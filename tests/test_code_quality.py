"""Unit tests of .github/scripts/code_quality.py, the Code quality check.

The script decides whether a pull request fails, so its own logic is tested
here, without the tools it drives: `run` - the only place it starts a process
- is replaced by a fake that returns prepared tool output. Covered:

- the three parsers (compiler warnings, cppcheck, shellcheck);
- normalisation: findings do not depend on line numbers, nor on how a path
  is spelt; each location counts once, however many builds report it;
- the comparison: new findings, and more occurrences of an existing one, fail
  (exit 1, one annotation each); fixed, fewer and moved ones do not, and the
  job summary gets the table;
- the collectors refuse incomplete runs: CMake failing to configure, a
  failed build, a missing compile_commands.json, cppcheck stopping or giving
  up on a file, shellcheck unable to read or parse a file;
- each compiler collection configures a fresh tree with the warning flags;
- cppcheck replays the C and C++ compile commands of compile_commands.json,
  each unit once, in its own language, the units in parallel but read in a
  fixed order; third-party code is left out of every check;
- what is built: both BDD packages (MoToBuddy and Sylvan), every leaf type,
  f128 on both routes (native, SoftFloat), the C++ gate path, with options
  CMakeLists.txt defines; a checkout whose CMake does not read one of them
  (a base from before it) is not collected, rather than built differently;
- the base a change is compared against, for each event.

Run from the repository root: python3 -m unittest -v tests/test_code_quality.py
"""
import contextlib
import importlib.util
import io
import json
import os
import re
import shlex
import subprocess
import tempfile
import threading
import time
import unittest
from unittest import mock

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
_spec = importlib.util.spec_from_file_location(
    "code_quality", os.path.join(ROOT, ".github", "scripts", "code_quality.py"))
cq = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(cq)


def done(returncode=0, stdout="", stderr=""):
    return subprocess.CompletedProcess([], returncode, stdout, stderr)


class FakeRun:
    """Stands in for code_quality.run: answers each command from a list of
    (prefix, CompletedProcess) pairs, the first matching prefix winning (the
    answer may also be a function of the command, returning one), and
    raises CalledProcessError for check=True on a non-zero exit, as
    subprocess.run does."""

    def __init__(self, answers):
        self.answers = answers
        self.calls = []

    def __call__(self, cmd, check=False, **kw):
        self.calls.append(list(cmd))
        for prefix, res in self.answers:
            if cmd[:len(prefix)] == prefix:
                if callable(res):
                    res = res(cmd)
                if check and res.returncode != 0:
                    raise subprocess.CalledProcessError(res.returncode, cmd)
                return res
        raise AssertionError(f"unexpected command: {cmd}")


def configured(commands="", returncode=0):
    """A fake `cmake -S . -B TREE ...` that writes TREE/compile_commands.json
    with an entry for each line of commands that compiles (has -c), the
    source being the word after -c, as CMake writes them."""
    def answer(cmd):
        tree = cmd[cmd.index("-B") + 1]
        os.makedirs(tree, exist_ok=True)
        entries = []
        for line in commands.splitlines():
            args = shlex.split(line)
            if "-c" in args:
                entries.append({"directory": os.getcwd(), "command": line,
                                "file": args[args.index("-c") + 1]})
        with open(os.path.join(tree, "compile_commands.json"), "w", encoding="utf-8") as f:
            json.dump(entries, f)
        return done(returncode, "CMake Error: boom\n" if returncode else "")
    return answer


CONFIGURE = ["cmake", "-S"]
BUILD = ["cmake", "--build"]


class InTempDir(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self._cwd = os.getcwd()
        os.chdir(self._tmp.name)
        self.addCleanup(self._tmp.cleanup)
        self.addCleanup(os.chdir, self._cwd)

    def quiet(self, fn, *args):
        """Calls fn, keeping the script's progress output out of the test log."""
        with contextlib.redirect_stdout(io.StringIO()):
            return fn(*args)


class Parsers(unittest.TestCase):
    def test_gcc_warning(self):
        m = cq.GCC_WARNING.match("src/sim.c:120:5: warning: unused variable 'x' [-Wunused-variable]")
        self.assertEqual((m["file"], m["loc"], m["msg"], m["flag"]),
                         ("src/sim.c", "120:5", "unused variable 'x'", "-Wunused-variable"))
        # without a flag, and not a note or an error
        self.assertIsNone(cq.GCC_WARNING.match("src/sim.c:1:1: warning: oops")["flag"])
        self.assertIsNone(cq.GCC_WARNING.match("src/sim.c:1:1: note: declared here"))
        self.assertIsNone(cq.GCC_WARNING.match("src/sim.c:1:1: error: expected ';'"))

    def test_cppcheck_line(self):
        m = cq.CPPCHECK_LINE.match("src/htab.c:42:1:warning:nullPointer:Possible null pointer dereference: t")
        self.assertEqual((m["file"], m["loc"], m["sev"], m["id"], m["msg"]),
                         ("src/htab.c", "42:1", "warning", "nullPointer", "Possible null pointer dereference: t"))

    def test_shellcheck_line(self):
        m = cq.SHELLCHECK_LINE.match("tests/x.sh:7:3: warning: Quote this to prevent word splitting. [SC2046]")
        self.assertEqual((m["file"], m["loc"], m["sev"], m["id"]), ("tests/x.sh", "7:3", "warning", "SC2046"))

    def test_file_names_with_colons(self):
        # a file name ends at the first :line:column:, so colons in it are kept
        m = cq.GCC_WARNING.match("src/a:b.c:3:4: warning: x [-Wunused]")
        self.assertEqual((m["file"], m["loc"], m["msg"]), ("src/a:b.c", "3:4", "x"))
        m = cq.CPPCHECK_LINE.match("src/a:b.c:3:4:error:preprocessorErrorDirective:#error x: 1:2:")
        self.assertEqual((m["file"], m["loc"], m["id"], m["msg"]),
                         ("src/a:b.c", "3:4", "preprocessorErrorDirective", "#error x: 1:2:"))
        m = cq.SHELLCHECK_LINE.match("tests/check:mode.sh:2:1: error: Couldn't parse this if expression. [SC1073]")
        self.assertEqual((m["file"], m["loc"], m["id"]), ("tests/check:mode.sh", "2:1", "SC1073"))


class Normalisation(InTempDir):
    def test_message_line_references(self):
        self.assertEqual(cq.norm_msg(" shadows the one at line 347 "), "shadows the one at line N")
        self.assertEqual(cq.norm_msg("outline 3"), "outline 3")    # only the word "line"

    def test_paths(self):
        os.makedirs("src")
        self.assertEqual(cq.norm_path("src/../src/sim.c"), os.path.join("src", "sim.c"))
        self.assertEqual(cq.norm_path(os.path.abspath("src/sim.c")), os.path.join("src", "sim.c"))

    def test_moved_lines_are_the_same_finding(self):
        """A finding moved by an unrelated edit above it is not new."""
        before = cq.GCC_WARNING.match("src/a.c:10:1: warning: unused variable 'x' [-Wunused-variable]")
        after = cq.GCC_WARNING.match("src/a.c:57:9: warning: unused variable 'x' [-Wunused-variable]")
        key = lambda m: (cq.norm_path(m["file"]), m["flag"], cq.norm_msg(m["msg"]))
        self.assertEqual(key(before), key(after))

    def test_write_counts_locations_and_sorts(self):
        # b.c:3:1 twice (two builds report it): one occurrence; b.c:8:1 another
        f = [("b.c", "3:1", "-Wx", "m"), ("a.c", "1:1", "-Wy", "n"),
             ("b.c", "3:1", "-Wx", "m"), ("b.c", "8:1", "-Wx", "m")]
        self.quiet(cq.write, f, "out.txt")
        with open("out.txt", encoding="utf-8") as fh:
            self.assertEqual(fh.read(), "a.c\t-Wy\tn\t1\nb.c\t-Wx\tm\t2\n")
        self.assertEqual(cq.read("out.txt"), {("a.c", "-Wy", "n"): 1, ("b.c", "-Wx", "m"): 2})


class Compare(InTempDir):
    def files(self, base, head):
        """base, head: (file, kind, message) per occurrence; each at a line
        of its own, so a repeated finding is a second occurrence."""
        at = lambda items: [(f, f"{i}:1", k, m) for i, (f, k, m) in enumerate(items, 1)]
        self.quiet(cq.write, at(base), "base.txt")
        self.quiet(cq.write, at(head), "head.txt")

    def run_compare(self):
        out = io.StringIO()
        with contextlib.redirect_stdout(out), mock.patch.dict(os.environ, {"GITHUB_STEP_SUMMARY": "summary.md"}):
            rc = cq.compare("gcc", "base.txt", "head.txt")
        return rc, out.getvalue()

    def test_new_fails_with_an_annotation_each(self):
        old, new1, new2 = ("a.c", "-Wx", "old"), ("b.c", "-Wy", "new one"), ("c.c", "-Wz", "new two")
        self.files([old], [old, new1, new2])
        rc, out = self.run_compare()
        self.assertEqual(rc, 1)
        self.assertEqual(out.count("::error "), 2)
        self.assertIn("::error file=b.c,title=gcc: new -Wy::new one", out)
        with open("summary.md", encoding="utf-8") as fh:
            summary = fh.read()
        self.assertIn("| **new** | **2** |", summary)
        self.assertIn("| fixed | 0 |", summary)

    def test_fixed_and_existing_pass(self):
        old, gone = ("a.c", "-Wx", "old"), ("b.c", "-Wy", "fixed")
        self.files([old, gone], [old])
        rc, out = self.run_compare()
        self.assertEqual(rc, 0)
        self.assertNotIn("::error", out)
        self.assertIn("| fixed | 1 |", out)
        self.assertIn("Fixed by this change", out)

    def test_another_occurrence_of_an_existing_finding_fails(self):
        old = ("a.c", "-Wunused-variable", "unused variable 'x'")
        self.files([old], [old, old])
        rc, out = self.run_compare()
        self.assertEqual(rc, 1)
        self.assertIn("::error file=a.c,title=gcc: new -Wunused-variable::unused variable 'x' "
                      "(1 more than on the base)", out)
        self.assertIn("| **new** | **1** |", out)
        self.assertIn("| this change | 2 |", out)
        self.assertIn("a.c  -Wunused-variable  unused variable 'x'  (x2)", out)

    def test_fewer_occurrences_are_fixed(self):
        old = ("a.c", "-Wx", "m")
        self.files([old, old, old], [old])
        rc, out = self.run_compare()
        self.assertEqual(rc, 0)
        self.assertIn("| fixed | 2 |", out)
        self.assertIn("| **new** | **0** |", out)
        self.assertIn("| base | 3 |", out)

    def test_moved_occurrences_are_not_new(self):
        # the same two occurrences, both moved down by an edit above them
        self.quiet(cq.write, [("a.c", "3:1", "-Wx", "m"), ("a.c", "9:1", "-Wx", "m")], "base.txt")
        self.quiet(cq.write, [("a.c", "13:1", "-Wx", "m"), ("a.c", "19:1", "-Wx", "m")], "head.txt")
        rc, out = self.run_compare()
        self.assertEqual(rc, 0)
        self.assertNotIn("::error", out)

    def test_base_not_collected_passes_with_a_notice(self):
        self.files([], [("a.c", "-Wx", "m")])
        with open("base.txt", "w", encoding="utf-8") as f:
            f.write(cq.NOT_COLLECTED)
        rc, out = self.run_compare()
        self.assertEqual(rc, 0)
        self.assertNotIn("::error", out)
        self.assertIn("::notice title=gcc: not compared::", out)
        self.assertIn("This change: 1 finding(s).", out)

    def test_change_not_collected_fails(self):
        self.files([], [])
        with open("head.txt", "w", encoding="utf-8") as f:
            f.write(cq.NOT_COLLECTED)
        rc, out = self.run_compare()
        self.assertEqual(rc, 1)
        self.assertIn("::error title=gcc: not collected::this change: no CMakeLists.txt", out)

    def test_reason_reaches_the_report(self):
        self.files([], [("a.c", "-Wx", "m")])
        with open("base.txt", "w", encoding="utf-8") as f:
            f.write(cq.NOT_COLLECTED_PREFIX + "its CMake build has no option MEDUSA_X\n")
        rc, out = self.run_compare()
        self.assertEqual(rc, 0)
        self.assertIn("::notice title=gcc: not compared::the base: its CMake build has no option MEDUSA_X", out)

    def test_nothing_on_either_side(self):
        self.files([], [])
        rc, out = self.run_compare()
        self.assertEqual(rc, 0)
        self.assertIn("| **new** | **0** |", out)


GOOD_BUILD = done(0, "src/sim.c:3:1: warning: unused variable 'x' [-Wunused-variable]\n"
                     "src/sim.c:9:1: warning: unused variable 'x' [-Wunused-variable]\n"
                     "src/sim.c:3:1: warning: unused variable 'x' [-Wunused-variable]\n")


class Collectors(InTempDir):
    def setUp(self):
        super().setUp()
        # a checkout with a CMake build (see test_no_cmake_build_is_not_collected)
        open("CMakeLists.txt", "w", encoding="utf-8").close()

    def collect(self, fn, fake, *args):
        with mock.patch.object(cq, "run", fake), contextlib.redirect_stdout(io.StringIO()):
            return fn(*args)

    def test_warnings_counted_once_per_location(self):
        # lines 3 and 9: two occurrences; line 3 again (another variant): not a third
        fake = FakeRun([(CONFIGURE, done()), (BUILD, GOOD_BUILD)])
        self.collect(cq.collect_warnings, fake, "clang", "w.txt")
        self.assertEqual(cq.read("w.txt"), {("src/sim.c", "-Wunused-variable", "unused variable 'x'"): 2})

    def test_warnings_configure_a_tree_with_the_flags(self):
        fake = FakeRun([(CONFIGURE, done()), (BUILD, done())])
        self.collect(cq.collect_warnings, fake, "clang", "w.txt")
        configure, build = fake.calls
        tree = configure[configure.index("-B") + 1]
        self.assertEqual(tree, os.path.join("build", "code-quality", "warnings-clang"))
        self.assertEqual(build[:3], ["cmake", "--build", tree])
        self.assertIn("-k", build)              # every unit, not up to the first error
        for arg in ("-DCMAKE_C_COMPILER=clang", "-DCMAKE_CXX_COMPILER=clang++",
                    f"-DCMAKE_C_FLAGS={cq.WARN_FLAGS}", f"-DCMAKE_CXX_FLAGS={cq.WARN_FLAGS}",
                    "-DCMAKE_BUILD_TYPE=Release", "-DMEDUSA_LTO=OFF"):
            self.assertIn(arg, configure)
        for name, value in cq.WARNING_TREES["clang"].items():
            self.assertIn(f"-D{name}={value}", configure)

    def test_warnings_start_from_a_fresh_tree(self):
        # objects left by an earlier collection would not compile (or warn) again
        stale = os.path.join("build", "code-quality", "warnings-gcc", "stale.o")
        os.makedirs(os.path.dirname(stale))
        open(stale, "w", encoding="utf-8").close()
        fake = FakeRun([(CONFIGURE, done()), (BUILD, done())])
        self.collect(cq.collect_warnings, fake, "gcc", "w.txt")
        self.assertFalse(os.path.exists(stale))

    def test_warnings_tree_that_cannot_be_removed(self):
        os.makedirs(os.path.join("build", "code-quality", "warnings-gcc"))
        fake = FakeRun([(CONFIGURE, done()), (BUILD, GOOD_BUILD)])
        with mock.patch.object(cq.shutil, "rmtree", side_effect=PermissionError(13, "Permission denied")), \
             self.assertRaises(SystemExit) as e:
            self.collect(cq.collect_warnings, fake, "gcc", "w.txt")
        self.assertIn("cannot remove the previous tree", str(e.exception.code))
        self.assertEqual(fake.calls, [])            # neither configured nor built
        self.assertFalse(os.path.exists("w.txt"))

    def test_warnings_third_party_dropped(self):
        # Sylvan's and Lace's headers are compiled into interface_sylvan.c
        build = done(0, "build/code-quality/warnings-gcc/_deps/sylvan-src/src/sylvan_mtbdd.h:7:3: warning: "
                        "unused parameter 'a' [-Wunused-parameter]\n"
                        "lib/sylvan/src/sylvan_mtbdd.h:7:3: warning: unused parameter 'a' [-Wunused-parameter]\n"
                        "src/interface_implementations/backends/interface_sylvan.c:5:1: warning: "
                        "unused variable 'y' [-Wunused-variable]\n")
        fake = FakeRun([(CONFIGURE, done()), (BUILD, build)])
        self.collect(cq.collect_warnings, fake, "gcc", "w.txt")
        self.assertEqual(cq.read("w.txt"), {
            ("src/interface_implementations/backends/interface_sylvan.c", "-Wunused-variable",
             "unused variable 'y'"): 1})

    def test_warnings_in_the_generated_wrappers_are_ours(self):
        build = done(0, "build/code-quality/warnings-gcc/cxx_gates/gates.cpp:2:1: warning: "
                        "extra ';' [-Wpedantic]\n"
                        "build/code-quality/warnings-gcc/include/nlohmann/json.hpp:9:1: warning: "
                        "extra ';' [-Wpedantic]\n")
        fake = FakeRun([(CONFIGURE, done()), (BUILD, build)])
        self.collect(cq.collect_warnings, fake, "gcc", "w.txt")
        self.assertEqual(cq.read("w.txt"), {
            ("build/code-quality/warnings-gcc/cxx_gates/gates.cpp", "-Wpedantic", "extra ';'"): 1})

    def test_no_cmake_build_is_not_collected(self):
        # a base from before the CMake build (main): marked, nothing run
        os.remove("CMakeLists.txt")
        for fn, args in ((cq.collect_warnings, ("gcc", "w.txt")), (cq.collect_cppcheck, ("w.txt",))):
            with self.subTest(fn.__name__):
                fake = FakeRun([])
                self.collect(fn, fake, *args)
                self.assertEqual(fake.calls, [])
                self.assertIsNone(cq.read("w.txt"))

    def test_unused_options_parsed(self):
        out = ("-- Generating done\nCMake Warning:\n  " + cq.CMAKE_UNUSED + "\n\n"
               "    MEDUSA_F128_SOFTFLOAT\n    MEDUSA_X\n\n\n-- Build files have been written\n")
        # CMake indents the header by two spaces and the names by four
        self.assertEqual(cq.unused_options(out), ["MEDUSA_F128_SOFTFLOAT", "MEDUSA_X"])
        self.assertEqual(cq.unused_options("-- Generating done\n"), [])

    def test_option_the_checkout_lacks_is_not_collected(self):
        # a base from before an option: CMake ignores the -D, so the tree
        # would be a different build; marked instead, nothing built
        unused = done(0, "CMake Warning:\n  " + cq.CMAKE_UNUSED + "\n\n    MEDUSA_F128_SOFTFLOAT\n\n")
        for fn, args in ((cq.collect_warnings, ("clang", "w.txt")), (cq.collect_cppcheck, ("w.txt",))):
            with self.subTest(fn.__name__):
                fake = FakeRun([(CONFIGURE, unused)])
                self.collect(fn, fake, *args)
                self.assertEqual(len(fake.calls), 1)        # configured, not built
                self.assertIsNone(cq.read("w.txt"))
                self.assertEqual(cq.not_collected("w.txt"),
                                 "its CMake build has no option MEDUSA_F128_SOFTFLOAT")

    def test_unused_non_medusa_variable_is_collected(self):
        # CMake's own (a toolchain variable a generator ignores) do not matter
        unused = done(0, "CMake Warning:\n  " + cq.CMAKE_UNUSED + "\n\n    CMAKE_CXX_COMPILER\n\n")
        fake = FakeRun([(CONFIGURE, unused), (BUILD, GOOD_BUILD)])
        self.collect(cq.collect_warnings, fake, "gcc", "w.txt")
        self.assertIsNotNone(cq.read("w.txt"))

    def test_warnings_failed_configure(self):
        fake = FakeRun([(CONFIGURE, done(1, "CMake Error: f128 needs libquadmath\n")), (BUILD, GOOD_BUILD)])
        with self.assertRaises(SystemExit) as e:
            self.collect(cq.collect_warnings, fake, "gcc", "w.txt")
        self.assertIn("could not configure", str(e.exception.code))
        self.assertEqual(len(fake.calls), 1)
        self.assertFalse(os.path.exists("w.txt"))

    def test_warnings_failed_build(self):
        fake = FakeRun([(CONFIGURE, done()),
                        (BUILD, done(2, "src/x.c:1:1: error: expected ';'\nmake: *** [x.o] Error 1\n"))])
        with self.assertRaises(SystemExit) as e:
            self.collect(cq.collect_warnings, fake, "gcc", "w.txt")
        self.assertIn("build failed", str(e.exception.code))
        self.assertFalse(os.path.exists("w.txt"))

    def test_compile_commands_parsed(self):
        tree = "t"
        os.makedirs(tree)
        entries = [
            {"command": "/usr/bin/cc -I src -Isrc/inc -D LEAF=3 -DX -isystem /opt/i -isystem/opt/j "
                        "-include src/h.h -o a.o -c src/sim.c", "file": "src/sim.c"},
            {"command": "/usr/bin/c++ -std=c++17 -DUSE_MOSF -o b.o -c src/sim_mosf.cpp", "file": "src/sim_mosf.cpp"},
            # gates.c as C++: a generated wrapper, or -x c++
            {"arguments": ["/usr/bin/c++", "-o", "g.o", "-c", "/w/build/cxx_gates/gates.cpp"],
             "file": "/w/build/cxx_gates/gates.cpp"},
            {"command": "clang -x c++ -c src/htab.c", "file": "src/htab.c"},
            # a .c file through a C++ driver is C++ (USE_CXX=1, LANGUAGE CXX)
            {"command": "/usr/bin/x86_64-linux-gnu-g++ -c src/gates.c", "file": "src/gates.c"},
            # an entry with a directory of its own
            {"command": "cc -I../src/inc -include ../src/h.h -c src/x.c", "file": "src/x.c", "directory": "/w/b"},
            # the dependencies' own units, and non-C sources, are not analysed
            {"command": "cc -c /w/build/t/_deps/motobuddy-src/src/bdd.c", "file": "/w/build/t/_deps/motobuddy-src/src/bdd.c"},
            {"command": "cc -c lib/a.s", "file": "lib/a.s"},
        ]
        with open(os.path.join(tree, "compile_commands.json"), "w", encoding="utf-8") as f:
            json.dump([{"directory": "/w", **e} for e in entries], f)
        self.assertEqual(cq.compile_commands(tree), [
            # relative paths are relative to the entry's directory
            ("/w/src/sim.c", "c", ["-I/w/src", "-I/w/src/inc", "-DLEAF=3", "-DX", "-I/opt/i", "-I/opt/j"],
             ["/w/src/h.h"]),
            ("/w/src/sim_mosf.cpp", "c++", ["-DUSE_MOSF"], []),
            ("/w/build/cxx_gates/gates.cpp", "c++", [], []),
            ("/w/src/htab.c", "c++", [], []),
            ("/w/src/gates.c", "c++", [], []),
            ("/w/b/src/x.c", "c", ["-I/w/src/inc"], ["/w/src/h.h"]),
        ])

    def test_compile_commands_missing(self):
        # a tree CMake did not finish configuring
        with self.assertRaises(SystemExit) as e:
            cq.compile_commands("nowhere")
        self.assertIn("cannot read", str(e.exception.code))

    def test_cppcheck_failed_configure(self):
        fake = FakeRun([(CONFIGURE, configured("gcc -c src/a.c -o a.o", returncode=1)),
                        (["cppcheck"], done(0))])
        with self.assertRaises(SystemExit) as e:
            self.collect(cq.collect_cppcheck, fake, "c.txt")
        self.assertIn("could not configure", str(e.exception.code))
        self.assertFalse(any(c[0] == "cppcheck" for c in fake.calls))
        self.assertFalse(os.path.exists("c.txt"))

    def test_cppcheck_stopped(self):
        fake = FakeRun([(CONFIGURE, configured("gcc -c src/a.c -o a.o\n")),
                        (["cppcheck"], done(1, "", "src/a.c:1:1:error:syntaxError:..."))])
        with self.assertRaises(SystemExit) as e:
            self.collect(cq.collect_cppcheck, fake, "c.txt")
        self.assertIn("cppcheck failed on src/a.c", str(e.exception.code))
        self.assertFalse(os.path.exists("c.txt"))

    def test_cppcheck_no_compile_commands(self):
        fake = FakeRun([(CONFIGURE, configured(""))])
        with self.assertRaises(SystemExit) as e:
            self.collect(cq.collect_cppcheck, fake, "c.txt")
        self.assertIn("no compile commands", str(e.exception.code))

    def test_cppcheck_findings(self):
        fake = FakeRun([(CONFIGURE, configured("gcc -c src/a.c -o a.o\n")),
                        (["cppcheck"], done(0, "", "src/a.c:5:1:warning:nullPointer:Possible null\n"
                                                   "src/a.c:9:1:error:arrayIndexOutOfBounds:Array 'a[2]' accessed at index 2\n"))])
        self.collect(cq.collect_cppcheck, fake, "c.txt")
        # A real bug of severity error is a finding like any other.
        self.assertEqual(cq.read("c.txt"), {("src/a.c", "warning:nullPointer", "Possible null"): 1,
                                            ("src/a.c", "error:arrayIndexOutOfBounds",
                                             "Array 'a[2]' accessed at index 2"): 1})

    def test_cppcheck_same_unit_analysed_once(self):
        # Two variants compile the same unit alike: cppcheck runs once.
        fake = FakeRun([(CONFIGURE, configured("gcc -c src/a.c -o a.o\ngcc -c src/a.c -o b.o\n")),
                        (["cppcheck"], done(0))])
        self.collect(cq.collect_cppcheck, fake, "c.txt")
        configure = [c for c in fake.calls if c[:2] == CONFIGURE]
        self.assertEqual(len(configure), 1)
        for name, value in cq.CPPCHECK_TREE.items():
            self.assertIn(f"-D{name}={value}", configure[0])
        self.assertEqual(len([c for c in fake.calls if c[0] == "cppcheck"]), 1)

    def test_cppcheck_languages_and_stubs(self):
        out = "gcc -c src/a.c -o a.o\ng++ -c src/b.cpp -o b.o\n"
        fake = FakeRun([(CONFIGURE, configured(out)), (["cppcheck"], done(0))])
        self.collect(cq.collect_cppcheck, fake, "c.txt")
        runs = {c[-1]: c for c in fake.calls if c[0] == "cppcheck"}
        self.assertIn("--language=c", runs["src/a.c"])
        self.assertIn("--std=c11", runs["src/a.c"])
        self.assertIn("--language=c++", runs["src/b.cpp"])
        self.assertIn("--std=c++17", runs["src/b.cpp"])
        # with the column, so two findings on one line stay two
        self.assertIn("--template={file}:{line}:{column}:{severity}:{id}:{message}", runs["src/a.c"])
        # the stand-in <quadmath.h> directory, after the build's own -I
        stubs = [a for a in runs["src/a.c"] if a.startswith("-I") and a.endswith("stubs")]
        self.assertEqual(len(stubs), 1)

    def test_cppcheck_knows_the_compiler_and_glibc(self):
        # what the f128 leaf header tests: __float128, GCC, and a glibc new
        # enough for the *f128 functions (it #errors without one)
        fake = FakeRun([(CONFIGURE, configured("gcc -c src/a.c -o a.o\n")), (["cppcheck"], done(0))])
        self.collect(cq.collect_cppcheck, fake, "c.txt")
        cmd = next(c for c in fake.calls if c[0] == "cppcheck")
        defs = dict(a[2:].split("=", 1) for a in cmd if a.startswith("-D") and "=" in a)
        self.assertEqual(defs["__SIZEOF_FLOAT128__"], "16")
        self.assertIn("__GNUC__", defs)
        self.assertEqual(defs["__GLIBC__"], "2")
        self.assertGreaterEqual(int(defs["__GLIBC_MINOR__"]), 26)

    def test_cppcheck_units_run_in_parallel(self):
        # Both cppcheck runs must be in progress at once to pass the barrier;
        # run one after the other, the first waits alone and the barrier breaks.
        barrier = threading.Barrier(2, timeout=5)
        base = FakeRun([(CONFIGURE, configured("gcc -c src/a.c -o a.o\ngcc -c src/b.c -o b.o\n")),
                        (["cppcheck"], done(0))])

        def fake(cmd, check=False, **kw):
            if cmd[0] == "cppcheck":
                barrier.wait()
            return base(cmd, check, **kw)
        with mock.patch.object(cq.os, "cpu_count", return_value=4):
            self.collect(cq.collect_cppcheck, fake, "c.txt")
        self.assertEqual(cq.read("c.txt"), {})

    def test_cppcheck_each_unit_has_its_own_prelude(self):
        out = "gcc -include src/x.h -c src/a.c -o a.o\ngcc -include src/y.h -c src/b.c -o b.o\n"
        fake = FakeRun([(CONFIGURE, configured(out)), (["cppcheck"], done(0))])
        self.collect(cq.collect_cppcheck, fake, "c.txt")
        preludes = {next(a for a in c if a.startswith("--include=")) for c in fake.calls if c[0] == "cppcheck"}
        self.assertEqual(len(preludes), 2)

    def test_cppcheck_results_read_in_order(self):
        # src/a.c is slower than src/b.c, and both fail: the report names
        # a.c, the first in the build's order, not the first to finish.
        base = FakeRun([(CONFIGURE, configured("gcc -c src/a.c -o a.o\ngcc -c src/b.c -o b.o\n")),
                        (["cppcheck"], done(2, "", "boom"))])

        def fake(cmd, check=False, **kw):
            if cmd[0] == "cppcheck" and cmd[-1] == "src/a.c":
                time.sleep(0.2)
            return base(cmd, check, **kw)
        with mock.patch.object(cq.os, "cpu_count", return_value=4), self.assertRaises(SystemExit) as e:
            self.collect(cq.collect_cppcheck, fake, "c.txt")
        self.assertIn("cppcheck failed on src/a.c", str(e.exception.code))
        self.assertFalse(os.path.exists("c.txt"))

    def test_cppcheck_gave_up_on_a_file(self):
        # cppcheck exits 0 although it stopped at the #error: no file
        # analysed, so no findings to compare - the collection fails.
        for aborted in sorted(cq.CPPCHECK_ABORTS):
            with self.subTest(aborted):
                fake = FakeRun([(CONFIGURE, configured("gcc -c src/a.c -o a.o\n")),
                                (["cppcheck"], done(0, "", f"src/h.h:88:1:error:{aborted}:#error \"no\"\n"))])
                with self.assertRaises(SystemExit) as e:
                    self.collect(cq.collect_cppcheck, fake, "c.txt")
                self.assertIn("could not analyse src/a.c", str(e.exception.code))
                self.assertFalse(os.path.exists("c.txt"))

    def test_cppcheck_aborts_listed(self):
        # every ID that means cppcheck stopped analysing a file
        self.assertEqual(cq.CPPCHECK_ABORTS, {
            "syntaxError", "preprocessorErrorDirective", "unknownMacro", "internalAstError",
            "internalError", "cppcheckError", "cppcheckLimit", "instantiationError"})

    def test_cppcheck_abort_in_third_party_code_still_stops(self):
        # the unit including it was not analysed, whoever's the header is
        fake = FakeRun([(CONFIGURE, configured("g++ -c src/b.cpp -o b.o\n")),
                        (["cppcheck"], done(0, "", "build/code-quality/cppcheck/include/nlohmann/json.hpp:1:1:error:cppcheckLimit:x\n"))])
        with self.assertRaises(SystemExit) as e:
            self.collect(cq.collect_cppcheck, fake, "c.txt")
        self.assertIn("could not analyse src/b.cpp", str(e.exception.code))

    def test_cppcheck_third_party_dropped(self):
        fake = FakeRun([(CONFIGURE, configured("g++ -c src/b.cpp -o b.o\n")),
                        (["cppcheck"], done(0, "", "build/code-quality/cppcheck/include/nlohmann/json.hpp:1:1:warning:accessMoved:x\n"
                                                   "src/b.cpp:2:1:warning:nullPointerOutOfMemory:y\n"))])
        self.collect(cq.collect_cppcheck, fake, "c.txt")
        self.assertEqual(cq.read("c.txt"), {("src/b.cpp", "warning:nullPointerOutOfMemory", "y"): 1})

    def test_shellcheck_unreadable_file(self):
        fake = FakeRun([(["git"], done(0, "a.sh\0b.sh\0")),
                        (["shellcheck"], done(2, "b.sh: openBinaryFile: does not exist"))])
        with self.assertRaises(SystemExit) as e:
            self.collect(cq.collect_shellcheck, fake, "s.txt")
        self.assertIn("shellcheck failed (2)", str(e.exception.code))

    def test_shellcheck_unparsable_script(self):
        # what shellcheck 0.11 prints for an `if` without `fi`, exit status 1
        bad = ("bad.sh:2:1: error: Couldn't find 'fi' for this 'if'. [SC1046]\n"
               "bad.sh:2:1: error: Couldn't parse this if expression. Fix to allow more checks. [SC1073]\n"
               "bad.sh:4:1: error: Expected 'fi' matching previously mentioned 'if'. [SC1047]\n"
               "bad.sh:4:1: error: Expected 'fi'. Fix any mentioned problems and try again. [SC1072]\n")
        # either code alone stops the collection
        without = lambda code: "\n".join(l for l in bad.splitlines() if code not in l)
        for out in (bad, without("SC1073"), without("SC1072")):
            with self.subTest(out=out):
                fake = FakeRun([(["git", "ls-files"], done(0, "bad.sh\0")), (["shellcheck"], done(1, out))])
                with self.assertRaises(SystemExit) as e:
                    self.collect(cq.collect_shellcheck, fake, "s.txt")
                self.assertIn("shellcheck could not parse bad.sh", str(e.exception.code))
                self.assertFalse(os.path.exists("s.txt"))

    def test_shellcheck_other_sc1_codes_are_findings(self):
        # a syntax warning in a script that parses
        out = "a.sh:3:9: warning: This \\c will be a regular 'c' in this context. [SC1001]\n"
        fake = FakeRun([(["git", "ls-files"], done(0, "a.sh\0")), (["shellcheck"], done(1, out))])
        self.collect(cq.collect_shellcheck, fake, "s.txt")
        self.assertEqual(cq.read("s.txt"), {("a.sh", "SC1001", "This \\c will be a regular 'c' in this context."): 1})

    def test_shellcheck_findings_and_paths_with_spaces(self):
        fake = FakeRun([(["git"], done(0, "a.sh\0dir/with space.sh\0")),
                        (["shellcheck"], done(1, "a.sh:3:1: warning: Quote this. [SC2086]\n"))])
        self.collect(cq.collect_shellcheck, fake, "s.txt")
        self.assertEqual(fake.calls[1][-2:], ["a.sh", "dir/with space.sh"])
        self.assertEqual(cq.read("s.txt"), {("a.sh", "SC2086", "Quote this."): 1})

    def test_shellcheck_unparsable_script_with_a_colon_in_its_name(self):
        out = "tests/check:mode.sh:2:1: error: Couldn't parse this if expression. [SC1073]\n"
        fake = FakeRun([(["git", "ls-files"], done(0, "tests/check:mode.sh\0")), (["shellcheck"], done(1, out))])
        with self.assertRaises(SystemExit) as e:
            self.collect(cq.collect_shellcheck, fake, "s.txt")
        self.assertIn("shellcheck could not parse tests/check:mode.sh", str(e.exception.code))

    def test_shellcheck_third_party_dropped(self):
        fake = FakeRun([(["git", "ls-files"], done(0, "lib/x/run.sh\0a.sh\0")),
                        (["shellcheck"], done(1, "lib/x/run.sh:3:1: warning: Quote this. [SC2086]\n"
                                                 "a.sh:3:1: warning: Quote this. [SC2086]\n"))])
        self.collect(cq.collect_shellcheck, fake, "s.txt")
        self.assertEqual(cq.read("s.txt"), {("a.sh", "SC2086", "Quote this."): 1})

    def test_shellcheck_unparsable_third_party_script_still_stops(self):
        out = "lib/x/run.sh:2:1: error: Couldn't parse this if expression. [SC1073]\n"
        fake = FakeRun([(["git", "ls-files"], done(0, "lib/x/run.sh\0")), (["shellcheck"], done(1, out))])
        with self.assertRaises(SystemExit):
            self.collect(cq.collect_shellcheck, fake, "s.txt")


class WhatIsChecked(unittest.TestCase):
    """The configured trees: dropping a variant would quietly leave code
    unchecked, with every check still passing."""

    TREES = {"warnings-gcc": cq.WARNING_TREES["gcc"], "warnings-clang": cq.WARNING_TREES["clang"],
             "cppcheck": cq.CPPCHECK_TREE}

    def test_every_tree_has_both_bdd_packages_and_gmp(self):
        # MoToBuddy is always built; Sylvan only when asked
        for name, tree in self.TREES.items():
            with self.subTest(tree=name):
                self.assertEqual(tree["MEDUSA_SYLVAN"], "ON")
                self.assertEqual(tree["MEDUSA_GMP"], "ON")

    def test_gcc_builds_every_float_type_and_the_cxx_gates(self):
        self.assertEqual(set(cq.WARNING_TREES["gcc"]["MEDUSA_FLOAT_TYPES"].split(";")),
                         {"f32", "f64", "f80", "f128"})
        self.assertEqual(cq.WARNING_TREES["gcc"]["MEDUSA_CXX_GATES"], "ON")

    def test_clang_builds_every_float_type_and_the_cxx_gates(self):
        self.assertEqual(set(cq.WARNING_TREES["clang"]["MEDUSA_FLOAT_TYPES"].split(";")),
                         {"f32", "f64", "f80", "f128"})
        self.assertEqual(cq.WARNING_TREES["clang"]["MEDUSA_CXX_GATES"], "ON")

    def test_f128_on_both_routes(self):
        # native binary128 with GCC; SoftFloat (macOS's route) with clang
        self.assertEqual(cq.WARNING_TREES["gcc"]["MEDUSA_F128_SOFTFLOAT"], "OFF")
        self.assertEqual(cq.WARNING_TREES["clang"]["MEDUSA_F128_SOFTFLOAT"], "ON")

    def test_cppcheck_covers_a_float_type_and_the_cxx_gates(self):
        self.assertEqual(cq.CPPCHECK_TREE["MEDUSA_FLOAT_TYPES"], "f128")
        self.assertEqual(cq.CPPCHECK_TREE["MEDUSA_CXX_GATES"], "ON")

    def test_options_exist(self):
        # CMake accepts any -D, so a renamed option would be silently ignored
        with open(os.path.join(ROOT, "CMakeLists.txt"), encoding="utf-8") as f:
            cmake = f.read()
        for name, tree in self.TREES.items():
            for option in tree:
                with self.subTest(tree=name, option=option):
                    self.assertRegex(cmake, r"(option|set)\(\s*" + option + r"\b")


class BaseRevision(unittest.TestCase):
    def test_events(self):
        sha, before = "a" * 40, "b" * 40
        self.assertEqual(cq.base_revision("pull_request", sha, before), sha)
        self.assertEqual(cq.base_revision("push", sha, before), before)
        # a push that created the branch: GitHub reports an all-zero before
        self.assertEqual(cq.base_revision("push", "", cq.NULL_SHA), "devel")
        self.assertEqual(cq.base_revision("push", "", ""), "devel")
        self.assertEqual(cq.base_revision("workflow_dispatch", "", ""), "devel")
        # a pull_request event without its base is not taken at face value
        self.assertEqual(cq.base_revision("pull_request", "", before), "devel")


if __name__ == "__main__":
    unittest.main()
