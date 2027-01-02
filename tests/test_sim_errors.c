/**
 * sim_file on invalid input: it must report the error and return, not end the
 * process, and leave the package usable for the next circuit.
 *
 * test_cli.sh already pins the diagnostics as the CLI prints them. What it
 * cannot see is the part a library caller depends on: that sim_file returns at
 * all, with the right status, that *circ holds no circuit afterwards, and that
 * nothing from the failed run is left behind - an open symbolic loop, the
 * symbolic expression table, a half-built mcx parameter list. So every case
 * here runs in one package, one after another, and the suite ends by
 * simulating valid circuits (classic and symbolic) in that same package.
 * Leaks are left to valgrind: tests/test_leaks.sh runs this binary.
 */
#include "test_harness.h"
#include "sim.h"
#include "interface.h"
#include "symb_utils.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <limits.h>
#include <errno.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <signal.h>
#include <sys/resource.h>

#define HDR "OPENQASM 3.0;\ninclude \"stdgates.inc\";\n"

typedef struct {
    const char *name;
    bool symbolic;
    const char *qasm;
    sim_status_t want;
    const char *msg; /* expected substring of info.error (NULL: no message) */
} error_case_t;

static const error_case_t CASES[] = {
    { "empty input", false, "", SIM_NO_CIRCUIT, NULL },
    { "comments only", false, "// nothing here\n", SIM_NO_CIRCUIT, NULL },
    { "non-digit register size", false, HDR "qubit[x] q;\n",
      SIM_ERR_SYNTAX, "non-digit character 'x'" },
    { "number too long", false, HDR "qubit[123456789012345678901234567890] q;\n",
      SIM_ERR_SYNTAX, "too many digits" },
    { "gate before the register", false, HDR "h q[0];\nqubit[2] q;\n",
      SIM_ERR_SYNTAX, "Circuit not initialized" },
    { "second qubit register", false, HDR "qubit[2] q;\nh q[0];\nqubit[3] r;\n",
      SIM_ERR_UNSUPPORTED, "Multiple qubit register" },
    { "register size mismatch", false, HDR "qubit[2] q;\nbit[3] c;\n",
      SIM_ERR_UNSUPPORTED, "different than the size" },
    { "qubit index out of range", false, HDR "qubit[2] q;\nh q[0];\ncx q[0], q[5];\n",
      SIM_ERR_SYNTAX, "q[5] is outside the declared register of 2 qubit(s)" },
    { "bit index out of range", false, HDR "qubit[2] q;\nbit[2] c;\nc[7] = measure q[0];\n",
      SIM_ERR_SYNTAX, "c[7] is outside the declared register of 2 bit(s)" },
    { "measure: bad qubit index (arrow form)", false,
      HDR "qubit[2] q;\nbit[2] c;\nmeasure q[9] -> c[0];\n",
      SIM_ERR_SYNTAX, "q[9] is outside" },
    { "measure: bad qubit index (assignment form)", false,
      HDR "qubit[2] q;\nbit[2] c;\nc[0] = measure q[9];\n",
      SIM_ERR_SYNTAX, "q[9] is outside" },
    { "measure without a bit register", false, HDR "qubit[2] q;\nmeasure q[0] -> c[0];\n",
      SIM_ERR_SYNTAX, "uninitialized bit register" },
    { "unknown gate", false, HDR "qubit[2] q;\nh q[0];\nswap q[0], q[1];\n",
      SIM_ERR_UNSUPPORTED, "Invalid command 'swap'" },
    { "bad rotation angle", false, HDR "qubit[2] q;\nrx(notanangle) q[0];\n",
      SIM_ERR_SYNTAX, "Invalid rx angle" },
    /* Used to be an assert, i.e. SIGABRT. */
    /* #99: a qubit twice among a gate's operands. */
    { "cx on one qubit", false, HDR "qubit[2] q;\ncx q[1], q[1];\n",
      SIM_ERR_SYNTAX, "Invalid 'cx' gate - the control and the target qubit must differ" },
    { "cx on one qubit, symbolic loop", true, HDR "qubit[2] q;\nfor int i in [1:3] {\ncx q[0], q[0];\n}\n",
      SIM_ERR_SYNTAX, "Invalid 'cx' gate" },
    { "ccx: control is the target", false, HDR "qubit[3] q;\nccx q[0], q[1], q[1];\n",
      SIM_ERR_SYNTAX, "Invalid 'ccx' gate - the control qubits and the target qubit must all differ" },
    { "ccx: first control is the target", false, HDR "qubit[3] q;\nccx q[2], q[1], q[2];\n",
      SIM_ERR_SYNTAX, "Invalid 'ccx' gate" },
    { "ccx: a control twice", false, HDR "qubit[3] q;\nccx q[0], q[0], q[1];\n",
      SIM_ERR_SYNTAX, "Invalid 'ccx' gate" },
    { "mcx: control is the target", false, HDR "qubit[4] q;\nmcx q[0], q[1], q[3], q[3];\n",
      SIM_ERR_SYNTAX, "Invalid 'mcx' gate - the control qubits and the target qubit must all differ" },
    { "mcx: a control twice", false, HDR "qubit[4] q;\nmcx q[0], q[1], q[0], q[3];\n",
      SIM_ERR_SYNTAX, "Invalid 'mcx' gate - the control qubits" },
    /* #100: without its ';', a statement used to swallow the next one. */
    { "missing ';' before the next gate", false, HDR "qubit[2] q;\nx q[0]\nx q[1];\n",
      SIM_ERR_SYNTAX, "expected ';' to end the statement, found 'x'" },
    { "missing ';' after a two-qubit gate", false, HDR "qubit[2] q;\ncx q[0], q[1]\nh q[0];\n",
      SIM_ERR_SYNTAX, "expected ';' to end the statement, found 'h'" },
    { "missing ';' after a rotation", false, HDR "qubit[2] q;\nrz(pi/4) q[0] x q[1];\n",
      SIM_ERR_SYNTAX, "expected ';' to end the statement, found 'x'" },
    { "missing ';' after a measurement", false, HDR "bit[2] c;\nqubit[2] q;\nc[0] = measure q[0]\nx q[1];\n",
      SIM_ERR_SYNTAX, "expected ';' to end the statement, found 'x'" },
    { "missing ';' in a symbolic loop", true, HDR "qubit[2] q;\nfor int i in [1:3] {\nh q[0]\nx q[1];\n}\n",
      SIM_ERR_SYNTAX, "expected ';' to end the statement, found 'x'" },
    /* #100: without the ';' after its first operand, a two-qubit gate used to
     * take its second operand from the next statement. */
    { "missing ';' inside a two-qubit gate", false, HDR "qubit[2] q;\nx q[0];\ncx q[0]\nx q[1];\n",
      SIM_ERR_SYNTAX, "expected ',', found 'x'" },
    { "cx with one operand", false, HDR "qubit[2] q;\ncx q[0];\nx q[1];\n",
      SIM_ERR_SYNTAX, "expected ',', found ';'" },
    { "cz without a comma", false, HDR "qubit[2] q;\ncz q[0] q[1];\n",
      SIM_ERR_SYNTAX, "expected ',', found 'q'" },
    { "ccx with two operands", false, HDR "qubit[3] q;\nccx q[0], q[1];\nx q[2];\n",
      SIM_ERR_SYNTAX, "expected ',', found ';'" },
    { "ccx: end of input after the first operand", false, HDR "qubit[3] q;\nccx q[0]",
      SIM_ERR_SYNTAX, "unexpected end of file (expected ',')" },
    { "a gate without an operand", false, HDR "qubit[2] q;\nx ;\nh q[0];\n",
      SIM_ERR_SYNTAX, "expected an index in '[' and ']', found ';'" },
    { "an operand of two names", false, HDR "qubit[2] q;\nx q r[0];\n",
      SIM_ERR_SYNTAX, "expected an index in '[' and ']', found 'r'" },
    { "measure without '->'", false, HDR "bit[2] c;\nqubit[2] q;\nmeasure q[0] c[0];\n",
      SIM_ERR_SYNTAX, "expected '->', found 'c'" },
    { "measure with half an arrow", false, HDR "bit[2] c;\nqubit[2] q;\nmeasure q[0] - c[0];\n",
      SIM_ERR_SYNTAX, "expected '->', found ' '" },
    { "measure: end of input in the arrow", false, HDR "bit[2] c;\nqubit[2] q;\nmeasure q[0] -",
      SIM_ERR_SYNTAX, "unexpected end of file (expected '->')" },
    { "assignment without measure", false, HDR "bit[2] c;\nqubit[2] q;\nc[0] = q[0];\n",
      SIM_ERR_SYNTAX, "expected 'measure', found 'q'" },
    { "bit index without '='", false, HDR "bit[2] c;\nqubit[2] q;\nc[0] measure q[0];\n",
      SIM_ERR_SYNTAX, "expected '=', found 'm'" },
    /* An error message is one line: what was found is shown escaped. */
    { "measure: the arrow split over two lines", false, HDR "bit[2] c;\nqubit[2] q;\nmeasure q[0] -\n> c[0];\n",
      SIM_ERR_SYNTAX, "expected '->', found '\\n'" },
    { "a control character for a comma", false, HDR "qubit[2] q;\ncx q[0] \x01 q[1];\n",
      SIM_ERR_SYNTAX, "expected ',', found '\\x01'" },
    { "a broken comment between operands", false, HDR "qubit[2] q;\ncx q[0], / c\nq[1];\n",
      SIM_ERR_SYNTAX, "expected a one-line comment" },
    { "a broken comment before the comma", false, HDR "qubit[2] q;\ncx q[0] / c\n, q[1];\n",
      SIM_ERR_SYNTAX, "expected a one-line comment" },
    { "mcx: a broken comment before the comma", false, HDR "qubit[3] q;\nmcx q[0] / c\n, q[1], q[2];\n",
      SIM_ERR_SYNTAX, "expected a one-line comment" },
    { "end of input in a comment between operands", false, HDR "qubit[2] q;\ncx q[0], // c",
      SIM_ERR_SYNTAX, "expected a qubit index" },
    { "an operand too many", false, HDR "qubit[2] q;\nx q[0], q[1];\n",
      SIM_ERR_SYNTAX, "expected ';' to end the statement, found ','" },
    { "a broken comment before the ';'", false, HDR "qubit[2] q;\nx q[0] / c\n;\n",
      SIM_ERR_SYNTAX, "expected a one-line comment" },
    { "end of input in a comment before the ';'", false, HDR "qubit[2] q;\nx q[0] // c",
      SIM_ERR_SYNTAX, "expected ';' to end the current line" },
    { "cz on one qubit", false, HDR "qubit[2] q;\nh q[0];\ncz q[1], q[1];\n",
      SIM_ERR_SYNTAX, "control and the target qubit must differ" },
    /* The two mcx cases fail with the parameter list half built. */
    { "mcx syntax", false, HDR "qubit[4] q;\nmcx q[0] q[1], q[2];\n",
      SIM_ERR_SYNTAX, "Invalid 'mcx' gate syntax" },
    { "mcx index out of range", false, HDR "qubit[4] q;\nmcx q[0], q[1], q[9];\n",
      SIM_ERR_SYNTAX, "q[9] is outside" },
    { "slash that is not a comment", false, HDR "qubit[2] q;\n/ h q[0];\n",
      SIM_ERR_SYNTAX, "expected a one-line comment" },
    { "lone slash at end of file", false, HDR "qubit[2] q;\n/",
      SIM_ERR_SYNTAX, "expected a one-line comment" },
    { "loop step zero", false, HDR "qubit[2] q;\nfor int i in [1:0:4] {\nh q[0];\n}\n",
      SIM_ERR_SYNTAX, "step must be non-zero" },
    { "nested loop", false,
      HDR "qubit[2] q;\nfor int i in [1:2] {\nfor int j in [1:2] {\nh q[0];\n}\n}\n",
      SIM_ERR_UNSUPPORTED, "Nested loops" },
    { "unfinished loop", false, HDR "qubit[2] q;\nfor int i in [1:3] {\nh q[0];\n",
      SIM_ERR_SYNTAX, "missing '}'" },
    { "stray closing brace", false, HDR "qubit[2] q;\n}\n",
      SIM_ERR_SYNTAX, "unexpected end of a loop" },

    /* Numbers and indices. */
    { "end of file inside a number", false, HDR "qubit[2",
      SIM_ERR_SYNTAX, "end of file when converting a number" },
    { "empty number", false, HDR "qubit[] q;\n",
      SIM_ERR_SYNTAX, "not a valid number." },
    { "no index at all", false, HDR "qubit q;\n",
      SIM_ERR_SYNTAX, "expected an index in '[' and ']', found ';'" },
    { "no index at all, end of input", false, HDR "qubit q",
      SIM_ERR_SYNTAX, "expected a qubit index" },
    /* the size is not searched for in the next statement */
    { "no register size, a gate follows", false, HDR "qubit q;\nx q[0];\n",
      SIM_ERR_SYNTAX, "expected an index in '[' and ']', found ';'" },
    { "negative register size", false, HDR "qubit[-1] q;\n",
      SIM_ERR_SYNTAX, "not a valid qubit identifier" },
    { "register size over 32 bits", false, HDR "qubit[4294967296] q;\n",
      SIM_ERR_SYNTAX, "not a valid qubit identifier" },
    { "non-digit qubit index", false, HDR "qubit[2] q;\nh q[x];\n",
      SIM_ERR_SYNTAX, "non-digit character 'x'" },
    { "non-digit bit index", false, HDR "qubit[2] q;\nbit[2] c;\nc[x] = measure q[0];\n",
      SIM_ERR_SYNTAX, "non-digit character 'x'" },

    /* Commands and registers. */
    { "end of file inside a command", false, HDR "qubit[2] q;\nh",
      SIM_ERR_SYNTAX, "end of file when loading a command" },
    { "command too long", false, HDR "qubit[2] q;\nabcdefghijklmnopqrstuvwxyzabcdef q[0];\n",
      SIM_ERR_UNSUPPORTED, "command too long" },
    { "missing ';'", false, HDR "qubit[2] q;\nh q[0]",
      SIM_ERR_SYNTAX, "expected ';' to end the current line" },
    { "non-digit bit register size", false, HDR "qubit[2] q;\nbit[x] c;\n",
      SIM_ERR_SYNTAX, "non-digit character 'x'" },
    { "end of file before the bit register name", false, HDR "qubit[2] q;\nbit[2]",
      SIM_ERR_SYNTAX, "bit register name expected" },
    { "bit register name too long", false,
      HDR "qubit[2] q;\nbit[2] abcdefghijklmnopqrstuvwxyzabcdef;\n",
      SIM_ERR_UNSUPPORTED, "identifier is too long, max supported length is 30" },
    { "qubit register after a bigger bit register", false, HDR "bit[2] c;\nqubit[3] q;\n",
      SIM_ERR_UNSUPPORTED, "different than the size" },
    { "bad ry angle", false, HDR "qubit[2] q;\nry(pi/) q[0];\n",
      SIM_ERR_SYNTAX, "Invalid ry angle" },
    { "bad rz angle", false, HDR "qubit[2] q;\nrz(2*) q[0];\n",
      SIM_ERR_SYNTAX, "Invalid rz angle" },

    /* Loop headers. */
    { "for without a range", false, HDR "qubit[2] q;\nfor int i in range;\n",
      SIM_ERR_SYNTAX, "expected a number of loop iterations" },
    { "bad loop start", false, HDR "qubit[2] q;\nfor int i in [a:2] {\nh q[0];\n}\n",
      SIM_ERR_SYNTAX, "non-digit character 'a'" },
    { "bad loop end", false, HDR "qubit[2] q;\nfor int i in [1:b] {\nh q[0];\n}\n",
      SIM_ERR_SYNTAX, "non-digit character 'b'" },
    { "bad loop step", false, HDR "qubit[2] q;\nfor int i in [1:1:c] {\nh q[0];\n}\n",
      SIM_ERR_SYNTAX, "non-digit character 'c'" },
    { "loop range overflow", false,
      HDR "qubit[2] q;\nfor int i in [-9223372036854775808:9223372036854775807] {\nh q[0];\n}\n",
      SIM_ERR_SYNTAX, "overflow detected" },
    { "loop range overflow, counting down", false,
      HDR "qubit[2] q;\nfor int i in [9223372036854775807:-1:-9223372036854775808] {\nh q[0];\n}\n",
      SIM_ERR_SYNTAX, "overflow detected" },
    /* end - start overflows by one; the old check caught just the exact
     * LLONG_MIN/LLONG_MAX pair. */
    { "loop range overflow by one", false,
      HDR "qubit[2] q;\nfor int i in [-1:9223372036854775807] {\nh q[0];\n}\n",
      SIM_ERR_SYNTAX, "overflow detected" },
    /* Nothing but whitespace and comments between the range and '{'. */
    { "gate before the '{' of a loop", false,
      HDR "qubit[2] q;\nfor int i in [1:2]\nx q[0];\n{\nh q[1];\n}\n",
      SIM_ERR_SYNTAX, "expected '{' after the loop range, found 'x'" },
    { "empty loop without '{'", false,
      HDR "qubit[2] q;\nfor int i in [1:1:0]\nx q[0];\n}\n",
      SIM_ERR_SYNTAX, "expected '{' after the loop range, found 'x'" },
    { "bad comment before the '{' of a loop", false,
      HDR "qubit[2] q;\nfor int i in [1:2] /x\n{\nh q[1];\n}\n",
      SIM_ERR_SYNTAX, "expected a one-line comment" },
    { "end of file in a comment before '{'", false,
      HDR "qubit[2] q;\nfor int i in [1:2] // no brace",
      SIM_ERR_SYNTAX, "at the start of a loop" },
    { "end of file before '{'", false, HDR "qubit[2] q;\nfor int i in [1:2]",
      SIM_ERR_SYNTAX, "at the start of a loop" },
    { "skipped loop never closed", false, HDR "qubit[2] q;\nfor int i in [1:1:0] {\nh q[0];\n",
      SIM_ERR_SYNTAX, "there is an unfinished loop" },
    { "skipped loop ends inside a comment", false, HDR "qubit[2] q;\nfor int i in [1:1:0] {\n// }",
      SIM_ERR_SYNTAX, "there is an unfinished loop" },
    { "skipped loop ends after a '/'", false, HDR "qubit[2] q;\nfor int i in [1:1:0] {\nrx(pi/",
      SIM_ERR_SYNTAX, "there is an unfinished loop" },
    /* The inner '}' used to end the skip: the rest of the outer body ran (x
     * here), and without the outer '}' the run even succeeded. */
    { "nested loop in a skipped loop", false,
      HDR "qubit[1] q;\nfor int i in [1:0] {\nfor int j in [1:2] {\nh q[0];\n}\nx q[0];\n}\n",
      SIM_ERR_UNSUPPORTED, "Nested loops are not allowed" },
    { "nested loop in a skipped loop, outer '}' missing", false,
      HDR "qubit[1] q;\nfor int i in [1:0] {\nfor int j in [1:2] {\nh q[0];\n}\nx q[0];\n",
      SIM_ERR_UNSUPPORTED, "Nested loops are not allowed" },

    /* Symbolic: each of these fails with symb_init's state live. */
    { "symbolic: unfinished loop", true, HDR "qubit[2] q;\nh q[0];\nfor int i in [1:3] {\nh q[1];\n",
      SIM_ERR_SYNTAX, "missing '}'" },
    { "symbolic: arbitrary angle in a loop", true,
      HDR "qubit[2] q;\nh q[0];\nfor int i in [1:3] {\nh q[1];\nrx(0.3) q[0];\n}\n",
      SIM_ERR_UNSUPPORTED, "Arbitrary-angle rx" },
    { "symbolic: bad index in a loop", true,
      HDR "qubit[2] q;\nfor int i in [1:3] {\nx q[0];\ncx q[0], q[2];\n}\n",
      SIM_ERR_SYNTAX, "q[2] is outside" },
    /* A first loop that completes, so the circuit and the symbolic expression
     * table have both moved on, then a second one that does not. */
    { "symbolic: error in the second loop", true,
      HDR "qubit[3] q;\nh q[0];\nfor int i in [1:4] {\nh q[1];\ncx q[1], q[2];\n}\n"
          "for int j in [1:2] {\nx q[2];\ny q[7];\n}\n",
      SIM_ERR_SYNTAX, "q[7] is outside" },
};

/** A stream holding text, seekable as loops need. */
static FILE *qasm_stream(const char *text)
{
    FILE *f = tmpfile();
    if (!f) {
        perror("tmpfile");
        exit(2);
    }
    fputs(text, f);
    rewind(f);
    return f;
}

static sim_status_t run(FILE *f, bool symbolic, qBDD *circ, sim_info_t *info)
{
    sim_flags_t flags = { .opt_symb = symbolic, .opt_info = false };
    init_sim_info(info);
    *circ = qBDD_false();
    return sim_file(f, circ, &flags, info);
}

static void test_error_cases(void)
{
    TEST_SECTION("invalid input: status, message, no circuit left");
    for (size_t i = 0; i < sizeof(CASES) / sizeof(CASES[0]); i++) {
        const error_case_t *t = &CASES[i];
        FILE *f = qasm_stream(t->qasm);
        qBDD circ;
        sim_info_t info;
        sim_status_t got = run(f, t->symbolic, &circ, &info);
        fclose(f);

        char what[512];
        snprintf(what, sizeof(what), "%s: status %d (want %d), error \"%s\"",
                 t->name, (int)got, (int)t->want, info.error);
        TEST_ASSERT_MSG(got == t->want, what);
        TEST_ASSERT_MSG(info.status == got, what);
        TEST_ASSERT_MSG(qBDD_isFalse(circ), what);
        if (t->msg) {
            TEST_ASSERT_MSG(strstr(info.error, t->msg) != NULL, what);
            /* One line, as CLI and API callers print it. */
            TEST_ASSERT_MSG(strchr(info.error, '\n') == NULL, what);
        }
        else {
            TEST_ASSERT_MSG(info.error[0] == '\0', what);
        }
        free_sim_info(&info);
    }
}

/** Probability of one basis state; bits[v] is qubit v. */
static double basis_prob(qBDD t, const char *bits)
{
    while (!qBDD_isTerminal(t) && !qBDD_isFalse(t)) {
        uint32_t v = (uint32_t)qBDD_getVar(t);
        t = (bits[v] == '1') ? qBDD_getHigh(t) : qBDD_getLow(t);
    }
    return qBDD_isFalse(t) ? 0.0 : PROB_TO_D(qBDD_calculateProb(t));
}

/* info.line names the input line the error is on (from 1; HDR is lines 1-2).
 * The loop cases matter most: a loop is read again for every iteration (and
 * for every symbolic refinement pass), so the count has to go back with the
 * stream each time, or an error after the loop would report a line past the
 * end of the file. */
static void test_error_lines(void)
{
    static const struct {
        const char *name;
        bool symbolic;
        const char *qasm;
        size_t line;
    } LINES[] = {
        { "unknown gate", false, HDR "qubit[2] q;\nh q[0];\nswap q[0], q[1];\n", 5 },
        { "after comments and blank lines", false,
          HDR "// one\n\n// two\nqubit[2] q;\nh q[9];\n", 7 },
        { "missing ';' at end of file", false, HDR "qubit[2] q;\nh q[0]", 4 },
        /* #100: the line of the statement, not of what stands in the ';'s place. */
        { "missing ';', the next statement two lines below", false, HDR "qubit[2] q;\nh q[0]\n\nx q[1];\n", 4 },
        { "missing ';' inside a two-qubit gate", false, HDR "qubit[2] q;\ncx q[0]\n\nx q[1];\n", 4 },
        { "a gate without an operand, the next statement below", false, HDR "qubit[2] q;\nx\n;\n", 4 },
        /* the line the statement starts on, when its operands run over lines */
        { "missing ';' after a statement of two lines", false, HDR "qubit[2] q;\ncx q[0],\n   q[1]\nx q[0];\n", 4 },
        { "missing ';' after a statement of three lines and a comment", false,
          HDR "qubit[3] q;\nx q[0];\nccx q[0], // c\n q[1],\n q[2]\nx q[0];\n", 5 },
        { "a repeated qubit", false, HDR "qubit[2] q;\nh q[0];\ncx q[1], q[1];\n", 5 },
        { "inside a loop body", false, HDR "qubit[2] q;\nfor int i in [1:3] {\nh q[0];\nx q[4];\n}\n", 6 },
        { "after a classic loop of 3 iterations", false,
          HDR "qubit[2] q;\nfor int i in [1:3] {\nh q[0];\n}\nswap q[0], q[1];\n", 7 },
        { "after a symbolic loop", true,
          HDR "qubit[2] q;\nh q[0];\nfor int i in [1:3] {\nh q[1];\ncx q[1], q[0];\n}\nswap q[0], q[1];\n", 9 },
        { "loop never closed", false, HDR "qubit[2] q;\nfor int i in [1:3] {\nh q[0];\n", 6 },
        /* A command that ends its line: reading it consumes the newline,
         * which used to put the error on the next line. */
        { "unknown command ending its line", false, HDR "qubit[1] q;\nswap\nh q[0];\n", 4 },
        { "stray '}' ending its line", false, HDR "qubit[1] q;\n}\nh q[0];\n", 4 },
        { "command ending its line, after a classic loop", false,
          HDR "qubit[1] q;\nfor int i in [1:2] {\nh q[0];\n}\nswap\n", 7 },
        { "command ending its line, after a symbolic loop", true,
          HDR "qubit[2] q;\nh q[0];\nfor int i in [1:3] {\nh q[1];\ncx q[1], q[0];\n}\nswap\n", 9 },
    };
    TEST_SECTION("errors name their input line");
    for (size_t i = 0; i < sizeof(LINES) / sizeof(LINES[0]); i++) {
        FILE *f = qasm_stream(LINES[i].qasm);
        qBDD circ;
        sim_info_t info;
        sim_status_t got = run(f, LINES[i].symbolic, &circ, &info);
        fclose(f);
        char what[512];
        snprintf(what, sizeof(what), "%s: status %d, line %zu (want %zu), error \"%s\"",
                 LINES[i].name, (int)got, info.line, LINES[i].line, info.error);
        TEST_ASSERT_MSG(got != SIM_OK && got != SIM_NO_CIRCUIT, what);
        TEST_ASSERT_MSG(info.line == LINES[i].line, what);
        free_sim_info(&info);
    }
}

/* In a coverage build, libgcov writes the counters at exit, which abort()
 * skips, so the death tests below would count for nothing. The Makefile
 * defines MEDUSA_COVERAGE there; elsewhere the handler only re-raises. */
#ifdef MEDUSA_COVERAGE
extern void __gcov_dump(void);
#endif

static void dump_coverage_and_abort(int sig)
{
#ifdef MEDUSA_COVERAGE
    __gcov_dump();
#endif
    signal(sig, SIG_DFL);
    raise(sig);
}

/* A NULL argument is a bug in the caller, so sim_file asserts rather than
 * returning an error. Each case runs in a child process, which must die of
 * SIGABRT; the parent only checks how it ended. */
static void test_null_arguments(void)
{
    TEST_SECTION("NULL arguments abort (asserts)");
    for (int which = 0; which < 4; which++) {
        fflush(NULL);
        pid_t pid = fork();
        if (pid < 0) {
            perror("fork");
            exit(2);
        }
        if (pid == 0) {
            /* No core files or assert messages from the expected aborts. */
            struct rlimit no_core = { 0, 0 };
            setrlimit(RLIMIT_CORE, &no_core);
            if (!freopen("/dev/null", "w", stderr))
                _exit(3);
            signal(SIGABRT, dump_coverage_and_abort);
            FILE *f = qasm_stream(HDR "qubit[1] q;\n");
            qBDD circ = qBDD_false();
            sim_flags_t flags = { .opt_symb = false, .opt_info = false };
            sim_info_t info;
            init_sim_info(&info);
            sim_file(which == 0 ? NULL : f, which == 1 ? NULL : &circ,
                     which == 2 ? NULL : &flags, which == 3 ? NULL : &info);
            _exit(0); /* reached only if the assert did not fire */
        }
        int status = 0;
        waitpid(pid, &status, 0);
        char what[64];
        snprintf(what, sizeof(what), "NULL argument %d: wait status %d", which + 1, status);
        TEST_ASSERT_MSG(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT, what);
    }
}

/* The iteration count of [start:step:end], which includes both ends. The
 * body is a 2-qubit counter - carry into q[1], then flip q[0] - so the final
 * state is the count modulo 4, as the basis state "q0 q1" (q0 the low bit).
 * Classic and symbolic simulation must agree on it. */
static void test_loop_counts(void)
{
    static const struct {
        const char *range;
        unsigned count;
    } RANGES[] = {
        { "1:5", 5 },     { "0:0", 1 },     { "5:1", 0 },     /* step 1 */
        { "1:2:5", 3 },   { "0:2:4", 3 },   { "0:3:7", 3 },   /* 0, 3, 6 */
        { "1:-1:0", 2 },  { "5:-1:5", 1 },  { "10:-3:1", 4 }, /* 10, 7, 4, 1 */
        { "1:-1:4", 0 },  { "-3:2:2", 3 },                    /* -3, -1, 1 */
    };
    static const char *STATE[4] = { "00", "10", "01", "11" };
    TEST_SECTION("loop ranges: inclusive counts, any step");
    for (size_t i = 0; i < sizeof(RANGES) / sizeof(RANGES[0]); i++) {
        for (int symbolic = 0; symbolic <= 1; symbolic++) {
            char qasm[256];
            snprintf(qasm, sizeof(qasm),
                     HDR "qubit[2] q;\nfor int i in [%s] {\ncx q[0], q[1];\nx q[0];\n}\n",
                     RANGES[i].range);
            FILE *f = qasm_stream(qasm);
            qBDD circ;
            sim_info_t info;
            sim_status_t got = run(f, symbolic, &circ, &info);
            fclose(f);
            char what[512];
            snprintf(what, sizeof(what), "[%s]%s: status %d, error \"%s\"", RANGES[i].range,
                     symbolic ? " (symbolic)" : "", (int)got, info.error);
            TEST_ASSERT_MSG(got == SIM_OK, what);
            if (got == SIM_OK) {
                TEST_ASSERT_NEAR_MSG(basis_prob(circ, STATE[RANGES[i].count % 4]), 1.0, 1e-9, what);
                deleteCircuit(&circ);
            }
            free_sim_info(&info);
        }
    }
}

/* The count itself at the edges of long long, where the circuits above
 * cannot go (a loop of 2^63 iterations does not finish): sim_loop_count must
 * give the exact count, with no overflow, up to the largest one, 2^63 + 1. */
static void test_loop_count_limits(void)
{
    const uint64_t P63 = (uint64_t)1 << 63;
    static const struct {
        long long start, step, end;
        sim_loop_count_t want;
        uint64_t count; /* for SIM_LOOP_OK; P63 below is added at run time */
        int plus_p63;
    } CASES[] = {
        { 0, 1, LLONG_MAX,          SIM_LOOP_OK, 0, 1 },          /* 2^63 */
        { LLONG_MIN, 1, -1,         SIM_LOOP_OK, 0, 1 },          /* 2^63 */
        { LLONG_MAX, -1, 0,         SIM_LOOP_OK, 0, 1 },          /* 2^63, step -1 */
        { 0, -1, LLONG_MIN,         SIM_LOOP_OK, 1, 1 },          /* 2^63 + 1, the largest */
        { -1, -1, LLONG_MIN,        SIM_LOOP_OK, 0, 1 },          /* 2^63 */
        { 0, 2, LLONG_MAX,          SIM_LOOP_OK, ((uint64_t)LLONG_MAX) / 2 + 1, 0 },
        { 0, LLONG_MAX, LLONG_MAX,  SIM_LOOP_OK, 2, 0 },          /* 0, MAX */
        { 0, LLONG_MIN, LLONG_MIN,  SIM_LOOP_OK, 2, 0 },          /* 0, MIN */
        { LLONG_MAX, LLONG_MIN, -1, SIM_LOOP_OK, 2, 0 },          /* MAX, -1 */
        { LLONG_MAX, 1, LLONG_MAX,  SIM_LOOP_OK, 1, 0 },
        { LLONG_MIN, -1, LLONG_MIN, SIM_LOOP_OK, 1, 0 },
        { LLONG_MAX, 1, LLONG_MIN,  SIM_LOOP_OVERFLOW, 0, 0 },    /* end - start */
        { -1, 1, LLONG_MAX,         SIM_LOOP_OVERFLOW, 0, 0 },    /* by one */
        { 1, -1, LLONG_MIN,         SIM_LOOP_OVERFLOW, 0, 0 },    /* by one, downwards */
        { 0, 0, 0,                  SIM_LOOP_STEP_ZERO, 0, 0 },
        { 0, 1, LLONG_MIN,          SIM_LOOP_OK, 0, 0 },          /* empty */
        { 0, -1, LLONG_MAX,         SIM_LOOP_OK, 0, 0 },          /* empty */
    };
    TEST_SECTION("loop count at the limits of long long");
    for (size_t i = 0; i < sizeof(CASES) / sizeof(CASES[0]); i++) {
        uint64_t iters = 12345;
        sim_loop_count_t got = sim_loop_count(CASES[i].start, CASES[i].step, CASES[i].end, &iters);
        uint64_t want = CASES[i].count + (CASES[i].plus_p63 ? P63 : 0);
        char what[160];
        snprintf(what, sizeof(what), "[%lld:%lld:%lld]: result %d, count %llu (want %d, %llu)",
                 CASES[i].start, CASES[i].step, CASES[i].end, (int)got,
                 (unsigned long long)iters, (int)CASES[i].want, (unsigned long long)want);
        TEST_ASSERT_MSG(got == CASES[i].want, what);
        if (CASES[i].want == SIM_LOOP_OK)
            TEST_ASSERT_MSG(iters == want, what);
        else
            TEST_ASSERT_MSG(iters == 12345, what); /* left untouched */
    }
}

/* Every gate checks each of its qubit operands. One case per operand
 * position, since each is parsed (and checked) by its own call. */
static void test_gate_operands(void)
{
    static const char *GATES[] = {
        "x q[9];", "y q[9];", "z q[9];", "h q[9];", "s q[9];", "t q[9];",
        "tdg q[9];", "rx(pi/2) q[9];", "ry(pi/2) q[9];",
        "rx(0.3) q[9];", "ry(0.3) q[9];", "rz(0.3) q[9];",
        "cx q[9], q[0];", "cx q[0], q[9];",
        "cz q[9], q[0];", "cz q[0], q[9];",
        "ccx q[9], q[0], q[1];", "ccx q[0], q[9], q[1];", "ccx q[0], q[1], q[9];",
        "mcx q[9], q[0], q[1];", "mcx q[0], q[1], q[9];",
    };
    TEST_SECTION("every gate operand is range-checked");
    for (size_t i = 0; i < sizeof(GATES) / sizeof(GATES[0]); i++) {
        char qasm[256];
        snprintf(qasm, sizeof(qasm), HDR "qubit[3] q;\nh q[0];\n%s\n", GATES[i]);
        FILE *f = qasm_stream(qasm);
        qBDD circ;
        sim_info_t info;
        sim_status_t got = run(f, false, &circ, &info);
        fclose(f);
        char what[512];
        snprintf(what, sizeof(what), "%s: status %d, error \"%s\"", GATES[i], (int)got, info.error);
        TEST_ASSERT_MSG(got == SIM_ERR_SYNTAX, what);
        TEST_ASSERT_MSG(strstr(info.error, "q[9] is outside the declared register of 3") != NULL, what);
        TEST_ASSERT_MSG(qBDD_isFalse(circ), what);
        free_sim_info(&info);
    }
}

/* Valid inputs at the edges of the paths above:
 *   - a comment as the very last thing in the file, with no newline after it;
 *   - loops with zero iterations (an empty range, either way round), whose
 *     body (comments included) is skipped without being simulated - x q[0]
 *     in it must not happen;
 *   - the bit register declared first, and with a space before its ';';
 *   - whitespace inside the brackets of a number;
 *   - a comment and blank lines between a loop's range and its '{';
 *   - in the body of a loop that runs no iterations, which is skipped unread:
 *     a division (rx(pi/2) - its '/' used to be taken for a broken comment),
 *     a comment holding a '}' (which must not end the body), and a '/' right
 *     before the closing '}'. */
static void test_valid_edges(void)
{
    static const char *QASM[] = {
        HDR "qubit[2] q;\nx q[1];\n// done",
        HDR "qubit[2] q;\nx q[1];\nfor int i in [1:1:0] {\n// skipped\nx q[0];\n}\n",
        HDR "qubit[2] q;\nx q[1];\nfor int i in [1:-1:4] {\nx q[0];\n}\n",
        HDR "qubit[2] q;\nx q[1];\nfor int i in [1:1:0] // empty\n\n{\nx q[0];\n}\n",
        HDR "bit[2] c ;\nqubit[2] q;\nx q[1];\n",
        HDR "qubit[ 2 ] q;\nx q[ 1 ];\n",
        HDR "qubit[2] q;\nx q[1];\nfor int i in [1:0] {\nrx(pi/2) q[0];\n}\n",
        HDR "qubit[2] q;\nx q[1];\nfor int i in [1:0] {\n// }\nx q[0];\n}\n",
        HDR "qubit[2] q;\nx q[1];\nfor int i in [1:0] {\nx q[0]; /}\n",
        /* #100: whitespace and comments may stand before a statement's ';' */
        HDR "qubit[2] q;\nx q[1] ;\n",
        HDR "qubit[2] q;\nx q[1]\n  ;\n",
        HDR "qubit[2] q;\nx q[1] // the ';' follows\n;\nx q[0] // one\n // two\n ;\nx q[0];\n",
        HDR "qubit[2] q;\nx q[0];\ncx q[0], q[1] // c\n;\nx q[0];\n",
        /* comments between the parts of a statement, as before #100 */
        HDR "qubit[2] q;\nx q[0];\ncx q[0], // control\nq[1];\nx q[0];\n",
        HDR "qubit[2] q;\nx q[0];\ncx q[0] // control\n, q[1];\nx q[0];\n",
        HDR "qubit[2] q;\nx // the gate\n q // the register\n [1];\n",
        HDR "qubit[3] q;\nx q[0];\nx q[2];\nmcx q[0] // one\n, q[2], // two\n q[1];\nx q[0];\nx q[2];\n",
        /* whitespace around the parts of an operand and between operands */
        HDR "qubit [2] q;\nx  q [1] ;\n",
        HDR "qubit[2] q;\nx q[0];\ncx q[0]\n ,\n q[1];\nx q[0];\n",
        HDR "qubit[3] reg_1;\nx reg_1[0];\nx reg_1[2];\nccx reg_1[0] , reg_1[2],reg_1[1];\nx reg_1[0];\nx reg_1[2];\n",
    };
    TEST_SECTION("valid edge inputs: trailing comment, empty loop, bit register first");
    for (size_t i = 0; i < sizeof(QASM) / sizeof(QASM[0]); i++) {
        FILE *f = qasm_stream(QASM[i]);
        qBDD circ;
        sim_info_t info;
        sim_status_t got = run(f, false, &circ, &info);
        fclose(f);
        TEST_ASSERT_MSG(got == SIM_OK, info.error);
        if (got == SIM_OK) {
            TEST_ASSERT_NEAR(basis_prob(circ, "01"), 1.0, 1e-6);
            deleteCircuit(&circ);
        }
        free_sim_info(&info);
    }
}

/* How a command is found: statements are compared exactly and come first,
 * then the bit register's name (an OpenQASM 3 measurement), then the gates,
 * in any case. */
static void test_command_lookup(void)
{
    TEST_SECTION("command lookup: statements exact and first, gates in any case");

    static const struct {
        const char *qasm;
        bool symbolic;
        const char *basis; /* the state the circuit must end in */
    } VALID[] = {
        { HDR "qubit[2] q;\nX q[1];\nH q[0];\nh q[0];\nTDG q[0];\nT q[0];\n", false, "01" },
        { HDR "qubit[2] q;\nx q[0];\nCX q[0], q[1];\nX q[0];\n", false, "01" },
        { HDR "qubit[3] q;\nx q[0];\nx q[1];\nCCX q[0], q[1], q[2];\nMCX q[0], q[1], q[2];\nCz q[0], q[1];\n", false, "110" },
        /* a bit register called as a statement: the statement wins */
        { HDR "bit[2] for;\nqubit[2] q;\nfor int i in [1:3] {\nx q[1];\n}\n", false, "01" },
        /* rx(pi/2) in any case is the gate with a symbolic form, not a
         * rotation by an arbitrary angle (refused in a symbolic loop) */
        { HDR "qubit[2] q;\nx q[1];\nfor int i in [1:4] {\nRX(PI/2) q[0];\n}\n", true, "01" },
        { HDR "qubit[2] q;\nx q[1];\nfor int i in [1:4] {\nRy(Pi/2) q[0];\n}\n", true, "01" },
        /* Each name runs its own gate. HZH = X, HXH = Z; on S H|0> a Y changes
         * nothing and an X or a Z flips the result; T T S = Z and Tdg Tdg S = I. */
        { HDR "qubit[1] q;\nh q[0];\nZ q[0];\nh q[0];\n", false, "1" },
        { HDR "qubit[1] q;\nh q[0];\nX q[0];\nh q[0];\n", false, "0" },
        { HDR "qubit[1] q;\nh q[0];\ns q[0];\nY q[0];\ns q[0];\nh q[0];\n", false, "1" },
        { HDR "qubit[1] q;\nh q[0];\ns q[0];\nZ q[0];\ns q[0];\nh q[0];\n", false, "0" },
        { HDR "qubit[1] q;\nh q[0];\nS q[0];\nS q[0];\nh q[0];\n", false, "1" },
        { HDR "qubit[1] q;\nh q[0];\nT q[0];\nT q[0];\ns q[0];\nh q[0];\n", false, "1" },
        { HDR "qubit[1] q;\nh q[0];\nTdg q[0];\ntDG q[0];\ns q[0];\nh q[0];\n", false, "0" },
        { HDR "qubit[1] q;\nh q[0];\nRx(pI/2) q[0];\nRX(PI/2) q[0];\nh q[0];\n", false, "0" },
        { HDR "qubit[1] q;\nh q[0];\ns q[0];\nRY(pi/2) q[0];\nrY(PI/2) q[0];\ns q[0];\nh q[0];\n", false, "1" },
        { HDR "qubit[1] q;\nRX(pi) q[0];\n", false, "1" },
        { HDR "qubit[1] q;\nh q[0];\nRx(pi) q[0];\nh q[0];\n", false, "0" },
        { HDR "qubit[1] q;\nh q[0];\ns q[0];\nRY(pi) q[0];\ns q[0];\nh q[0];\n", false, "1" },
        { HDR "qubit[1] q;\nh q[0];\nRz(pi) q[0];\nh q[0];\n", false, "1" },
        { HDR "qubit[1] q;\nh q[0];\ns q[0];\nRZ(pi) q[0];\ns q[0];\nh q[0];\n", false, "0" },
        { HDR "qubit[2] q;\nx q[0];\nh q[1];\nCZ q[0], q[1];\nh q[1];\n", false, "11" },
        /* OpenQASM 2 declarations and measurement */
        { HDR "qreg q[2];\ncreg c[2];\nx q[1];\nmeasure q[1] -> c[1];\n", false, "01" },
    };
    for (size_t i = 0; i < sizeof(VALID) / sizeof(VALID[0]); i++) {
        FILE *f = qasm_stream(VALID[i].qasm);
        qBDD circ;
        sim_info_t info;
        sim_status_t got = run(f, VALID[i].symbolic, &circ, &info);
        fclose(f);
        TEST_ASSERT_MSG(got == SIM_OK, info.error);
        if (got == SIM_OK) {
            TEST_ASSERT_NEAR(basis_prob(circ, VALID[i].basis), 1.0, 1e-6);
            deleteCircuit(&circ);
        }
        free_sim_info(&info);
    }

    /* A bit register named as a gate: its name starts a measurement. */
    {
        FILE *f = qasm_stream(HDR "bit[2] x;\nqubit[2] q;\nh q[0];\nx[1] = measure q[0];\n");
        qBDD circ;
        sim_info_t info;
        sim_status_t got = run(f, false, &circ, &info);
        fclose(f);
        TEST_ASSERT_MSG(got == SIM_OK, info.error);
        TEST_ASSERT(got == SIM_OK && info.is_measure && info.qubit_of_bit[1] == 0);
        if (got == SIM_OK) {
            TEST_ASSERT_NEAR(basis_prob(circ, "00"), 0.5, 1e-6);
            deleteCircuit(&circ);
        }
        free_sim_info(&info);
    }

    /* A NUL byte inside a command does not end it: "h\0zzz" is not h. */
    {
        static const char text[] = HDR "qubit[1] q;\nh\0zzz q[0];\n";
        FILE *f = tmpfile();
        TEST_ASSERT(f != NULL);
        if (f != NULL) {
            fwrite(text, 1, sizeof(text) - 1, f);
            rewind(f);
            qBDD circ;
            sim_info_t info;
            sim_status_t got = run(f, false, &circ, &info);
            fclose(f);
            TEST_ASSERT_MSG(got == SIM_ERR_UNSUPPORTED && strcmp(info.error, "Invalid command 'hzzz'.") == 0,
                            info.error);
            free_sim_info(&info);
        }
    }

    static const struct {
        const char *qasm;
        sim_status_t want;
        const char *msg;
        bool symbolic;
    } INVALID[] = {
        { HDR "QUBIT[2] q;\n", SIM_ERR_SYNTAX, "Circuit not initialized." },
        { HDR "nonsense q;\n", SIM_ERR_SYNTAX, "Circuit not initialized." },
        { HDR "qubit[2] q;\nFOR int i in [1:2] {\nx q[0];\n}\n", SIM_ERR_UNSUPPORTED, "Invalid command 'FOR'." },
        { HDR "bit[2] c;\nqubit[2] q;\nMEASURE q[0] -> c[0];\n", SIM_ERR_UNSUPPORTED, "Invalid command 'MEASURE'." },
        { HDR "bit[2] c;\nqubit[2] q;\nC[0] = measure q[0];\n", SIM_ERR_UNSUPPORTED, "Invalid command 'C'." },
        { HDR "qubit[2] q;\nxx q[0];\n", SIM_ERR_UNSUPPORTED, "Invalid command 'xx'." },
        { HDR "qubit[2] q;\nrx q[0];\n", SIM_ERR_UNSUPPORTED, "Invalid command 'rx'." },
        /* a statement that works on the circuit, before there is one */
        { HDR "for int i in [1:2] {\n", SIM_ERR_SYNTAX, "Circuit not initialized." },
        { HDR "}\n", SIM_ERR_SYNTAX, "Circuit not initialized." },
        { HDR "bit[2] c;\nmeasure q[0] -> c[0];\n", SIM_ERR_SYNTAX, "Circuit not initialized." },
        { HDR "bit[2] c;\nc[0] = measure q[0];\n", SIM_ERR_SYNTAX, "Circuit not initialized." },
        { HDR "QREG q[2];\n", SIM_ERR_SYNTAX, "Circuit not initialized." },
        { HDR "qubit[2] q;\nCREG c[2];\n", SIM_ERR_UNSUPPORTED, "Invalid command 'CREG'." },
        /* the whole text of the rotation errors: the gate's name comes from
         * the table, the command as it was written */
        { HDR "qubit[1] q;\nRX() q[0];\n", SIM_ERR_SYNTAX, "Invalid rx angle in command 'RX()'." },
        { HDR "qubit[1] q;\nRy(pi/0) q[0];\n", SIM_ERR_SYNTAX, "Invalid ry angle in command 'Ry(pi/0)'." },
        { HDR "qubit[1] q;\nrz(1 q[0];\n", SIM_ERR_SYNTAX, "Invalid rz angle in command 'rz(1'." },
        { HDR "qubit[1] q;\nfor int i in [1:2] {\nRX(0.3) q[0];\n}\n",
          SIM_ERR_UNSUPPORTED, "Arbitrary-angle rx is not supported inside symbolic loops (only rx(pi/2) has a symbolic form); command 'RX(0.3)'.", true },
        { HDR "qubit[1] q;\nfor int i in [1:2] {\nry(0.3) q[0];\n}\n",
          SIM_ERR_UNSUPPORTED, "Arbitrary-angle ry is not supported inside symbolic loops (only ry(pi/2) has a symbolic form); command 'ry(0.3)'.", true },
        { HDR "qubit[1] q;\nfor int i in [1:2] {\nRz(0.3) q[0];\n}\n",
          SIM_ERR_UNSUPPORTED, "Arbitrary-angle rz is not supported inside symbolic loops; command 'Rz(0.3)'.", true },
    };
    for (size_t i = 0; i < sizeof(INVALID) / sizeof(INVALID[0]); i++) {
        FILE *f = qasm_stream(INVALID[i].qasm);
        qBDD circ;
        sim_info_t info;
        sim_status_t got = run(f, INVALID[i].symbolic, &circ, &info);
        fclose(f);
        TEST_ASSERT_MSG(got == INVALID[i].want && strcmp(info.error, INVALID[i].msg) == 0, info.error);
        TEST_ASSERT(qBDD_isFalse(circ));
        free_sim_info(&info);
    }
}

#ifdef __GLIBC__
/*
 * fopencookie needs _GNU_SOURCE on glibc before 2.39 (it was __USE_GNU, now
 * __USE_MISC); both builds define it for this file.
 *
 * A stream whose n-th seek fails, for the repositioning errors a pipe cannot
 * reach: on a pipe the very first one (the fseek in get_iters) fails already.
 * Each of fseek, fgetpos and fsetpos calls the seek function exactly once, so
 * for a single loop the 1st seek is get_iters' fseek, the 2nd the fgetpos that
 * marks the start of the body, and the 3rd the fsetpos that rewinds to it at
 * the first '}'.
 */
typedef struct {
    const char *buf;
    size_t len, pos;
    int seeks, fail_at;
} flaky_t;

static ssize_t flaky_read(void *cookie, char *out, size_t n)
{
    flaky_t *m = cookie;
    size_t k = m->len - m->pos;
    if (k > n)
        k = n;
    memcpy(out, m->buf + m->pos, k);
    m->pos += k;
    return (ssize_t)k;
}

static int flaky_seek(void *cookie, __off64_t *off, int whence)
{
    flaky_t *m = cookie;
    if (++m->seeks == m->fail_at)
        return -1;
    __off64_t base = whence == SEEK_SET ? 0 : whence == SEEK_CUR ? (__off64_t)m->pos : (__off64_t)m->len;
    if (base + *off < 0 || base + *off > (__off64_t)m->len)
        return -1;
    m->pos = (size_t)(base + *off);
    *off = (__off64_t)m->pos;
    return 0;
}

static void test_failing_seeks(void)
{
    static const struct {
        int fail_at;
        bool symbolic;
        const char *msg;
    } STEPS[] = {
        { 2, false, "mark the start of a loop" },
        { 3, false, "start the next iteration" },
        { 3, true,  "during symbolic simulation" },
    };
    /* The body needs more than one symbolic pass (the h on q[1] makes the
     * first refinement change the variable mapping), so the symbolic run
     * rewinds too. */
    const char *text = HDR "qubit[2] q;\nh q[0];\nfor int i in [1:3] {\nh q[1];\ncx q[1], q[0];\n}\n";
    TEST_SECTION("stream repositioning fails: SIM_ERR_STREAM");
    for (size_t i = 0; i < sizeof(STEPS) / sizeof(STEPS[0]); i++) {
        flaky_t m = { text, strlen(text), 0, 0, STEPS[i].fail_at };
        FILE *f = fopencookie(&m, "r", (cookie_io_functions_t){ .read = flaky_read, .seek = flaky_seek });
        qBDD circ;
        sim_info_t info;
        sim_status_t got = run(f, STEPS[i].symbolic, &circ, &info);
        fclose(f);
        char what[512];
        snprintf(what, sizeof(what), "seek %d fails%s: status %d, error \"%s\"", STEPS[i].fail_at,
                 STEPS[i].symbolic ? " (symbolic)" : "", (int)got, info.error);
        TEST_ASSERT_MSG(got == SIM_ERR_STREAM, what);
        TEST_ASSERT_MSG(strstr(info.error, STEPS[i].msg) != NULL, what);
        TEST_ASSERT_MSG(qBDD_isFalse(circ), what);
        free_sim_info(&info);
    }
}

/* A stream that delivers text and then fails to read: next_char sees EOF
 * either way, but this is no end of input. Seekable (flaky_seek with no
 * failing seek), as loops need. */
static ssize_t broken_read(void *cookie, char *out, size_t n)
{
    flaky_t *m = cookie;
    size_t k = m->len - m->pos;
    if (k == 0) {
        errno = EIO;
        return -1;
    }
    if (k > n)
        k = n;
    memcpy(out, m->buf + m->pos, k);
    m->pos += k;
    return (ssize_t)k;
}

static void test_read_error(void)
{
    /* Complete statements before the failure, so the parse loop simply ends:
     * it used to return SIM_OK with the truncated circuit. The third case
     * fails inside a loop, which used to read as a missing '}', the last one
     * inside an operand, which used to read as a syntax error. */
    static const struct {
        const char *text;
        bool symbolic;
    } CASES_R[] = {
        { HDR "qubit[1] q;\nh q[0];\n", false },
        { HDR "qubit[2] q;\nh q[0];\ncx q[0], q[1];\n", true },
        { HDR "qubit[1] q;\nfor int i in [1:2] {\nh q[0];\n", false },
        /* mid-operand: parse_num sees the end first, as a syntax error */
        { HDR "qubit[1] q;\nh q[", false },
    };
    TEST_SECTION("read error on the input: SIM_ERR_STREAM, not a truncated circuit");
    for (size_t i = 0; i < sizeof(CASES_R) / sizeof(CASES_R[0]); i++) {
        flaky_t m = { CASES_R[i].text, strlen(CASES_R[i].text), 0, 0, 0 };
        FILE *f = fopencookie(&m, "r", (cookie_io_functions_t){ .read = broken_read, .seek = flaky_seek });
        qBDD circ;
        sim_info_t info;
        sim_status_t got = run(f, CASES_R[i].symbolic, &circ, &info);
        fclose(f);
        char what[512];
        snprintf(what, sizeof(what), "case %zu: status %d, error \"%s\"", i, (int)got, info.error);
        TEST_ASSERT_MSG(got == SIM_ERR_STREAM, what);
        TEST_ASSERT_MSG(strstr(info.error, "read error") != NULL, what);
        TEST_ASSERT_MSG(qBDD_isFalse(circ), what);
        free_sim_info(&info);
    }
}
#endif

/* The caller's handle need not be initialised: on every status other than
 * SIM_OK, *circ holds no circuit (sim.h), including the paths that return
 * before any circuit exists. */
static void test_output_handle_reset(void)
{
    static const char *TEXTS[] = {
        "",                                  /* SIM_NO_CIRCUIT */
        HDR,                                 /* SIM_NO_CIRCUIT */
        HDR "h q[0];\n",                     /* error before the declaration */
        HDR "qubit[2] q;\nfoo q[0];\n",      /* error after it */
    };
    TEST_SECTION("output handle: no circuit on every non-SIM_OK status");
    for (size_t i = 0; i < sizeof(TEXTS) / sizeof(TEXTS[0]); i++) {
        FILE *f = qasm_stream(TEXTS[i]);
        sim_flags_t flags = { .opt_symb = false, .opt_info = false };
        sim_info_t info;
        init_sim_info(&info);
        qBDD circ;
        memset(&circ, 0x5a, sizeof(circ));   /* what an uninitialised variable may hold */
        sim_status_t got = sim_file(f, &circ, &flags, &info);
        fclose(f);
        char what[256];
        snprintf(what, sizeof(what), "text %zu: status %d", i, (int)got);
        TEST_ASSERT_MSG(got != SIM_OK, what);
        TEST_ASSERT_MSG(qBDD_isFalse(circ), what);
        free_sim_info(&info);
    }
}

/* Loops rewind the stream, which a pipe cannot do. That is an error of its
 * own, distinct from a malformed circuit. */
static void test_unseekable_stream(void)
{
    TEST_SECTION("loop on an unseekable stream: SIM_ERR_STREAM");
    int fds[2];
    if (pipe(fds) != 0) {
        perror("pipe");
        exit(2);
    }
    const char *text = HDR "qubit[2] q;\nfor int i in [1:2] {\nh q[0];\n}\n";
    /* Fits in the pipe buffer, so the write cannot block. */
    if (write(fds[1], text, strlen(text)) != (ssize_t)strlen(text)) {
        perror("write");
        exit(2);
    }
    close(fds[1]);
    FILE *f = fdopen(fds[0], "r");
    qBDD circ;
    sim_info_t info;
    sim_status_t got = run(f, false, &circ, &info);
    fclose(f);
    TEST_ASSERT_MSG(got == SIM_ERR_STREAM, info.error);
    TEST_ASSERT(strstr(info.error, "cannot be simulated from stdin") != NULL);
    TEST_ASSERT(info.line == 4); /* counted while reading, so a pipe has lines too */
    TEST_ASSERT(qBDD_isFalse(circ));
    free_sim_info(&info);
}

/* After all of the above, in the same package, valid circuits still simulate
 * correctly - classic and symbolic, loops included. */
static void test_valid_after_errors(void)
{
    static const char *QASM =
        HDR "qubit[3] q;\nh q[0];\n"
            "for int i in [1:5] {\nx q[1];\ncx q[1], q[2];\n}\n"
            "for int j in [1:2] {\nh q[0];\n}\n";
    /* x on q[1] five times leaves it at 1, and so is cx onto q[2] (odd
     * count). Two h on q[0] undo each other, after the first one: q[0] is in
     * (|0> + |1>)/sqrt(2). */
    for (int symbolic = 0; symbolic <= 1; symbolic++) {
        TEST_SECTION(symbolic ? "valid circuit after the errors: symbolic"
                              : "valid circuit after the errors: classic");
        FILE *f = qasm_stream(QASM);
        qBDD circ;
        sim_info_t info;
        sim_status_t got = run(f, symbolic, &circ, &info);
        fclose(f);
        TEST_ASSERT_MSG(got == SIM_OK, info.error);
        TEST_ASSERT(info.error[0] == '\0');
        TEST_ASSERT(info.n_qubits == 3);
        TEST_ASSERT(info.n_loops == 2);
        if (got == SIM_OK) {
            TEST_ASSERT_NEAR(PROB_TO_D(qBDD_total_prob(circ, 3)), 1.0, 1e-6);
            TEST_ASSERT_NEAR(basis_prob(circ, "011"), 0.5, 1e-6);
            TEST_ASSERT_NEAR(basis_prob(circ, "111"), 0.5, 1e-6);
            TEST_ASSERT_NEAR(basis_prob(circ, "000"), 0.0, 1e-6);
            deleteCircuit(&circ);
        }
        free_sim_info(&info);
    }
}

int main(void)
{
    printf("MEDUSA sim_file error tests\n");
    initPackage(0, 0, 0);
    test_silence_gbc();
    init_symb_backend();

    test_error_cases();
    test_unseekable_stream();
    test_error_lines();
    test_loop_counts();
    test_loop_count_limits();
    test_null_arguments();
    test_gate_operands();
    test_valid_edges();
    test_command_lookup();
#ifdef __GLIBC__
    test_failing_seeks();
    test_read_error();
#endif
    test_output_handle_reset();
    test_valid_after_errors();

    freePackage();
    return test_report("test_sim_errors");
}
