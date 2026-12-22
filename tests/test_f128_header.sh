#!/usr/bin/env bash
# The f128 leaf header on platforms other than the one CI runs, simulated on
# Linux/GCC so that a regression shows up in every run, not only in the
# platform probe. Independent of the build system: it compiles the header
# directly (make test-build-config, and CTest's f128_header).
#
#   f128-no-quadmath  f128 compiles where <quadmath.h> is missing (clang on
#                     Linux, macOS), with glibc: it does not need libquadmath
#   f128-libc         f128 on a C library without glibc's *f128 functions and
#                     without libquadmath stops with the #error that says so,
#                     not at link time
#   f128-libquadmath  without glibc but with GCC's libquadmath (musl, FreeBSD,
#                     macOS x86_64 with GCC), f128 falls back to it: builds,
#                     links with -lquadmath and prints sqrt(2)
#   f128-no-binary128 f128 on a target with neither __float128 nor a 128-bit
#                     long double (arm64 macOS) stops with its #error
#
# The simulations need `gcc` to be GNU GCC; where it is not (macOS: Apple
# clang) they are skipped, and so are the last two where long double is
# binary128 (aarch64 Linux). Exits 77 (CTest: skipped) if every check was.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "${ROOT}"
# shellcheck source=test_summary.sh
source "${ROOT}/tests/test_summary.sh"
summary_init

WORKDIR="${ROOT}/.test-work/f128_header_$$"
mkdir -p "${WORKDIR}"
trap 'rm -rf "${WORKDIR}"' EXIT

ran=0
pass() { echo "OK   $1"; summary_record "$1" 0; ran=$((ran + 1)); }
fail() { echo "FAIL $1: $2"; summary_record "$1" 1; ran=$((ran + 1)); }
skip() { echo "SKIP $1 ($2)"; }

# GNU GCC, as the Makefile tells it from clang: __GNUC__ without __clang__.
GNU_GCC=0
if gcc -dM -E -x c /dev/null 2> /dev/null \
   | awk '$2 == "__clang__" { c = 1 } $2 == "__GNUC__" { g = 1 } END { exit !(g && !c) }'; then
    GNU_GCC=1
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

if [[ "${ran}" -eq 0 ]]; then
    echo "test_f128_header: every check skipped"
    exit 77
fi
summary_print "test_f128_header"
exit $?
