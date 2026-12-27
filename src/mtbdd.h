/**
 * @file mtbdd.h
 * @brief qBDD types and operations with algebraic complex number representation in leaves
 */

#include <gmp.h>
#include <stdbool.h>
#include "interface.h"
#ifndef MEDUSA_MTBDD_H
#define MEDUSA_MTBDD_H

/// Type of single complex number coefficient
typedef leaf_primitive_t coef_t;

/// Complex number in algebraic representation
typedef struct cnum {
    /// a * 1
    coef_t a;
    /// b * ω
    coef_t b;
    /// c * ω²
    coef_t c;
    /// d * ω³
    coef_t d;
}cnum;

/// Type for the probability that a given qubit is 1: the leaves' own scalar,
/// so measurement and norm tracking keep their precision.
typedef leaf_scalar_t prob_t;

/* Arithmetic on prob_t. SoftFloat's float128_t (leaf_f128_soft.h) is a struct
 * without C operators, so code that computes with probabilities goes through
 * these; everywhere else they are the plain operators and conversions, and
 * compile to what the operators did.
 *
 * PROB_MUL_SQRT_D(a, p) is a * sqrt(p) with the square root in double, as
 * measure_all has always taken it: natively the product itself is in double
 * too (for f32 the result is rounded once, on assignment, not first the root
 * and then the product); on SoftFloat the root is converted exactly to
 * binary128 and multiplied there, as the native f128 build does.
 *
 * PROB_D_LT(d, p) is the double d < p, compared in the wider of double and
 * prob_t: never by converting d to an f32 prob_t, which rounds every d above
 * 1 - 2^-25 to 1 (a sample drawn that high then loses to p = 1). On SoftFloat
 * binary128 holds every double exactly; natively the usual arithmetic
 * conversions already compare in the wider type. */
#ifdef LEAF_SCALAR_IS_SOFT
#define PROB_ZERO           LEAF_ZERO
#define PROB_ONE            LEAF_ONE
#define PROB_ADD(a, b)      f128_add((a), (b))
#define PROB_SUB(a, b)      f128_sub((a), (b))
#define PROB_MUL(a, b)      f128_mul((a), (b))
#define PROB_DIV(a, b)      f128_div((a), (b))
#define PROB_LE(a, b)       f128_le((a), (b))
#define PROB_EQ(a, b)       f128_eq((a), (b))
#define PROB_FROM_I(i)      i64_to_f128((int64_t)(i))
#define PROB_FROM_U(u)      ui64_to_f128((uint64_t)(u))
#define PROB_FROM_D(d)      leaf_s_from_d(d)
#define PROB_TO_D(p)        leaf_s_to_d(p)
#define PROB_MUL_SQRT_D(a, p) f128_mul((a), leaf_s_from_d(sqrt(leaf_s_to_d(p))))
#define PROB_D_LT(d, p)     (!f128_le((p), leaf_s_from_d(d)))
#else
#define PROB_ZERO           ((prob_t)0)
#define PROB_ONE            ((prob_t)1)
#define PROB_ADD(a, b)      ((a) + (b))
#define PROB_SUB(a, b)      ((a) - (b))
#define PROB_MUL(a, b)      ((a) * (b))
#define PROB_DIV(a, b)      ((a) / (b))
#define PROB_LE(a, b)       ((a) <= (b))
#define PROB_EQ(a, b)       ((a) == (b))
#define PROB_FROM_I(i)      ((prob_t)(i))
#define PROB_FROM_U(u)      ((prob_t)(u))
#define PROB_FROM_D(d)      ((prob_t)(d))
#define PROB_TO_D(p)        ((double)(p))
#define PROB_MUL_SQRT_D(a, p) ((a) * sqrt((double)(p)))
#define PROB_D_LT(d, p)     ((d) < (p))
#endif

// ==========================================
// Measurement operations:

#define NOT_MEASURED_CHAR 'x'


/**
 * The number of the variables first .. end-1, which a path in the diagram
 * skips, that double the paths: each one not yet measured (both of its values
 * lead to the same leaf, and both count), but not a measured one nor the
 * target. Apply it with prob_mul_pow2: the factor 2^k can overflow where the
 * probability it scales is in range.
 *
 * @param first the first skipped variable
 * @param end the variable of the next node (or n for a terminal)
 * @param target the qubit being measured, not counted
 * @param qubit_state per qubit: '0', '1', or NOT_MEASURED_CHAR
 */
uint32_t get_skip_count(uint32_t first, uint32_t end, uint32_t target, const char *qubit_state);

/// 2^k as a prob_t, exact while in the type's range
prob_t prob_pow2(uint32_t k);

/// p * 2^k without forming 2^k: no overflow while the product is in range
prob_t prob_mul_pow2(prob_t p, uint32_t k);

/**
 * Computes the sum of all probabilities in the quantum state t.
 * For a perfectly normalized state this should equal 1.0.
 * The deviation from 1.0 quantifies the floating-point error
 * accumulated during simulation.
 *
 * @param t     The qBDD representing the quantum state
 * @param n     Total number of qubits
 * @return      Sum of all basis state probabilities
 */
prob_t qBDD_total_prob(qBDD t, int n);

qBDD my_mtbdd_b_xt_comp_mul_i(qBDD t, size_t xt);
qBDD my_mtbdd_b_xt_mul_i(qBDD t, size_t xt);
qBDD my_mtbdd_t_xt_comp_i(qBDD t, size_t xt);
qBDD my_mtbdd_t_xt_i(qBDD t, size_t xt);
#endif
/* end of "mtbdd.h" */