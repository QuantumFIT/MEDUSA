#!/usr/bin/env bash
# Probe which configurations build and pass on the current platform.
#
# For every leaf type (f32, f64, f80, f128, gmp) this builds MEDUSA, then runs
# the unit suite, the Grover matrix (amplitude-level checks, classic and
# --symbolic) and the circuit smoke test against that binary. Each step is
# recorded as pass / FAIL / skip (a step whose build failed), a Markdown table
# goes to $GITHUB_STEP_SUMMARY (or stdout), and failing logs are tailed.
#
# Exit status: 0 when every failure is expected, 1 otherwise. EXPECT_FAIL holds
# the step names (as printed, e.g. "grover-f32") expected to fail on this
# platform; an expected failure that passes is reported, so the list does not
# go stale silently. EXPECT_FAIL_MATCH, when set, is an extended regex the log
# of each expected failure must match: a failure for another reason (say, an
# unrelated compile error in the f128 build that is expected to stop at its
# "no binary128" #error) then counts as unexpected. PLATFORM labels the summary.
#
# Run from the repository root. Builds with CMake in two trees under
# build/probe: one for f128 alone, so that a platform without binary128 (where
# configuring f128 stops with the reason) fails only the f128 row, and one for
# f32, f64, f80 and GMP. Each tree fetches and builds MoToBuddy with the same
# compiler. Honours CC, CXX (read by CMake) and JOBS, and passes CMAKE_EXTRA
# (e.g. "-DMEDUSA_LTO=OFF") to both configures.
set -u

JOBS="${JOBS:-$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 2)}"
EXPECT_FAIL=" ${EXPECT_FAIL:-} "
EXPECT_FAIL_MATCH="${EXPECT_FAIL_MATCH:-}"
# shellcheck disable=SC2206 # word splitting intended
CMAKE_ARGS=(-DCMAKE_BUILD_TYPE=Release -DMEDUSA_CXX_GATES=OFF ${CMAKE_EXTRA:-})
PROBE="build/probe"
LOGS="probe-logs"; mkdir -p "${LOGS}"

names=(); results=(); unexpected=0

# step NAME CMD... - run CMD, log it, record the outcome.
step() {
    local name="$1"; shift
    local t0=$SECONDS r
    if "$@" > "${LOGS}/${name}.log" 2>&1; then r=pass; else r=FAIL; fi
    local dt=$((SECONDS - t0))
    if [ "${r}" = FAIL ]; then
        if [[ "${EXPECT_FAIL}" == *" ${name} "* ]] \
           && { [ -z "${EXPECT_FAIL_MATCH}" ] || grep -qE "${EXPECT_FAIL_MATCH}" "${LOGS}/${name}.log"; }; then
            r="FAIL (expected)"
        else
            unexpected=1
            echo "::group::${name} failed - last 40 lines"
            tail -40 "${LOGS}/${name}.log"
            echo "::endgroup::"
        fi
    elif [[ "${EXPECT_FAIL}" == *" ${name} "* ]]; then
        r="pass (expected to fail)"
        echo "::warning::${name} passes here but is listed in EXPECT_FAIL"
    fi
    echo "${name}: ${r} (${dt}s)"
    names+=("${name}"); results+=("${r}")
    [[ "${r}" == pass* ]]
}

skip() { names+=("$1"); results+=("skip"); echo "$1: skip"; }

# configure TREE CMAKE_ARGS... - a fresh tree, so a rerun does not reuse a cache.
configure() {
    local tree="$1"; shift
    rm -rf "${tree}"
    cmake -S . -B "${tree}" "${CMAKE_ARGS[@]}" "$@"
}

build() { local tree="$1"; shift; cmake --build "${tree}" -j "${JOBS}" --target "$@"; }

# ctest_one TREE TEST TARGET - build the harness, then run that one test, in
# the work directory CTest gives it.
ctest_one() {
    build "$1" "$3" && ctest --test-dir "$1" -R "^$2\$" --no-tests=error --output-on-failure
}

# probe_leaf TREE LEAF UNIT_TEST UNIT_TARGET BINARY BUILD_CMD...
probe_leaf() {
    local tree="$1" s="$2" unit_test="$3" unit_target="$4" bin="$5"
    shift 5
    if step "build-${s}" "$@"; then
        step "unit-${s}" ctest_one "${tree}" "${unit_test}" "${unit_target}"
        step "grover-${s}" ctest_one "${tree}" "grover_${s}" "test_grover_${s}"
        step "circuits-${s}" env MEDUSA_BIN="${bin}" bash tests/test_circuits.sh
    else
        skip "unit-${s}"; skip "grover-${s}"; skip "circuits-${s}"
    fi
}

OTHERS="${PROBE}/others"
if step configure-others configure "${OTHERS}" -DMEDUSA_FLOAT_TYPES="f32;f64;f80" -DMEDUSA_GMP=ON; then
    for s in f32 f64 f80; do
        probe_leaf "${OTHERS}" "${s}" "unit_api_${s}" "test_unit_api_${s}" \
                   "${OTHERS}/bin/MEDUSA_buddy_doubles_${s}" build "${OTHERS}" "medusa_buddy_doubles_${s}"
    done
    probe_leaf "${OTHERS}" gmp unit_leaf_gmp test_unit_leaf_gmp \
               "${OTHERS}/bin/MEDUSA_buddy_gmp" build "${OTHERS}" medusa_buddy_gmp
else
    for s in f32 f64 f80 gmp; do
        skip "build-${s}"; skip "unit-${s}"; skip "grover-${s}"; skip "circuits-${s}"
    done
fi

# Configuring f128 compiles and links a small f128 program first
# (cmake/check_f128.c), so where f128 cannot work the configure stops with the
# reason. It is part of the f128 build step, whose log then shows it.
F128="${PROBE}/f128"
# Where there is no binary128 type (arm64 macOS), CMake puts f128 on Berkeley
# SoftFloat by itself (MEDUSA_F128_SOFTFLOAT=AUTO, the default); the summary
# then says so. The SoftFloat Linux job builds a second tree forced onto it
# (below), next to this native one.
build_f128() {
    configure "${F128}" -DMEDUSA_FLOAT_TYPES=f128 -DMEDUSA_GMP=OFF \
        && build "${F128}" medusa_buddy_doubles_f128
}
probe_leaf "${F128}" f128 unit_api_f128 test_unit_api "${F128}/bin/MEDUSA_buddy_doubles_f128" build_f128
F128_ROUTE=native
grep -q '^MEDUSA_F128_USES_SOFTFLOAT:INTERNAL=ON$' "${F128}/CMakeCache.txt" 2> /dev/null && F128_ROUTE=SoftFloat

# The SoftFloat Linux job: CMake f128 forced onto SoftFloat (=ON) in a tree of
# its own - unit suite, Grover, circuits, SoftFloat's own unit test - and its
# results digit for digit against the native tree above.
if [ "${SOFTFLOAT_PROBE:-}" = 1 ]; then
    F128SF="${PROBE}/f128-softfloat"
    build_cf128() {
        configure "${F128SF}" -DMEDUSA_FLOAT_TYPES=f128 -DMEDUSA_GMP=OFF -DMEDUSA_F128_SOFTFLOAT=ON \
            && build "${F128SF}" medusa_buddy_doubles_f128
    }
    if step build-cf128 build_cf128; then
        step unit-cf128 ctest_one "${F128SF}" unit_api_f128 test_unit_api
        step grover-cf128 ctest_one "${F128SF}" grover_f128 test_grover_f128
        step circuits-cf128 env MEDUSA_BIN="${F128SF}/bin/MEDUSA_buddy_doubles_f128" bash tests/test_circuits.sh
        step cmake-softfloat-unit ctest_one "${F128SF}" unit_softfloat test_unit_softfloat
        if [ "${F128_ROUTE}" = native ] && [ -x "${F128}/bin/MEDUSA_buddy_doubles_f128" ]; then
            step cmake-softfloat-vs-native bash tests/test_softfloat_vs_native.sh \
                "${F128SF}/bin/MEDUSA_buddy_doubles_f128" "${F128}/bin/MEDUSA_buddy_doubles_f128"
        else
            skip cmake-softfloat-vs-native
        fi
    else
        skip unit-cf128; skip grover-cf128; skip circuits-cf128
        skip cmake-softfloat-unit; skip cmake-softfloat-vs-native
    fi
fi

# The C++ gate variants (MEDUSA_CXX_GATES, on by default), which the trees
# above leave out: f64 and f128 (on SoftFloat where f128 has no binary128),
# built and run through the cxx tests. The C++ compiler is what differs here
# (Apple clang rejected GCC's -fext-numeric-literals).
CXXT="${PROBE}/cxx"
build_cxx() {
    configure "${CXXT}" -DMEDUSA_FLOAT_TYPES="f64;f128" -DMEDUSA_GMP=OFF -DMEDUSA_CXX_GATES=ON \
        && cmake --build "${CXXT}" -j "${JOBS}"
}
if step build-cxx build_cxx; then
    step cxx ctest --test-dir "${CXXT}" -L cxx --output-on-failure
else
    skip cxx
fi

# f128 links libquadmath only where the leaf header takes that route (no glibc
# *f128: MEDUSA_F128_QUADMATH_ROUTE); otherwise nothing may link it back. A
# static libquadmath.a leaves no dynamic dependency to see, so there the
# binary is only required to have been inspected.
if [ -x "${F128}/bin/MEDUSA_buddy_doubles_f128" ]; then
    QM=0
    if grep -qE '^MEDUSA_F128_QUADMATH_ROUTE:INTERNAL=(1|TRUE)$' "${F128}/CMakeCache.txt" 2> /dev/null; then
        QM=1
        grep -qE '^MEDUSA_QUADMATH_LIBRARY:FILEPATH=.*\.a$' "${F128}/CMakeCache.txt" && QM=static
    fi
    # The inspection has to succeed: an empty listing would pass the grep
    # without having looked at the binary.
    step no-libquadmath-f128 bash -c '
        if command -v readelf > /dev/null; then deps=$(readelf -d "$1") || exit 1
        elif command -v otool > /dev/null; then deps=$(otool -L "$1") || exit 1
        else echo "neither readelf nor otool available"; exit 1
        fi
        echo "${deps}"
        if [ "$2" = static ]; then echo "(static libquadmath fallback: no dynamic dependency to check)"
        elif [ "$2" = 1 ]; then echo "(libquadmath fallback: expected)"; grep -q quadmath <<< "${deps}"
        else
        ! grep -q quadmath <<< "${deps}"
        fi' _ "${F128}/bin/MEDUSA_buddy_doubles_f128" "${QM}"
fi

# f128 on SoftFloat with the Makefile too: on macOS, where it is what f128
# runs on, and in the Linux job that sets SOFTFLOAT_PROBE=1 it is built (which
# needs make init; SoftFloat itself the build fetches and builds) and tested:
# the leaf's own helpers and printing, the unit suite, the Grover matrix and the
# circuits, and - on Linux, where native binary128 builds next to it - the same
# results as native f128, digit for digit.
if [ "${SOFTFLOAT_PROBE:-}" = 1 ] || [ "$(uname -s)" = Darwin ]; then
    # The Makefile sets CC := gcc and CXX := g++, which the environment does
    # not override; on the command line the compilers named for this job win.
    MAKE_CC=(CC="${CC:-gcc}" CXX="${CXX:-g++}")
    MK=(make -j"${JOBS}" "${MAKE_CC[@]}" SOFTFLOAT=1)
    if step build-sf128 "${MK[@]}" buddy_doubles LEAF_FLOAT_TYPE=3; then
        step softfloat-unit "${MK[@]}" test-unit-softfloat
        # test_unit_api has one name for every leaf type; never reuse another's.
        step unit-sf128 bash -c 'rm -f test_unit_api && "$@" test_unit_api LEAF_FLOAT_TYPE=3 && ./test_unit_api' _ "${MK[@]}"
        step grover-sf128 "${MK[@]}" test-grover-f128
        step circuits-sf128 env MEDUSA_BIN=./MEDUSA_buddy_doubles_f128 bash tests/test_circuits.sh
        # Native f128 needs __float128 with glibc's *f128 functions or
        # libquadmath, or a 128-bit long double; elsewhere the header stops it
        # with an #error, and there is nothing to compare against.
        native_f128=0
        printf '#include "leaf_primitive_double.h"\n' \
            | "${CC:-gcc}" -fsyntax-only -DLEAF_FLOAT_TYPE=3 \
                  -I src/interface_implementations/leaf_primitives -x c - 2> /dev/null \
            && native_f128=1
        if [ "$(uname -s)" = Linux ] && [ "${native_f128}" = 0 ]; then
            echo "native f128 cannot be built here: no SoftFloat comparison"
            skip build-f128-native; skip softfloat-vs-native
        elif [ "$(uname -s)" = Linux ]; then
            cp ./MEDUSA_buddy_doubles_f128 ./MEDUSA_softfloat_f128
            if step build-f128-native make -j"${JOBS}" "${MAKE_CC[@]}" SOFTFLOAT=0 buddy_doubles LEAF_FLOAT_TYPE=3; then
                step softfloat-vs-native bash tests/test_softfloat_vs_native.sh \
                    ./MEDUSA_softfloat_f128 ./MEDUSA_buddy_doubles_f128
            else
                skip softfloat-vs-native
            fi
        fi
    else
        skip softfloat-unit; skip unit-sf128; skip grover-sf128; skip circuits-sf128
    fi
fi

{
    cc="${CC:-cc}"   # what CMake picks without CC
    ldbl=$("${cc}" -dM -E -x c /dev/null 2>/dev/null | awk '$2 == "__LDBL_MANT_DIG__" { print $3 }')
    case "${ldbl}" in
        64)  f80_note="80-bit" ;;
        53)  f80_note="= f64, long double is double" ;;
        113) f80_note="128-bit, long double is binary128" ;;
        *)   f80_note="long double with ${ldbl:-?}-bit mantissa" ;;
    esac
    gmp=$(echo '#include <gmp.h>' | "${cc}" -dM -E -x c - 2>/dev/null | awk '
          $2 == "__GNU_MP_VERSION" { a = $3 } $2 == "__GNU_MP_VERSION_MINOR" { b = $3 }
          $2 == "__GNU_MP_VERSION_PATCHLEVEL" { c = $3 } END { if (a != "") print a "." b "." c }')
    echo "### ${PLATFORM:-$(uname -sm)}"
    echo
    echo "$("${cc}" --version 2>/dev/null | head -1); $(cmake --version 2>/dev/null | head -1); GMP ${gmp:-?}; $(uname -m)"
    echo
    if [ "${f80_note}" != "80-bit" ]; then
        echo "f80 builds \`long double\`, which here is ${f80_note}: that row does not test 80-bit extended precision."
        echo
    fi
    echo "| leaf | build | unit | grover | circuits |"
    echo "|---|---|---|---|---|"
    for s in f32 f64 f80 f128 cf128 sf128 gmp; do
        # SoftFloat f128: only where the probe built it.
        if [ "${s}" = sf128 ] && [[ " ${names[*]} " != *" build-sf128 "* ]]; then continue; fi
        if [ "${s}" = cf128 ] && [[ " ${names[*]} " != *" build-cf128 "* ]]; then continue; fi
        row="| ${s}"
        [ "${s}" = f128 ] && [ "${F128_ROUTE}" = SoftFloat ] && row="| f128 (SoftFloat, CMake: no binary128 here)"
        [ "${s}" = cf128 ] && row="| f128 (SoftFloat, CMake, forced)"
        [ "${s}" = sf128 ] && row="| f128 (SoftFloat, Makefile)"
        # f80 is whatever `long double` is: x87 80-bit extended only on x86.
        [ "${s}" = f80 ] && row+=" (${f80_note})"
        row+=" "
        for k in build unit grover circuits; do
            for i in "${!names[@]}"; do
                [ "${names[$i]}" = "${k}-${s}" ] && row+="| ${results[$i]} "
            done
        done
        echo "${row}|"
    done
    for i in "${!names[@]}"; do
        [ "${names[$i]}" = no-libquadmath-f128 ] && { echo; echo "f128 binary free of libquadmath: ${results[$i]}"; }
        [ "${names[$i]}" = build-cxx ] && { echo; echo "C++ gate variants (f64, f128) build: ${results[$i]}"; }
        [ "${names[$i]}" = cxx ] && echo "C++ gate variants, ctest -L cxx: ${results[$i]}"
        [ "${names[$i]}" = softfloat-unit ] && { echo; echo "SoftFloat helpers and printing (test-unit-softfloat): ${results[$i]}"; }
        [ "${names[$i]}" = softfloat-vs-native ] && { echo; echo "SoftFloat f128 = native f128, digit for digit (Makefile): ${results[$i]}"; }
        [ "${names[$i]}" = cmake-softfloat-unit ] && { echo; echo "SoftFloat helpers and printing (CMake unit_softfloat): ${results[$i]}"; }
        [ "${names[$i]}" = cmake-softfloat-vs-native ] && { echo; echo "SoftFloat f128 = native f128, digit for digit (CMake): ${results[$i]}"; }
    done
    echo
} | tee -a "${GITHUB_STEP_SUMMARY:-/dev/null}"

exit "${unexpected}"
