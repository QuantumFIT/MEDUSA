#include <assert.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <gmp.h>
#include "symexp.h"
#include "error.h"

/* ==========================================================================
 * The intern table: chained, a power-of-two number of buckets, the hash kept
 * in each expression. An expression is allocated only when no equal one is
 * in the table: the operations build their result in scratch arrays first.
 * ========================================================================== */

/// Max allowed average chain length
#define AVG_LEN_MAX 2

static struct {
    symexp_t **buckets;   /// NULL before symexp_htab_init and after symexp_htab_delete
    size_t mask;          /// number of buckets - 1
    size_t count;         /// number of expressions
} tab;

/* ANDed into every hash: all ones, except in the tests that force different
 * expressions onto one hash (symexp_htab_test_hash_mask). */
static uint64_t hash_mask = UINT64_MAX;

/* Scratch for the result of an operation: terms, and for the big path their
 * coefficients. Both only grow; the mpz_t stay initialized for reuse. */
static symexp_term_t *scr_terms;
static size_t scr_terms_cap;
static mpz_t *scr_big;
static size_t scr_big_cap;
static mpz_t scr_tmp;
static bool scr_tmp_live;

static inline mpz_t *big_coefs(const symexp_t *e)
{
    return (mpz_t *)(e->terms + e->nterms);
}

static inline bool is_big(const symexp_t *e)
{
    return (e->flags & SYMEXP_F_BIG) != 0;
}

static void scr_reserve(size_t n)
{
    if (n > scr_terms_cap) {
        size_t cap = scr_terms_cap ? scr_terms_cap : 16;
        while (cap < n) cap *= 2;
        scr_terms = my_realloc(scr_terms, cap * sizeof(symexp_term_t));
        scr_terms_cap = cap;
    }
}

static void scr_big_reserve(size_t n)
{
    if (!scr_tmp_live) {
        mpz_init(scr_tmp);
        scr_tmp_live = true;
    }
    if (n > scr_big_cap) {
        size_t cap = scr_big_cap ? scr_big_cap : 16;
        while (cap < n) cap *= 2;
        scr_big = my_realloc(scr_big, cap * sizeof(mpz_t));
        for (size_t i = scr_big_cap; i < cap; i++) {
            mpz_init(scr_big[i]);
        }
        scr_big_cap = cap;
    }
}

static void scr_free(void)
{
    free(scr_terms);
    scr_terms = NULL;
    scr_terms_cap = 0;
    for (size_t i = 0; i < scr_big_cap; i++) {
        mpz_clear(scr_big[i]);
    }
    free(scr_big);
    scr_big = NULL;
    scr_big_cap = 0;
    if (scr_tmp_live) {
        mpz_clear(scr_tmp);
        scr_tmp_live = false;
    }
}

/* int64_t <-> mpz_t. long is 32 bits on Wasm32 and on 64-bit Windows, so
 * mpz_set_si/mpz_fits_slong_p alone would not do there. */
static void mpz_set_i64(mpz_t z, int64_t v)
{
#if LONG_MAX >= INT64_MAX
    mpz_set_si(z, (long)v);
#else
    uint64_t m = v < 0 ? (uint64_t)0 - (uint64_t)v : (uint64_t)v;
    mpz_import(z, 1, 1, sizeof m, 0, 0, &m);
    if (v < 0) {
        mpz_neg(z, z);
    }
#endif
}

/// Returns false (and leaves *out alone) if z does not fit an int64_t
static bool mpz_get_i64(const mpz_t z, int64_t *out)
{
#if LONG_MAX >= INT64_MAX
    if (!mpz_fits_slong_p(z)) {
        return false;
    }
    *out = (int64_t)mpz_get_si(z);
    return true;
#else
    if (mpz_sizeinbase(z, 2) > 64) {
        return false;
    }
    uint64_t m = 0;
    mpz_export(&m, NULL, 1, sizeof m, 0, 0, z);   /* |z|; writes nothing for 0 */
    if (mpz_sgn(z) >= 0) {
        if (m > (uint64_t)INT64_MAX) {
            return false;
        }
        *out = (int64_t)m;
    }
    else {
        if (m > (uint64_t)INT64_MAX + 1) {
            return false;
        }
        *out = (m == (uint64_t)INT64_MAX + 1) ? INT64_MIN : -(int64_t)m;
    }
    return true;
#endif
}

static inline uint64_t hash_mix(uint64_t h, uint64_t x)
{
    h = (h ^ x) * UINT64_C(0x9e3779b97f4a7c15);
    return h ^ (h >> 32);
}

static uint64_t hash_small(const symexp_term_t *t, size_t n)
{
    uint64_t h = n;
    for (size_t i = 0; i < n; i++) {
        h = hash_mix(h, ((uint64_t)t[i].sqrt2_inv << 32) | t[i].var);
        h = hash_mix(h, (uint64_t)t[i].coef);
    }
    return h;
}

/* The sign is hashed with the limbs (which hold only |c|): c and -c must not
 * share a bucket, as v0 + v1 and v0 - v1 would. */
static uint64_t hash_big(const symexp_term_t *t, mpz_t *c, size_t n)
{
    uint64_t h = ~(uint64_t)n;
    for (size_t i = 0; i < n; i++) {
        h = hash_mix(h, ((uint64_t)t[i].sqrt2_inv << 32) | t[i].var);
        h = hash_mix(h, (uint64_t)(int64_t)mpz_sgn(c[i]));
        size_t limbs = mpz_size(c[i]);
        for (size_t k = 0; k < limbs; k++) {
            h = hash_mix(h, (uint64_t)mpz_getlimbn(c[i], (mp_size_t)k));
        }
    }
    return h;
}

static void expr_free(symexp_t *e)
{
    if (is_big(e)) {
        mpz_t *c = big_coefs(e);
        for (uint32_t i = 0; i < e->nterms; i++) {
            mpz_clear(c[i]);
        }
    }
    free(e);
}

static void tab_grow(void)
{
    size_t n = (tab.mask + 1) * 2;
    symexp_t **nb = my_calloc(n, sizeof(symexp_t *));
    for (size_t b = 0; b <= tab.mask; b++) {
        symexp_t *e = tab.buckets[b];
        while (e != NULL) {
            symexp_t *next = e->next;
            size_t idx = e->hash & (n - 1);
            e->next = nb[idx];
            nb[idx] = e;
            e = next;
        }
    }
    free(tab.buckets);
    tab.buckets = nb;
    tab.mask = n - 1;
}

static void tab_insert(symexp_t *e)
{
    symexp_t **slot = &tab.buckets[e->hash & tab.mask];
    e->next = *slot;
    *slot = e;
    tab.count++;
    if (tab.count > AVG_LEN_MAX * (tab.mask + 1)) {
        tab_grow();
    }
}

/// Interns the n (> 0) scratch-or-other terms t, which have int64_t coefficients
static symexp_t *intern_small(const symexp_term_t *t, size_t n)
{
    uint64_t h = hash_small(t, n) & hash_mask;
    for (symexp_t *e = tab.buckets[h & tab.mask]; e != NULL; e = e->next) {
        if (e->hash == h && e->nterms == n && !is_big(e)
            && memcmp(e->terms, t, n * sizeof(symexp_term_t)) == 0) {
            return e;
        }
    }
    symexp_t *e = my_malloc(sizeof(symexp_t) + n * sizeof(symexp_term_t));
    e->hash = h;
    e->nterms = (uint32_t)n;
    e->flags = 0;
    memcpy(e->terms, t, n * sizeof(symexp_term_t));  // Flawfinder: ignore // nosemgrep (e has room for n terms)
    tab_insert(e);
    return e;
}

/**
 * Interns the n (> 0) terms t with the coefficients c (t[i].coef is ignored).
 * When every coefficient fits an int64_t, the result is a small expression.
 * t is changed.
 */
static symexp_t *intern_big(symexp_term_t *t, mpz_t *c, size_t n)
{
    bool all_fit = true;
    for (size_t i = 0; i < n; i++) {
        if (all_fit && !mpz_get_i64(c[i], &t[i].coef)) {
            all_fit = false;
        }
    }
    if (all_fit) {
        return intern_small(t, n);
    }
    for (size_t i = 0; i < n; i++) {
        t[i].coef = 0;
    }

    uint64_t h = hash_big(t, c, n) & hash_mask;
    for (symexp_t *e = tab.buckets[h & tab.mask]; e != NULL; e = e->next) {
        if (e->hash == h && e->nterms == n && is_big(e)
            && memcmp(e->terms, t, n * sizeof(symexp_term_t)) == 0) {
            mpz_t *ec = big_coefs(e);
            size_t i = 0;
            while (i < n && mpz_cmp(ec[i], c[i]) == 0) {
                i++;
            }
            if (i == n) {
                return e;
            }
        }
    }
    symexp_t *e = my_malloc(sizeof(symexp_t) + n * (sizeof(symexp_term_t) + sizeof(mpz_t)));
    e->hash = h;
    e->nterms = (uint32_t)n;
    e->flags = SYMEXP_F_BIG;
    memcpy(e->terms, t, n * sizeof(symexp_term_t));  // Flawfinder: ignore // nosemgrep (e has room for n terms)
    mpz_t *ec = big_coefs(e);
    for (size_t i = 0; i < n; i++) {
        mpz_init_set(ec[i], c[i]);
    }
    tab_insert(e);
    return e;
}

void symexp_htab_init(size_t size)
{
    size_t n = 16;
    while (n < size) {
        n *= 2;
    }
    tab.buckets = my_calloc(n, sizeof(symexp_t *));
    tab.mask = n - 1;
    tab.count = 0;
}

void symexp_htab_test_hash_mask(uint64_t mask)
{
    hash_mask = mask;
}

void symexp_htab_clear(void)
{
    if (tab.buckets == NULL) {
        return;
    }
    for (size_t b = 0; b <= tab.mask; b++) {
        symexp_t *e = tab.buckets[b];
        while (e != NULL) {
            symexp_t *next = e->next;
            expr_free(e);
            e = next;
        }
        tab.buckets[b] = NULL;
    }
    tab.count = 0;
}

void symexp_htab_delete(void)
{
    if (tab.buckets != NULL) {
        symexp_htab_clear();
        free(tab.buckets);
        tab.buckets = NULL;
        tab.mask = 0;
    }
    scr_free();
}

size_t symexp_htab_count(void)
{
    return tab.count;
}

void symexp_coef_get(const symexp_t *e, size_t i, mpz_t out)
{
    if (is_big(e)) {
        mpz_set(out, big_coefs(e)[i]);
    }
    else {
        mpz_set_i64(out, e->terms[i].coef);
    }
}

symexp_t* symexp_init(vars_t v)
{
    assert(v <= UINT32_MAX);
    symexp_term_t t = { .var = (uint32_t)v, .sqrt2_inv = 0, .coef = 1 };
    return intern_small(&t, 1);
}

symexp_t* symexp_mul_c(symexp_t *a, unsigned long c)
{
    if (a == NULL || c == 0) {
        return NULL;
    }
    size_t n = a->nterms;
    scr_reserve(n);
    memcpy(scr_terms, a->terms, n * sizeof(symexp_term_t));  // Flawfinder: ignore // nosemgrep (scr_reserve(n) above)
    if (!is_big(a) && c <= (unsigned long)INT64_MAX) {
        size_t i = 0;
        while (i < n && !__builtin_mul_overflow(a->terms[i].coef, (int64_t)c, &scr_terms[i].coef)) {
            i++;
        }
        if (i == n) {
            return intern_small(scr_terms, n);
        }
    }
    scr_big_reserve(n);
    for (size_t i = 0; i < n; i++) {
        symexp_coef_get(a, i, scr_big[i]);
        mpz_mul_ui(scr_big[i], scr_big[i], c);
    }
    return intern_big(scr_terms, scr_big, n);
}

symexp_t* symexp_mul_sqrt2inv(symexp_t *a)
{
    if (a == NULL) {
        return NULL;
    }
    /* Every term's power goes up by one, so the order stays. */
    size_t n = a->nterms;
    scr_reserve(n);
    for (size_t i = 0; i < n; i++) {
        scr_terms[i] = a->terms[i];
        scr_terms[i].sqrt2_inv++;
    }
    if (!is_big(a)) {
        return intern_small(scr_terms, n);
    }
    return intern_big(scr_terms, big_coefs(a), n);
}

static inline int term_cmp(const symexp_term_t *a, const symexp_term_t *b)
{
    if (a->var != b->var) return a->var < b->var ? -1 : 1;
    if (a->sqrt2_inv != b->sqrt2_inv) return a->sqrt2_inv < b->sqrt2_inv ? -1 : 1;
    return 0;
}

/**
 * a op b for int64_t coefficients, as a merge of the two sorted term arrays
 * (a may be NULL: the zero expression). Returns false if a coefficient
 * overflowed; otherwise *n_out terms are in scr_terms.
 */
static bool op_small(const symexp_t *a, const symexp_t *b, bool sub, size_t *n_out)
{
    size_t na = a ? a->nterms : 0, nb = b->nterms;
    const symexp_term_t *ta = a ? a->terms : NULL, *tb = b->terms;
    scr_reserve(na + nb);
    symexp_term_t *r = scr_terms;
    size_t i = 0, j = 0, n = 0;
    while (i < na || j < nb) {
        int c = (i == na) ? 1 : (j == nb) ? -1 : term_cmp(&ta[i], &tb[j]);
        if (c < 0) {
            r[n++] = ta[i++];
        }
        else if (c > 0) {
            r[n] = tb[j];
            if (sub && __builtin_sub_overflow((int64_t)0, tb[j].coef, &r[n].coef)) {
                return false;
            }
            n++;
            j++;
        }
        else {
            int64_t s;
            if (sub ? __builtin_sub_overflow(ta[i].coef, tb[j].coef, &s)
                    : __builtin_add_overflow(ta[i].coef, tb[j].coef, &s)) {
                return false;
            }
            if (s != 0) {
                r[n] = ta[i];
                r[n].coef = s;
                n++;
            }
            i++;
            j++;
        }
    }
    *n_out = n;
    return true;
}

/// a op b with mpz_t coefficients: the terms in scr_terms, the coefficients in scr_big
static size_t op_big(const symexp_t *a, const symexp_t *b, bool sub)
{
    size_t na = a ? a->nterms : 0, nb = b->nterms;
    const symexp_term_t *ta = a ? a->terms : NULL, *tb = b->terms;
    scr_reserve(na + nb);
    scr_big_reserve(na + nb);
    symexp_term_t *r = scr_terms;
    size_t i = 0, j = 0, n = 0;
    while (i < na || j < nb) {
        int c = (i == na) ? 1 : (j == nb) ? -1 : term_cmp(&ta[i], &tb[j]);
        if (c < 0) {
            r[n] = ta[i];
            symexp_coef_get(a, i, scr_big[n]);
            n++;
            i++;
        }
        else if (c > 0) {
            r[n] = tb[j];
            symexp_coef_get(b, j, scr_big[n]);
            if (sub) {
                mpz_neg(scr_big[n], scr_big[n]);
            }
            n++;
            j++;
        }
        else {
            symexp_coef_get(a, i, scr_big[n]);
            symexp_coef_get(b, j, scr_tmp);
            if (sub) {
                mpz_sub(scr_big[n], scr_big[n], scr_tmp);
            }
            else {
                mpz_add(scr_big[n], scr_big[n], scr_tmp);
            }
            if (mpz_sgn(scr_big[n]) != 0) {
                r[n] = ta[i];
                n++;
            }
            i++;
            j++;
        }
    }
    return n;
}

symexp_t* symexp_op(symexp_t *a, symexp_t *b, symexp_op_t op)
{
    // Case: NULL + NULL, NULL - NULL, a + NULL, a - NULL
    if (b == NULL) {
        return a;
    }
    // Case: NULL + b
    if (a == NULL && op == SYMEXP_ADD) {
        return b;
    }

    bool sub = (op == SYMEXP_SUB);
    size_t n;
    if ((a == NULL || !is_big(a)) && !is_big(b) && op_small(a, b, sub, &n)) {
        // Check if cannot be reduced to NULL
        return n ? intern_small(scr_terms, n) : NULL;
    }
    n = op_big(a, b, sub);
    return n ? intern_big(scr_terms, scr_big, n) : NULL;
}

bool symexp_is_first_var_marked(const symexp_t *e, const bool *is_zero)
{
    return is_zero[e->terms[0].var];   /* an expression has at least one term */
}

/* end of "symexp.c" */
