#!/usr/bin/env bash
# Targeted mutation testing: reintroduce known bugs and expect the suite to
# kill them (tests must FAIL). Restores sources after each mutant.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "${ROOT}"

# shellcheck source=test_summary.sh
source "${ROOT}/tests/test_summary.sh"
summary_init

NPROC="$(nproc 2>/dev/null || echo 4)"
# A build tree of its own, with only the variant the mutants are checked on:
# MoToBuddy, f128, C gates. Each mutant is an incremental rebuild of it (the
# mutated and the restored sources are newer than their objects).
BUILD_DIR="${MEDUSA_MUTATION_BUILD:-${ROOT}/build/mutation}"
BIN="${BUILD_DIR}/bin"   # bin/Release under a multi-config generator, see below
WORKDIR="${TMPDIR:-/tmp}/medusa_mut_$$"
mkdir -p "${WORKDIR}/bak"
trap 'restore_all; rm -rf "${WORKDIR}"' EXIT

MUT_FILES=(
    src/gates.c
    src/interface_implementations/leaves/leaf_reim_double.c
    src/interface_implementations/backends/interface_motobuddy.c
)

restore_all() {
    local f
    for f in "${MUT_FILES[@]}"; do
        local base
        base="$(basename "$f")"
        if [[ -f "${WORKDIR}/bak/${base}" ]]; then
            cp -f "${WORKDIR}/bak/${base}" "${ROOT}/${f}"
        fi
    done
}

backup_files() {
    local f
    for f in "${MUT_FILES[@]}"; do
        cp -f "${ROOT}/${f}" "${WORKDIR}/bak/$(basename "$f")"
    done
}

apply_mut() {
    local file="$1" old="$2" new="$3"
    python3 - "$ROOT/$file" "$old" "$new" <<'PY'
import sys
path, old, new = sys.argv[1], sys.argv[2], sys.argv[3]
text = open(path, encoding="utf-8").read()
n = text.count(old)
if n != 1:
    sys.stderr.write(f"mutant apply failed in {path}: expected 1 occurrence, found {n}\n")
    sys.exit(2)
open(path, "w", encoding="utf-8").write(text.replace(old, new, 1))
PY
}

configure() {
    cmake -S "${ROOT}" -B "${BUILD_DIR}" -DCMAKE_BUILD_TYPE=Release \
          -DMEDUSA_FLOAT_TYPES=f128 -DMEDUSA_GMP=OFF -DMEDUSA_CXX_GATES=OFF >/dev/null
}

# --config: a multi-config generator (CMAKE_GENERATOR="Ninja Multi-Config")
# builds Release only when asked, and into bin/Release.
build() { cmake --build "${BUILD_DIR}" --config Release -j "${NPROC}" --target "$@" >/dev/null 2>&1; }

# Both harnesses, so a mutant that breaks either build is reported as
# "build failed" rather than as caught by a test.
rebuild_harnesses() { build test_unit_api test_grover_f128; }

# The harnesses open their inputs relative to the repository root.
run_unit() { "${BIN}/test_unit_api" >/dev/null 2>&1; }

run_grover_f128() { "${BIN}/test_grover_f128" >/dev/null 2>&1; }

record_mutant() {
    local id="$1" killed="$2"
    if [[ "${killed}" -eq 1 ]]; then
        echo "  KILLED   ${id}"
        summary_record "${id}" 0
    else
        echo "  SURVIVED ${id}"
        summary_record "${id}" 1
    fi
}

run_mutant() {
    local id="$1" file="$2" old="$3" new="$4" check="$5"
    echo
    echo ">>> mutant: ${id}"
    restore_all
    if ! apply_mut "${file}" "${old}" "${new}"; then
        echo "  APPLY-FAIL ${id}"
        summary_record "${id} (apply failed)" 1
        restore_all
        return
    fi
    if ! rebuild_harnesses; then
        # Build failure counts as killed (mutant is invalid / caught by compile)
        echo "  KILLED   ${id} (build failed)"
        summary_record "${id}" 0
        restore_all
        return
    fi
    local killed=0
    case "${check}" in
        unit)
            if ! run_unit; then killed=1; fi
            ;;
        unit_or_grover)
            if ! run_unit; then
                killed=1
            elif ! run_grover_f128; then
                killed=1
            fi
            ;;
        *)
            echo "unknown check: ${check}"; exit 2
            ;;
    esac
    restore_all
    record_mutant "${id}" "${killed}"
}

backup_files

# On the unmutated sources, so a mutant's build failure is the mutant's: a
# tree that does not build at all stops here instead of killing every mutant.
echo "Building ${BUILD_DIR} (MoToBuddy, f128, C gates)"
configure
if ! build test_unit_api test_grover_f128; then
    echo "error: the unmutated sources do not build in ${BUILD_DIR}" >&2
    cmake --build "${BUILD_DIR}" --config Release -j "${NPROC}" --target test_unit_api test_grover_f128 >&2 || true
    exit 2
fi
if [[ -x "${BIN}/Release/test_unit_api" ]]; then
    BIN="${BIN}/Release"
fi
# A mutant counts as killed when a harness fails, so the harnesses must pass
# here: otherwise one that cannot even start would kill every mutant.
for h in test_unit_api test_grover_f128; do
    if ! "${BIN}/${h}" >/dev/null 2>&1; then
        echo "error: ${BIN}/${h} fails on the unmutated sources" >&2
        exit 2
    fi
done

echo "MEDUSA targeted mutation testing"
echo "(KILLED = suite detected the bug; SURVIVED = gap in tests)"

run_mutant "gate_x_inverted_skip" \
    "src/gates.c" \
    'if (!qBDD_isTerminal(*p_t) && xt < qBDD_level(*p_t)) {
        return;
    }' \
    'if (xt >= qBDD_level(*p_t)) {
        return;
    }' \
    "unit_or_grover"

run_mutant "addLeaf_alias_null_operand" \
    "src/interface_implementations/leaves/leaf_reim_double.c" \
    'if (a.pImpl == NULL) return clonePimpl(b);
    if (b.pImpl == NULL) return clonePimpl(a);' \
    'if (a.pImpl == NULL) return (b);
    if (b.pImpl == NULL) return (a);' \
    "unit"

run_mutant "classic_freefun_unregistered" \
    "src/interface_implementations/backends/interface_motobuddy.c" \
    'mtbdd_register_free_function(lt_classic, freePimpl);' \
    '/* mutant: mtbdd_register_free_function(lt_classic, freePimpl); */' \
    "unit"

# The C++ path's epilogue moved outside its #else/#endif, so the C path runs it
# too: after its own `*p_t = res2` it re-protects the intermediate `res`
# (Bxc_c * T), drops the reference on res2 and returns `res` - a wrong result
# and a refcount underflow. The search string is the epilogue as it stands in
# gates.c today (protect first, then unprotect); if the epilogue changes, this
# mutant fails to apply and test-mutation fails loudly (issue #26).
run_mutant "toffoli_endif_epilogue" \
    "src/gates.c" \
    '    qBDD_protect(res);
    qBDD_unprotect(*p_t);
    *p_t = res;
#endif

    if (g_norm_track_enabled) {
        char label[32];
        snprintf(label, sizeof(label), "Toffoli(%u,%u,%u)", xt, xc1, xc2);' \
    '#endif

    qBDD_protect(res);
    qBDD_unprotect(*p_t);
    *p_t = res;

    if (g_norm_track_enabled) {
        char label[32];
        snprintf(label, sizeof(label), "Toffoli(%u,%u,%u)", xt, xc1, xc2);' \
    "unit"

run_mutant "toffoli_drop_result_assign" \
    "src/gates.c" \
    '    qBDD_unprotect(res);
    qBDD_unprotect(inter_res3);
    qBDD_unprotect(*p_t);
    *p_t = res2;
    
#else' \
    '    qBDD_unprotect(res);
    qBDD_unprotect(inter_res3);
    qBDD_unprotect(*p_t);
    /* mutant: *p_t = res2; */
    
#else' \
    "unit"

restore_all
# Leave tree clean and binaries consistent with clean sources
rebuild_harnesses >/dev/null 2>&1 || true

echo
# summary_print: PASS = mutant killed; FAIL = survived
# Remap labels for clarity in the table
summary_print "test_mutation"
exit $?
