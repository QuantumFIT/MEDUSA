#!/usr/bin/env bash
# Integration smoke tests: run MEDUSA on small OpenQASM circuits.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
# shellcheck source=test_summary.sh
source "$(dirname "$0")/test_summary.sh"
summary_init

# Default: preferred MoToBuddy f128 binary. Override with MEDUSA_BIN for Sylvan.
BIN="${MEDUSA_BIN:-${ROOT}/MEDUSA_buddy_doubles_f128}"
if [[ "${BIN}" != /* ]]; then
    BIN="${ROOT}/${BIN#./}"
fi

# The simulator writes res.dot into its working directory, so it runs in a
# directory of this run's own - like the other suites - rather than in the
# repository: concurrent runs (two build trees, or make and ctest at once)
# would otherwise read each other's res.dot.
WORKDIR="${ROOT}/.test-work/circuits_$$"
mkdir -p "${WORKDIR}"
trap 'rm -rf "${WORKDIR}"' EXIT
cd "${WORKDIR}"
OUT="${WORKDIR}/out.txt"

run_one() {
    local label="$1"
    local file="$2"
    local extra="${3:-}"
    rm -f res.dot
    if ! "${BIN}" --file "${file}" ${extra} >"${OUT}" 2>&1; then
        echo "FAIL ${label}: simulator exited non-zero"
        cat "${OUT}"
        summary_record "${label}" 1
        return
    fi
    if [[ ! -s res.dot ]]; then
        echo "FAIL ${label}: missing/empty res.dot"
        summary_record "${label}" 1
        return
    fi
    echo "OK   ${label}"
    summary_record "${label}" 0
}

if [[ ! -x "${BIN}" ]]; then
    echo "Binary ${BIN} not found - build with: make buddy_doubles_f128"
    echo "(or MEDUSA_BIN=./MEDUSA_sylvan_doubles_f128 after make sylvan_doubles)"
    exit 1
fi

echo "MEDUSA circuit integration tests (${BIN})"

help_out="${WORKDIR}/help.txt"
if ! "${BIN}" --help >"${help_out}" 2>&1; then
    echo "FAIL help: --help exited non-zero"
    cat "${help_out}"
    summary_record "help" 1
elif ! grep -Eq -- '--norm-csv,[[:space:]]+-c' "${help_out}"; then
    echo "FAIL help: --norm-csv is not documented as -c"
    cat "${help_out}"
    summary_record "help" 1
elif grep -Eq -- '--norm-csv,[[:space:]]+-e' "${help_out}"; then
    echo "FAIL help: --norm-csv still listed as -e"
    cat "${help_out}"
    summary_record "help" 1
else
    echo "OK   help"
    summary_record "help" 0
fi

run_one "BV-01"          "${ROOT}/benchmarks/no-measure/BernsteinVazirani/01.qasm"
run_one "BV-02"          "${ROOT}/benchmarks/no-measure/BernsteinVazirani/02.qasm"
if [[ -f "${ROOT}/benchmarks/no-measure/LP-Grover/NL_06.qasm" ]]; then
    run_one "Grover-NL-small" "${ROOT}/benchmarks/no-measure/LP-Grover/NL_06.qasm"
else
    run_one "Grover-07"    "${ROOT}/benchmarks/no-measure/LP-Grover/07.qasm"
fi
run_one "MCToffoli-12"   "${ROOT}/benchmarks/no-measure/MCToffoli/12.qasm"

# Bell-like tiny circuit
BELL="${WORKDIR}/bell.qasm"
cat > "${BELL}" <<'EOF'
OPENQASM 2.0;
include "qelib1.inc";
qreg q[2];
h q[0];
cx q[0],q[1];
EOF
rm -f res.dot
if "${BIN}" --file "${BELL}" >"${OUT}" 2>&1 \
   && [[ -s res.dot ]]; then
    echo "OK   bell-stdin"
    summary_record "bell-stdin" 0
else
    echo "FAIL bell-stdin"
    cat "${OUT}" || true
    summary_record "bell-stdin" 1
fi

rm -f res.dot
if "${BIN}" --file "${BELL}" --probability >"${OUT}" 2>&1 \
   && [[ -s res.dot ]] \
   && python3 - res.dot <<'PY'
import re, sys
text = open(sys.argv[1], encoding="utf-8").read()
ok = False
for line in text.splitlines():
    if "shape=box" not in line or "filled" not in line:
        continue
    m = re.search(r'label="([^"]*)"', line)
    if not m:
        continue
    lab = m.group(1).strip()
    if lab in ("0", "F", "False", "false"):
        continue
    if "i" in lab or "ω" in lab or "omega" in lab.lower():
        sys.exit(2)
    float(lab)
    ok = True
sys.exit(0 if ok else 1)
PY
then
    echo "OK   bell-probability"
    summary_record "bell-probability" 0
else
    echo "FAIL bell-probability: expected |amp|^2 floats on res.dot terminals"
    cat "${OUT}" || true
    summary_record "bell-probability" 1
fi

meas_out="${WORKDIR}/measure.txt"
if "${BIN}" --file "${ROOT}/benchmarks/measure/BernsteinVazirani/01.qasm" \
        --measure "${meas_out}" --nsamples 8 >"${OUT}" 2>&1 \
        && [[ -s "${meas_out}" ]]; then
    echo "OK   BV-01-measure"
    summary_record "BV-01-measure" 0
else
    echo "FAIL BV-01-measure: expected non-empty measure file"
    cat "${OUT}" || true
    summary_record "BV-01-measure" 1
fi

# Measurement sampling (#91). measure_one QASM NAME NSAMPLES EXPECTED... checks
# that the sampled outcome strings are exactly the EXPECTED ones, each present,
# and that their counts add up to NSAMPLES; PRELOAD=lib.so runs it with that
# library preloaded.
measure_one() {
    local name=$1 qasm=$2 nsamples=$3; shift 3
    local out="${WORKDIR}/${name}.txt"
    if env ${PRELOAD:+LD_PRELOAD="${PRELOAD}"} "${BIN}" --file "${qasm}" \
            --measure "${out}" --nsamples "${nsamples}" > "${OUT}" 2>&1 \
        && python3 - "${out}" "${nsamples}" "$@" <<'PY'
import re, sys
counts = dict(re.findall(r"'([01x]+)'\s+(\d+)", open(sys.argv[1]).read()))
ok = set(counts) == set(sys.argv[3:]) \
    and sum(map(int, counts.values())) == int(sys.argv[2])
sys.exit(0 if ok else 1)
PY
    then
        echo "OK   ${name}"
        summary_record "${name}" 0
    else
        echo "FAIL ${name}: expected exactly $*, ${nsamples} samples in all"
        cat "${out}" "${OUT}" 2> /dev/null || true
        summary_record "${name}" 1
    fi
}
qasm() {   # qasm FILE NQUBITS GATES...: a circuit with a qreg q and a creg c
    local f=$1 n=$2; shift 2
    { echo 'OPENQASM 2.0;'; echo 'include "qelib1.inc";'
      echo "qreg q[${n}];"; echo "creg c[${n}];"; printf '%s\n' "$@"; } > "${f}"
}

# A Bell pair: both outcomes of the first qubit, then probability exactly 0
# or 1 for the second. With the bits crossed (q[0] -> c[1]) the second qubit
# must still be conditioned on the first: it was read by classical index.
qasm "${WORKDIR}/bell.qasm" 2 'h q[0];' 'cx q[0], q[1];' \
    'measure q[0] -> c[0];' 'measure q[1] -> c[1];'
measure_one bell-measure "${WORKDIR}/bell.qasm" 200 00 11
qasm "${WORKDIR}/bell_crossed.qasm" 2 'h q[0];' 'cx q[0], q[1];' \
    'measure q[0] -> c[1];' 'measure q[1] -> c[0];'
measure_one bell-measure-crossed-bits "${WORKDIR}/bell_crossed.qasm" 200 00 11
# |0> then |1> on qubit 0, measured into c[1]: only c[1] is set.
qasm "${WORKDIR}/crossed_x.qasm" 2 'x q[0];' 'measure q[0] -> c[1];'
measure_one measure-into-other-bit "${WORKDIR}/crossed_x.qasm" 5 1x

# One qubit: the result table had n^3 - 1 = 0 buckets (a division by zero).
qasm "${WORKDIR}/one_qubit.qasm" 1 'measure q[0] -> c[0];'
measure_one measure-one-qubit "${WORKDIR}/one_qubit.qasm" 3 0

# rand() at its ends: 0 took an outcome of probability 0, and RAND_MAX must
# still take one of probability 1. Needs LD_PRELOAD (Linux) and a compiler.
shim() {   # shim NAME VALUE: a library whose rand() returns VALUE
    printf 'int rand(void) { return %s; }\n' "$2" > "${WORKDIR}/$1.c"
    "${CC:-cc}" -shared -fPIC -o "${WORKDIR}/$1.so" "${WORKDIR}/$1.c" 2> /dev/null
}
if [[ "$(uname -s)" == Linux ]] && shim rand0 0 && shim randmax 2147483647; then
    qasm "${WORKDIR}/zero2.qasm" 2 'measure q[0] -> c[0];'
    qasm "${WORKDIR}/one2.qasm" 2 'x q[0];' 'measure q[0] -> c[0];'
    PRELOAD="${WORKDIR}/rand0.so" measure_one measure-rand-0 "${WORKDIR}/zero2.qasm" 3 x0
    PRELOAD="${WORKDIR}/randmax.so" measure_one measure-rand-max "${WORKDIR}/one2.qasm" 3 x1
else
    echo "SKIP measure-rand-0 / measure-rand-max: need Linux (LD_PRELOAD) and \${CC:-cc}"
fi

# --info on a circuit with loops: the totals and a line per loop.
if "${BIN}" --file "${ROOT}/benchmarks/no-measure/LP-Grover/05.qasm" --info >"${OUT}" 2>&1 \
        && grep -q '^Time=' "${OUT}" && grep -q 'Loop\[0\] - Total time=' "${OUT}"; then
    echo "OK   info-loop-stats"
    summary_record "info-loop-stats" 0
else
    echo "FAIL info-loop-stats: expected Time= and a Loop[0] line from --info"
    cat "${OUT}" || true
    summary_record "info-loop-stats" 1
fi

summary_print "test_circuits"
exit $?
