#!/usr/bin/env bash
# No MEDUSA target in a CMake build tree uses GCC's libquadmath: f128 is
# __float128 with glibc's *f128 functions (or long double, where that is
# binary128), and nothing else needs it. libquadmath does not exist on macOS,
# and a link that passed it there would fail.
#
#   links     no link command of MEDUSA's own targets (variants and test
#             harnesses) names quadmath. Checked on the commands, because a
#             Linux linker with --as-needed drops an unused -lquadmath from
#             the binary anyway.
#   binaries  no executable in the tree's bin/ depends on libquadmath
#
# Usage: test_no_quadmath.sh BUILD_DIR   (CTest's no_quadmath, after a build)
set -euo pipefail

if [[ $# -ne 1 || ! -d "$1" ]]; then
    echo "usage: $0 BUILD_DIR" >&2
    exit 2
fi
BUILD="$(cd "$1" && pwd)"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
# shellcheck source=test_summary.sh
source "${ROOT}/tests/test_summary.sh"
summary_init

pass() { echo "OK   $1"; summary_record "$1" 0; }
fail() { echo "FAIL $1: $2"; summary_record "$1" 1; }

# Makefile generators write each target's link command to
# CMakeFiles/<target>.dir/link.txt - MEDUSA's in the top directory and tests/,
# the dependencies' under _deps/, which are not looked at. Ninja keeps them in
# build.ninja, as the LINK_LIBRARIES and LINK_FLAGS of each link edge.
links=()
for f in "${BUILD}"/CMakeFiles/*.dir/link.txt "${BUILD}"/tests/CMakeFiles/*.dir/link.txt; do
    [[ -f "$f" ]] && links+=("$f")
done
if [[ ${#links[@]} -gt 0 ]]; then
    if bad=$(grep -l quadmath "${links[@]}"); then
        fail "links" "quadmath in: $(echo "${bad}" | sed "s|${BUILD}/||" | tr '\n' ' ')"
    else
        pass "links"
    fi
elif [[ -f "${BUILD}/build.ninja" ]]; then
    n=$(grep -cE '^ *(LINK_LIBRARIES|LINK_FLAGS) =' "${BUILD}/build.ninja" || true)
    if [[ "${n}" -eq 0 ]]; then
        fail "links" "no link commands in ${BUILD}/build.ninja"
    elif grep -E '^ *(LINK_LIBRARIES|LINK_FLAGS) =' "${BUILD}/build.ninja" | grep -q quadmath; then
        fail "links" "quadmath in a link command of ${BUILD}/build.ninja"
    else
        pass "links"
    fi
else
    fail "links" "no link commands under ${BUILD} (not a CMake build tree?)"
fi

deps() {
    if command -v readelf > /dev/null; then readelf -d "$1"
    elif command -v otool > /dev/null; then otool -L "$1"
    else return 1
    fi
}
checked=0
bad=""
for b in "${BUILD}"/bin/*; do
    [[ -f "$b" && -x "$b" && ! -L "$b" ]] || continue
    checked=$((checked + 1))
    out=$(deps "$b") || { bad+=" $(basename "$b")(no readelf/otool)"; continue; }
    grep -q quadmath <<< "${out}" && bad+=" $(basename "$b")"
done
if [[ "${checked}" -eq 0 ]]; then
    fail "binaries" "no executables in ${BUILD}/bin (build first)"
elif [[ -n "${bad}" ]]; then
    fail "binaries" "depend on libquadmath:${bad}"
else
    pass "binaries"
fi

summary_print "test_no_quadmath"
exit $?
