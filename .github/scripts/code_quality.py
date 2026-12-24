#!/usr/bin/env python3
"""Collect code-quality findings, and compare two sets of them.

The Code quality workflow runs each collector twice, on the pull request and
on its base, and fails only on findings the pull request adds. Existing ones
are reported but do not block anything, so the check can be required from the
start and the backlog paid off separately.

A finding is identified by file, kind and message, *not* by line: unrelated
edits move every line below them, and a line-sensitive diff would report all
of those as new. What is compared is how often each finding occurs, so a
second, identical finding in the same file (the same unused variable name in
another function, say) is new. Occurrences are told apart by their location
(line and column) within one collection, where builds and variants that report
the same location count once.

  code_quality.py warnings --compiler gcc|clang --out F   compiler warnings
  code_quality.py cppcheck --out F                         static analysis
  code_quality.py shellcheck --out F                       shell scripts
  code_quality.py compare --name N BASE HEAD               new findings -> exit 1
  code_quality.py base --event E [--pr-base SHA] [--before SHA]
                                                           what to compare against

Each collector runs in the current directory, which must be a MEDUSA checkout.
The compiler collectors configure fresh CMake trees under build/code-quality/
(FetchContent clones MoToBuddy, Sylvan and Lace into each, so git and network
access are needed); shellcheck needs only the checkout.
"""
import argparse
import os
import re
import json
import shlex
import shutil
import subprocess  # nosec B404
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

# Added to the Release flags (-O2 -g): several warnings (maybe-uninitialized,
# for one) only appear with the optimiser on. LTO is off so that every warning
# is reported at compile time, once per file.
WARN_FLAGS = "-Wall -Wextra"

# Where the collectors configure their CMake trees, one per collection,
# relative to the checkout.
BUILD_ROOT = os.path.join("build", "code-quality")

# The variants each tree builds (MEDUSA's CMake options). Every leaf type
# compiles the shared sources with different macros, so all of them are built,
# on both backends: MoToBuddy and Sylvan (interface_sylvan.c, sylvan_compat/),
# and the C++ gate path (gates.c compiled as C++, and sim_mosf.cpp). f128 is
# built on both routes: GCC's tree on the native binary128 type, clang's on
# Berkeley SoftFloat (MEDUSA_F128_SOFTFLOAT=ON), the route macOS takes, with
# clang as there. The test harnesses are not built.
WARNING_TREES = {
    "gcc": {"MEDUSA_FLOAT_TYPES": "f32;f64;f80;f128", "MEDUSA_GMP": "ON",
            "MEDUSA_CXX_GATES": "ON", "MEDUSA_SYLVAN": "ON", "MEDUSA_F128_SOFTFLOAT": "OFF"},
    "clang": {"MEDUSA_FLOAT_TYPES": "f32;f64;f80;f128", "MEDUSA_GMP": "ON",
              "MEDUSA_CXX_GATES": "ON", "MEDUSA_SYLVAN": "ON", "MEDUSA_F128_SOFTFLOAT": "ON"},
}

# The tree whose compile commands cppcheck replays: one float type and GMP,
# as the same sources are compiled with different force-included (-include)
# headers for the two leaf representations, on both backends, with the C++
# gate path. Only configured: compile_commands.json and the headers the
# dependencies generate (nlohmann/json, lace.h) exist once CMake has run.
# Units that two variants compile alike are analysed once.
CPPCHECK_TREE = {"MEDUSA_FLOAT_TYPES": "f128", "MEDUSA_GMP": "ON",
                 "MEDUSA_CXX_GATES": "ON", "MEDUSA_SYLVAN": "ON", "MEDUSA_F128_SOFTFLOAT": "OFF"}

# Where the findings of third-party code land, as paths norm_path returns:
# MoToBuddy, Sylvan and Lace, and the headers they bundle (nlohmann/json),
# which FetchContent puts in each collector tree's _deps/ (and include/), and
# lib/, where the Makefile's `make init` put them. Neither the compiler
# warnings nor cppcheck's findings in them are this repository's to fix. The
# rest of a tree is MEDUSA's own (the generated C++ gate wrappers, cxx_gates/).
THIRD_PARTY = re.compile(r"^(lib/|build/code-quality/[^/]+/(_deps|include)/)")

CXX_SOURCES = (".cpp", ".cc", ".cxx")
CXX_DRIVERS = ("g++", "c++", "clang++")

# What a compiler collector writes, instead of findings, on a checkout it
# cannot collect on as asked, with the reason after the prefix. compare() then
# has nothing to compare against: for the base it says so and passes, for the
# change itself it fails.
#  - No CMake build: a base from before the CMake migration (main, until devel
#    is merged into it; a branch cut before it).
#  - A tree option (-D) the checkout's CMake build does not read: a base from
#    before the option was added. CMake ignores an unknown -D (with a warning
#    only), so that base would build a different set of variants, and the
#    findings of the ones it lacks would all look new.
NOT_COLLECTED_PREFIX = "# not collected: "
NOT_COLLECTED = NOT_COLLECTED_PREFIX + "no CMakeLists.txt in this checkout\n"

# How CMake lists the -D variables the project never read, after configuring:
# the header, a blank line, then one indented name per line.
CMAKE_UNUSED = "Manually-specified variables were not used by the project:"

# cppcheck reports these when it gave up on a file (or never got past its
# preprocessing), and still exits 0. The file is then not analysed at all, so
# they stop the collection rather than becoming findings: as findings, the
# same failure on the base would make them "existing" and the check would
# pass on code nobody looked at. Real bugs of severity error (nullPointer,
# arrayIndexOutOfBounds, ...) stay findings.
CPPCHECK_ABORTS = {
    "syntaxError", "preprocessorErrorDirective", "unknownMacro",
    "internalAstError", "internalError", "cppcheckError",
    # internal limits (cppcheckLimit: the leak checker's recursion limit) and
    # template instantiation failures end the file's analysis the same way
    "cppcheckLimit", "instantiationError",
}

# shellcheck reports a script it cannot parse with these (SC1073: "Couldn't
# parse this ...", SC1072: "... Fix any mentioned problems and try again"),
# exits 1 as for any finding, and checks nothing else in that script. As
# findings, the same failure on the base would hide every change to it. The
# other SC1xxx (syntax warnings in a script that does parse) stay findings.
SHELLCHECK_ABORTS = {"SC1072", "SC1073"}

# A file name may contain colons, so it ends at the first :line:column:.
GCC_WARNING = re.compile(r"^(?P<file>[^:\s].*?):(?P<loc>\d+:\d+): warning: (?P<msg>.*?)(?: \[(?P<flag>-W[^\]]+)\])?$")
CPPCHECK_LINE = re.compile(r"^(?P<file>.+?):(?P<loc>\d+:\d+):(?P<sev>[a-z]+):(?P<id>[A-Za-z0-9_]+):(?P<msg>.*)$")
SHELLCHECK_LINE = re.compile(r"^(?P<file>.+?):(?P<loc>\d+:\d+): (?P<sev>[a-z]+): (?P<msg>.*) \[(?P<id>SC\d+)\]$")


def norm_path(path):
    """Repository-relative, with ../ folded, so base and head agree."""
    return os.path.relpath(os.path.normpath(os.path.join(os.getcwd(), path)))


def norm_msg(msg):
    # Messages that cite another line ("... at line 347") would differ on
    # every unrelated edit above that line.
    return re.sub(r"\bline \d+\b", "line N", msg).strip()


def write(findings, out):
    """findings: (file, location, kind, message) as collected, a location
    reported more than once (by several builds) counting once. Written as
    file, kind, message and the number of locations, without the locations
    themselves, which any edit above them would change."""
    counts = {}
    for file, _loc, kind, msg in set(findings):
        counts[(file, kind, msg)] = counts.get((file, kind, msg), 0) + 1
    with open(out, "w", encoding="utf-8") as f:
        f.writelines("\t".join((*key, str(n))) + "\n" for key, n in sorted(counts.items()))
    print(f"{len(counts)} distinct finding(s), {sum(counts.values())} occurrence(s) -> {out}")


def run(cmd, check=False, **kw):
    """Run cmd (a list, no shell) and echo it, as `set -x` would.

    The only place this script starts a process. The commands are fixed tool
    names (cmake, cppcheck, shellcheck, git) with arguments taken from the
    repository itself (compile_commands.json, `git ls-files`), run in CI on the
    repository's own checkout. Most callers read the exit status themselves,
    hence check=False by default.
    """
    print("+ " + " ".join(shlex.quote(c) for c in cmd), flush=True)
    return subprocess.run(cmd, check=check, **kw)  # nosec B603 # nosemgrep


def unused_options(cmake_output):
    """The -D variables CMake reports it never read, from its configure output."""
    lines = cmake_output.splitlines()
    names = []
    for i, line in enumerate(lines):
        if line.strip() == CMAKE_UNUSED:
            for name in lines[i + 1:]:
                if not name.strip():
                    if names:
                        break
                    continue
                if not name.startswith(" "):
                    break
                names.append(name.strip())
    return names


def configure(name, options, out, compiler="gcc", flags=""):
    """Configures a fresh CMake tree BUILD_ROOT/name with the given MEDUSA
    options and returns its path. Fresh, so that every unit compiles (and
    warns) again, whatever an earlier collection left there.

    If this checkout's CMake build does not read one of the MEDUSA options,
    the tree is not what was asked for: writes the reason to out (see
    NOT_COLLECTED_PREFIX) and returns None."""
    cc, cxx = ("gcc", "g++") if compiler == "gcc" else ("clang", "clang++")
    tree = os.path.join(BUILD_ROOT, name)
    # A tree that could not be removed would let make reuse its objects without
    # printing their warnings again, so its report would show them as fixed.
    try:
        shutil.rmtree(tree)
    except FileNotFoundError:
        pass
    except OSError as e:
        sys.exit(f"cannot remove the previous tree {tree}: {e}")
    cmd = ["cmake", "-S", ".", "-B", tree, "-G", "Unix Makefiles",
           "-DCMAKE_BUILD_TYPE=Release", f"-DCMAKE_C_COMPILER={cc}", f"-DCMAKE_CXX_COMPILER={cxx}",
           f"-DCMAKE_C_FLAGS={flags}", f"-DCMAKE_CXX_FLAGS={flags}",
           "-DMEDUSA_LTO=OFF", "-DMEDUSA_TESTS=OFF", "-DCMAKE_EXPORT_COMPILE_COMMANDS=ON",
           *(f"-D{k}={v}" for k, v in options.items())]
    res = run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if res.returncode != 0:
        print(res.stdout[-4000:])
        sys.exit(f"cmake could not configure {tree} ({res.returncode})")
    unknown = [o for o in unused_options(res.stdout) if o.startswith("MEDUSA_")]
    if unknown:
        with open(out, "w", encoding="utf-8") as f:
            f.write(f"{NOT_COLLECTED_PREFIX}its CMake build has no option {', '.join(unknown)}\n")
        print(f"{os.getcwd()}: CMake does not read {', '.join(unknown)}: not collected -> {out}")
        return None
    return tree


def no_cmake_build(out):
    """True, having written NOT_COLLECTED to out, if this checkout has no
    CMake build to collect on."""
    if os.path.isfile("CMakeLists.txt"):
        return False
    with open(out, "w", encoding="utf-8") as f:
        f.write(NOT_COLLECTED)
    print(f"No CMakeLists.txt in {os.getcwd()}: not collected -> {out}")
    return True


def collect_warnings(compiler, out):
    if no_cmake_build(out):
        return
    findings = []
    tree = configure(f"warnings-{compiler}", WARNING_TREES[compiler], out, compiler, WARN_FLAGS)
    if tree is None:
        return
    # -k: report every unit's warnings, not just those built before a failure
    # (which fails the collection anyway, below). --output-sync keeps each
    # unit's output in one piece: with -j, interleaved diagnostics turn into
    # lines no pattern can parse.
    cmd = ["cmake", "--build", tree, f"-j{os.cpu_count() or 2}", "--", "-k", "--output-sync=target"]
    res = run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    for line in res.stdout.splitlines():
        m = GCC_WARNING.match(line)
        if m and not THIRD_PARTY.match(norm_path(m["file"])):
            findings.append((norm_path(m["file"]), m["loc"], m["flag"] or "-W", norm_msg(m["msg"])))
    if res.returncode != 0:
        # A build that stops early would just report fewer warnings and so
        # look like an improvement. The errors come first: with make -k
        # they can be anywhere in the output, not just at its end.
        lines = res.stdout.splitlines()
        errors = [i for i, line in enumerate(lines)
                  if re.search(r"\berror\b|undefined reference|\*\*\*", line)]
        for i in errors[:40]:
            print("\n".join(lines[max(0, i - 2):i + 3]))
            print("--")
        print(res.stdout[-4000:])
        sys.exit(f"build failed: {tree}")
    write(findings, out)


def compile_commands(tree):
    """(source, language, -I/-D flags, -include headers) for every C and C++
    unit of MEDUSA's own in tree's compile_commands.json; language is "c" or
    "c++". The dependencies' units (in _deps/) are left out: their findings
    are not this repository's, and analysing them would only take time."""
    path = os.path.join(tree, "compile_commands.json")
    try:
        with open(path, encoding="utf-8") as f:
            entries = json.load(f)
    except (OSError, ValueError) as e:
        sys.exit(f"cannot read {path}: {e}")
    units = []
    for entry in entries:
        # Relative paths in an entry are relative to its directory (CMake
        # writes absolute ones, but the format allows both).
        at = lambda path, d=entry["directory"]: os.path.normpath(os.path.join(d, path))
        src = at(entry["file"])
        if f"{os.sep}_deps{os.sep}" in src:
            continue
        args = entry.get("arguments") or shlex.split(entry["command"])
        driver = os.path.basename(args[0])
        if src.endswith(CXX_SOURCES) or driver in CXX_DRIVERS or driver.endswith("-g++"):
            lang = "c++"
        elif src.endswith(".c"):
            lang = "c"
        else:
            continue
        flags, includes = [], []
        it = iter(args[1:])
        for a in it:
            if a in ("-I", "-isystem"):
                flags.append("-I" + at(next(it)))
            elif a == "-D":
                flags.append(a + next(it))
            elif a.startswith("-isystem"):
                flags.append("-I" + at(a[len("-isystem"):]))
            elif a.startswith("-I"):
                flags.append("-I" + at(a[2:]))
            elif a.startswith("-D"):
                flags.append(a)
            elif a == "-include":
                includes.append(at(next(it)))
            elif a == "-x":
                lang = "c++" if next(it) == "c++" else lang
        units.append((src, lang, flags, includes))
    return units


def collect_cppcheck(out):
    """Replays the compile commands of CPPCHECK_TREE through cppcheck.

    The units are independent cppcheck runs, so they run in parallel, one per
    CPU; their results are then read in a fixed order (that of
    compile_commands.json), so the report and the first failure reported do
    not depend on timing.
    """
    if no_cmake_build(out):
        return
    with tempfile.TemporaryDirectory() as tmp:
        # cppcheck does not read the system headers (missingIncludeSystem is
        # suppressed), so the f128 leaf header's __has_include(<quadmath.h>)
        # test fails and its #error stops every f128 unit. An empty stand-in
        # lets the analysis through; quadmath's functions are then unknown to
        # cppcheck, as every other library function it has no config for.
        stubs = os.path.join(tmp, "stubs")
        os.mkdir(stubs)
        open(os.path.join(stubs, "quadmath.h"), "w", encoding="utf-8").close()
        jobs = []                                   # (src, lang, cppcheck command)
        seen = set()
        tree = configure("cppcheck", CPPCHECK_TREE, out)
        if tree is None:
            return
        units = compile_commands(tree)
        if not units:
            sys.exit(f"no compile commands found in {tree}")
        for src, lang, flags, includes in units:
            key = (src, lang, tuple(flags), tuple(includes))
            if key in seen:
                continue
            seen.add(key)
            # cppcheck honours only one --include, so the force-included
            # headers go through one prelude, one per unit as they run
            # at the same time.
            prelude = os.path.join(tmp, f"prelude-{len(jobs)}.h")
            with open(prelude, "w", encoding="utf-8") as f:
                f.writelines(f'#include "{os.path.abspath(inc)}"\n' for inc in includes)
            std = ["--language=c++", "--std=c++17"] if lang == "c++" else ["--language=c", "--std=c11"]
            cmd = ["cppcheck", "-q", *std, "--enable=warning,portability,performance",
                   "--inline-suppr", "--suppress=missingIncludeSystem",
                   # cppcheck does not know the compiler's predefined macros,
                   # nor glibc's version, which comes from <features.h>, a
                   # system header it does not read: without it, the f128
                   # leaf header's "glibc 2.26 or newer" #error stops every
                   # f128 unit. 2.39 is Ubuntu 24.04's.
                   "-D__SIZEOF_FLOAT128__=16", "-D__GNUC__=13",
                   "-D__GLIBC__=2", "-D__GLIBC_MINOR__=39",
                   f"--include={prelude}",
                   "--template={file}:{line}:{column}:{severity}:{id}:{message}", *flags,
                   # after the build's own -I, as the system headers come
                   f"-I{stubs}", norm_path(src)]
            jobs.append((norm_path(src), lang, cmd))

        def analyse(job):
            return run(job[2], stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)

        # map() yields the results in the order of jobs, whatever finishes first.
        with ThreadPoolExecutor(max_workers=os.cpu_count() or 2) as pool:
            results = list(pool.map(analyse, jobs))

    findings = []
    for (src, lang, _), res in zip(jobs, results):
        # Without --error-exitcode, cppcheck exits 0 whatever it finds, so
        # anything else means it did not run to the end - and a partial report
        # would make the comparison pass on findings it never saw. The same
        # goes for a file it gave up on.
        if res.returncode != 0:
            sys.exit(f"cppcheck failed on {src} ({res.returncode}):\n{res.stderr}")
        for line in res.stderr.splitlines():
            m = CPPCHECK_LINE.match(line)
            if not m:
                continue
            if m["id"] in CPPCHECK_ABORTS:
                sys.exit(f"cppcheck could not analyse {src} ({lang}): {line}")
            path = norm_path(m["file"])
            if THIRD_PARTY.match(path):
                continue
            findings.append((path, m["loc"], f"{m['sev']}:{m['id']}", norm_msg(m["msg"])))
    write(findings, out)


def collect_shellcheck(out):
    # NUL-separated, so a path with a space stays one argument.
    out_z = run(["git", "ls-files", "-z", "*.sh"], check=True, stdout=subprocess.PIPE,
                text=True).stdout
    files = [f for f in out_z.split("\0") if f]
    res = run(["shellcheck", "-S", "warning", "-f", "gcc", *files],
              stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    # 1 means findings; anything else (2: a file could not be read, ...) means
    # the scan itself failed, and its report would be incomplete.
    if res.returncode not in (0, 1):
        sys.exit(f"shellcheck failed ({res.returncode}):\n{res.stdout}")
    findings = []
    for line in res.stdout.splitlines():
        m = SHELLCHECK_LINE.match(line)
        if not m:
            continue
        if m["id"] in SHELLCHECK_ABORTS:
            sys.exit(f"shellcheck could not parse {m['file']}: {line}")
        path = norm_path(m["file"])
        if THIRD_PARTY.match(path):
            continue
        findings.append((path, m["loc"], m["id"], norm_msg(m["msg"])))
    write(findings, out)


NULL_SHA = "0" * 40


def base_revision(event, pr_base, before):
    """The commit a change is compared against: the pull request's base, the
    branch's previous tip for a push, and devel otherwise - a manual run, or
    a push that created the branch (GitHub reports an all-zero `before`)."""
    if event == "pull_request" and pr_base:
        return pr_base
    if event == "push" and before and before != NULL_SHA:
        return before
    return "devel"


def not_collected(path):
    """Why the collector did not collect (see NOT_COLLECTED_PREFIX), or None."""
    with open(path, encoding="utf-8") as f:
        first = f.readline()
    if first.startswith(NOT_COLLECTED_PREFIX):
        return first[len(NOT_COLLECTED_PREFIX):].strip()
    return None


def read(path):
    """{(file, kind, message): occurrences}, or None if the collector did not
    collect (NOT_COLLECTED_PREFIX)."""
    if not_collected(path) is not None:
        return None
    counts = {}
    with open(path, encoding="utf-8") as f:
        for line in f:
            if line.strip():
                *key, n = line.rstrip("\n").split("\t")
                counts[tuple(key)] = int(n)
    return counts


def show(items):
    """One line per finding, its count when more than one."""
    return ["  ".join(key) + (f"  (x{n})" if n > 1 else "") for key, n in items]


def report(text):
    print(text)
    summary = os.environ.get("GITHUB_STEP_SUMMARY")
    if summary:
        with open(summary, "a", encoding="utf-8") as f:
            f.write(text + "\n")


def compare(name, base_path, head_path):
    base, head = read(base_path), read(head_path)
    if head is None:
        why = not_collected(head_path)
        report(f"### {name}\n\nNothing was collected on this change: {why}.")
        print(f"::error title={name}: not collected::this change: {why}")
        return 1
    if base is None:
        # Nothing to tell new findings from existing ones: the check passes,
        # and says why, with what this change has.
        why = not_collected(base_path)
        lines = [f"### {name}", "",
                 (f"Nothing was collected on the base ({why}: it predates what this "
                  "check builds), so nothing is compared."), "",
                 f"This change: {sum(head.values())} finding(s).", ""]
        if head:
            lines += ["<details><summary>All findings in this change</summary>", "", "```"]
            lines += show(sorted(head.items()))
            lines += ["```", "</details>", ""]
        report("\n".join(lines))
        print(f"::notice title={name}: not compared::the base: {why}")
        return 0
    # More occurrences than on the base are new, fewer are fixed.
    new = sorted((k, n - base.get(k, 0)) for k, n in head.items() if n > base.get(k, 0))
    fixed = sorted((k, n - head.get(k, 0)) for k, n in base.items() if n > head.get(k, 0))
    total = lambda items: sum(n for _, n in items)
    lines = [f"### {name}", "",
             "| | findings |", "|---|---|",
             f"| base | {total(base.items())} |", f"| this change | {total(head.items())} |",
             f"| **new** | **{total(new)}** |", f"| fixed | {total(fixed)} |", ""]
    if new:
        lines += ["New findings (they fail the check):", "", "```"]
        lines += show(new)
        lines += ["```", ""]
    if fixed:
        lines += ["<details><summary>Fixed by this change</summary>", "", "```"]
        lines += show(fixed)
        lines += ["```", "</details>", ""]
    if head:
        lines += ["<details><summary>All findings in this change</summary>", "", "```"]
        lines += show(sorted(head.items()))
        lines += ["```", "</details>", ""]
    report("\n".join(lines))
    for (file, kind, msg), n in new:
        # GitHub annotation on the file (no line: findings are line-free).
        more = f" ({n} more than on the base)" if base.get((file, kind, msg)) else ""
        print(f"::error file={file},title={name}: new {kind}::{msg}{more}")
    return 1 if new else 0


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest="cmd", required=True)
    w = sub.add_parser("warnings")
    w.add_argument("--compiler", choices=sorted(WARNING_TREES), required=True)
    w.add_argument("--out", required=True)
    for name in ("cppcheck", "shellcheck"):
        sub.add_parser(name).add_argument("--out", required=True)
    c = sub.add_parser("compare")
    c.add_argument("--name", required=True)
    c.add_argument("base")
    c.add_argument("head")
    b = sub.add_parser("base")
    b.add_argument("--event", required=True)
    b.add_argument("--pr-base", default="")
    b.add_argument("--before", default="")
    a = p.parse_args()
    out = os.path.abspath(a.out) if hasattr(a, "out") else None
    if a.cmd == "warnings":
        collect_warnings(a.compiler, out)
    elif a.cmd == "cppcheck":
        collect_cppcheck(out)
    elif a.cmd == "shellcheck":
        collect_shellcheck(out)
    elif a.cmd == "base":
        print(base_revision(a.event, a.pr_base, a.before))
    else:
        sys.exit(compare(a.name, a.base, a.head))


if __name__ == "__main__":
    main()
