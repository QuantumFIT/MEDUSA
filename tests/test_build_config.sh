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
#   f128-no-quadmath f128 compiles where <quadmath.h> is missing (clang on
#                    Linux, macOS): it no longer needs GCC's libquadmath
#   f128-libc        f128 on a C library without glibc's *f128 functions and
#                    without libquadmath stops with the #error that says so,
#                    not at link time
#   f128-libquadmath without glibc but with GCC's libquadmath (musl, FreeBSD,
#                    macOS x86_64 with GCC), f128 falls back to it: builds,
#                    links with -lquadmath and prints sqrt(2)
#   f128-no-binary128 f128 on a target with neither __float128 nor a 128-bit
#                    long double (arm64 macOS) stops with its #error
#   f128-no-quadmath-link with glibc, the f128 links do not pass -lquadmath
#   gmp-no-quadmath  the GMP links do not pass -lquadmath, which macOS does
#                    not have (checked on the commands: a Linux linker with
#                    --as-needed drops it from the binary either way), and the
#                    GMP binaries do not depend on it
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

# ---------------------------------------------------------------------------
# f128 without <quadmath.h>: GCC's own include directory, minus quadmath*.h,
# in place of the real one - what clang on Linux sees. f128 must compile there,
# and stop with its own #error where the C library or the target lacks it.
# ---------------------------------------------------------------------------
if [[ "${GNU_GCC}" -eq 1 ]]; then
    GCC_INC="$(gcc -print-file-name=include)"
    NOQM="${WORKDIR}/gcc-include-no-quadmath"
    mkdir -p "${NOQM}"
    for f in "${GCC_INC}"/*; do
        case "$(basename "$f")" in quadmath*) ;; *) ln -s "$f" "${NOQM}/" ;; esac
    done
    SYS_INC=()
    while read -r d; do
        [ "$d" = "${GCC_INC}" ] || SYS_INC+=(-isystem "$d")
    done < <(echo | gcc -E -Wp,-v -x c - 2>&1 | sed -n '/<...> search starts here/,/End of search/p' | grep '^ /' | sed 's/^ //')
    LEAF_INC=(-I src/interface_implementations/leaf_primitives -DLEAF_FLOAT_TYPE=3)
    F128_EXTRA=()
    f128_compile() {  # name, prelude lines; compiles the leaf header after them (and F128_EXTRA flags)
        local name="$1"; shift
        printf '%s\n' "$@" '#include "leaf_primitive_double.h"' 'int main(void) { return 0; }' \
            > "${WORKDIR}/${name}.c"
        gcc -nostdinc -isystem "${NOQM}" "${SYS_INC[@]}" "${LEAF_INC[@]}" ${F128_EXTRA[@]+"${F128_EXTRA[@]}"} \
            -fsyntax-only "${WORKDIR}/${name}.c" > "${WORKDIR}/${name}.log" 2>&1
    }
    # Without quadmath.h only glibc's *f128 (or a binary128 long double) is
    # left; where neither is there the header must stop with its #error.
    F128_ROUTE=$(printf '%s\n' '#include "leaf_primitive_double.h"' \
        '#if defined(LEAF_QUAD_IS_LONG_DOUBLE) || defined(LEAF_QUAD_GLIBC)' 'NO_QUADMATH_NEEDED' '#endif' \
        | gcc -E -P "${LEAF_INC[@]}" -x c - 2> /dev/null | grep -c NO_QUADMATH_NEEDED || true)
    if [[ "${F128_ROUTE}" -ge 1 ]]; then
        if f128_compile f128-ok; then
            pass "f128-no-quadmath"
        else
            fail "f128-no-quadmath" "the f128 header does not compile without quadmath.h"
            head -5 "${WORKDIR}/f128-ok.log"
        fi
    elif ! f128_compile f128-ok && grep -q 'glibc 2.26 or newer is needed' "${WORKDIR}/f128-ok.log"; then
        pass "f128-no-quadmath"     # libquadmath is this platform's only route
    else
        fail "f128-no-quadmath" "expected the #error without glibc *f128 and quadmath.h"
        head -5 "${WORKDIR}/f128-ok.log"
    fi

    # Where long double is binary128 (aarch64, riscv64, s390x Linux) f128 is
    # long double: neither glibc's *f128 functions nor __float128 matter there.
    LDBL_BINARY128=0
    [ "$(gcc -dM -E -x c /dev/null | awk '$2 == "__LDBL_MANT_DIG__" { print $3 }')" = 113 ] \
        && LDBL_BINARY128=1

    # The C library checks need glibc's macros gone, after a libc header
    # defined them. Without glibc and without quadmath.h: the #error.
    if [[ "${LDBL_BINARY128}" -eq 1 ]]; then
        skip "f128-libc" "long double is binary128 here"
    elif ! f128_compile f128-libc '#include <stdio.h>' '#undef __GLIBC__' \
       && grep -q 'glibc 2.26 or newer is needed' "${WORKDIR}/f128-libc.log"; then
        pass "f128-libc"
    else
        fail "f128-libc" "expected the glibc #error"
        head -5 "${WORKDIR}/f128-libc.log"
    fi

    # Without glibc but with GCC's libquadmath (musl, FreeBSD, macOS on x86_64
    # with GCC): the header falls back to it. Built against the real include
    # directory, linked with -lquadmath and run: sqrt(2) to 30 digits.
    if [[ "${LDBL_BINARY128}" -eq 1 ]]; then
        skip "f128-libquadmath" "long double is binary128 here"
    elif [ ! -f "${GCC_INC}/quadmath.h" ]; then
        skip "f128-libquadmath" "this GCC has no quadmath.h"
    else
        printf '%s\n' '#include <stdio.h>' '#undef __GLIBC__' '#include "leaf_primitive_double.h"' \
            '#ifndef LEAF_QUAD_LIBQUADMATH' '#error "the libquadmath branch was not taken"' '#endif' \
            'int main(void) { char b[64]; LEAF_QUAD_TO_STR(b, sizeof b, LEAF_SQRT(2 * LEAF_ONE)); puts(b); return 0; }' \
            > "${WORKDIR}/f128-qm.c"
        if gcc "${LEAF_INC[@]}" "${WORKDIR}/f128-qm.c" -o "${WORKDIR}/f128-qm" -lquadmath -lm \
               > "${WORKDIR}/f128-qm.log" 2>&1 \
           && [ "$("${WORKDIR}/f128-qm")" = 1.41421356237309504880168872421 ]; then
            pass "f128-libquadmath"
        else
            fail "f128-libquadmath" "the libquadmath fallback does not build or print sqrt(2)"
            head -5 "${WORKDIR}/f128-qm.log"
        fi
    fi

    # x86_64 without __float128: long double is 80-bit there, so no binary128 at all.
    F128_EXTRA=(-U__SIZEOF_FLOAT128__)
    if [[ "${LDBL_BINARY128}" -eq 1 ]]; then
        skip "f128-no-binary128" "long double is binary128 here"
    elif ! f128_compile f128-none \
       && grep -q 'needs an IEEE binary128 type' "${WORKDIR}/f128-none.log"; then
        pass "f128-no-binary128"
    else
        fail "f128-no-binary128" "expected the binary128 #error"
        head -5 "${WORKDIR}/f128-none.log"
    fi
else
    for t in f128-no-quadmath f128-libc f128-libquadmath f128-no-binary128; do skip "$t" "gcc is not GNU GCC"; done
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
