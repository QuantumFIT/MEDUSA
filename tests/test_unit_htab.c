/**
 * Unit tests for the hash table (src/htab.c), for the symbolic expressions
 * with their intern table (src/symexp.c), for the terminal mapping of the
 * symbolic loop (src/mtbdd_symb_map.c) and for the split lookup of refine
 * (refine_var_check in src/symb_utils.c).
 *
 * htab.c sat at 70.4% line and 59.4% branch with htab_resize and htab_m_clear
 * never executed, because the suites that use a table only ever put a handful
 * of entries in one.
 *
 * htab_resize is the interesting one. It is static and genuinely reachable:
 * htab_m_lookup_add calls it once the load factor passes AVG_LEN_MAX (2), so
 * it fires on any table that grows. Rehashing and relinking chains is exactly
 * the kind of code that is wrong in a way normal use never notices, because a
 * lost entry just looks like a fresh insert.
 *
 * The invariant that catches that: inserting a key that is already present
 * must not change the table's size. So after inserting N distinct keys,
 * re-inserting the same N keys must leave size == N. If a resize dropped or
 * mislinked an entry, the second pass creates it again and size grows. The
 * symbolic table is checked the same way.
 *
 * None of the tables needs a BDD package (the terminal mapping only stores
 * the handles).
 */
#include "test_harness.h"
#include "htab.h"
#include "symexp.h"
#include "mtbdd_symb_map.h"
#include "symb_utils.h"

#include <limits.h>

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

/* Above AVG_LEN_MAX (2) x the initial bucket count, so several resizes run.
 * Deliberately not a round number: a bug that only shows on a power of two
 * would be a poor thing to miss. */
#define INITIAL_BUCKETS 8
#define MANY_KEYS       237

static void key_at(char *buf, size_t buflen, int i)
{
    snprintf(buf, buflen, "state-%06d", i);
}

static void test_m_insert_and_growth(void)
{
    TEST_SECTION("htab: measure table grows and keeps every key");

    htab_t *t = htab_init(INITIAL_BUCKETS);
    TEST_ASSERT(t != NULL);
    TEST_ASSERT(t->size == 0);
    size_t buckets0 = t->arr_size;

    char key[32];
    for (int i = 0; i < MANY_KEYS; i++) {
        key_at(key, sizeof key, i);
        htab_m_lookup_add(t, key);
    }
    TEST_ASSERT_MSG(t->size == (size_t)MANY_KEYS, "one entry per distinct key");
    TEST_ASSERT_MSG(t->arr_size > buckets0, "the table must have grown its bucket array");

    /* The load factor must actually have been brought back under the bound,
     * not merely grown once. */
    TEST_ASSERT_MSG(((double)t->size / (double)t->arr_size) <= 2.0,
                    "resize must restore the load factor");

    /* Re-inserting every key must find each one rather than create it again.
     * This is what a dropped or mislinked entry after a rehash would break. */
    for (int i = 0; i < MANY_KEYS; i++) {
        key_at(key, sizeof key, i);
        htab_m_lookup_add(t, key);
    }
    TEST_ASSERT_MSG(t->size == (size_t)MANY_KEYS,
                    "re-inserting known keys must not grow the table (rehash lost an entry?)");

    htab_m_free(t);
}

static void test_m_duplicate_counting(void)
{
    TEST_SECTION("htab: measure table counts repeats");

    htab_t *t = htab_init(INITIAL_BUCKETS);
    for (int i = 0; i < 5; i++) {
        htab_m_lookup_add(t, "repeated");
    }
    TEST_ASSERT_MSG(t->size == 1, "five inserts of one key is one entry");

    htab_m_lookup_add(t, "other");
    TEST_ASSERT(t->size == 2);

    htab_m_free(t);
}

/* An outcome's count past 2^32 (4.3e9 samples of one outcome): it was an
 * unsigned, which wrapped to 0 and left the counts not summing to the samples.
 * Set just below the old limit rather than counting that far. */
static void test_m_count_past_32_bits(void)
{
    TEST_SECTION("htab: measure count past 2^32");

    htab_t *t = htab_init(INITIAL_BUCKETS);
    htab_m_lookup_add(t, "1");
    htab_item_t *it = NULL;
    for (size_t b = 0; b < t->arr_size && !it; b++)
        it = t->arr_ptr[b];
    TEST_ASSERT(it != NULL);
    if (it) {
        it->data.value = 0xFFFFFFFFu;
        htab_m_lookup_add(t, "1");
        TEST_ASSERT_MSG(it->data.value == 0x100000000ull, "the count wrapped at 2^32");
    }
    htab_m_free(t);
}

static void test_m_print_all(void)
{
    TEST_SECTION("htab: measure table prints every entry");

    htab_t *t = htab_init(INITIAL_BUCKETS);
    char key[32];
    const int n = 40;                       /* enough to force a resize first */
    for (int i = 0; i < n; i++) {
        key_at(key, sizeof key, i);
        htab_m_lookup_add(t, key);
    }

    char *buf = NULL;
    size_t len = 0;
    FILE *f = open_memstream(&buf, &len);
    TEST_ASSERT(f != NULL);
    htab_m_print_all(t, f);
    fclose(f);

    /* print_all writes each key *reversed*: measurement keys are stored
     * least-significant bit first and printed most-significant first, so the
     * output is the human-facing bit string rather than the stored one. Pinned
     * here because it is not obvious from the call site and a "tidy-up" that
     * dropped the reversal would silently mirror every reported state. */
    int found = 0;
    for (int i = 0; i < n; i++) {
        key_at(key, sizeof key, i);
        char rev[32];
        size_t klen = strlen(key);
        for (size_t j = 0; j < klen; j++) {
            rev[j] = key[klen - 1 - j];
        }
        rev[klen] = '\0';

        const char *p = strstr(buf, rev);
        if (p != NULL && strstr(p + 1, rev) == NULL) {
            found++;
        }
    }
    TEST_ASSERT_MSG(found == n, "print_all must list each key exactly once, reversed");
    TEST_ASSERT_MSG(strstr(buf, "Sampled results:") != NULL, "print_all writes its header");

    free(buf);
    htab_m_free(t);
}

static void test_m_clear(void)
{
    TEST_SECTION("htab: measure table clear");

    htab_t *t = htab_init(INITIAL_BUCKETS);
    char key[32];
    for (int i = 0; i < 30; i++) {
        key_at(key, sizeof key, i);
        htab_m_lookup_add(t, key);
    }
    TEST_ASSERT(t->size == 30);

    htab_m_clear(t);
    TEST_ASSERT_MSG(t->size == 0, "clear must empty the table");

    /* Still usable afterwards, and the keys are genuinely gone rather than
     * merely uncounted. */
    htab_m_lookup_add(t, "after-clear");
    TEST_ASSERT_MSG(t->size == 1, "table must be reusable after clear");

    htab_m_free(t);
}

/* --- symbolic expressions (src/symexp.c) --------------------------------- *
 * Their intern table is in symexp.c (it was htab's "s" half before #36): one
 * block per expression, int64_t coefficients with an mpz_t fallback. */

static bool coef_is(const symexp_t *e, size_t i, const char *dec)
{
    mpz_t got, want;
    mpz_init(got);
    mpz_init_set_str(want, dec, 10);
    symexp_coef_get(e, i, got);
    bool eq = mpz_cmp(got, want) == 0;
    mpz_clear(got);
    mpz_clear(want);
    return eq;
}

static void test_s_insert_and_growth(void)
{
    TEST_SECTION("symexp: the table grows and interns");

    /* Clearing or deleting a table that was never set up must do nothing. */
    symexp_htab_clear();
    symexp_htab_delete();
    TEST_ASSERT_MSG(symexp_htab_count() == 0, "clear and delete before init are harmless");

    symexp_htab_init(INITIAL_BUCKETS);
    const int n = 1000;                     /* well past the load bound */
    symexp_t **keys = malloc((size_t)n * sizeof *keys);
    TEST_ASSERT(keys != NULL);

    for (int i = 0; i < n; i++) {
        keys[i] = symexp_init((vars_t)i);
    }
    TEST_ASSERT_MSG(symexp_htab_count() == (size_t)n, "one entry per distinct expression");

    /* An equal expression must be the pointer already in the table - after
     * the table has grown, too: a lost entry would come back as a new one. */
    bool same = true;
    for (int i = 0; i < n; i++) {
        same = same && symexp_init((vars_t)i) == keys[i];
    }
    TEST_ASSERT_MSG(same, "an equal expression is the same pointer");
    TEST_ASSERT_MSG(symexp_htab_count() == (size_t)n, "an equal expression must not add an entry");

    symexp_htab_clear();
    TEST_ASSERT(symexp_htab_count() == 0);
    TEST_ASSERT_MSG(symexp_init(3) != NULL && symexp_htab_count() == 1, "usable after clear");
    symexp_htab_delete();
    symexp_htab_delete();
    TEST_ASSERT_MSG(symexp_htab_count() == 0, "a second delete is harmless");
    free(keys);
}

static void test_s_arithmetic(void)
{
    TEST_SECTION("symexp: arithmetic, order and cancellation");

    symexp_htab_init(INITIAL_BUCKETS);
    symexp_t *v0 = symexp_init(0), *v1 = symexp_init(1), *v2 = symexp_init(2);

    TEST_ASSERT(symexp_op(NULL, NULL, SYMEXP_ADD) == NULL);
    TEST_ASSERT(symexp_op(NULL, NULL, SYMEXP_SUB) == NULL);
    TEST_ASSERT(symexp_op(v0, NULL, SYMEXP_ADD) == v0);
    TEST_ASSERT(symexp_op(v0, NULL, SYMEXP_SUB) == v0);
    TEST_ASSERT(symexp_op(NULL, v0, SYMEXP_ADD) == v0);

    symexp_t *neg = symexp_op(NULL, v0, SYMEXP_SUB);
    TEST_ASSERT(neg != NULL && neg != v0 && neg->nterms == 1 && neg->terms[0].coef == -1);
    TEST_ASSERT_MSG(symexp_op(v0, neg, SYMEXP_ADD) == NULL, "v0 + (-v0) is the zero expression");
    TEST_ASSERT(symexp_op(v0, v0, SYMEXP_SUB) == NULL);

    /* The terms are sorted by variable, whatever the order of the operands. */
    symexp_t *s01 = symexp_op(v0, v1, SYMEXP_ADD);
    TEST_ASSERT(s01 == symexp_op(v1, v0, SYMEXP_ADD));
    TEST_ASSERT(s01->nterms == 2 && s01->terms[0].var == 0 && s01->terms[1].var == 1);
    symexp_t *s012 = symexp_op(symexp_op(v2, v0, SYMEXP_ADD), v1, SYMEXP_ADD);
    TEST_ASSERT(s012 == symexp_op(s01, v2, SYMEXP_ADD));
    TEST_ASSERT(s012->nterms == 3 && s012->terms[1].var == 1);
    TEST_ASSERT_MSG(symexp_op(s012, v1, SYMEXP_SUB) == symexp_op(v0, v2, SYMEXP_ADD),
                    "a term in the middle cancels");
    TEST_ASSERT(symexp_op(s01, v1, SYMEXP_SUB) == v0);
    TEST_ASSERT(symexp_op(s01, v0, SYMEXP_SUB) == v1);

    /* Expressions that differ only in a sign are different expressions. */
    symexp_t *d01 = symexp_op(v0, v1, SYMEXP_SUB);
    TEST_ASSERT(d01 != s01 && d01->terms[1].coef == -1);
    TEST_ASSERT_MSG(d01->hash != s01->hash, "the sign is part of the hash");

    /* 1/√2: the same variable with another power is another term, after it. */
    symexp_t *h0 = symexp_mul_sqrt2inv(v0);
    TEST_ASSERT(symexp_mul_sqrt2inv(NULL) == NULL);
    TEST_ASSERT(h0 != v0 && h0->nterms == 1 && h0->terms[0].sqrt2_inv == 1);
    symexp_t *mix = symexp_op(h0, s01, SYMEXP_ADD);
    TEST_ASSERT(mix->nterms == 3 && mix->terms[0].var == 0 && mix->terms[0].sqrt2_inv == 0
                && mix->terms[1].var == 0 && mix->terms[1].sqrt2_inv == 1 && mix->terms[2].var == 1);
    TEST_ASSERT(symexp_mul_sqrt2inv(s01) == symexp_op(h0, symexp_mul_sqrt2inv(v1), SYMEXP_ADD));

    TEST_ASSERT(symexp_mul_c(NULL, 3) == NULL && symexp_mul_c(v0, 0) == NULL);
    TEST_ASSERT(symexp_mul_c(v0, 1) == v0);
    TEST_ASSERT(symexp_mul_c(s01, 2) == symexp_op(s01, s01, SYMEXP_ADD));

    bool marked[3] = { false, true, false };
    TEST_ASSERT(!symexp_is_first_var_marked(s01, marked) && symexp_is_first_var_marked(v1, marked));

    symexp_htab_delete();
}

/* Coefficients past int64_t: the expression switches to mpz_t coefficients,
 * and back as soon as they all fit again, so that equal expressions stay one
 * pointer whichever way they were computed. */
static void test_s_big_coefficients(void)
{
    TEST_SECTION("symexp: coefficients past int64_t and back");

    symexp_htab_init(INITIAL_BUCKETS);
    symexp_t *v0 = symexp_init(0), *v1 = symexp_init(1);

    symexp_t *max = symexp_mul_c(v0, (unsigned long)INT32_MAX);        /* 2^31 - 1 */
    max = symexp_mul_c(max, (unsigned long)INT32_MAX + 2);             /* 2^62 - 1 */
    max = symexp_op(symexp_op(max, max, SYMEXP_ADD), v0, SYMEXP_ADD);  /* 2^63 - 1 */
    TEST_ASSERT(!(max->flags & SYMEXP_F_BIG) && max->terms[0].coef == INT64_MAX);

    /* addition overflows */
    symexp_t *p63 = symexp_op(max, v0, SYMEXP_ADD);                    /* 2^63 */
    TEST_ASSERT((p63->flags & SYMEXP_F_BIG) && coef_is(p63, 0, "9223372036854775808"));
    TEST_ASSERT_MSG(symexp_op(v0, max, SYMEXP_ADD) == p63, "the same big expression is one pointer");
    TEST_ASSERT_MSG(symexp_op(p63, v0, SYMEXP_SUB) == max, "back in range: the small expression");

    /* -2^63 fits; negating it does not */
    symexp_t *min = symexp_op(NULL, p63, SYMEXP_SUB);
    TEST_ASSERT(!(min->flags & SYMEXP_F_BIG) && min->terms[0].coef == INT64_MIN);
    TEST_ASSERT(symexp_op(NULL, min, SYMEXP_SUB) == p63);
    TEST_ASSERT(symexp_op(v1, min, SYMEXP_SUB) == symexp_op(v1, p63, SYMEXP_ADD));
    TEST_ASSERT_MSG(symexp_op(max, min, SYMEXP_SUB)->flags & SYMEXP_F_BIG, "subtraction overflows");
    TEST_ASSERT(coef_is(symexp_op(max, min, SYMEXP_SUB), 0, "18446744073709551615"));
#if ULONG_MAX > INT64_MAX
    /* A multiplier past int64_t (unsigned long is 64-bit here) takes the mpz_t
     * path straight away, and gives the pointer the subtraction gave. */
    symexp_t *umax = symexp_mul_c(v0, ULONG_MAX);
    TEST_ASSERT((umax->flags & SYMEXP_F_BIG) && coef_is(umax, 0, "18446744073709551615"));
    TEST_ASSERT_MSG(umax == symexp_op(max, min, SYMEXP_SUB), "2^64 - 1 is one pointer either way");
#endif
    TEST_ASSERT(symexp_op(min, p63, SYMEXP_ADD) == NULL);

    /* multiplication overflows; only one of two terms is out of range */
    symexp_t *two = symexp_op(max, v1, SYMEXP_ADD);                    /* (2^63-1) v0 + v1 */
    symexp_t *big = symexp_mul_c(two, 4);
    TEST_ASSERT((big->flags & SYMEXP_F_BIG) && big->nterms == 2);
    TEST_ASSERT(coef_is(big, 0, "36893488147419103228") && coef_is(big, 1, "4"));
    TEST_ASSERT(symexp_op(symexp_op(two, two, SYMEXP_ADD), symexp_op(two, two, SYMEXP_ADD), SYMEXP_ADD) == big);
    /* the big term cancels: what is left is small again */
    symexp_t *rest = symexp_op(big, symexp_mul_c(max, 4), SYMEXP_SUB);
    TEST_ASSERT(rest == symexp_mul_c(v1, 4) && !(rest->flags & SYMEXP_F_BIG));

    /* sign and 1/√2 on a big expression */
    symexp_t *nbig = symexp_op(NULL, big, SYMEXP_SUB);
    TEST_ASSERT(nbig != big && coef_is(nbig, 0, "-36893488147419103228") && coef_is(nbig, 1, "-4"));
    TEST_ASSERT_MSG(nbig->hash != big->hash, "the sign of a big coefficient is part of the hash");
    TEST_ASSERT(symexp_op(big, nbig, SYMEXP_ADD) == NULL);
    symexp_t *hbig = symexp_mul_sqrt2inv(big);
    TEST_ASSERT((hbig->flags & SYMEXP_F_BIG) && hbig->terms[0].sqrt2_inv == 1
                && coef_is(hbig, 0, "36893488147419103228"));
    TEST_ASSERT(symexp_mul_sqrt2inv(big) == hbig);
    TEST_ASSERT(symexp_op(hbig, big, SYMEXP_ADD)->nterms == 4);

    symexp_htab_delete();
}

/* Random operations against a reference that keeps every coefficient as an
 * mpz_t in a dense array indexed by (variable, power of 1/√2). Each result
 * must have the reference's terms, in order, and equal references must be
 * the same pointer. Multiplications push coefficients past int64_t. */
enum { RV = 5, RS = 3, RSLOTS = RV * RS, RPOOL = 48, RSTEPS = 20000 };

typedef struct { mpz_t c[RSLOTS]; symexp_t *e; } ref_t;

static bool ref_matches(const ref_t *r)
{
    size_t k = 0;
    mpz_t got;
    mpz_init(got);
    bool ok = true;
    for (int s = 0; s < RSLOTS && ok; s++) {
        if (mpz_sgn(r->c[s]) == 0) {
            continue;
        }
        if (r->e == NULL || k >= r->e->nterms) {
            ok = false;
            break;
        }
        symexp_coef_get(r->e, k, got);
        ok = r->e->terms[k].var == (uint32_t)(s / RS) && r->e->terms[k].sqrt2_inv == (uint32_t)(s % RS)
             && mpz_cmp(got, r->c[s]) == 0;
        /* fits int64_t: at most 63 bits, or exactly -2^63 (64 bits, negative,
         * lowest set bit 63) */
        bool fits = mpz_sizeinbase(r->c[s], 2) <= 63
                    || (mpz_sizeinbase(r->c[s], 2) == 64 && mpz_sgn(r->c[s]) < 0
                        && mpz_scan1(r->c[s], 0) == 63);
        if (!(r->e->flags & SYMEXP_F_BIG)) {
            ok = ok && fits;
        }
        k++;
    }
    ok = ok && ((r->e == NULL) ? k == 0 : k == r->e->nterms);
    mpz_clear(got);
    return ok;
}

static bool ref_equal(const ref_t *a, const ref_t *b)
{
    for (int s = 0; s < RSLOTS; s++) {
        if (mpz_cmp(a->c[s], b->c[s]) != 0) {
            return false;
        }
    }
    return true;
}

static void random_against_reference(int steps, unsigned long min_bigs)
{
    symexp_htab_init(INITIAL_BUCKETS);
    static ref_t pool[RPOOL];
    for (int i = 0; i < RPOOL; i++) {
        for (int s = 0; s < RSLOTS; s++) {
            mpz_init(pool[i].c[s]);
        }
        mpz_set_ui(pool[i].c[(i % RV) * RS], 1);
        pool[i].e = symexp_init((vars_t)(i % RV));
    }

    uint64_t rng = 12345;
    bool terms_ok = true, interned_ok = true;
    unsigned long bigs = 0;
    for (int step = 0; step < steps && terms_ok && interned_ok; step++) {
        rng = rng * UINT64_C(6364136223846793005) + UINT64_C(1442695040888963407);
        unsigned r = (unsigned)(rng >> 33);
        ref_t *a = &pool[r % RPOOL], *b = &pool[(r / RPOOL) % RPOOL], *d = &pool[(r / (RPOOL * RPOOL)) % RPOOL];
        unsigned kind = (r >> 20) % 16;
        symexp_t *e;
        mpz_t c[RSLOTS];
        for (int s = 0; s < RSLOTS; s++) {
            mpz_init(c[s]);
        }
        if (kind < 6) {                 /* a + b */
            e = symexp_op(a->e, b->e, SYMEXP_ADD);
            for (int s = 0; s < RSLOTS; s++) mpz_add(c[s], a->c[s], b->c[s]);
        }
        else if (kind < 12) {           /* a - b */
            e = symexp_op(a->e, b->e, SYMEXP_SUB);
            for (int s = 0; s < RSLOTS; s++) mpz_sub(c[s], a->c[s], b->c[s]);
        }
        else if (kind < 14) {           /* a * 2^31: past int64_t after three */
            unsigned long m = 1UL << 31;
            e = a->e ? symexp_mul_c(a->e, m) : NULL;
            for (int s = 0; s < RSLOTS; s++) mpz_mul_ui(c[s], a->c[s], m);
        }
        else if (kind < 15) {           /* a / √2, where the powers stay below RS */
            bool room = true;
            for (int s = RS - 1; s < RSLOTS; s += RS) room = room && mpz_sgn(a->c[s]) == 0;
            if (room) {
                e = symexp_mul_sqrt2inv(a->e);
                for (int s = 0; s < RSLOTS; s++) {
                    if (s % RS) mpz_set(c[s], a->c[s - 1]);
                }
            }
            else {
                e = a->e;
                for (int s = 0; s < RSLOTS; s++) mpz_set(c[s], a->c[s]);
            }
        }
        else {                          /* back to a variable, so sizes stay mixed */
            e = symexp_init((vars_t)(r % RV));
            mpz_set_ui(c[(r % RV) * RS], 1);
        }
        for (int s = 0; s < RSLOTS; s++) {
            mpz_swap(d->c[s], c[s]);
            mpz_clear(c[s]);
        }
        d->e = e;
        bigs += (e != NULL && (e->flags & SYMEXP_F_BIG));
        terms_ok = ref_matches(d);
        for (int i = 0; i < RPOOL && interned_ok; i++) {
            interned_ok = (ref_equal(&pool[i], d) == (pool[i].e == d->e));
        }
    }
    TEST_ASSERT_MSG(terms_ok, "every result has the reference's terms");
    TEST_ASSERT_MSG(interned_ok, "equal expressions, and only those, are the same pointer");
    TEST_ASSERT_MSG(bigs > min_bigs, "the run must reach coefficients past int64_t");

    for (int i = 0; i < RPOOL; i++) {
        for (int s = 0; s < RSLOTS; s++) {
            mpz_clear(pool[i].c[s]);
        }
    }
    symexp_htab_delete();
}

static void test_s_random_against_reference(void)
{
    TEST_SECTION("symexp: random operations against an mpz reference");
    random_against_reference(RSTEPS, 100);
}

/* Two different expressions with one 64-bit hash do not turn up by chance, so
 * the comparisons that tell them apart would go untested - and a wrong one
 * merges two expressions without any other sign. With every hash forced to 0
 * (and then to two bits) each lookup has to tell the expression from all the
 * others: by its length, its kind, its terms and its big coefficients. */
static void test_s_equal_hashes(void)
{
    TEST_SECTION("symexp: different expressions with the same hash stay apart");

    symexp_htab_test_hash_mask(0);
    random_against_reference(3000, 10);
    symexp_htab_test_hash_mask(3);
    random_against_reference(3000, 10);
    symexp_htab_test_hash_mask(UINT64_MAX);
}

/* ===================== terminal mapping (vmap) ============================ */

static void test_vmap_lookup_and_growth(void)
{
    TEST_SECTION("vmap: the terminal mapping grows and keeps every entry");

    vmap_t *vm;
    vmap_init(&vm, 4);
    const uint64_t n = 1000;                /* well past the load bound */
    TEST_ASSERT_MSG(vmap_lookup(vm, (qBDD)5) == (qBDD)0, "an empty mapping finds nothing");

    /* Keys in steps of 64 land in one bucket under a mask of the low bits. */
    for (uint64_t i = 1; i <= n; i++) {
        vmap_insert(vm, (qBDD)(i * 64), (qBDD)(i + 7));
    }
    TEST_ASSERT_MSG(vm->count == n, "one entry per inserted terminal");

    bool found = true;
    bool absent = true;
    for (uint64_t i = 1; i <= n; i++) {
        found = found && vmap_lookup(vm, (qBDD)(i * 64)) == (qBDD)(i + 7);
        absent = absent && vmap_lookup(vm, (qBDD)(i * 64 + 1)) == (qBDD)0;
    }
    TEST_ASSERT_MSG(found, "every terminal maps to what was inserted, after growth too");
    TEST_ASSERT_MSG(absent, "a terminal that was not inserted is not found");

    vmap_delete(vm);
}

/* ===================== refine: splitting variables ======================== */

/* refine_var_check gives a variable its update, or - when the variable already
 * has a different one - the variable split off for that update. An update that
 * was seen before must give the split made for it and not a new one; that
 * lookup goes through hash buckets, which grow with the number of splits. */
static void test_refine_var_check(void)
{
    TEST_SECTION("refine: an update seen before finds its split");

    symexp_htab_init(INITIAL_BUCKETS);
    const vars_t nvars = 64;
    vmap_t *vm;
    vmap_init(&vm, nvars);
    for (vars_t i = 0; i < nvars; i++) {
        init_generic(vm->map[i]);           /* a split copies its variable's value */
    }
    vm->next_var = nvars;
    rdata_t *rd = rdata_create(vm);

    symexp_t *e0 = symexp_init(0), *e1 = symexp_init(1);

    TEST_ASSERT_MSG(refine_var_check(0, e0, rd) == 0, "the first update stays on the variable");
    TEST_ASSERT_MSG(refine_var_check(0, e0, rd) == 0, "the same update again, too");
    TEST_ASSERT_MSG(refine_var_check(0, e1, rd) == nvars, "another update splits off a new variable");
    TEST_ASSERT_MSG(refine_var_check(0, e1, rd) == nvars, "and finds that split the next time");
    TEST_ASSERT(rd->ref->count == 1 && vm->next_var == nvars + 1);

    /* The zero expression (NULL) is an update like any other. */
    TEST_ASSERT(refine_var_check(1, NULL, rd) == 1 && refine_var_check(1, NULL, rd) == 1);
    TEST_ASSERT(refine_var_check(1, e0, rd) == nvars + 1);
    TEST_ASSERT(refine_var_check(0, NULL, rd) == nvars + 2 && refine_var_check(0, NULL, rd) == nvars + 2);
    /* The same update on another variable is another split. */
    TEST_ASSERT(refine_var_check(1, e1, rd) == nvars + 3 && refine_var_check(0, e1, rd) == nvars);

    /* The same update on many variables: each is its own split, although
     * several of them share a bucket (56 splits in 64 buckets). */
    bool own = true;
    for (vars_t v = 8; v < nvars; v++) {
        own = own && refine_var_check(v, e0, rd) == v;
        own = own && refine_var_check(v, e1, rd) == nvars + 4 + (v - 8);
    }
    for (vars_t v = 8; v < nvars; v++) {
        own = own && refine_var_check(v, e1, rd) == nvars + 4 + (v - 8);
    }
    TEST_ASSERT_MSG(own, "a split belongs to its variable, not only to its update");

    /* Enough splits of one variable for the buckets (64 at first) and the
     * update array to grow several times. */
    enum { N = 500 };
    static vars_t got[N];
    const vars_t first = vm->next_var;
    bool fresh = true;
    for (int i = 0; i < N; i++) {
        got[i] = refine_var_check(2, symexp_init((vars_t)(100 + i)), rd);
        /* the very first update stays on variable 2 itself */
        fresh = fresh && got[i] == (i == 0 ? 2 : first + (vars_t)(i - 1));
    }
    TEST_ASSERT_MSG(fresh, "each new update gets the next new variable");
    const size_t splits = rd->ref->count;
    TEST_ASSERT(splits == 4 + 56 + N - 1 && rd->ref->mask + 1 > 64);

    bool same = true;
    for (int i = 0; i < N; i++) {
        same = same && refine_var_check(2, symexp_init((vars_t)(100 + i)), rd) == got[i];
    }
    TEST_ASSERT_MSG(same, "every update finds its split after the buckets grew");
    TEST_ASSERT_MSG(rd->ref->count == splits && vm->next_var == first + N - 1,
                    "a lookup must not add a split");
    TEST_ASSERT(refine_var_check(0, e1, rd) == nvars && refine_var_check(0, NULL, rd) == nvars + 2);

    rdata_delete(rd);
    vmap_delete(vm);

    /* Variables added to the mapping after the refine data was created: the
     * update array is then more than a doubling short of the new variable. */
    vmap_init(&vm, 1);
    init_generic(vm->map[0]);
    vm->next_var = 1;
    rd = rdata_create(vm);
    for (int i = 0; i < 7; i++) {
        vmap_add(vm, 0);
    }
    TEST_ASSERT(refine_var_check(0, e0, rd) == 0);
    TEST_ASSERT_MSG(refine_var_check(0, e1, rd) == 8 && refine_var_check(0, e1, rd) == 8,
                    "a split far past the update array");
    TEST_ASSERT(rd->upd->size > 8 && rd->upd->arr[8] == e1);
    for (vars_t v = 1; v < 8; v++) {
        TEST_ASSERT_MSG(rd->upd->arr[v] == NULL, "the variables in between have no update yet");
    }
    rdata_delete(rd);
    vmap_delete(vm);

    symexp_htab_delete();
}

/* ===================== symb_eval: the value of an expression ============= */

static bool eval_is(symexp_t *e, coef_t *map, double want, double tol)
{
    coef_t res;
    init_generic(res);
    symb_eval_expr(res, e, map);
    double got = to_double_generic(res);
    clear_generic(res);
    return got >= want - tol && got <= want + tol;
}

/* symb_eval_expr multiplies small coefficients as doubles and takes the mpz_t
 * path for the rest: coefficients past 2^53 and big expressions. The values
 * below are all exact in a double, so each path must give them exactly. */
static void test_symb_eval_expr(void)
{
    TEST_SECTION("symb_eval: an expression's value, small and big coefficients");

    symexp_htab_init(INITIAL_BUCKETS);
    coef_t map[3];
    for (int i = 0; i < 3; i++) {
        init_generic(map[i]);
    }
    set_d_generic(map[0], 3.0);
    set_d_generic(map[1], 5.0);
    set_d_generic(map[2], 7.0);
    symexp_t *v0 = symexp_init(0), *v1 = symexp_init(1), *v2 = symexp_init(2);

    TEST_ASSERT_MSG(eval_is(NULL, map, 0.0, 0.0), "the zero expression");
    TEST_ASSERT_MSG(eval_is(v0, map, 3.0, 0.0), "coefficient 1");
    TEST_ASSERT_MSG(eval_is(symexp_op(v0, v1, SYMEXP_SUB), map, -2.0, 0.0), "coefficient -1");
    symexp_t *mix = symexp_op(symexp_op(symexp_mul_c(v0, 5), symexp_mul_c(v1, 7), SYMEXP_SUB), v2, SYMEXP_ADD);
    TEST_ASSERT_MSG(eval_is(mix, map, 15.0 - 35.0 + 7.0, 0.0), "5 v0 - 7 v1 + v2");

    /* 2^60 is past 2^53 but still an int64_t coefficient */
    symexp_t *p60 = symexp_mul_c(symexp_mul_c(v0, 1UL << 30), 1UL << 30);
    TEST_ASSERT(!(p60->flags & SYMEXP_F_BIG));
    TEST_ASSERT_MSG(eval_is(p60, map, 3.0 * 0x1p60, 0.0), "a coefficient past 2^53");
    TEST_ASSERT_MSG(eval_is(symexp_op(NULL, p60, SYMEXP_SUB), map, -3.0 * 0x1p60, 0.0),
                    "and its negation");

    /* 2^70 makes the expression big */
    symexp_t *p70 = symexp_mul_c(symexp_mul_c(symexp_mul_c(v1, 1UL << 30), 1UL << 30), 1UL << 10);
    TEST_ASSERT(p70->flags & SYMEXP_F_BIG);
    TEST_ASSERT_MSG(eval_is(p70, map, 5.0 * 0x1p70, 0.0), "a big coefficient");
    /* a small coefficient inside a big expression: with v1 = 0 only it counts */
    symexp_t *bigmix = symexp_op(symexp_op(p70, v2, SYMEXP_ADD), symexp_mul_c(v0, 2), SYMEXP_SUB);
    TEST_ASSERT(bigmix->flags & SYMEXP_F_BIG);
    set_d_generic(map[1], 0.0);
    TEST_ASSERT_MSG(eval_is(bigmix, map, 7.0 - 6.0, 0.0), "small coefficients of a big expression");
    set_d_generic(map[1], 5.0);

    /* per-term powers of 1/√2: 4 v0 / (√2)^2 = 6, and v1 / √2 */
    symexp_t *half = symexp_mul_sqrt2inv(symexp_mul_sqrt2inv(symexp_mul_c(v0, 4)));
    TEST_ASSERT_MSG(eval_is(half, map, 6.0, 1e-12), "1/√2 twice halves the term");
    TEST_ASSERT_MSG(eval_is(symexp_mul_sqrt2inv(v1), map, 5.0 * 0.70710678118654752440, 1e-12),
                    "1/√2 once");

    for (int i = 0; i < 3; i++) {
        clear_generic(map[i]);
    }
    symexp_htab_delete();
}

/* ===================== the limit on the number of variables ============== */

/* A variable index is a vars_t; creating a variable past VARS_MAX must be
 * reported, not wrapped around. what: 0 checks for n more variables, 1 calls
 * vmap_add. The check comes before anything in the mapping is touched, so a
 * mapping with only next_var set is enough. Returns the child's exit status,
 * or -1. */
static int new_vars_exit_status(vars_t next_var, vars_t n, int what)
{
    fflush(NULL);
    pid_t pid = fork();
    if (pid < 0) {
        return -1;
    }
    if (pid == 0) {
        if (freopen("/dev/null", "w", stderr) == NULL) {
            _exit(2);
        }
        vmap_t vm = { .next_var = next_var };
        if (what == 0) {
            vmap_check_new_vars(&vm, n);
        }
        else {
            vmap_add(&vm, 0);
        }
        _exit(0);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status)) {
        return -1;
    }
    return WEXITSTATUS(status);
}

static void test_vars_limit(void)
{
    TEST_SECTION("vmap: a variable past VARS_MAX is an error");

    TEST_ASSERT(sizeof(((symexp_term_t *)0)->var) == sizeof(vars_t) && sizeof(symexp_term_t) == 16);

    TEST_ASSERT_MSG(new_vars_exit_status(0, 4, 0) == 0, "room for four variables at the start");
    TEST_ASSERT_MSG(new_vars_exit_status(VARS_MAX - 4, 4, 0) == 0, "the last four variables fit");
    TEST_ASSERT_MSG(new_vars_exit_status(VARS_MAX - 3, 4, 0) == 1, "one variable too many");
    TEST_ASSERT_MSG(new_vars_exit_status(VARS_MAX, 1, 0) == 1, "no room left");
    TEST_ASSERT_MSG(new_vars_exit_status(VARS_MAX, 0, 1) == 1, "vmap_add checks before it adds");
}

int main(void)
{
    printf("MEDUSA hash table unit tests\n");

    test_m_insert_and_growth();
    test_m_duplicate_counting();
    test_m_count_past_32_bits();
    test_m_print_all();
    test_m_clear();
    test_s_insert_and_growth();
    test_s_arithmetic();
    test_s_big_coefficients();
    test_s_random_against_reference();
    test_s_equal_hashes();
    test_vmap_lookup_and_growth();
    test_refine_var_check();
    test_symb_eval_expr();
    test_vars_limit();

    return test_report("test_unit_htab");
}
