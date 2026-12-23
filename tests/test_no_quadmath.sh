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
# build.ninja, as the LINK_LIBRARIES and LINK_FLAGS of each link edge; the
# multi-config Ninja generator in CMakeFiles/impl-<Config>.ninja instead.
links=()
for f in "${BUILD}"/CMakeFiles/*.dir/link.txt "${BUILD}"/tests/CMakeFiles/*.dir/link.txt; do
    [[ -f "$f" ]] && links+=("$f")
done
ninja=()
for f in "${BUILD}/build.ninja" "${BUILD}"/CMakeFiles/impl-*.ninja; do
    [[ -f "$f" ]] && ninja+=("$f")
done
LINK_VARS='^ *(LINK_LIBRARIES|LINK_FLAGS) ='
if [[ ${#links[@]} -gt 0 ]]; then
    if bad=$(grep -l quadmath "${links[@]}"); then
        fail "links" "quadmath in: $(echo "${bad}" | sed "s|${BUILD}/||" | tr '\n' ' ')"
    else
        pass "links"
    fi
elif [[ ${#ninja[@]} -gt 0 ]]; then
    # One grep each, on the files: under pipefail a `grep | grep -q` reports
    # the first grep's SIGPIPE when the second one stops at a match, and the
    # forbidden link would pass.
    n=$(cat "${ninja[@]}" | grep -cE "${LINK_VARS}" || true)
    if [[ "${n}" -eq 0 ]]; then
        fail "links" "no link commands in ${ninja[*]#"${BUILD}/"}"
    elif grep -qE "${LINK_VARS}.*quadmath" "${ninja[@]}"; then
        fail "links" "quadmath in a link command of ${ninja[*]#"${BUILD}/"}"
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
# bin/, or bin/<Config>/ with a multi-config generator.
while IFS= read -r -d '' b; do
    checked=$((checked + 1))
    out=$(deps "$b") || { bad+=" $(basename "$b")(no readelf/otool)"; continue; }
    grep -q quadmath <<< "${out}" && bad+=" $(basename "$b")"
done < <(find "${BUILD}/bin" -maxdepth 2 -type f -perm -u+x -print0 2> /dev/null)
if [[ "${checked}" -eq 0 ]]; then
    fail "binaries" "no executables in ${BUILD}/bin (build first)"
elif [[ -n "${bad}" ]]; then
    fail "binaries" "depend on libquadmath:${bad}"
else
    pass "binaries"
fi

summary_print "test_no_quadmath"
exit $?
