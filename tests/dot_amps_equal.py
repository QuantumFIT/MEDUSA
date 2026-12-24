#!/usr/bin/env python3
"""Compare two MEDUSA res.dot files by basis-state amplitude.

    dot_amps_equal.py A.dot B.dot N [REL_TOL]

Exits 0 when the two decision diagrams assign the same terminal label to every
one of the 2^N basis states, 1 otherwise, printing each disagreement.

Why not just diff the files: node ids in res.dot are allocation order, so two
runs that agree on every amplitude can still differ byte for byte. The MOSF
and OpenQASM front ends build the same state while numbering its terminals
differently, and a byte comparison calls that a failure.

Labels are compared as strings rather than parsed as numbers. Both sides are
the same binary and the same leaf type, so agreement should be exact; parsing
would only introduce a tolerance where none is wanted.

REL_TOL is for the one case where it is wanted: two front ends that compute
the same amplitude at different precisions. MOSF's phase_mul takes its phase
as a JSON double and multiplies by cos/sin computed in double, while the
OpenQASM T gate uses the leaf's own precision, so on f128 the two agree only
to double precision. With REL_TOL the labels are parsed as complex numbers and
must agree within it, relative to the larger magnitude.
"""
import re
import sys


def to_complex(label):
    """A terminal label ("0.7+0.7i", "-0.5i", "1") as a Python complex."""
    return complex(label.replace(" ", "").replace("i", "j"))


def close(x, y, rel_tol):
    """Equal labels, or (with rel_tol) complex values within rel_tol."""
    if x == y:
        return True
    if rel_tol is None:
        return False
    try:
        a, b = to_complex(x), to_complex(y)
    except ValueError:
        return False
    return abs(a - b) <= rel_tol * max(abs(a), abs(b))


def parse(path):
    """Return (root, var_of, term_of, low, high) from a res.dot."""
    var_of, term_of, low, high, root = {}, {}, {}, {}, None
    for line in open(path, encoding="utf-8", errors="replace"):
        m = re.search(r"invisible -> (\d+)", line)
        if m:
            root = int(m.group(1))
        # Terminals: filled boxes carrying the amplitude.
        for m in re.finditer(r'(\d+) \[label="([^"]*)", style=filled,shape=box\]', line):
            term_of[int(m.group(1))] = m.group(2).strip()
        # Internal nodes: label is the variable level.
        for m in re.finditer(r'(\d+) \[label="(\d+)"\]', line):
            node = int(m.group(1))
            if node not in term_of:
                var_of[node] = int(m.group(2))
        for m in re.finditer(r"(\d+) -> (\d+) \[style=(dashed|filled)\]", line):
            src, dst, style = int(m.group(1)), int(m.group(2)), m.group(3)
            (low if style == "dashed" else high)[src] = dst
    return root, var_of, term_of, low, high


def amplitudes(path, n):
    """Terminal label for each of the 2^n basis states, index i = bit pattern."""
    root, var_of, term_of, low, high = parse(path)
    out = []
    for state in range(1 << n):
        node = root
        # Walk to a terminal. A missing edge or an unlabelled node means the
        # path leads to the zero sink, which res.dot does not always draw.
        while node is not None and node not in term_of:
            if node not in var_of:
                node = None
                break
            edges = high if (state >> var_of[node]) & 1 else low
            node = edges.get(node)
        out.append(term_of[node] if node in term_of else "0")
    return out


def main():
    if len(sys.argv) not in (4, 5):
        print(__doc__, file=sys.stderr)
        return 2
    a_path, b_path, n = sys.argv[1], sys.argv[2], int(sys.argv[3])
    rel_tol = None
    if len(sys.argv) == 5:
        try:
            rel_tol = float(sys.argv[4])
        except ValueError:
            rel_tol = -1.0
        # Not "not rel_tol >= 0", which would let a NaN through.
        if not 0 <= rel_tol < 1:
            print(f"  REL_TOL must be a number in [0, 1), not {sys.argv[4]!r}",
                  file=sys.stderr)
            return 2

    # An empty or rootless dot means the run that should have produced it
    # failed. Comparing it silently would report a difference at every basis
    # state, or - if both sides failed - a spurious match. Say so instead.
    for path in (a_path, b_path):
        try:
            text = open(path, encoding="utf-8", errors="replace").read()
        except OSError as e:
            print(f"  cannot read {path}: {e}", file=sys.stderr)
            return 2
        if "invisible ->" not in text:
            print(f"  {path} has no diagram - did that run fail?", file=sys.stderr)
            return 2

    a, b = amplitudes(a_path, n), amplitudes(b_path, n)

    bad = [(i, x, y) for i, (x, y) in enumerate(zip(a, b)) if not close(x, y, rel_tol)]
    if not bad:
        return 0
    for i, x, y in bad[:8]:
        print(f"  basis {i:0{n}b}:  {a_path.split('/')[-1]}={x!r}  "
              f"{b_path.split('/')[-1]}={y!r}", file=sys.stderr)
    if len(bad) > 8:
        print(f"  ... and {len(bad) - 8} more", file=sys.stderr)
    return 1


if __name__ == "__main__":
    sys.exit(main())
