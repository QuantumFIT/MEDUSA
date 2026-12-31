/**
 * @file symexp.h
 * @brief Symbolic expressions (interned) and their arithmetic
 *
 * An expression is a sum of terms coef * var * (1/√2)^sqrt2_inv, kept sorted
 * by (var, sqrt2_inv) with no zero coefficient. Each expression is one
 * allocated block: a header followed by its terms. Expressions are interned:
 * equal expressions are the same pointer, so symexp_cmp compares pointers.
 * The zero expression is NULL.
 *
 * Coefficients are int64_t. An expression with a coefficient that does not
 * fit is "big": its coefficients are then mpz_t, stored after the terms in
 * the same block. An expression is big only when it has to be, so equal
 * expressions always have the same layout.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <gmp.h>

#ifndef SYMEXP_H
#define SYMEXP_H

/// Type for symbolic variables (their indices). An expression term stores it
/// next to a 32-bit exponent, so 32 bits keep the term at 16 bytes.
typedef uint32_t vars_t;
/// The largest variable index; vmap_check_new_vars reports running past it
#define VARS_MAX UINT32_MAX

/// Operations that can be performed on the symbolic values when updating the MTBDDs
typedef enum {
    SYMEXP_ADD,
    SYMEXP_SUB,
} symexp_op_t;

/// One term of an expression: coef * var * (1/√2)^sqrt2_inv
typedef struct symexp_term {
    /// variable
    vars_t var;
    /// extra (1/√2)^{sqrt2_inv} on this term (float symbolic T/Tdg; 0 for GMP)
    uint32_t sqrt2_inv;
    /// the coefficient by which the variable is multiplied (0 in a big expression)
    int64_t coef;
} symexp_term_t;

/// symexp_t.flags: the coefficients are the mpz_t array after the terms
#define SYMEXP_F_BIG 1u

/// A symbolic expression. Read-only outside symexp.c.
typedef struct symexp {
    /// next expression in the same bucket of the intern table
    struct symexp *next;
    /// hash of the terms
    uint64_t hash;
    /// number of terms (at least 1)
    uint32_t nterms;
    /// SYMEXP_F_*
    uint32_t flags;
    /// the terms, sorted by (var, sqrt2_inv); for SYMEXP_F_BIG followed by nterms mpz_t
    symexp_term_t terms[];
} symexp_t;

/// Value for distinguishing between uninitialized expression and NULL expression
#define SYMEXP_NULL (void*)1

/// Max. string size when converting expression from tree to string
#define MAX_ST_TO_STR_LEN 2000

/**
 * Initializes the symbolic hash table - must be initialized before any symbolic value MTBDD can be initialized!
 *
 * @param size the initial number of buckets (rounded up to a power of two)
 */
void symexp_htab_init(size_t size);

/**
 * Clears the symbolic hash table - deletes all expressions (the array size is not changed)
 */
void symexp_htab_clear(void);

/**
 * Deletes the symbolic hash table (and all expressions)
 */
void symexp_htab_delete(void);

/**
 * The number of expressions in the symbolic hash table
 */
size_t symexp_htab_count(void);

/**
 * Returns the expression 1 * v
 */
symexp_t* symexp_init(vars_t v);

/**
 * Multiplies the expression with the given coefficient
 */
symexp_t* symexp_mul_c(symexp_t *a, unsigned long c);

/**
 * For the tests only: ANDs the mask into every hash from now on, so that a
 * mask with few bits (or 0) makes different expressions share a hash - a case
 * that a 64-bit hash does not produce by itself. The table must be empty;
 * UINT64_MAX restores the normal hashing.
 */
void symexp_htab_test_hash_mask(uint64_t mask);

/**
 * Multiplies the expression by 1/√2 (per-term scale, interned).
 */
symexp_t* symexp_mul_sqrt2inv(symexp_t *a);

/**
 * Performs the given operation on the two expressions (a op b) and returns the result
 */
symexp_t* symexp_op(symexp_t *a, symexp_t *b, symexp_op_t op);

/**
 * Returns true if the two expressions are equal
 */
static inline bool symexp_cmp(const symexp_t *a, const symexp_t *b)
{
    return a == b;
}

/**
 * Sets out to the coefficient of the i-th term of e
 *
 * @param out an initialized mpz_t
 */
void symexp_coef_get(const symexp_t *e, size_t i, mpz_t out);

/**
 * Returns true if the first variable of the expression is true in the given array.
 */
bool symexp_is_first_var_marked(const symexp_t *e, const bool *is_zero);

#endif
/* end of "symexp.h" */
