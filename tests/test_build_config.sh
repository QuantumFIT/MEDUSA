#!/usr/bin/env bash
# Build-configuration checks: what the Makefile does on compilers and C
# libraries other than the one CI runs. Each is checked here on Linux/GCC by
# simulating the other platform, so that a regression shows up in every run,
# not only in the platform probe:
#
#   fat-lto-gcc      a GCC release build compiles with -ffat-lto-objects
#                    (fat objects let a later `make LTO=0` relink without a
#                    rebuild), and says nothing about it
#   fat-lto-apple    a compiler that rejects -ffat-lto-objects next to -flto,
#                    as Apple clang does, still builds - without the flag and
#                    without the warning meant for GCC
#   fat-lto-warning  GCC whose test compile fails gets the warning, once
#   cxx-literals-clang  USE_CXX=1 with a C++ compiler that rejects
#                    -fext-numeric-literals, as clang does: no C++ compile
#                    command passes it
#   cxx-literals-gcc USE_CXX=1 with g++: every C++ compile command passes it
#                    (the q suffix of __float128 literals in strict C++17)
#   f128-no-quadmath-link with glibc, the f128 links do not pass -lquadmath
#   softfloat-off    SOFTFLOAT=0: the f128 commands carry neither
#                    -DLEAF_F128_SOFTFLOAT nor softfloat.a
#   softfloat-auto-build  SOFTFLOAT=1 without a usable lib/softfloat (none,
#                    one built before its state was thread-local, or one built
#                    from another pin or other options) builds it first (make
#                    init-softfloat), one that is usable is left alone, a
#                    failed fetch stops before anything compiles, a missing
#                    parent directory or a stale lock does not hang it, a dry
#                    run does nothing, and the GMP build does not need SoftFloat
#   softfloat-pins-agree  the Makefile and cmake/softfloat.cmake pin the same
#                    SoftFloat commit and build it with the same options
#   softfloat-eps-override  LEAF_ABS_EPS / LEAF_REL_EPS with SoftFloat is an
#                    #error in the header and an error in make (which would
#                    otherwise only relink up-to-date objects), not ignored
#                    - only where the f128 float leaves are built, not for
#                    the f32/f64/f80 aliases, the GMP build or clean
#   gmp-no-quadmath  the GMP links do not pass -lquadmath, which macOS does
#                    not have (checked on the commands: a Linux linker with
#                    --as-needed drops it from the binary either way), and the
#                    GMP binaries do not depend on it
#
# The f128 leaf header's own checks, which do not depend on the build system,
# are in test_f128_header.sh (make test-build-config runs both; CTest runs
# that one as f128_header, and test_no_quadmath.sh checks a CMake tree's links).
#
# Run from the repository root (make test-build-config). The last check needs
# the GMP binaries, which make test-unit-gmp builds. The simulations of GCC need
# `gcc` to be GNU GCC; where it is not (macOS: Apple clang), they are skipped.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "${ROOT}"
# shellcheck source=test_summary.sh
source "${ROOT}/tests/test_summary.sh"
summary_init

WORKDIR="${ROOT}/.test-work/build_config_$$"
mkdir -p "${WORKDIR}"
trap 'rm -rf "${WORKDIR}"' EXIT

pass() { echo "OK   $1"; summary_record "$1" 0; }
fail() { echo "FAIL $1: $2"; summary_record "$1" 1; }
skip() { echo "SKIP $1 ($2)"; }

# GNU GCC, as the Makefile tells it from clang: __GNUC__ without __clang__.
GNU_GCC=0
if gcc -dM -E -x c /dev/null 2> /dev/null \
   | awk '$2 == "__clang__" { c = 1 } $2 == "__GNUC__" { g = 1 } END { exit !(g && !c) }'; then
    GNU_GCC=1
fi

# The makes below must run as top-level makes even under `make
# test-build-config`: the Makefile's warning is printed by the top level only.
make() { env -u MAKELEVEL -u MAKEFLAGS -u MFLAGS make "$@"; }

# The compile commands make would run for TARGET, one per line (make -n prints
# them with backslash continuations), and its own messages (warnings) on stderr.
dry_run() {
    local out="$1"; shift
    make --no-print-directory -n -B "$@" > "${out}.cmds" 2> "${out}.err" || true
    sed -e ':a' -e '/\\$/N; s/\\\n//; ta' "${out}.cmds" | grep -- ' -c src/' > "${out}.cc" || true
}

# ---------------------------------------------------------------------------
# Fat LTO objects.
# ---------------------------------------------------------------------------
if [[ "${GNU_GCC}" -eq 1 ]]; then
    dry_run "${WORKDIR}/gcc" buddy_doubles_f64 BUILD=release LTO=1 CC=gcc
    n=$(wc -l < "${WORKDIR}/gcc.cc")
    fat=$(grep -c -- '-ffat-lto-objects' "${WORKDIR}/gcc.cc" || true)
    if [[ "${n}" -gt 0 && "${fat}" -eq "${n}" ]] && ! grep -q 'failed a test compile' "${WORKDIR}/gcc.err"; then
        pass "fat-lto-gcc"
    else
        fail "fat-lto-gcc" "${fat} of ${n} compile commands have -ffat-lto-objects"
    fi
else
    skip "fat-lto-gcc" "gcc is not GNU GCC"
fi

# A stand-in for Apple clang: GCC underneath, but it rejects -ffat-lto-objects
# together with -flto (as Apple clang does) and identifies as clang.
APPLE_CC="${WORKDIR}/apple-cc"
cat > "${APPLE_CC}" <<'SH'
#!/bin/sh
lto=0; fat=0; dm=0
for a in "$@"; do
    case "$a" in -flto*) lto=1 ;; -ffat-lto-objects) fat=1 ;; -dM) dm=1 ;; esac
done
if [ "$lto" = 1 ] && [ "$fat" = 1 ]; then
    echo "clang: error: unsupported option '-ffat-lto-objects'" >&2
    exit 1
fi
if [ "$dm" = 1 ]; then exec gcc -D__clang__=1 "$@"; fi
exec gcc "$@"
SH
chmod +x "${APPLE_CC}"
dry_run "${WORKDIR}/apple" buddy_doubles_f64 BUILD=release LTO=1 CC="${APPLE_CC}"
n=$(wc -l < "${WORKDIR}/apple.cc")
fat=$(grep -c -- '-ffat-lto-objects' "${WORKDIR}/apple.cc" || true)
first=$(head -1 "${WORKDIR}/apple.cc")
# And one of those commands really compiles with it, into a scratch object.
if [[ "${n}" -gt 0 && "${fat}" -eq 0 ]] && ! grep -q 'failed a test compile' "${WORKDIR}/apple.err" \
   && eval "${first% -o *} -o ${WORKDIR}/probe.o" 2> "${WORKDIR}/apple.cc.err"; then
    pass "fat-lto-apple"
else
    fail "fat-lto-apple" "${fat} of ${n} commands have -ffat-lto-objects; warning: $(grep -c 'failed a test compile' "${WORKDIR}/apple.err" || true)"
    tail -3 "${WORKDIR}/apple.cc.err" 2>/dev/null || true
fi

# GCC whose test compile fails for some other reason (no LTO plugin, ...).
BROKEN_CC="${WORKDIR}/broken-gcc"
cat > "${BROKEN_CC}" <<'SH'
#!/bin/sh
for a in "$@"; do [ "$a" = -ffat-lto-objects ] && exit 1; done
exec gcc "$@"
SH
chmod +x "${BROKEN_CC}"
if [[ "${GNU_GCC}" -eq 1 ]]; then
    dry_run "${WORKDIR}/broken" buddy_doubles_f64 BUILD=release LTO=1 CC="${BROKEN_CC}"
    warnings=$(grep -c 'failed a test compile' "${WORKDIR}/broken.err" || true)
    if [[ "${warnings}" -eq 1 ]]; then
        pass "fat-lto-warning"
    else
        fail "fat-lto-warning" "expected one warning, got ${warnings}"
    fi
else
    skip "fat-lto-warning" "gcc is not GNU GCC"
fi

# USE_CXX=1: -fext-numeric-literals only for a C++ compiler that accepts it.
# GCC needs it for the q suffix of __float128 literals in strict C++17; clang
# rejects it as an unknown argument (Apple clang's builds failed on it). The
# stand-in is g++ underneath, rejecting the flag with clang's message.
cxx_literal_cmds() {
    dry_run "$1" buddy_doubles_f64 USE_CXX=1 CXX="$2"
    # The C++ compiles: the gates (-x c++) and sim_mosf.cpp.
    grep -E -- ' -x c\+\+ | -c src/sim_mosf\.cpp' "$1.cc" > "$1.cxx" || true
}
if command -v g++ > /dev/null 2>&1; then
    CLANG_CXX="${WORKDIR}/clang-cxx"
    cat > "${CLANG_CXX}" <<'SH'
#!/bin/sh
for a in "$@"; do
    if [ "$a" = -fext-numeric-literals ]; then
        echo "clang++: error: unknown argument: '-fext-numeric-literals'" >&2
        exit 1
    fi
done
exec g++ "$@"
SH
    chmod +x "${CLANG_CXX}"
    cxx_literal_cmds "${WORKDIR}/cxx-clang" "${CLANG_CXX}"
    n=$(wc -l < "${WORKDIR}/cxx-clang.cxx")
    with=$(grep -c -- '-fext-numeric-literals' "${WORKDIR}/cxx-clang.cxx" || true)
    if [[ "${n}" -gt 0 && "${with}" -eq 0 ]]; then
        pass "cxx-literals-clang"
    else
        fail "cxx-literals-clang" "${with} of ${n} C++ compile commands pass -fext-numeric-literals"
    fi
    if g++ -x c++ -std=c++17 -fext-numeric-literals -fsyntax-only - < /dev/null > /dev/null 2>&1; then
        cxx_literal_cmds "${WORKDIR}/cxx-gcc" g++
        n=$(wc -l < "${WORKDIR}/cxx-gcc.cxx")
        with=$(grep -c -- '-fext-numeric-literals' "${WORKDIR}/cxx-gcc.cxx" || true)
        if [[ "${n}" -gt 0 && "${with}" -eq "${n}" ]]; then
            pass "cxx-literals-gcc"
        else
            fail "cxx-literals-gcc" "${with} of ${n} C++ compile commands pass -fext-numeric-literals"
        fi
    else
        skip "cxx-literals-gcc" "g++ is not GNU g++"
    fi
else
    skip "cxx-literals-clang" "no g++ to stand in for clang++"
    skip "cxx-literals-gcc" "no g++"
fi

# The Makefile links libquadmath only where the leaf header falls back to it.
# make -q exits 1 when the goal is out of date, so the database goes to a file
# first (under pipefail the pipeline's status would be make's, not grep's).
make --no-print-directory -s -p -n -q LEAF_FLOAT_TYPE=3 > "${WORKDIR}/make-db" 2> /dev/null || true
if grep -qE '^F128_USES_LIBQUADMATH := [1-9]' "${WORKDIR}/make-db"; then
    skip "f128-no-quadmath-link" "no glibc *f128 here: f128 uses libquadmath"
else
    make --no-print-directory -n -B buddy_doubles_f128 2> /dev/null \
        | sed -e ':a' -e '/\\$/N; s/\\\n//; ta' \
        | grep -E -- '-o [^ ]*MEDUSA_buddy_doubles_f128( |$)' | grep -v -- ' -c ' > "${WORKDIR}/f128-links" || true
    if [[ "$(wc -l < "${WORKDIR}/f128-links")" -ge 1 ]] && ! grep -q -- '-lquadmath' "${WORKDIR}/f128-links"; then
        pass "f128-no-quadmath-link"
    else
        fail "f128-no-quadmath-link" "the f128 link passes -lquadmath (or was not found)"
    fi
fi

# ---------------------------------------------------------------------------
# SoftFloat f128 (SOFTFLOAT=1, the default on macOS).
# ---------------------------------------------------------------------------
make --no-print-directory -n -B buddy_doubles LEAF_FLOAT_TYPE=3 SOFTFLOAT=0 2> /dev/null \
    | sed -e ':a' -e '/\\$/N; s/\\\n//; ta' > "${WORKDIR}/sf-off.cmds" || true
ncc=$(grep -c -- ' -c ' "${WORKDIR}/sf-off.cmds" || true)
if [[ "${ncc}" -gt 0 ]] && ! grep -q -- 'LEAF_F128_SOFTFLOAT\|softfloat\.a' "${WORKDIR}/sf-off.cmds"; then
    pass "softfloat-off"
else
    fail "softfloat-off" "${ncc} compile commands; SoftFloat flags or library present: $(grep -c -- 'LEAF_F128_SOFTFLOAT\|softfloat\.a' "${WORKDIR}/sf-off.cmds" || true)"
fi

# No SoftFloat at all, one built before it had thread-local state (a library
# but no stamp), and one built from another pin or other options (a stamp with
# other contents, or an older empty one): softfloat-lib, which the f128 build
# waits for, fetches and builds it (init-softfloat). Checked with a repository
# that does not exist, so nothing is downloaded: the fetch is attempted and
# fails, and the f128 build stops before any object exists. A usable one
# (matching stamp and a library) is left alone. A dry run fetches nothing.
bad=""
for sf in sf-stale sf-other sf-empty sf-good; do
    mkdir -p "${WORKDIR}/${sf}/build/Linux-x86_64-GCC"
    : > "${WORKDIR}/${sf}/build/Linux-x86_64-GCC/softfloat.a"
done
echo "0000000 -DSOFTFLOAT_ROUND_ODD" > "${WORKDIR}/sf-other/.medusa-thread-local"
: > "${WORKDIR}/sf-empty/.medusa-thread-local"
make --no-print-directory -s -f Makefile -f - sf-built <<< 'sf-built: ; @echo $(SOFTFLOAT_BUILT)' \
    > "${WORKDIR}/sf-good/.medusa-thread-local"
NOREPO="${WORKDIR}/no-such-repo"
for sf in sf-none sf-stale sf-other sf-empty sf-good; do
    rc=0
    make --no-print-directory softfloat-lib SOFTFLOAT=1 SOFTFLOAT_DIR="${WORKDIR}/${sf}" \
        SOFTFLOAT_REPO="${NOREPO}" > "${WORKDIR}/${sf}-lib.log" 2>&1 || rc=$?
    if [[ "${sf}" == sf-good ]]; then
        [[ "${rc}" -eq 0 && ! -s "${WORKDIR}/${sf}-lib.log" ]] || bad+=" ${sf}(rebuilt: exit ${rc})"
    elif [[ "${rc}" -eq 0 ]] || ! grep -q 'building it (make init-softfloat)' "${WORKDIR}/${sf}-lib.log" \
         || ! grep -qF "${NOREPO}" "${WORKDIR}/${sf}-lib.log"; then
        bad+=" ${sf}(no fetch: exit ${rc})"
    fi
    [[ -e "${WORKDIR}/${sf}.lock" ]] && bad+=" ${sf}(lock left behind)"
done
# A SOFTFLOAT_DIR whose parent does not exist yet, and a lock left by a make
# that is gone (a PID that is not running): both go on to the fetch instead of
# waiting forever (bounded here by timeout).
mkdir -p "${WORKDIR}/sf-stalelock/softfloat.lock"
echo 999999999 > "${WORKDIR}/sf-stalelock/softfloat.lock/pid"
TO=()   # macOS has no timeout without coreutils; the check then just runs
command -v timeout > /dev/null && TO=(timeout 60)
for d in "${WORKDIR}/sf-nested/a/b/softfloat" "${WORKDIR}/sf-stalelock/softfloat"; do
    rc=0
    ${TO[@]+"${TO[@]}"} make --no-print-directory softfloat-lib SOFTFLOAT=1 SOFTFLOAT_DIR="${d}" \
        SOFTFLOAT_REPO="${NOREPO}" > "${WORKDIR}/sf-lockcase.log" 2>&1 || rc=$?
    if [[ "${rc}" -eq 0 || "${rc}" -eq 124 ]] \
       || ! grep -q 'building it (make init-softfloat)' "${WORKDIR}/sf-lockcase.log" \
       || [[ -e "${d}.lock" ]]; then
        bad+=" ${d#"${WORKDIR}/"}(exit ${rc})"
    fi
done
# The whole f128 build stops at the failed fetch, before compiling anything.
rc=0
mkdir -p "${WORKDIR}/sf-none2"
make --no-print-directory buddy_doubles LEAF_FLOAT_TYPE=3 SOFTFLOAT=1 \
    SOFTFLOAT_DIR="${WORKDIR}/sf-none2/softfloat" SOFTFLOAT_REPO="${NOREPO}" \
    OBJ_ROOT="${WORKDIR}/obj-sf-none2" > "${WORKDIR}/sf-none2.log" 2>&1 || rc=$?
nobj=$( { find "${WORKDIR}/obj-sf-none2" -name '*.o' 2> /dev/null || true; } | wc -l)
# ...and it stops there because the fetch failed, not for another reason (a
# compile that no longer waits for softfloat-lib would fail on softfloat.h).
if [[ "${rc}" -eq 0 || "${nobj}" -ne 0 ]] \
   || ! grep -q 'building it (make init-softfloat)' "${WORKDIR}/sf-none2.log" \
   || ! grep -qF "${NOREPO}" "${WORKDIR}/sf-none2.log" \
   || grep -q 'softfloat\.h' "${WORKDIR}/sf-none2.log"; then
    bad+=" build(exit ${rc}, ${nobj} objects, no failed fetch)"
fi
# A dry run prints the check but runs nothing: no fetch, no directory.
rc=0
make --no-print-directory -n buddy_doubles LEAF_FLOAT_TYPE=3 SOFTFLOAT=1 \
    SOFTFLOAT_DIR="${WORKDIR}/sf-dry" OBJ_ROOT="${WORKDIR}/obj-sf-dry" \
    > "${WORKDIR}/sf-dry.log" 2>&1 || rc=$?
[[ "${rc}" -eq 0 && ! -e "${WORKDIR}/sf-dry" && ! -e "${WORKDIR}/sf-dry.lock" ]] \
    || bad+=" dry-run(exit ${rc})"
# The GMP build with SoftFloat selected neither waits for it nor links it.
rc=0
make --no-print-directory -n -B buddy_gmp SOFTFLOAT=1 SOFTFLOAT_DIR="${WORKDIR}/sf-none" \
    > "${WORKDIR}/sf-gmp.cmds" 2>&1 || rc=$?
if [[ "${rc}" -ne 0 ]] || grep -q 'init-softfloat\|softfloat\.a' "${WORKDIR}/sf-gmp.cmds"; then
    bad+=" buddy_gmp(exit ${rc})"
fi
if [[ -z "${bad}" ]]; then
    pass "softfloat-auto-build"
else
    fail "softfloat-auto-build" "${bad# }"
    tail -3 "${WORKDIR}/sf-none-lib.log" 2> /dev/null || true
fi

# The two builds pin SoftFloat each; they must agree, commit and options.
mk_commit=$(sed -n 's/^SOFTFLOAT_COMMIT *:= *//p' Makefile)
cm_commit=$(sed -n 's/^set(MEDUSA_SOFTFLOAT_COMMIT *"\([0-9a-f]*\)".*/\1/p' cmake/softfloat.cmake)
mk_opts=$(make --no-print-directory -s -f Makefile -f - sf-opts <<< 'sf-opts: ; @echo $(SOFTFLOAT_OPTS)' \
          | tr ' ' '\n' | sed -n 's/^-D//p' | sort | tr '\n' ' ')
cm_opts=$(sed -n '/^set(MEDUSA_SOFTFLOAT_OPTS/,/)/p' cmake/softfloat.cmake \
          | sed 's/set(MEDUSA_SOFTFLOAT_OPTS//; s/)//' | tr -s ' \n' '\n' | sed '/^$/d' | sort | tr '\n' ' ')
if [[ -n "${mk_commit}" && "${mk_commit}" == "${cm_commit}" && -n "${mk_opts}" && "${mk_opts}" == "${cm_opts}" ]]; then
    pass "softfloat-pins-agree"
else
    fail "softfloat-pins-agree" "Makefile ${mk_commit} [${mk_opts}] vs cmake/softfloat.cmake ${cm_commit} [${cm_opts}]"
fi

# The epsilon check comes first in leaf_f128_soft.h, so this needs no SoftFloat.
printf '#include "leaf_primitive_double.h"\nint main(void) { return 0; }\n' > "${WORKDIR}/sf-eps.c"
bad=""
for eps in -DLEAF_ABS_EPS=1e-40 -DLEAF_REL_EPS=1e-30; do
    if gcc -fsyntax-only -DLEAF_F128_SOFTFLOAT -DLEAF_FLOAT_TYPE=3 "${eps}" \
           -I src/interface_implementations/leaf_primitives "${WORKDIR}/sf-eps.c" \
           > "${WORKDIR}/sf-eps.log" 2>&1 \
       || ! grep -q 'cannot be overridden in the SoftFloat' "${WORKDIR}/sf-eps.log"; then
        bad+=" ${eps}"
    fi
done
# And through make, which must refuse before it looks at the objects: with
# them up to date it would only relink, and the #error never runs.
for eps in LEAF_ABS_EPS=1e-6 LEAF_REL_EPS=1e-20; do
    rc=0
    make --no-print-directory -n buddy_doubles LEAF_FLOAT_TYPE=3 SOFTFLOAT=1 "${eps}" \
        > "${WORKDIR}/sf-eps-make.log" 2>&1 || rc=$?
    if [[ "${rc}" -eq 0 ]] || ! grep -q 'cannot be overridden in the SoftFloat' "${WORKDIR}/sf-eps-make.log"; then
        bad+=" make ${eps}"
    fi
done
# Only a build of the f128 float leaves refuses: f128 is only the default leaf
# type, so the f32/f64/f80 aliases (their own make builds the other type), the
# GMP build and clean take the overrides; the f128 alias does not.
for alias in buddy_doubles_f32 buddy_doubles_f64 buddy_doubles_f80 buddy_gmp clean; do
    make --no-print-directory -n "${alias}" SOFTFLOAT=1 LEAF_ABS_EPS=1e-6 \
        > "${WORKDIR}/sf-eps-alias.log" 2>&1 || bad+=" make ${alias} (refused)"
done
rc=0
make --no-print-directory -n buddy_doubles_f128 SOFTFLOAT=1 LEAF_ABS_EPS=1e-6 \
    > "${WORKDIR}/sf-eps-alias.log" 2>&1 || rc=$?
if [[ "${rc}" -eq 0 ]] || ! grep -q 'cannot be overridden in the SoftFloat' "${WORKDIR}/sf-eps-alias.log"; then
    bad+=" make buddy_doubles_f128 (exit ${rc}, no refusal)"
fi
if [[ -z "${bad}" ]]; then
    pass "softfloat-eps-override"
else
    fail "softfloat-eps-override" "no #error for:${bad}"
    head -3 "${WORKDIR}/sf-eps.log"
fi

# ---------------------------------------------------------------------------
# GMP builds must not depend on libquadmath.
# ---------------------------------------------------------------------------
deps() {
    if command -v readelf > /dev/null; then readelf -d "$1"
    elif command -v otool > /dev/null; then otool -L "$1"
    else return 1
    fi
}
# The link commands first: the default leaf type is f128, so CLIBS carries
# -lquadmath, and a GMP link that used it would fail on macOS.
make --no-print-directory -n -B buddy_gmp ./test_unit_leaf_gmp ./test_stress_gmp \
    2> /dev/null | sed -e ':a' -e '/\\$/N; s/\\\n//; ta' \
    | grep -E -- '-o [^ ]*(MEDUSA_buddy_gmp|test_unit_leaf_gmp|test_stress_gmp)( |$)' \
    | grep -v -- ' -c ' > "${WORKDIR}/gmp-links" || true
links=$(wc -l < "${WORKDIR}/gmp-links")
withqm=$(grep -c -- '-lquadmath' "${WORKDIR}/gmp-links" || true)
bad=""
checked=0
[[ "${links}" -ge 3 ]] || bad+=" (found ${links} of 3 GMP link commands)"
[[ "${withqm}" -eq 0 ]] || bad+=" (${withqm} GMP link commands pass -lquadmath)"
for b in MEDUSA_buddy_gmp test_unit_leaf_gmp; do
    [ -x "$b" ] || continue
    checked=$((checked + 1))
    out=$(deps "$b") || { bad+=" $b(no readelf/otool)"; continue; }
    grep -q quadmath <<< "${out}" && bad+=" $b"
done
if [[ "${checked}" -eq 0 ]]; then
    fail "gmp-no-quadmath" "no GMP binaries found (run make buddy_gmp test-unit-gmp first)"
elif [[ -n "${bad}" ]]; then
    fail "gmp-no-quadmath" "linked against libquadmath:${bad}"
else
    pass "gmp-no-quadmath"
fi

summary_print "test_build_config"
exit $?
