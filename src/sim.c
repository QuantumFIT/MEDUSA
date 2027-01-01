#include <ctype.h>  // For isspace(), isdigit()
#include <string.h>
#include <math.h>
#include <errno.h>
#include <stdarg.h>
#include "sim.h"
#include "gates.h"
#include "gates_symb.h"
#include "mtbdd_symb_val.h"
#include "symb_utils.h"
#include "qparam.h"
#include "htab.h"
#include "error.h"
#include "interface.h"
#include <assert.h>
#include "norm_track.h"
#include "medusa_debug.h"

/// Max. supported length of the string with classical bit register identifier (includes '\0')
#define BIT_REG_ID_MAX_LEN (30+1)
/// Max. supported length of the string with the qasm command (set to identifier length because of OpenQASM 3 measurement syntax)
#define CMD_MAX_LEN BIT_REG_ID_MAX_LEN
/// Max. number of characters in a parsed number
#define NUM_MAX_LEN 25
/// Constant for no other possible end character for 'parse_num()'
#define NO_ALT_END -2
/// Eps for checking if probability is > 0 & < 1
#define EPSILON 0.001
/// Size increment for time arrays resize in sim_info
#define TIMES_RESIZE_COEF 10
/// Whether the leaf type of this build has rx, ry and rz by an arbitrary angle
/// (the exact algebraic leaves do not). A constant, not an #if around the
/// code that uses it, so that every build compiles the same parser.
#if defined(LEAF_BACKEND_GMP)
#define LEAF_HAS_ROTATIONS false
#else
#define LEAF_HAS_ROTATIONS true
#endif

void init_sim_info(sim_info_t *i)
{
    i->n_qubits = 0;
    i->is_measure = false;
    i->qubit_of_bit = NULL;
    i->n_loops = 0;
    i->t_len = 0;
    i->t_el_loop = NULL;
    i->t_el_eval = NULL;
    i->status = SIM_OK;
    i->error[0] = '\0';
    i->line = 0;
}

void free_sim_info(sim_info_t *i)
{
    free(i->qubit_of_bit);
    i->qubit_of_bit = NULL;
    free(i->t_el_loop);
    i->t_el_loop = NULL;
    free(i->t_el_eval);
    i->t_el_eval = NULL;
    i->t_len = 0;
    i->n_loops = 0;
}

/**
 * Resizes both the arrays used for time tracking to the new size (or allocates memory if empty)
 */
static void sim_info_times_addsize(sim_info_t *i, int inc)
{
    size_t size;
    if (i->t_len == 0) {
        size = (size_t)inc;
        i->t_el_loop = my_malloc(sizeof(double) * size);
        i->t_el_eval = my_malloc(sizeof(double) * size);
    }
    else {
        size = i->t_len + (size_t)inc;
        i->t_el_loop = my_realloc(i->t_el_loop, sizeof(double) * size);
        i->t_el_eval = my_realloc(i->t_el_eval, sizeof(double) * size);
    }
    i->t_len = size;
}

/**
 * Records why the simulation failed and returns false, so that a parse helper
 * can report an error with `return sim_error(...)`.
 *
 * Called once per run: every error stops the parse.
 */
__attribute__((format(printf, 3, 4)))
static bool sim_error(sim_info_t *info, sim_status_t status, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    /* fmt is always a string literal at the call site, and the format
     * attribute above has the compiler check it against the arguments. */
    vsnprintf(info->error, sizeof(info->error), fmt, args); // Flawfinder: ignore
    va_end(args);
    info->status = status;
    return false;
}

/**
 * Reads the next character of the circuit, keeping info->line up to date.
 *
 * Every read in the parser goes through here, so that an error can say on
 * which line of the input it was found. Counting as we read (rather than
 * seeking back and counting afterwards) also works on stdin.
 */
static int next_char(FILE *in, sim_info_t *info)
{
    int c = fgetc(in);
    if (c == '\n') {
        info->line++;
    }
    return c;
}

/**
 * Function for number parsing from the input file (reads the number from the input until the end character is encountered)
 * Checks for two possible end characters. If only one character should be checked agains, set alt_end to NO_ALT_END.
 */
static bool parse_num(FILE *in, char end, char alt_end, sim_info_t *info, long long *out)
{
    int c = next_char(in, info);
    char num[NUM_MAX_LEN] = {0};
    size_t len = 0; // characters in num; num[len] is always its terminating '\0'

    // Skip leading whitespace
    while (isspace(c)) {
        c = next_char(in, info);
    }

    // Load number to string
    while ( c != end && c != alt_end) {
        if (c == EOF) {
            return sim_error(info, SIM_ERR_SYNTAX, "Invalid format - reached an unexpected end of file when converting a number.");
        }
        else if (!isdigit(c) && c != '-') {
            // Check if isn't just trailing whitespace
            while (isspace(c)) {
                c = next_char(in, info);
            }
            if (c == end || c == alt_end) {
                break;
            }
            else {
                return sim_error(info, SIM_ERR_SYNTAX, "Invalid format - not a valid number (a non-digit character '%c' encountered while parsing a number).", c);
            }
        }
        else if (len + 1 < NUM_MAX_LEN) {
            /* Append the character itself. (Passing &c, an int, as a
             * one-character string took the int's first byte - the character
             * only on a little-endian machine.) */
            num[len++] = (char)c;
            num[len] = '\0';
        }
        else {
            return sim_error(info, SIM_ERR_SYNTAX, "Invalid format - not a valid number (too many digits).");
        }
        c = next_char(in, info);
    }

    // Convert to integer value
    char *ptr;
    errno = 0;
    *out = strtoll(num, &ptr, 10);
    if (num == ptr || errno != 0) {
        return sim_error(info, SIM_ERR_SYNTAX, "Invalid format - not a valid number.");
    }
    return true;
}

/**
 * Parse an OpenQASM-style angle expression (inner text of rx(...)/ry(...)/rz(...)).
 * Grammar (left-associative * and / only):
 *   expr := term (('*'|'/') term)*
 *   term := ['+'|'-'] (number | "pi")
 * Rejects leftovers after a successful parse (aside from whitespace).
 */
static bool parse_qasm_angle(const char *inner, double *out)
{
    const char *p = inner;
    double value;

    while (isspace((unsigned char)*p))
        p++;

    /* ---- first term ---- */
    {
        int sign = 1;
        double term;
        while (*p == '+' || *p == '-') {
            if (*p == '-')
                sign = -sign;
            p++;
            while (isspace((unsigned char)*p))
                p++;
        }
        if (strncasecmp(p, "pi", 2) == 0 &&
            !isalnum((unsigned char)p[2]) && p[2] != '_') {
            term = M_PI;
            p += 2;
        } else {
            char *end = NULL;
            errno = 0;
            term = strtod(p, &end);
            if (end == p || errno != 0)
                return false;
            p = end;
        }
        value = sign * term;
    }

    while (isspace((unsigned char)*p))
        p++;

    /* ---- (*|/) term)* ---- */
    while (*p == '*' || *p == '/') {
        char op = *p++;
        int sign = 1;
        double term;

        while (isspace((unsigned char)*p))
            p++;
        while (*p == '+' || *p == '-') {
            if (*p == '-')
                sign = -sign;
            p++;
            while (isspace((unsigned char)*p))
                p++;
        }
        if (strncasecmp(p, "pi", 2) == 0 &&
            !isalnum((unsigned char)p[2]) && p[2] != '_') {
            term = M_PI;
            p += 2;
        } else {
            char *end = NULL;
            errno = 0;
            term = strtod(p, &end);
            if (end == p || errno != 0)
                return false;
            p = end;
        }
        term *= sign;
        if (op == '*')
            value *= term;
        else {
            if (term == 0.0)
                return false;
            value /= term;
        }
        while (isspace((unsigned char)*p))
            p++;
    }

    if (*p != '\0')
        return false;
    *out = value;
    return true;
}

/**
 * Extract "..." from "rx(...)" / "ry(...)" / "rz(...)" into angle.
 */
static bool parse_rotation_cmd_angle(const char *cmd, double *angle)
{
    const char *open = strchr(cmd, '(');
    const char *close = strrchr(cmd, ')');
    char buf[CMD_MAX_LEN];
    size_t n;

    if (!open || !close || close <= open + 1)
        return false;
    n = (size_t)(close - open - 1);
    if (n >= sizeof(buf))
        return false;
    memcpy(buf, open + 1, n);
    buf[n] = '\0';
    return parse_qasm_angle(buf, angle);
}

/// skip_one_line_comments: there was a comment and it has been skipped
#define COMMENT_SKIPPED 1
/// skip_one_line_comments: there is no comment here
#define COMMENT_NONE 0
/// skip_one_line_comments: the input ended inside the comment
#define COMMENT_EOF (-1)
/// skip_one_line_comments: a '/' that does not start a comment (the error is in info)
#define COMMENT_INVALID (-2)

/**
 * Skips a one line comment (checks if the given char doesn't mark a start of a comment)
 * 
 * @return One of the COMMENT_* values above
 */
static int skip_one_line_comments(int c, FILE *in, sim_info_t *info)
{
    if (c == '/') {
        if ((c = next_char(in, info)) == '/') {
            while ((c = next_char(in, info)) != '\n') {
                if (c == EOF) {
                    return COMMENT_EOF;
                }
            }
            return COMMENT_SKIPPED;
        }
        else {
            sim_error(info, SIM_ERR_SYNTAX, "Invalid command, expected a one-line comment.");
            return COMMENT_INVALID;
        }
    }
    return COMMENT_NONE;
}

/// skip_blank: a '/' that does not start a comment (the error is in info)
#define CHAR_INVALID (-3)

/**
 * Skips whitespace and one-line comments, starting with the character c that
 * was just read: what may stand between any two parts of a statement.
 *
 * @return The first character after them, EOF, or CHAR_INVALID
 */
static int skip_blank(int c, FILE *in, sim_info_t *info)
{
    for (;;) {
        if (isspace(c)) {
            c = next_char(in, info);
            continue;
        }
        if (c != '/') {
            return c;
        }
        int comment = skip_one_line_comments(c, in, info);
        if (comment == COMMENT_EOF) {
            return EOF;
        }
        if (comment == COMMENT_INVALID) {
            return CHAR_INVALID;
        }
        c = next_char(in, info);
    }
}

/// Size of the buffer for char_repr
#define CHAR_REPR_LEN 8

/**
 * A character as an error message shows it: itself, or an escape if it is
 * not printable (a newline, say), since an error message is one line.
 */
static const char* char_repr(int c, char buf[CHAR_REPR_LEN])
{
    if (c == '\n') {
        return "\\n";
    }
    if (c == '\t') {
        return "\\t";
    }
    if (c == '\r') {
        return "\\r";
    }
    if (isprint(c)) {
        snprintf(buf, CHAR_REPR_LEN, "%c", c);
    }
    else {
        snprintf(buf, CHAR_REPR_LEN, "\\x%02X", (unsigned)c & 0xFFu);
    }
    return buf;
}

/**
 * Reads the start of an indexed name up to and including its '[': the name
 * (letters, digits and '_') and the '[', each after any whitespace and comments. The name may be
 * missing: it was read as the command (c[0] = measure ...), or the size
 * stands before it (qubit[2] q).
 *
 * Nothing else may stand there. Skipping to the next '[', whatever came
 * before it, took `cx q[0]` followed by `x q[1];` for `cx q[0], q[1];` (#100).
 */
static bool open_index(FILE *in, sim_info_t *info)
{
    /* An error names the line where the index was expected, not the line of
     * what was found instead. */
    const size_t line = info->line;
    int c = skip_blank(next_char(in, info), in, info);
    while (isalnum(c) || c == '_') {
        c = next_char(in, info);
    }
    c = skip_blank(c, in, info);
    if (c == '[') {
        return true;
    }
    if (c == CHAR_INVALID) {
        return false;
    }
    if (c == EOF) {
        return sim_error(info, SIM_ERR_SYNTAX, "Invalid format - reached an unexpected end of file (expected a qubit index).");
    }
    char repr[CHAR_REPR_LEN];
    info->line = line;
    return sim_error(info, SIM_ERR_SYNTAX, "Invalid format - expected an index in '[' and ']', found '%s'.", char_repr(c, repr));
}

/**
 * Reads the given characters (after any whitespace and comments): what has to stand
 * between two operands, as the ',' of a gate or the '->' of a measurement.
 */
static bool expect_token(FILE *in, sim_info_t *info, const char *token)
{
    const size_t line = info->line;
    int c = skip_blank(next_char(in, info), in, info);
    if (c == CHAR_INVALID) {
        return false;
    }
    for (const char *t = token; *t != '\0'; t++) {
        if (c == EOF) {
            return sim_error(info, SIM_ERR_SYNTAX, "Invalid format - reached an unexpected end of file (expected '%s').", token);
        }
        if (c != *t) {
            char repr[CHAR_REPR_LEN];
            info->line = line;
            return sim_error(info, SIM_ERR_SYNTAX, "Invalid format - expected '%s', found '%s'.", token, char_repr(c, repr));
        }
        if (t[1] != '\0') {
            c = next_char(in, info);
        }
    }
    return true;
}

/** 
 * Function for getting the next qubit index for the command on the given line.
 */
static bool get_q_num(FILE *in, sim_info_t *info, uint32_t *out)
{
    long long n;

    if (!open_index(in, info)) {
        return false;
    }

    if (!parse_num(in, ']', NO_ALT_END, info, &n)) {
        return false;
    }
    if (n > UINT32_MAX || n < 0) {
        return sim_error(info, SIM_ERR_SYNTAX, "Invalid format - not a valid qubit identifier.");
    }

    *out = (uint32_t)n;
    return true;
}

/**
 * Qubit index for a gate operand, checked against the declared register.
 *
 * get_q_num alone only rejects indices that do not fit in a uint32_t, which
 * says nothing about whether the qubit exists. An index past the end of the
 * register used to be applied at a BDD variable level that was never
 * allocated: the walk in prob_sum_recurse and the dot output both read off
 * the end of a heap block, res.dot still looked well-formed, and the exit
 * status was 0. See issue #13.
 *
 * Declaration sites (creg/bit, qreg/qubit) read a register *size* rather than
 * an index and so keep calling get_q_num directly.
 */
static bool get_q_idx(FILE *in, sim_info_t *info, uint32_t *out)
{
    uint32_t q;
    if (!get_q_num(in, info, &q)) {
        return false;
    }

    /* No "register not declared yet" check here: every command that reads a
     * qubit index has needs_init set in its table entry, and cmd_run reports
     * "Circuit not initialized" for those. A guard here would be unreachable. */
    if (q >= (uint32_t)info->n_qubits) {
        return sim_error(info, SIM_ERR_SYNTAX,
                         "Invalid format - qubit index q[%u] is outside the declared "
                         "register of %d qubit(s).", q, info->n_qubits);
    }

    *out = q;
    return true;
}

/**
 * Classical bit index for a measurement target, checked against the declared
 * bit register. Separate from get_q_idx so the diagnostic names the right
 * register: the two are required to be the same size, but a user who wrote
 * c[9] should not be told about qubits.
 */
static bool get_c_idx(FILE *in, sim_info_t *info, int n_bits, uint32_t *out)
{
    uint32_t c;
    if (!get_q_num(in, info, &c)) {
        return false;
    }

    /* Likewise no "bit register missing" check: the measure branch rejects a
     * NULL qubit_of_bit before it reads either operand. */
    if (c >= (uint32_t)n_bits) {
        return sim_error(info, SIM_ERR_SYNTAX,
                         "Invalid format - bit index c[%u] is outside the declared "
                         "register of %d bit(s).", c, n_bits);
    }

    *out = c;
    return true;
}

sim_loop_count_t sim_loop_count(long long start, long long step, long long end, uint64_t *iters)
{
    /* OpenQASM 3 ranges include both ends: [start:step:end] runs start,
     * start + step, ... while the value has not passed end. That is
     * (end - start) / step + 1 iterations when step points from start towards
     * end (or start == end), and none otherwise - an empty range, not an
     * error. The loop variable itself is not used by the body.
     *
     * end - start is checked for overflow. From there diff and step have the
     * same sign (or diff is 0), so diff / step is the non-negative count minus
     * one - except that LLONG_MIN / -1 overflows, so a step of -1 counts
     * |diff| + 1 directly. Either way the count is at most 2^63 + 1. */
    long long diff;
    if (step == 0) {
        return SIM_LOOP_STEP_ZERO;
    }
    if (__builtin_sub_overflow(end, start, &diff)) {
        return SIM_LOOP_OVERFLOW;
    }
    if ((diff > 0 && step < 0) || (diff < 0 && step > 0)) {
        *iters = 0;
    }
    else if (step == -1) {
        *iters = (uint64_t)(-(diff + 1)) + 2; /* |diff| + 1, diff <= 0 */
    }
    else {
        *iters = (uint64_t)(diff / step) + 1;
    }
    return SIM_LOOP_OK;
}

/**
 * Reads the number of iterations into *iters, should be called when a for loop is encountered
 */
static bool get_iters(FILE *in, sim_info_t *info, uint64_t *iters)
{
    int c;
    long long start, end;
    long long step = 1;

    while ((c = next_char(in, info)) != '[') {
        if (c == EOF) {
            return sim_error(info, SIM_ERR_SYNTAX, "Invalid format - reached an unexpected end of file (expected a number of loop iterations).");
        }
    }

    if (!parse_num(in, ':', NO_ALT_END, info, &start) ||
        !parse_num(in, ']', ':', info, &end)) {
        return false;
    }
    if (fseek(in, -1, SEEK_CUR) != 0) {
        return sim_error(info, SIM_ERR_STREAM, "Error has occured when parsing loop parameters (fseek error). Circuits with loops cannot be simulated from stdin.");
    }
    if ((c = next_char(in, info)) == ':') {
        step = end;
        if (!parse_num(in, ']', NO_ALT_END, info, &end)) {
            return false;
        }
    }
    
    switch (sim_loop_count(start, step, end, iters)) {
    case SIM_LOOP_STEP_ZERO:
        return sim_error(info, SIM_ERR_SYNTAX, "Invalid number of loop iterations - step must be non-zero.");
    case SIM_LOOP_OVERFLOW:
        return sim_error(info, SIM_ERR_SYNTAX, "Invalid number of loop iterations - overflow detected.");
    default:
        return true;
    }
}

/* ===================== the parser: one handler per command =================
 *
 * sim_file reads the circuit command by command. Each command is looked up
 * in a table (statements, then gates, below) and run by its handler; the
 * handler reads the command's arguments and says how the statement ended.
 * Whatever a run sets up is released in one place, at the end of sim_file.
 */

/// State of one sim_file run, shared by the command handlers
typedef struct sim_parser {
    FILE *in;
    qBDD *circ;
    const sim_flags_t *flags;
    sim_info_t *info;

    /// the command being run
    char cmd[CMD_MAX_LEN];
    /// the line the command starts on
    size_t stmt_line;
    /// name of the classical bit register (to detect OpenQASM 3 measurements)
    char bit_reg[BIT_REG_ID_MAX_LEN];
    /// the qubit register was declared and *circ built
    bool init;
    /// size of the bit register (0 = not declared yet)
    int n_bits;

    /// inside the body of a loop
    bool is_loop;
    /// where the loop's body starts, to run it again
    fpos_t loop_start;
    /// info->line at loop_start, restored on each rewind
    size_t loop_start_line;
    /// the loop's symbolic state (valid in a symbolic loop only)
    mtbdd_symb_t symbc;
    /// iterations left (the total number of iterations in a symbolic loop)
    uint64_t iters;
    struct timespec t_loop_start;
    /// symexp_htab_init has run and needs the clean-up
    bool symexp_live;
} sim_parser_t;

/// How a command handler left the statement
typedef enum {
    /// an error was recorded in info
    CMD_FAIL,
    /// done, the statement's end was read (or it has none, as a loop's braces)
    CMD_DONE,
    /// done, the rest of the statement up to its ';' is still to be skipped
    /// (a declaration: what follows is the register's name)
    CMD_REST,
    /// done, the statement's ';' is still to be read, and only whitespace and
    /// comments may stand before it (a gate or a measurement, after its operands)
    CMD_END,
} cmd_result_t;

struct cmd_entry;
typedef cmd_result_t (*cmd_handler_t)(sim_parser_t *p, const struct cmd_entry *e);

/// How a command is compared with a table entry's name
typedef enum {
    /// the same string
    MATCH_EXACT,
    /// the same string, ignoring case
    MATCH_NOCASE,
    /// starts with the name, ignoring case
    MATCH_PREFIX_NOCASE,
} cmd_match_t;

/// One command of the input language
typedef struct cmd_entry {
    const char *name;
    cmd_match_t match;
    /// may only come after the qubit register declaration
    bool needs_init;
    cmd_handler_t handler;
    /// single-qubit gates: the gate and its symbolic form
    void (*gate)(qBDD *p_t, uint32_t xt);
    void (*gate_symb)(qBDD *p_t, uint32_t xt);
    /// rotations by an arbitrary angle: the gate, and a note for the error
    /// about the missing symbolic form (what there is instead)
    void (*gate_rot)(qBDD *p_t, uint32_t xt, double theta);
    const char *rot_note;
} cmd_entry_t;

/// In a command handler: record the error and leave
#define FAIL(status, ...) do { sim_error(p->info, (status), __VA_ARGS__); return CMD_FAIL; } while (0)
/// In a command handler: leave if a parse helper reported an error
#define TRY(call) do { if (!(call)) return CMD_FAIL; } while (0)

/// True if gates are to be applied symbolically (inside a loop, with --symbolic)
static inline bool in_symb_loop(const sim_parser_t *p)
{
    return p->flags->opt_symb && p->is_loop;
}

/// OPENQASM, include: nothing to do
static cmd_result_t cmd_ignored(sim_parser_t *p, const cmd_entry_t *e)
{
    (void)p;
    (void)e;
    return CMD_REST;
}

/// creg, bit: the classical bit register
static cmd_result_t cmd_bit_register(sim_parser_t *p, const cmd_entry_t *e)
{
    (void)e;
    FILE *in = p->in;
    sim_info_t *info = p->info;
    if (p->n_bits != 0) {
        FAIL(SIM_ERR_UNSUPPORTED, "Multiple bit register definitions encountered - currently not supported.");
    }

    uint32_t n;
    TRY(get_q_num(in, info, &n));
    p->n_bits = (int)n;
    if (info->n_qubits != 0 && n != (uint32_t)info->n_qubits) { // != 0 check because maybe it's not initialized yet
        FAIL(SIM_ERR_UNSUPPORTED, "Bit register size is different than the size of the qubit register - currently not supported.");
    }

    info->qubit_of_bit = my_malloc(n * sizeof(int));
    for (uint32_t i=0; i < n; i++) {
        (info->qubit_of_bit)[i] =  Q_NOT_MEASURED;
    }

    int c;
    while (isspace(c = next_char(in, info))) { }
    // Save the register name to detect measurements
    do {
        if (c == ';') {
            return CMD_DONE; // end of command
        }
        else if (c == EOF) {
            FAIL(SIM_ERR_SYNTAX, "Invalid format - reached an unexpected end of file (bit register name expected).");
        }
        int len = strlen(p->bit_reg);  // Flawfinder: ignore (zero-initialized, filled below up to its size - 1)
        if (len + 1 < BIT_REG_ID_MAX_LEN) {
            p->bit_reg[len] = (char) c;
        }
        else {
            FAIL(SIM_ERR_UNSUPPORTED, "Invalid bit register identifier (identifier is too long, max supported length is %d).", BIT_REG_ID_MAX_LEN-1);
        }
    } while (!isspace(c = next_char(in, info)));
    return CMD_REST;
}

/// qreg, qubit: the qubit register; builds the circuit
static cmd_result_t cmd_qubit_register(sim_parser_t *p, const cmd_entry_t *e)
{
    (void)e;
    sim_info_t *info = p->info;
    if (p->init) {
        FAIL(SIM_ERR_UNSUPPORTED, "Multiple qubit register definitions encountered - currently not supported.");
    }

    uint32_t n;
    TRY(get_q_num(p->in, info, &n));
    info->n_qubits = (int)n;
    g_num_qubits = (int)n; // for norm tracking
    if (p->n_bits != 0 && n != (uint32_t)p->n_bits) { // != 0 check because maybe it's not initialized yet
        FAIL(SIM_ERR_UNSUPPORTED, "Bit register size is different than the size of the qubit register - currently not supported.");
    }

    circuit_init_interface(p->circ, n); /* returns already protected root */
    p->init = true;
    return CMD_REST;
}

/**
 * Reads up to the '{' that opens a loop's body. Only whitespace and comments
 * may stand between the range and the '{'. Anything else used to be skipped
 * without a word - a gate there silently lost, or an empty loop's body taken
 * as running to the next '}' with no '{' at all.
 */
static cmd_result_t loop_open_brace(sim_parser_t *p)
{
    int c;
    while ((c = next_char(p->in, p->info)) != '{') {
        if (c == EOF) {
            FAIL(SIM_ERR_SYNTAX, "Invalid format - reached an unexpected end of file at the start of a loop.");
        }
        if (isspace(c)) {
            continue;
        }
        int comment = skip_one_line_comments(c, p->in, p->info);
        if (comment == COMMENT_INVALID) {
            return CMD_FAIL;
        }
        if (comment == COMMENT_EOF) {
            FAIL(SIM_ERR_SYNTAX, "Invalid format - reached an unexpected end of file at the start of a loop.");
        }
        if (comment == COMMENT_NONE) {
            FAIL(SIM_ERR_SYNTAX, "Invalid loop syntax - expected '{' after the loop range, found '%c'.", c);
        }
    }
    return CMD_DONE;
}

/**
 * Skips the body of a loop with no iterations, unread, up to its '}'.
 * Comments are skipped whole, so a '}' in one does not end it; any other '/'
 * is a division, as in rx(pi/2), not a broken comment; a '{' is a nested
 * loop, refused as everywhere else.
 */
static cmd_result_t loop_skip_body(sim_parser_t *p)
{
    FILE *in = p->in;
    sim_info_t *info = p->info;
    int c;
    while ((c = next_char(in, info)) != '}') {
        if (c == '/' && (c = next_char(in, info)) == '/') {
            while ((c = next_char(in, info)) != '\n' && c != EOF) {}
        }
        if (c == EOF) {
            FAIL(SIM_ERR_SYNTAX, "Invalid format - reached an unexpected end of file (there is an unfinished loop).");
        }
        if (c == '}') {
            break;          /* a '/' right before the '}' */
        }
        if (c == '{') {
            /* As in a loop that runs: the inner '}' would end
             * the skip, and the rest of the outer body run. */
            FAIL(SIM_ERR_UNSUPPORTED, "Nested loops are not allowed, aborting.");
        }
    }
    return CMD_DONE;
}

/// for: the start of a loop
static cmd_result_t cmd_for(sim_parser_t *p, const cmd_entry_t *e)
{
    (void)e;
    sim_info_t *info = p->info;
    if (p->is_loop) { // currently doesn't allow nested loops
        FAIL(SIM_ERR_UNSUPPORTED, "Nested loops are not allowed, aborting.");
    }
    TRY(get_iters(p->in, info, &p->iters));
    if (loop_open_brace(p) == CMD_FAIL) {
        return CMD_FAIL;
    }
    if (p->iters == 0) {
        return loop_skip_body(p);
    }
    p->is_loop = true;
    if (p->flags->opt_symb) {
        if (!p->symexp_live) {
            symexp_htab_init(1LL<<17);
            p->symexp_live = true;
        }
        symb_init(p->circ, &p->symbc);
        MEDUSA_DBG(.cat = MEDUSA_DBG_SYMB, .evt = "loop_start", .where = "sim_file",
                   .use_bdd = 1, .bdd = (int)*p->circ, .ref = medusa_dbg_bdd_ref((int)*p->circ),
                   .is_false = qBDD_isFalse(*p->circ), .leaves = qBDD_leafcount(*p->circ),
                   .use_n = 1, .n_qubits = info->n_qubits,
                   .use_iters = 1, .iters = p->iters,
                   .use_loop = 1, .loop_idx = (int)info->n_loops);
    }
    p->loop_start_line = info->line;
    if (fgetpos(p->in, &p->loop_start) != 0) {
        FAIL(SIM_ERR_STREAM, "Could not get the current position of the stream to mark the start of a loop.");
    }
    if (info->n_loops == info->t_len) {
        sim_info_times_addsize(info, TIMES_RESIZE_COEF);
    }
    clock_gettime(CLOCK_MONOTONIC, &p->t_loop_start);
    return CMD_DONE; // ';' not expected
}

/// The end of a loop's body when the loop is run iteration by iteration
static cmd_result_t loop_end_iterated(sim_parser_t *p)
{
    sim_info_t *info = p->info;
    p->iters--;
    if (!p->iters) {
        struct timespec t_loop_finish;
        p->is_loop = false;
        clock_gettime(CLOCK_MONOTONIC, &t_loop_finish);
        info->t_el_loop[info->n_loops] = get_time_el(p->t_loop_start, t_loop_finish);
        info->n_loops++;
    }
    else { // next iteration
        if (fsetpos(p->in, &p->loop_start) != 0) {
            FAIL(SIM_ERR_STREAM, "Could not set a new position of the stream to start the next iteration.");
        }
        info->line = p->loop_start_line;
    }
    return CMD_DONE;
}

/// A symbolic loop whose last pass over the body gave the final update:
/// evaluates it for all the iterations
static void loop_symb_finish(sim_parser_t *p, rdata_t *rdata)
{
    sim_info_t *info = p->info;
    qBDD *circ = p->circ;
    struct timespec t_eval_start, t_loop_finish;

    p->is_loop = false;
    clock_gettime(CLOCK_MONOTONIC, &t_eval_start);
    symb_eval(circ, &p->symbc, p->iters, rdata);
    clock_gettime(CLOCK_MONOTONIC, &t_loop_finish);
    info->t_el_loop[info->n_loops] = get_time_el(p->t_loop_start, t_loop_finish);
    info->t_el_eval[info->n_loops] = get_time_el(t_eval_start, t_loop_finish);

#ifdef MEDUSA_DEBUG
    /* A full walk over the diagram, for the log only. */
    {
        double tp = PROB_TO_D(qBDD_total_prob(*circ, info->n_qubits));
        MEDUSA_DBG(.cat = MEDUSA_DBG_NORM, .evt = "loop_done", .where = "sim_file",
                   .use_bdd = 1, .bdd = (int)*circ,
                   .ref = medusa_dbg_bdd_ref((int)*circ),
                   .is_false = qBDD_isFalse(*circ),
                   .leaves = qBDD_leafcount(*circ),
                   .use_total = 1, .total = tp,
                   .use_n = 1, .n_qubits = info->n_qubits,
                   .use_iters = 1, .iters = p->iters,
                   .use_loop = 1, .loop_idx = (int)info->n_loops);
    }
#endif

    info->n_loops++;

    if (g_norm_track_enabled) {
        char label[32];
        snprintf(label, sizeof(label), "LOOP (%lu iters)", (unsigned long)p->iters);
        norm_track_record(label, *circ, g_num_qubits);
    }
}

/// The end of a loop's body in a symbolic loop: refines the update, and
/// either runs the body once more or evaluates the final update
static cmd_result_t loop_end_symbolic(sim_parser_t *p)
{
    rdata_t *rdata = rdata_create(p->symbc.vm); // vm will be directly updated during refine
    if (symb_refine(&p->symbc, rdata)) {
        // is final result
        loop_symb_finish(p, rdata);
    }
    else {
        if (fsetpos(p->in, &p->loop_start) != 0) {
            rdata_delete(rdata);
            FAIL(SIM_ERR_STREAM, "Could not set a new position of the stream during symbolic simulation.");
        }
        p->info->line = p->loop_start_line;
    }
    rdata_delete(rdata);
    return CMD_DONE;
}

/// }: the end of a loop's body
static cmd_result_t cmd_loop_end(sim_parser_t *p, const cmd_entry_t *e)
{
    (void)e;
    if (!p->is_loop) {
        FAIL(SIM_ERR_SYNTAX, "Invalid loop syntax - reached an unexpected end of a loop.");
    }
    // ';' not expected after either
    return p->flags->opt_symb ? loop_end_symbolic(p) : loop_end_iterated(p);
}

/// measure q[i] -> c[j] (OpenQASM 2) or c[j] = measure q[i] (OpenQASM 3,
/// where the command read is the bit register's name)
static cmd_result_t cmd_measure(sim_parser_t *p, const cmd_entry_t *e)
{
    (void)e;
    FILE *in = p->in;
    sim_info_t *info = p->info;
    if (info->qubit_of_bit == NULL) {
        FAIL(SIM_ERR_SYNTAX, "Measuring into an uninitialized bit register.");
    }
    /* qt is a qubit index and gets the qubit bound; ct is a
     * *classical bit* index and gets the bit-register bound - the
     * two registers are required to be the same size, so today these
     * coincide, but checking ct against n_qubits
     * would report "qubit index" for what the user wrote as a bit
     * index. Indexed by bit, so a later measurement into the same
     * bit replaces an earlier one, and a qubit can fill several
     * bits. */
    uint32_t qt, ct;
    if ((strcmp(p->cmd, "measure") == 0)) {
        TRY(get_q_idx(in, info, &qt));
        TRY(expect_token(in, info, "->"));
        TRY(get_c_idx(in, info, p->n_bits, &ct));
    }
    else {
        TRY(get_c_idx(in, info, p->n_bits, &ct));
        TRY(expect_token(in, info, "="));
        TRY(expect_token(in, info, "measure"));
        TRY(get_q_idx(in, info, &qt));
    }

    info->is_measure = true;
    (info->qubit_of_bit)[ct] = (int)qt;
    return CMD_END;
}

/// A gate on one qubit that has a symbolic form: the entry says which
static cmd_result_t cmd_gate_1q(sim_parser_t *p, const cmd_entry_t *e)
{
    uint32_t qt;
    TRY(get_q_idx(p->in, p->info, &qt));
    if (in_symb_loop(p)) {
        e->gate_symb(&p->symbc.val, qt);
    }
    else {
        e->gate(p->circ, qt);
    }
    return CMD_END;
}

/// rx(angle), ry(angle), rz(angle): the angle is a part of the command
static cmd_result_t cmd_gate_rotation(sim_parser_t *p, const cmd_entry_t *e)
{
    /* The entry's name is the gate's name and the '(', e.g. "rx(". */
    const int name_len = (int)strlen(e->name) - 1;  // Flawfinder: ignore (a string literal of the table)
    /* The exact algebraic leaves have no rotation by an arbitrary angle.
     * Refused here, when the circuit is read, with the gate and its line;
     * the leaf functions could only end the process (#55). */
    if (!LEAF_HAS_ROTATIONS) {
        FAIL(SIM_ERR_UNSUPPORTED, "Arbitrary-angle %.*s is not supported by the exact algebraic (GMP) build, "
                                  "use a floating-point build; command '%s'.", name_len, e->name, p->cmd);
    }
    if (in_symb_loop(p)) {
        FAIL(SIM_ERR_UNSUPPORTED, "Arbitrary-angle %.*s is not supported inside symbolic loops%s "
                                  "command '%s'.", name_len, e->name, e->rot_note, p->cmd);
    }
    double angle;
    if (!parse_rotation_cmd_angle(p->cmd, &angle)) {
        FAIL(SIM_ERR_SYNTAX, "Invalid %.*s angle in command '%s'.", name_len, e->name, p->cmd);
    }
    uint32_t qt;
    TRY(get_q_idx(p->in, p->info, &qt));
    e->gate_rot(p->circ, qt, angle);
    return CMD_END;
}

static cmd_result_t cmd_gate_cx(sim_parser_t *p, const cmd_entry_t *e)
{
    (void)e;
    uint32_t qc;
    TRY(get_q_idx(p->in, p->info, &qc));
    TRY(expect_token(p->in, p->info, ","));
    uint32_t qt;
    TRY(get_q_idx(p->in, p->info, &qt));
    if (qc == qt) {
        FAIL(SIM_ERR_SYNTAX, "Invalid 'cx' gate - the control and the target qubit must differ.");
    }
    in_symb_loop(p) ? gate_symb_cnot(&p->symbc.val, qt, qc) : gate_cnot(p->circ, qt, qc);
    return CMD_END;
}

static cmd_result_t cmd_gate_cz(sim_parser_t *p, const cmd_entry_t *e)
{
    (void)e;
    uint32_t qc;
    TRY(get_q_idx(p->in, p->info, &qc));
    TRY(expect_token(p->in, p->info, ","));
    uint32_t qt;
    TRY(get_q_idx(p->in, p->info, &qt));
    if (qc == qt) {
        FAIL(SIM_ERR_SYNTAX, "Invalid 'cz' gate - the control and the target qubit must differ.");
    }
    if (qc > qt) { // can swap as it is only a controlled rotation
        uint32_t temp = qt;
        qt = qc;
        qc = temp;
    }
    in_symb_loop(p) ? gate_symb_cz(&p->symbc.val, qt, qc) : gate_cz(p->circ, qt, qc);
    return CMD_END;
}

static cmd_result_t cmd_gate_ccx(sim_parser_t *p, const cmd_entry_t *e)
{
    (void)e;
    uint32_t qc1;
    TRY(get_q_idx(p->in, p->info, &qc1));
    TRY(expect_token(p->in, p->info, ","));
    uint32_t qc2;
    TRY(get_q_idx(p->in, p->info, &qc2));
    TRY(expect_token(p->in, p->info, ","));
    uint32_t qt;
    TRY(get_q_idx(p->in, p->info, &qt));
    if (qc1 == qc2 || qc1 == qt || qc2 == qt) {
        FAIL(SIM_ERR_SYNTAX, "Invalid 'ccx' gate - the control qubits and the target qubit must all differ.");
    }
    in_symb_loop(p) ? gate_symb_toffoli(&p->symbc.val, qt, qc1, qc2) : gate_toffoli(p->circ, qt, qc1, qc2);
    return CMD_END;
}

/**
 * Reads the control qubits and the target qubit of an mcx gate into qparams,
 * up to and including the ';' that ends the statement.
 */
static cmd_result_t mcx_read_qubits(sim_parser_t *p, qparam_list_t *qparams)
{
    FILE *in = p->in;
    sim_info_t *info = p->info;
    while(true) {
        uint32_t q;
        TRY(get_q_idx(in, info, &q));
        for (const qparam_t *other = qparams->first; other != NULL; other = other->next) {
            if (other->q_index == q) {
                FAIL(SIM_ERR_SYNTAX, "Invalid 'mcx' gate - the control qubits and the target qubit must all differ.");
            }
        }
        qparam_list_insert_first(qparams, q);
        int c = skip_blank(next_char(in, info), in, info);
        if (c == CHAR_INVALID) {
            return CMD_FAIL;
        }

        if (c == ',') {
            continue; // additional qubit indices are present in the file
        }
        else if (c == ';') {
            return CMD_DONE; // all qubit parameters loaded
        }
        else {
            FAIL(SIM_ERR_SYNTAX, "Invalid 'mcx' gate syntax.");
        }
    }
}

/// mcx: supports 2 and 3 control qubits
static cmd_result_t cmd_gate_mcx(sim_parser_t *p, const cmd_entry_t *e)
{
    (void)e;
    qparam_list_t* qparams = qparam_list_create();
    cmd_result_t res = mcx_read_qubits(p, qparams);
    if (res != CMD_FAIL) {
        in_symb_loop(p) ? gate_symb_mcx(&p->symbc.val, qparams) : gate_mcx(p->circ, qparams);
    }
    qparam_list_del(qparams);
    return res; // ';' already encountered
}

#undef FAIL
#undef TRY

/// Statements: compared exactly. The declarations may come before the qubit
/// register; everything else needs the circuit.
static const cmd_entry_t statements[] = {
    { .name = "OPENQASM", .handler = cmd_ignored },
    { .name = "include",  .handler = cmd_ignored },
    { .name = "creg",     .handler = cmd_bit_register },
    { .name = "bit",      .handler = cmd_bit_register },
    { .name = "qreg",     .handler = cmd_qubit_register },
    { .name = "qubit",    .handler = cmd_qubit_register },
    { .name = "for",      .needs_init = true, .handler = cmd_for },
    { .name = "}",        .needs_init = true, .handler = cmd_loop_end },
    { .name = "measure",  .needs_init = true, .handler = cmd_measure },
};

/// OpenQASM 3 measurement, c[j] = measure q[i]: the command is the name of
/// the bit register, which is only known once the input declares it
static const cmd_entry_t measure_into_bit = {
    .name = "<bit register>", .needs_init = true, .handler = cmd_measure,
};

#define GATE_1Q(str, fn) \
    { .name = (str), .match = MATCH_NOCASE, .needs_init = true, .handler = cmd_gate_1q, \
      .gate = gate_##fn, .gate_symb = gate_symb_##fn }
#define GATE_ROT(str, fn, note) \
    { .name = (str), .match = MATCH_PREFIX_NOCASE, .needs_init = true, .handler = cmd_gate_rotation, \
      .gate_rot = (fn), .rot_note = (note) }
#define GATE(str, fn) \
    { .name = (str), .match = MATCH_NOCASE, .needs_init = true, .handler = (fn) }

/// Gates: compared ignoring case, the first match wins. rx(pi/2) and ry(pi/2)
/// stand before the rotations by an arbitrary angle, which match by prefix.
static const cmd_entry_t gates[] = {
    GATE_1Q("x", x),
    GATE_1Q("y", y),
    GATE_1Q("z", z),
    GATE_1Q("h", h),
    GATE_1Q("s", s),
    GATE_1Q("t", t),
    GATE_1Q("tdg", tdg),
    GATE_1Q("rx(pi/2)", rx_pihalf),
    GATE_1Q("ry(pi/2)", ry_pihalf),
    GATE_ROT("rx(", gate_rx, " (only rx(pi/2) has a symbolic form);"),
    GATE_ROT("ry(", gate_ry, " (only ry(pi/2) has a symbolic form);"),
    GATE_ROT("rz(", gate_rz, ";"),
    GATE("cx", cmd_gate_cx),
    GATE("cz", cmd_gate_cz),
    GATE("ccx", cmd_gate_ccx),
    GATE("mcx", cmd_gate_mcx),
};

#undef GATE_1Q
#undef GATE_ROT
#undef GATE

static bool cmd_matches(const cmd_entry_t *e, const char *cmd)
{
    if (e->match == MATCH_EXACT) {
        return strcmp(cmd, e->name) == 0;
    }
    if (e->match == MATCH_NOCASE) {
        return strcasecmp(cmd, e->name) == 0;
    }
    // MATCH_PREFIX_NOCASE
    size_t len = strlen(e->name);  // Flawfinder: ignore (a string literal of the table)
    return strncasecmp(cmd, e->name, len) == 0;
}

static const cmd_entry_t* cmd_find_in(const cmd_entry_t *table, size_t n, const char *cmd)
{
    for (size_t i = 0; i < n; i++) {
        if (cmd_matches(&table[i], cmd)) {
            return &table[i];
        }
    }
    return NULL;
}

/// Returns the entry of the parser's current command, NULL if there is none.
/// A statement comes before the bit register's name, and that before a gate.
static const cmd_entry_t* cmd_find(const sim_parser_t *p)
{
    const cmd_entry_t *e = cmd_find_in(statements, sizeof(statements) / sizeof(statements[0]), p->cmd);
    if (e != NULL) {
        return e;
    }
    if (strcmp(p->cmd, p->bit_reg) == 0) {
        return &measure_into_bit;
    }
    return cmd_find_in(gates, sizeof(gates) / sizeof(gates[0]), p->cmd);
}

/// Runs the parser's current command
static cmd_result_t cmd_run(sim_parser_t *p)
{
    const cmd_entry_t *e = cmd_find(p);
    if (e != NULL && !e->needs_init) {
        return e->handler(p, e);
    }
    if (!p->init) {
        sim_error(p->info, SIM_ERR_SYNTAX, "Circuit not initialized.");
        return CMD_FAIL;
    }
    if (e == NULL) {
        sim_error(p->info, SIM_ERR_UNSUPPORTED, "Invalid command '%s'.", p->cmd);
        return CMD_FAIL;
    }
    return e->handler(p, e);
}

/// What cmd_read found
typedef enum {
    /// a command, now in the parser's cmd
    READ_CMD,
    /// a comment, which was skipped
    READ_COMMENT,
    /// the end of the input
    READ_END,
    /// an error, recorded in info
    READ_FAIL,
} cmd_read_t;

/**
 * Reads the next command (the first word of a statement) into p->cmd.
 */
static cmd_read_t cmd_read(sim_parser_t *p)
{
    char *cmd = p->cmd;
    FILE *in = p->in;
    sim_info_t *info = p->info;
    int c = next_char(in, info);
    while (isspace(c)) {
        c = next_char(in, info);
    }
    if (c == EOF) {
        return READ_END;
    }

    // Skip one-line comments
    int comment_check = skip_one_line_comments(c, in, info);
    if (comment_check == COMMENT_EOF) {
        return READ_END;
    }
    else if (comment_check == COMMENT_SKIPPED) {
        return READ_COMMENT;
    }
    else if (comment_check == COMMENT_INVALID) {
        return READ_FAIL;
    }

    // Load the command
    p->stmt_line = info->line;
    int len = 0;
    do {
        if (c == EOF) {
            sim_error(info, SIM_ERR_SYNTAX, "Invalid format - reached an unexpected end of file when loading a command.");
            return READ_FAIL;
        }
        if (len + 1 >= CMD_MAX_LEN) {
            sim_error(info, SIM_ERR_UNSUPPORTED, "Invalid command (command too long).");
            return READ_FAIL;
        }
        /* A NUL byte in the input is dropped: it would end the string here,
         * and hide the rest of the command from the lookup and from an error
         * message. */
        if (c != '\0') {
            cmd[len++] = (char) c;
        }
    } while (!isspace(c = next_char(in, info)) && (c != '['));
    cmd[len] = '\0';
    /* The loop above ends only on whitespace or '[': an EOF is reported
     * inside it, as an end of file while loading the command. */
    if (c == '[') {
        // get_q_num() needs to see '[' (needed because of OpenQASM 3 new syntax)
        ungetc(c, in);
    }
    else if (c == '\n') {
        /* The command ended its line: leave the newline unread, so that
         * an error about the command (an unknown one, a stray '}') names
         * the command's line, not the next. It is read again, and counted
         * once, as whitespace before the next command. */
        ungetc(c, in);
        info->line--;
    }
    return READ_CMD;
}

/// Skips all remaining characters of the current statement, its ';' included
static bool skip_statement_rest(sim_parser_t *p)
{
    int c;
    while ((c = next_char(p->in, p->info)) != ';') {
        if (c == EOF) {
            return sim_error(p->info, SIM_ERR_SYNTAX, "Invalid format - reached an unexpected end of file (expected ';' to end the current line).");
        }
    }
    return true;
}

/**
 * Reads the ';' that ends a statement whose operands have been read. Only
 * whitespace and comments may stand before it: skipping anything, as
 * skip_statement_rest does, would take the next statement for a part of this
 * one when the ';' is missing, and drop it without a word.
 */
static bool expect_statement_end(sim_parser_t *p)
{
    int c = skip_blank(next_char(p->in, p->info), p->in, p->info);
    if (c == ';') {
        return true;
    }
    if (c == CHAR_INVALID) {
        return false;
    }
    if (c == EOF) {
        return sim_error(p->info, SIM_ERR_SYNTAX, "Invalid format - reached an unexpected end of file (expected ';' to end the current line).");
    }
    /* The error names the line the statement starts on, not the line of its
     * last operand or of what was found instead of the ';'. */
    char repr[CHAR_REPR_LEN];
    p->info->line = p->stmt_line;
    return sim_error(p->info, SIM_ERR_SYNTAX, "Invalid format - expected ';' to end the statement, found '%s'.", char_repr(c, repr));
}

/// Reads and runs the commands up to the end of the input. Returns false if
/// an error stopped it (the error is in info).
static bool parse_commands(sim_parser_t *p)
{
    for (;;) {
        cmd_read_t rd = cmd_read(p);
        if (rd == READ_END) {
            return true;
        }
        if (rd == READ_FAIL) {
            return false;
        }
        if (rd == READ_COMMENT) {
            continue;
        }
        cmd_result_t res = cmd_run(p);
        if (res == CMD_FAIL || (res == CMD_REST && !skip_statement_rest(p))
            || (res == CMD_END && !expect_statement_end(p))) {
            return false;
        }
    }
}

sim_status_t sim_file(FILE *in, qBDD *circ, const sim_flags_t *flags, sim_info_t *info)
{
    /* A NULL here is a bug in the caller, not bad input, so it is an assert
     * rather than an error status. */
    assert(in != NULL);
    assert(circ != NULL);
    assert(flags != NULL);
    assert(info != NULL);

    sim_parser_t p = { .in = in, .circ = circ, .flags = flags, .info = info };

    /* No circuit until the qubit declaration builds one: every error
     * below leaves *circ as the contract in sim.h says, whatever the caller
     * passed in. */
    *circ = qBDD_false();
    info->status = SIM_OK;
    info->error[0] = '\0';
    info->line = 1;

    bool ok = parse_commands(&p);

    /* next_char returns EOF for a failed read too. Ending the parse there is
     * only right at the real end of the input; after a read error, what was
     * read is a truncated circuit, not the circuit. */
    if (ok && ferror(in)) {
        ok = sim_error(info, SIM_ERR_STREAM, "A read error occurred on the input stream.");
    }

    /* The input ending with a loop still open means the file
     * ended inside a `for` body. Before issue #13 this was silently accepted
     * and the loop dropped, so a truncated circuit simulated as though the
     * missing gates were never meant to be there - a wrong answer with no
     * indication. */
    if (ok && p.is_loop) {
        ok = sim_error(info, SIM_ERR_SYNTAX, "Invalid format - reached the end of the file inside a loop "
                                             "(missing '}').");
    }

    /* A read that failed mid-statement looks like an early end of input to
     * the parse helpers (a syntax error, say in parse_num). The stream error
     * is the real cause; report that instead. */
    if (!ok && ferror(in) && info->status != SIM_ERR_STREAM) {
        sim_error(info, SIM_ERR_STREAM, "A read error occurred on the input stream.");
    }

    /* The one clean-up. After an error it releases what this run set up, so
     * that the caller can go on (and run another circuit), as a library has
     * to. */
    if (!ok && p.is_loop && flags->opt_symb) {
        symb_abort(&p.symbc);
    }
    if (p.symexp_live) {
        symexp_htab_clear();
        symexp_htab_delete();
    }
    if (!ok) {
        if (p.init) {
            deleteCircuit(circ);
        }
    }
    else if (!p.init) {
        info->status = SIM_NO_CIRCUIT;
    }
    return info->status;
}

sim_status_t sim_string(const char *qasm, qBDD *circ, const sim_flags_t *flags, sim_info_t *info)
{
    assert(qasm != NULL);
    assert(circ != NULL);
    assert(flags != NULL);
    assert(info != NULL);

    /* fmemopen may refuse a zero-length buffer (POSIX leaves it open), and
     * an empty string holds no circuit anyway. */
    if (qasm[0] == '\0') {
        *circ = qBDD_false();
        info->status = SIM_NO_CIRCUIT;
        info->error[0] = '\0';
        info->line = 1;
        return SIM_NO_CIRCUIT;
    }
    /* "r" never writes, so the cast away from const is safe. */
    size_t len = strlen(qasm);  // Flawfinder: ignore (qasm is a C string by contract)
    FILE *in = fmemopen((void *)qasm, len, "r");
    if (in == NULL) {
        *circ = qBDD_false();
        info->line = 1;
        sim_error(info, SIM_ERR_STREAM, "Could not open the circuit string as a stream (%s).",
                  strerror(errno));
        return SIM_ERR_STREAM;
    }
    sim_status_t status = sim_file(in, circ, flags, info);
    fclose(in);
    return status;
}

/* SplitMix64 (Steele, Lea, Flood 2014): a small generator of good quality,
 * the same on every platform, unlike rand(). */
static uint64_t splitmix64(uint64_t *state)
{
    uint64_t z = (*state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

/// A uniform double in [0, 1): the top 53 bits of the next number.
static double uniform01(uint64_t *state)
{
    return (double)(splitmix64(state) >> 11) * 0x1.0p-53;
}

sim_status_t measure_all(unsigned long samples, uint64_t seed, qBDD circ, int n,
                         const int *qubit_of_bit, sim_samples_t *out)
{
    assert(out != NULL);
    assert(n > 0);
    /* The draw stays a double: compared with p_qt_is_one in the wider of the
     * two types, as C does. Converted to prob_t first, an f32 build would
     * round draws above 1 - 2^-25 to 1.0f, and a qubit that is certainly 1
     * would be sampled as 0. */
    double random;
    prob_t p_qt_is_one;
    prob_t norm_coef;
    /* curr_state is the classical register, as reported; qubit_state what
     * measure reads: the outcomes so far per qubit. They differ whenever a
     * qubit is measured into a bit of another index. Each qubit that some bit
     * reads is measured once (measured[]), in qubit order, and the bits are
     * filled from the outcomes afterwards: a qubit measured into two bits
     * gives both the same value, and a bit measured into twice reads the
     * qubit of the last measurement. */
    char curr_state[n+1];
    char qubit_state[n+1];
    bool measured[n];
    curr_state[n] = '\0';
    qubit_state[n] = '\0';
    for (int j = 0; j < n; j++) {
        measured[j] = false;
    }
    for (int b = 0; b < n; b++) {
        if (qubit_of_bit[b] != Q_NOT_MEASURED) {
            assert(qubit_of_bit[b] >= 0 && qubit_of_bit[b] < n);
            measured[qubit_of_bit[b]] = true;
        }
    }
    uint64_t rng = seed;

    /* The whole state must be in prob_t's range: an amplitude whose square
     * underflows to 0 (f32/f64, and gmp, whose prob_t is a double) would
     * otherwise be sampled as probability 0, with no error. The bounds are
     * loose: they catch 0, infinity and NaN, not rounding drift. */
    if (samples > 0) {
        prob_t total = qBDD_total_prob(circ, n);
        if (!(PROB_LE(PROB_FROM_D(0.5), total) && PROB_LE(total, PROB_FROM_D(2.0)))) {
            out->n = 0;
            out->v = NULL;
            return SIM_ERR_RANGE;
        }
    }

    /* n^3 - 1 buckets, as ever (the order the outcomes come out in follows
     * it), but at least one - a single qubit gave 0, and the bucket index a
     * division by zero - and at most 2^20, where n^3 would overflow. */
    size_t buckets = (size_t)n * (size_t)n * (size_t)n - 1;
    if (n <= 1) buckets = 1;
    if (n > 101) buckets = (size_t)1 << 20;
    htab_t *state_table = htab_init(buckets);

    for (unsigned long i=0; i < samples; i++) {
        norm_coef = PROB_ONE;
        for (int j=0; j < n; j++) {
            curr_state[j] = NOT_MEASURED_CHAR;
            qubit_state[j] = NOT_MEASURED_CHAR;
        }

        for (int j=0; j < n; j++) {
            if (!measured[j]) {
                continue;
            }

            p_qt_is_one = PROB_MUL(PROB_MUL(measure(&circ, j, qubit_state, n), norm_coef), norm_coef);
            /* Outside [0, 1], NaN or infinite: the probabilities are out of
             * prob_t's range (an underflowed leaf times an infinite skip
             * factor is NaN). An error, not samples from garbage. */
            if (!(PROB_LE(p_qt_is_one, PROB_FROM_D(1 + EPSILON))
                  && PROB_LE(PROB_FROM_D(0 - EPSILON), p_qt_is_one))) {
                htab_m_free(state_table);
                out->n = 0;
                out->v = NULL;
                return SIM_ERR_RANGE;
            }
            // round
            if (PROB_LE(PROB_ONE, p_qt_is_one)) p_qt_is_one = PROB_ONE;
            else if (PROB_LE(p_qt_is_one, PROB_ZERO)) p_qt_is_one = PROB_ZERO;
            // The draw is in [0, 1): never below p = 0, always below p = 1.
            // Compared as a double (PROB_D_LT), not rounded to prob_t first.
            random = uniform01(&rng);
            if (PROB_D_LT(random, p_qt_is_one)) {
                qubit_state[j] = '1';
                assert(!PROB_EQ(p_qt_is_one, PROB_ZERO));
                norm_coef = PROB_MUL_SQRT_D(norm_coef, PROB_DIV(PROB_ONE, p_qt_is_one));
            }
            else {
                qubit_state[j] = '0';
                assert(!PROB_EQ(p_qt_is_one, PROB_ONE));
                norm_coef = PROB_MUL_SQRT_D(norm_coef, PROB_DIV(PROB_ONE, PROB_SUB(PROB_ONE, p_qt_is_one)));
            }
        }
        for (int b = 0; b < n; b++) {
            if (qubit_of_bit[b] != Q_NOT_MEASURED) {
                curr_state[b] = qubit_state[qubit_of_bit[b]];
            }
        }
        htab_m_lookup_add(state_table, curr_state);
    }

    /* The outcomes in the table's order, which is the order the CLI has
     * always printed them in. The keys are stored lowest bit first. */
    out->n = state_table->size;
    out->v = out->n ? my_malloc(out->n * sizeof(sim_sample_t)) : NULL;
    size_t k = 0;
    for (size_t b = 0; b < state_table->arr_size; b++) {
        for (htab_item_t *it = state_table->arr_ptr[b]; it != NULL; it = it->next) {
            const char *key = (const char *)it->data.key;   /* n characters */
            char *bits = my_malloc((size_t)n + 1);
            for (int c = 0; c < n; c++) {
                bits[c] = key[n - 1 - c];
            }
            bits[n] = '\0';
            out->v[k].bits = bits;
            out->v[k].count = it->data.value;
            k++;
        }
    }
    htab_m_free(state_table);
    return SIM_OK;
}

void print_samples(FILE *output, const sim_samples_t *s)
{
    fprintf(output, "Sampled results:\n");
    for (size_t k = 0; k < s->n; k++) {
        fprintf(output, "    '%s'    %lu\n", s->v[k].bits, s->v[k].count);
    }
}

void free_samples(sim_samples_t *s)
{
    for (size_t k = 0; k < s->n; k++) {
        free(s->v[k].bits);
    }
    free(s->v);
    s->v = NULL;
    s->n = 0;
}

/* end of "sim.c" */