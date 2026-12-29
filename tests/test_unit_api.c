/**
 * @file test_unit_api.c
 * Unit / integration tests for MoToBuddy backend API:
 * leaf ownership, protect/unprotect, apply free-of-unused, gates, circuits.
 */
#include "test_harness.h"

#include "interface.h"
#include "gates.h"
#include "mtbdd.h"
#include "kernel.h" /* bddnodes[].refcou for protect checks */
#include "terminal.h" /* CUSTOMFREE / freefun registration */
#include "medusa_mem_track.h"
#include "qparam.h"
#include "symexp.h"
#include "norm_track.h"
#include "sim.h"
#include "error.h"

#include <stdint.h>
#include <sys/types.h>
#include <sys/wait.h>

/* Complete the opaque leaf layout used by LEAF_BACKEND_DOUBLES (must match
 * leaf_reim_double.c). Needed only for constructing/inspecting leaves in tests. */
struct LEAF_TYPE_IMPL {
    leaf_primitive_t re;
    leaf_primitive_t im;
};

/*
 * Tolerance floor for the leaf representation.
 *
 * The literals at the comparison sites below (1e-6 down to 1e-12) are
 * unsatisfiable in single precision. FLT_EPSILON is 1.19e-7, so a probability
 * near 1.0 cannot be resolved any finer than that; a norm summed over as few as
 * sixteen terminals was measured 2e-6 away from 1.0, and widening a float
 * amplitude of 0.3 back to double lands about 1.2e-8 out. None of that is a
 * fault - it is what the type can represent - so the comparisons are floored per
 * leaf type rather than loosened for every type.
 *
 * For double and wider the floor is zero and the literals apply unchanged: 1e-12
 * is still some four thousand times DBL_EPSILON, so there is ample headroom.
 */
#if LEAF_FLOAT_TYPE == LEAF_TYPE_FLOAT
#define UNIT_EPS_FLOOR 1e-4
#else
#define UNIT_EPS_FLOOR 0.0
#endif
#define UNIT_EPS(e) ((e) > (UNIT_EPS_FLOOR) ? (e) : (UNIT_EPS_FLOOR))

/* -------------------------------------------------------------------------- */
/* Helpers                                                                    */
/* -------------------------------------------------------------------------- */

static LEAF_TYPE make_leaf(double re, double im) {
    LEAF_TYPE leaf;
    leaf.pImpl = malloc(sizeof(LEAF_TYPE_IMPL));
    if (!leaf.pImpl) abort();
    init_generic(leaf.pImpl->re);
    init_generic(leaf.pImpl->im);
    set_d_generic(leaf.pImpl->re, re);
    set_d_generic(leaf.pImpl->im, im);
    return leaf;
}

static LEAF_TYPE *heap_leaf(double re, double im) {
    LEAF_TYPE *p = malloc(sizeof(LEAF_TYPE));
    if (!p) abort();
    *p = make_leaf(re, im);
    return p;
}

static unsigned refcount(qBDD n) {
    if (n < 0 || n >= bddnodesize) return 0;
    return bddnodes[n].refcou;
}

static void destroy_owned_leaf(LEAF_TYPE *leaf);

static void setup_pkg(void) {
    initPackage(0, 0, 0);
    test_silence_gbc();
}

static void test_init_package_sizes(void) {
    TEST_SECTION("initPackage honors node/cache/var sizes");

    initPackage(2048, 4096, 8);
    test_silence_gbc();

    bddStat st;
    bdd_stats(&st);
    TEST_ASSERT_MSG(st.varnum == 8, "varNum should be 8");
    TEST_ASSERT_MSG(st.cachesize == 2048, "cacheSize should be 2048");
    TEST_ASSERT_MSG(st.nodenum >= 4096, "node table should be at least nodeSize");
    freePackage();

    initPackage(0, 0, 0);
    test_silence_gbc();
    bdd_stats(&st);
    TEST_ASSERT_MSG(st.varnum == 1, "0 varNum defaults to 1");
    TEST_ASSERT_MSG(st.cachesize == 10000, "0 cacheSize defaults to 10000");
    TEST_ASSERT_MSG(st.nodenum >= 10000, "0 nodeSize defaults to 10000");
    freePackage();
}

static void test_leaf_print_prob(void) {
    TEST_SECTION("setLeafPrintProb prints |z|^2");

    setup_pkg();
    LEAF_TYPE *p = heap_leaf(0.5, 0.0);
    char buf[64];

    setLeafPrintProb(true);
    char *s = terminal_to_str_generic(p, buf, sizeof buf);
    TEST_ASSERT(s != NULL);
    TEST_ASSERT_NEAR(strtod(s, NULL), 0.25, UNIT_EPS(1e-6));
    TEST_ASSERT(strchr(s, 'i') == NULL);

    setLeafPrintProb(false);
    s = terminal_to_str_generic(p, buf, sizeof buf);
    TEST_ASSERT(s != NULL);
    TEST_ASSERT(strchr(s, 'i') != NULL);

    destroy_owned_leaf(p);
    free(p);
    freePackage();
}

/* -------------------------------------------------------------------------- */
/* Leaf ownership / free-of-unused regression                                 */
/* -------------------------------------------------------------------------- */

static void test_leaf_add_does_not_alias(void) {
    TEST_SECTION("leaf addLeaf/subLeaf clone on NULL operand");

    LEAF_TYPE a = make_leaf(1.0, 2.0);
    LEAF_TYPE z = { .pImpl = NULL };

    LEAF_TYPE r1 = addLeaf(z, a);
    TEST_ASSERT(r1.pImpl != NULL);
    TEST_ASSERT_MSG(r1.pImpl != a.pImpl,
        "addLeaf(NULL,a) must clone - aliasing breaks MoToBuddy free-of-unused");
    TEST_ASSERT_NEAR(to_double_generic(r1.pImpl->re), 1.0, UNIT_EPS(1e-12));
    TEST_ASSERT_NEAR(to_double_generic(r1.pImpl->im), 2.0, UNIT_EPS(1e-12));

    /* Simulate MoToBuddy apply path: free unused equal result */
    LEAF_TYPE *wrap = malloc(sizeof(LEAF_TYPE));
    wrap->pImpl = r1.pImpl;
    freePimpl(wrap);
    free(wrap);

    /* Original must still be intact */
    TEST_ASSERT_NEAR(to_double_generic(a.pImpl->re), 1.0, UNIT_EPS(1e-12));
    TEST_ASSERT_NEAR(to_double_generic(a.pImpl->im), 2.0, UNIT_EPS(1e-12));

    LEAF_TYPE r2 = subLeaf(a, z);
    TEST_ASSERT(r2.pImpl != a.pImpl);

    LEAF_TYPE *wrap2 = malloc(sizeof(LEAF_TYPE));
    wrap2->pImpl = r2.pImpl;
    freePimpl(wrap2);
    free(wrap2);

    clear_generic(a.pImpl->re);
    clear_generic(a.pImpl->im);
    free(a.pImpl);
}

static void test_apply_free_unused_preserves_terminals(void) {
    TEST_SECTION("apply free-of-unused does not corrupt live terminals");

    setup_pkg();
    qBDD circ;
    circuit_init_interface(&circ, 1);

    /* |0> --H--> equal superposition; forces addLeafS/subLeafS with false branches */
    gate_h(&circ, 0);
    forceGC();

    TEST_ASSERT(qBDD_isInternal(circ) || qBDD_isTerminal(circ));
    double p = PROB_TO_D(qBDD_total_prob(circ, 1));
    /* After H on |0>, amplitudes are 1/sqrt(2); total prob ~ 1 */
    TEST_ASSERT_NEAR(p, 1.0, UNIT_EPS(1e-9));

    /* Apply again: results equal to existing leaves must free clones only */
    gate_h(&circ, 0);
    forceGC();
    p = PROB_TO_D(qBDD_total_prob(circ, 1));
    TEST_ASSERT_NEAR(p, 1.0, UNIT_EPS(1e-9));

    /* Read a terminal value after GC - must not be freed-as-unused */
    qBDD walk = circ;
    while (qBDD_isInternal(walk))
        walk = qBDD_getLow(walk);
    if (qBDD_isTerminal(walk) && !qBDD_isFalse(walk)) {
        LEAF_TYPE v = qBDD_getTerminalValue(walk);
        TEST_ASSERT(v.pImpl != NULL);
        double mag2 = to_double_generic(v.pImpl->re) * to_double_generic(v.pImpl->re)
                    + to_double_generic(v.pImpl->im) * to_double_generic(v.pImpl->im);
        TEST_ASSERT(mag2 > 0.0);
    }

    qBDD_unprotect(circ);
    freePackage();
}

/* -------------------------------------------------------------------------- */
/* Protect / unprotect                                                        */
/* -------------------------------------------------------------------------- */

static void test_protect_unprotect_refcount(void) {
    TEST_SECTION("protect/unprotect reference counts");

    setup_pkg();
    qBDD circ;
    circuit_init_interface(&circ, 2);

    unsigned base = refcount(circ);
    TEST_ASSERT(base >= 1);

    qBDD_protect(circ);
    TEST_ASSERT(refcount(circ) == base + 1 || refcount(circ) == 0x3FF /* MAXREF */);

    qBDD_unprotect(circ);
    TEST_ASSERT(refcount(circ) == base || refcount(circ) == 0x3FF);

    qBDD old = circ;
    unsigned old_ref = refcount(old);
    gate_x(&circ, 0);
    /* gate_x protects res and unprotects old */
    TEST_ASSERT(circ != 0);
    TEST_ASSERT(refcount(circ) >= 1);

    /* After replace, old should not keep an extra protect from gate_x */
    if (old != circ && old_ref != 0x3FF) {
        TEST_ASSERT(refcount(old) <= old_ref);
    }

    qBDD_unprotect(circ);
    freePackage();
}

static void test_cnot_protect_balance(void) {
    TEST_SECTION("CNOT protect balance + norm");

    setup_pkg();
    qBDD circ;
    circuit_init_interface(&circ, 3);

    gate_h(&circ, 0);
    gate_cnot(&circ, 1, 0);
    forceGC();
    TEST_ASSERT_NEAR(PROB_TO_D(qBDD_total_prob(circ, 3)), 1.0, UNIT_EPS(1e-9));
    TEST_ASSERT(refcount(circ) >= 1);

    qBDD_unprotect(circ);
    freePackage();
}

/* Known bug fixed: Toffoli after H+CNOT must preserve total_prob == 1. */
#ifndef EXPECT_TOFFOLI_OK
#define EXPECT_TOFFOLI_OK 1
#endif

static void test_toffoli_norm_regression(void) {
    TEST_SECTION("Toffoli norm (H+CNOT+Toffoli GHZ)");

    setup_pkg();
    qBDD circ;
    circuit_init_interface(&circ, 3);

    gate_h(&circ, 0);
    gate_cnot(&circ, 1, 0);
    gate_toffoli(&circ, 2, 0, 1);
    forceGC();

    double p = PROB_TO_D(qBDD_total_prob(circ, 3));
#if EXPECT_TOFFOLI_OK
    TEST_ASSERT_NEAR(p, 1.0, UNIT_EPS(1e-9));
#else
    TEST_ASSERT_MSG(fabs((double)p - 0.5) < UNIT_EPS(1e-9) ||
                    fabs((double)p - 1.0) < UNIT_EPS(1e-9),
        "Toffoli total_prob neither 0.5 (known bug) nor 1.0 (fixed)");
    if (fabs((double)p - 1.0) < UNIT_EPS(1e-9)) {
        fprintf(stdout, "    NOTE: Toffoli norm looks fixed - set EXPECT_TOFFOLI_OK=1\n");
    } else {
        fprintf(stdout, "    KNOWN BUG: Toffoli total_prob=%g (expected 1.0)\n", (double)p);
    }
#endif

    qBDD_unprotect(circ);
    freePackage();
}

/* -------------------------------------------------------------------------- */
/* Gate / API correctness                                                     */
/* -------------------------------------------------------------------------- */

static void test_gates_norm_and_idempotence(void) {
    TEST_SECTION("gates preserve norm; X/X and H/H identity");

    setup_pkg();
    qBDD circ;
    circuit_init_interface(&circ, 2);

    TEST_ASSERT_NEAR(PROB_TO_D(qBDD_total_prob(circ, 2)), 1.0, UNIT_EPS(1e-9));

    gate_x(&circ, 0);
    TEST_ASSERT_NEAR(PROB_TO_D(qBDD_total_prob(circ, 2)), 1.0, UNIT_EPS(1e-9));
    gate_x(&circ, 0);
    TEST_ASSERT_NEAR(PROB_TO_D(qBDD_total_prob(circ, 2)), 1.0, UNIT_EPS(1e-9));

    gate_z(&circ, 0);
    gate_z(&circ, 0);
    TEST_ASSERT_NEAR(PROB_TO_D(qBDD_total_prob(circ, 2)), 1.0, UNIT_EPS(1e-9));

    gate_y(&circ, 1);
    gate_y(&circ, 1);
    TEST_ASSERT_NEAR(PROB_TO_D(qBDD_total_prob(circ, 2)), 1.0, UNIT_EPS(1e-9));

    gate_h(&circ, 0);
    gate_h(&circ, 0);
    TEST_ASSERT_NEAR(PROB_TO_D(qBDD_total_prob(circ, 2)), 1.0, UNIT_EPS(1e-9));

    gate_s(&circ, 0);
    gate_s(&circ, 0);
    gate_s(&circ, 0);
    gate_s(&circ, 0); /* S^4 = I */
    TEST_ASSERT_NEAR(PROB_TO_D(qBDD_total_prob(circ, 2)), 1.0, UNIT_EPS(1e-9));

    qBDD_unprotect(circ);
    freePackage();
}

static double test_basis_prob(qBDD t, const char *bits)
{
    while (!qBDD_isTerminal(t) && !qBDD_isFalse(t)) {
        uint32_t v = (uint32_t)qBDD_getVar(t);
        t = (bits[v] == '1') ? qBDD_getHigh(t) : qBDD_getLow(t);
    }
    if (qBDD_isFalse(t))
        return 0.0;
    return PROB_TO_D(qBDD_calculateProb(t));
}

static void test_x_flips_computational_basis(void) {
    TEST_SECTION("X actually flips |0> -> |1> (not a no-op)");

    setup_pkg();
    qBDD circ;
    circuit_init_interface(&circ, 2);

    TEST_ASSERT_NEAR(test_basis_prob(circ, "00"), 1.0, UNIT_EPS(1e-9));
    gate_x(&circ, 0);
    TEST_ASSERT_NEAR(test_basis_prob(circ, "10"), 1.0, UNIT_EPS(1e-9));
    TEST_ASSERT_NEAR(test_basis_prob(circ, "00"), 0.0, UNIT_EPS(1e-9));
    gate_x(&circ, 1);
    TEST_ASSERT_NEAR(test_basis_prob(circ, "11"), 1.0, UNIT_EPS(1e-9));
    gate_x(&circ, 0);
    TEST_ASSERT_NEAR(test_basis_prob(circ, "01"), 1.0, UNIT_EPS(1e-9));

    qBDD_unprotect(circ);
    freePackage();
}

static void test_grover_2q_marks_11(void) {
    TEST_SECTION("2-qubit Grover (classic gates) concentrates on |11>");

    setup_pkg();
    qBDD circ;
    circuit_init_interface(&circ, 2);

    gate_h(&circ, 0);
    gate_h(&circ, 1);
    gate_cz(&circ, 1, 0);
    gate_h(&circ, 0);
    gate_h(&circ, 1);
    gate_x(&circ, 0);
    gate_x(&circ, 1);
    gate_cz(&circ, 1, 0);
    gate_x(&circ, 0);
    gate_x(&circ, 1);
    gate_h(&circ, 0);
    gate_h(&circ, 1);

    TEST_ASSERT_NEAR(PROB_TO_D(qBDD_total_prob(circ, 2)), 1.0, UNIT_EPS(1e-9));
    TEST_ASSERT_MSG(test_basis_prob(circ, "11") > 0.9,
        "classic X/CZ Grover must amplify |11>");

    qBDD_unprotect(circ);
    freePackage();
}

static void test_bell_state(void) {
    TEST_SECTION("Bell state H+CNOT has total prob 1");

    setup_pkg();
    qBDD circ;
    circuit_init_interface(&circ, 2);

    gate_h(&circ, 0);
    gate_cnot(&circ, 1, 0);
    forceGC();

    TEST_ASSERT_NEAR(PROB_TO_D(qBDD_total_prob(circ, 2)), 1.0, UNIT_EPS(1e-9));
    TEST_ASSERT(qBDD_leafcount(circ) >= 1);

    qBDD_unprotect(circ);
    freePackage();
}

static void test_terminal_compare_and_maketerminal(void) {
    TEST_SECTION("terminal compare / maketerminal dedup");

    setup_pkg();

    LEAF_TYPE *a = heap_leaf(0.5, -0.25);
    LEAF_TYPE *b = heap_leaf(0.5, -0.25);
    LEAF_TYPE *c = heap_leaf(1.0, 0.0);

    TEST_ASSERT(terminal_compare_generic(a, b));
    TEST_ASSERT(!terminal_compare_generic(a, c));

    qBDD t1 = qBDD_maketerminal(qBDD_classicLType(), a);
    qBDD t2 = qBDD_maketerminal(qBDD_classicLType(), b);
    /* equal values must share the same terminal node; unused b is freed */
    TEST_ASSERT(t1 == t2);
    TEST_ASSERT(qBDD_isTerminal(t1));

    LEAF_TYPE v = qBDD_getTerminalValue(t1);
    TEST_ASSERT_NEAR(to_double_generic(v.pImpl->re), 0.5, UNIT_EPS(1e-12));

    qBDD t3 = qBDD_maketerminal(qBDD_classicLType(), c);
    TEST_ASSERT(t3 != t1);

    freePackage();
}

static void test_node_classification(void) {
    TEST_SECTION("node classification API");

    setup_pkg();
    qBDD circ;
    circuit_init_interface(&circ, 1);

    TEST_ASSERT(!qBDD_isFalse(circ));
    TEST_ASSERT(qBDD_isInternal(circ) || qBDD_isTerminal(circ));
    TEST_ASSERT(qBDD_isFalse(qBDD_false()));
    TEST_ASSERT(qBDD_isTerminal(qBDD_false()) || qBDD_isFalse(qBDD_false()));

    if (qBDD_isInternal(circ)) {
        qBDD lo = qBDD_getLow(circ);
        qBDD hi = qBDD_getHigh(circ);
        TEST_ASSERT(qBDD_isTerminal(lo) || qBDD_isFalse(lo) || qBDD_isInternal(lo));
        TEST_ASSERT(qBDD_isTerminal(hi) || qBDD_isFalse(hi) || qBDD_isInternal(hi));
        TEST_ASSERT(qBDD_getVar(circ) == 0);
    }

    qBDD_unprotect(circ);
    freePackage();
}

static void test_binary_apply_with_false(void) {
    TEST_SECTION("binary_apply with bdd_false (NULL leaf path)");

    setup_pkg();
    qBDD circ;
    circuit_init_interface(&circ, 1);

    /* Walk to the |1> leaf (false on |0> cube) and add with false */
    qBDD leaf = circ;
    while (qBDD_isInternal(leaf))
        leaf = qBDD_getHigh(leaf);

    qBDD_protect(leaf);
    qBDD sum = binary_apply(leaf, qBDD_false(), addLeaf);
    qBDD_protect(sum);
    forceGC();

    /* leaf + 0 == leaf (same terminal after dedup) */
    TEST_ASSERT(sum == leaf || (qBDD_isTerminal(sum) && qBDD_isTerminal(leaf)));
    if (qBDD_isTerminal(sum) && !qBDD_isFalse(sum)) {
        LEAF_TYPE v = qBDD_getTerminalValue(sum);
        TEST_ASSERT(v.pImpl != NULL);
        TEST_ASSERT_NEAR(to_double_generic(v.pImpl->re), 1.0, UNIT_EPS(1e-12));
    }

    qBDD_unprotect(sum);
    qBDD_unprotect(leaf);
    qBDD_unprotect(circ);
    freePackage();
}

/* -------------------------------------------------------------------------- */
/* Terminal memory handling                                                   */
/* -------------------------------------------------------------------------- */

/** MoToBuddy apply free-of-unused: freefun(result); free(result); */
static void buddy_free_unused_result(LEAF_TYPE *result_wrap) {
    freePimpl(result_wrap);
    free(result_wrap);
}

static LEAF_TYPE *wrap_owned(LEAF_TYPE leaf) {
    LEAF_TYPE *w = malloc(sizeof(LEAF_TYPE));
    if (!w) abort();
    w->pImpl = leaf.pImpl;
    return w;
}

static void destroy_owned_leaf(LEAF_TYPE *leaf) {
    if (!leaf || !leaf->pImpl) return;
    clear_generic(leaf->pImpl->re);
    clear_generic(leaf->pImpl->im);
    free(leaf->pImpl);
    leaf->pImpl = NULL;
}

static void test_freepimpl_registered_with_motobuddy(void) {
    TEST_SECTION("freePimpl is registered as classic terminal freefun");

    setup_pkg();
    size_t ty = qBDD_classicLType();
    TEST_ASSERT(mtbdd_terminal_functions_list != NULL);
    TEST_ASSERT_MSG(
        mtbdd_terminal_functions_list[ty].freefun == freePimpl,
        "lt_classic freefun must be freePimpl");

    /* Exercise real MoToBuddy equal-result path: freefun(result)+free(wrapper) */
    LEAF_TYPE *a = heap_leaf(7.0, 1.0);
    qBDD t = qBDD_maketerminal(qBDD_classicLType(), a);
    qBDD_protect(t);

    for (int i = 0; i < 64; i++) {
        qBDD same = binary_apply(t, qBDD_false(), addLeaf);
        TEST_ASSERT(same == t);
    }
    forceGC();
    LEAF_TYPE v = qBDD_getTerminalValue(t);
    TEST_ASSERT(v.pImpl != NULL);
    TEST_ASSERT_NEAR(to_double_generic(v.pImpl->re), 7.0, UNIT_EPS(1e-12));

    qBDD_unprotect(t);
    freePackage();
}

static void test_motobuddy_freepimpl_frees_unused_pimpl(void) {
    TEST_SECTION("MoToBuddy freefun frees unused pImpl (counter)");

    setup_pkg();
    medusa_mem_reset();

    LEAF_TYPE *a = heap_leaf(1.0, 0.0);
    /* heap_leaf bypasses allocPimpl counters - note manually for the stored one */
    medusa_mem_note_pimpl_alloc();
    qBDD t = qBDD_maketerminal(qBDD_classicLType(), a);
    qBDD_protect(t);

    size_t a0, f0, w0;
    medusa_mem_get(&a0, &f0, &w0);

    const int N = 128;
    for (int i = 0; i < N; i++) {
        qBDD same = binary_apply(t, qBDD_false(), addLeaf);
        TEST_ASSERT(same == t);
    }

    size_t a1, f1, w1;
    medusa_mem_get(&a1, &f1, &w1);

    /* Each addLeaf(t, false) clones then MoToBuddy freePimpls the unused clone */
    TEST_ASSERT_MSG(f1 >= f0 + (size_t)N,
        "expected freePimpl called once per equal-result apply");
    TEST_ASSERT_MSG(w1 >= w0 + (size_t)N,
        "expected apply wrapper alloc per iteration");
    /* Net live pImpl from this loop should not grow by N (clones were freed) */
    TEST_ASSERT_MSG((a1 - f1) <= (a0 - f0) + 2,
        "live pImpl grew - unused results not freed via freePimpl");

    LEAF_TYPE v = qBDD_getTerminalValue(t);
    TEST_ASSERT(v.pImpl != NULL);
    TEST_ASSERT_NEAR(to_double_generic(v.pImpl->re), 1.0, UNIT_EPS(1e-12));

    qBDD_unprotect(t);
    freePackage();
}

/* leaks_leaf_cache runs this binary under valgrind with the list on, but the
 * list is also released at exit, so valgrind alone would not notice freePackage
 * leaving it full. Check that here: the list fills during a run and freePackage
 * empties it. */
static void test_free_package_releases_leaf_cache(void) {
    TEST_SECTION("freePackage empties the leaf free list");

    if (!leafCacheActive()) {
        printf("  (leaf free list off in this build or run: skipped)\n");
        return;
    }
    setup_pkg();

    qBDD t = qBDD_maketerminal(qBDD_classicLType(), heap_leaf(1.0, 0.0));
    medusa_mem_note_pimpl_alloc();
    qBDD_protect(t);
    for (int i = 0; i < 16; i++) {
        /* each equal-result apply frees its clone onto the list */
        (void)binary_apply(t, qBDD_false(), addLeaf);
    }
    TEST_ASSERT_MSG(leafCacheCount() > 0,
        "equal-result applies should have put blocks on the free list");
    qBDD_unprotect(t);

    freePackage();
    TEST_ASSERT_MSG(leafCacheCount() == 0,
        "freePackage left blocks on the leaf free list");
}

static void test_maketerminal_dedup_frees_via_freepimpl(void) {
    TEST_SECTION("maketerminal dedup calls freePimpl on unused value");

    setup_pkg();
    medusa_mem_reset();

    LEAF_TYPE *first = heap_leaf(0.25, 0.75);
    medusa_mem_note_pimpl_alloc();
    qBDD t = qBDD_maketerminal(qBDD_classicLType(), first);
    qBDD_protect(t);

    size_t a0, f0, w0;
    medusa_mem_get(&a0, &f0, &w0);

    const int N = 64;
    for (int i = 0; i < N; i++) {
        LEAF_TYPE *dup = heap_leaf(0.25, 0.75);
        medusa_mem_note_pimpl_alloc();
        qBDD t2 = qBDD_maketerminal(qBDD_classicLType(), dup);
        TEST_ASSERT(t2 == t);
    }

    size_t a1, f1, w1;
    medusa_mem_get(&a1, &f1, &w1);
    (void)w0; (void)w1;

    TEST_ASSERT_MSG(f1 >= f0 + (size_t)N,
        "dedup must freePimpl each unused duplicate payload");
    TEST_ASSERT_MSG((a1 - f1) == (a0 - f0),
        "live pImpl count must be unchanged after dedup flood");

    LEAF_TYPE v = qBDD_getTerminalValue(t);
    TEST_ASSERT_NEAR(to_double_generic(v.pImpl->re), 0.25, UNIT_EPS(1e-12));

    qBDD_unprotect(t);
    freePackage();
}

static void test_cancel_apply_no_pimpl_leak(void) {
    TEST_SECTION("cancel apply (a + -a) does not leak pImpl");

    setup_pkg();
    qBDD circ;
    circuit_init_interface(&circ, 1);

    qBDD leaf = circ;
    while (qBDD_isInternal(leaf))
        leaf = qBDD_getLow(leaf);
    qBDD_protect(leaf);

    medusa_mem_reset();
    size_t a0, f0, w0;
    medusa_mem_get(&a0, &f0, &w0);

    for (int i = 0; i < 64; i++) {
        qBDD neg = unary_apply(leaf, invertLeaf);
        qBDD_protect(neg);
        qBDD z = binary_apply(leaf, neg, addLeaf);
        TEST_ASSERT(qBDD_isFalse(z));
        qBDD_unprotect(neg);
        forceGC();
    }

    size_t a1, f1, w1;
    medusa_mem_get(&a1, &f1, &w1);
    (void)w0; (void)w1;

    /* Temps from invert should be freed when unprotected+GC and/or when
     * unused apply results are discarded - live delta must stay small. */
    TEST_ASSERT_MSG((a1 - f1) <= (a0 - f0) + 8,
        "cancel loop leaked many pImpl payloads");
    TEST_ASSERT(f1 > f0);

    LEAF_TYPE v = qBDD_getTerminalValue(leaf);
    TEST_ASSERT(v.pImpl != NULL);

    qBDD_unprotect(leaf);
    qBDD_unprotect(circ);
    freePackage();
}

static void test_freepimpl_contract(void) {
    TEST_SECTION("freePimpl: null-safe, frees pImpl only (not outer wrapper)");

    freePimpl(NULL); /* must not crash */

    LEAF_TYPE *wrap = heap_leaf(3.0, -1.5);
    void *outer = wrap;
    freePimpl(wrap);
    /* Outer LEAF_TYPE* must still be freeable by caller (MoToBuddy does free()). */
    TEST_ASSERT(wrap == outer);
    TEST_ASSERT(wrap->pImpl == NULL);
    free(wrap);

    /* Second freePimpl on emptied wrapper is safe */
    LEAF_TYPE empty = { .pImpl = NULL };
    LEAF_TYPE *ew = malloc(sizeof(LEAF_TYPE));
    *ew = empty;
    freePimpl(ew);
    free(ew);
}

static void test_clone_independent_of_source(void) {
    TEST_SECTION("clonePimpl is deep-independent");

    LEAF_TYPE src = make_leaf(2.0, 4.0);
    LEAF_TYPE c = clonePimpl(src);
    TEST_ASSERT(c.pImpl != NULL);
    TEST_ASSERT(c.pImpl != src.pImpl);

    set_d_generic(src.pImpl->re, 99.0);
    TEST_ASSERT_NEAR(to_double_generic(c.pImpl->re), 2.0, UNIT_EPS(1e-12));

    LEAF_TYPE *cw = wrap_owned(c);
    buddy_free_unused_result(cw);
    TEST_ASSERT_NEAR(to_double_generic(src.pImpl->re), 99.0, UNIT_EPS(1e-12));

    destroy_owned_leaf(&src);
}

static void test_apply_equal_result_free_does_not_touch_live(void) {
    TEST_SECTION("apply equal-result free path (simulate MoToBuddy)");

    /* Case: addLeaf(NULL, live) clones; freeing the clone must leave live intact */
    LEAF_TYPE live = make_leaf(1.25, -0.5);
    LEAF_TYPE z = { .pImpl = NULL };

    LEAF_TYPE r = addLeaf(z, live);
    TEST_ASSERT(terminal_compare_generic(
        &(LEAF_TYPE){ .pImpl = r.pImpl },
        &(LEAF_TYPE){ .pImpl = live.pImpl }));
    TEST_ASSERT(r.pImpl != live.pImpl);

    buddy_free_unused_result(wrap_owned(r));
    TEST_ASSERT_NEAR(to_double_generic(live.pImpl->re), 1.25, UNIT_EPS(1e-12));
    TEST_ASSERT_NEAR(to_double_generic(live.pImpl->im), -0.5, UNIT_EPS(1e-12));

    /* subLeaf(live, NULL) same contract */
    LEAF_TYPE r2 = subLeaf(live, z);
    TEST_ASSERT(r2.pImpl != live.pImpl);
    buddy_free_unused_result(wrap_owned(r2));
    TEST_ASSERT_NEAR(to_double_generic(live.pImpl->re), 1.25, UNIT_EPS(1e-12));

    /* unary invert: free unused result after compare-equal to another invert */
    LEAF_TYPE inv = invertLeaf(live);
    LEAF_TYPE inv2 = invertLeaf(live);
    TEST_ASSERT(inv.pImpl != inv2.pImpl);
    TEST_ASSERT(terminal_compare_generic(
        &(LEAF_TYPE){ .pImpl = inv.pImpl },
        &(LEAF_TYPE){ .pImpl = inv2.pImpl }));
    buddy_free_unused_result(wrap_owned(inv2));
    TEST_ASSERT_NEAR(to_double_generic(inv.pImpl->re), -1.25, UNIT_EPS(1e-12));

    buddy_free_unused_result(wrap_owned(inv));
    destroy_owned_leaf(&live);
}

static void test_leaf_ops_null_and_cancel(void) {
    TEST_SECTION("leaf ops: NULL/NULL, cancel-to-zero");

    LEAF_TYPE z = { .pImpl = NULL };
    LEAF_TYPE r = addLeaf(z, z);
    TEST_ASSERT(r.pImpl == NULL);

    LEAF_TYPE a = make_leaf(0.5, 0.25);
    LEAF_TYPE neg = invertLeaf(a);
    LEAF_TYPE sum = addLeaf(a, neg);
    TEST_ASSERT_MSG(sum.pImpl == NULL, "a + (-a) must be NULL leaf (false)");

    /* subLeaf both-non-null cancel (covers LEAF_ZERO path never hit via gates) */
    LEAF_TYPE diff = subLeaf(a, a);
    TEST_ASSERT_MSG(diff.pImpl == NULL, "a - a must be NULL leaf (false)");

    /* Both-non-null, non-zero result: first && clause must take the false edge */
    LEAF_TYPE c = make_leaf(1.0, 2.0);
    LEAF_TYPE d = make_leaf(3.0, 4.0);
    LEAF_TYPE sum_nz = addLeaf(c, d);
    TEST_ASSERT(sum_nz.pImpl != NULL);
    TEST_ASSERT_NEAR(to_double_generic(sum_nz.pImpl->re), 4.0, UNIT_EPS(1e-12));
    buddy_free_unused_result(wrap_owned(sum_nz));
    LEAF_TYPE diff_nz = subLeaf(d, c);
    TEST_ASSERT(diff_nz.pImpl != NULL);
    TEST_ASSERT_NEAR(to_double_generic(diff_nz.pImpl->re), 2.0, UNIT_EPS(1e-12));
    buddy_free_unused_result(wrap_owned(diff_nz));
    destroy_owned_leaf(&c);
    destroy_owned_leaf(&d);

    /* re cancels, im does not: second clause of && must evaluate false */
    LEAF_TYPE b = make_leaf(-0.5, 0.1);
    LEAF_TYPE partial = addLeaf(a, b);
    TEST_ASSERT(partial.pImpl != NULL);
    TEST_ASSERT_NEAR(to_double_generic(partial.pImpl->re), 0.0, UNIT_EPS(1e-12));
    TEST_ASSERT_NEAR(to_double_generic(partial.pImpl->im), 0.35, UNIT_EPS(1e-12));
    buddy_free_unused_result(wrap_owned(partial));

    LEAF_TYPE partial_sub_b = make_leaf(0.5, 0.0);
    LEAF_TYPE partial_sub = subLeaf(a, partial_sub_b);
    TEST_ASSERT(partial_sub.pImpl != NULL);
    TEST_ASSERT_NEAR(to_double_generic(partial_sub.pImpl->re), 0.0, UNIT_EPS(1e-12));
    TEST_ASSERT_NEAR(to_double_generic(partial_sub.pImpl->im), 0.25, UNIT_EPS(1e-12));
    buddy_free_unused_result(wrap_owned(partial_sub));
    destroy_owned_leaf(&partial_sub_b);
    destroy_owned_leaf(&b);

    buddy_free_unused_result(wrap_owned(neg));
    destroy_owned_leaf(&a);
}

static void test_rz_leaf_zero_result(void) {
    TEST_SECTION("rz_low/high_leaf free when result is exact zero");

    /* Non-canonical zero pImpl (not the NULL false leaf) still rounds to NULL. */
    LEAF_TYPE zero = make_leaf(0.0, 0.0);
    double theta = 0.0;
    size_t theta0 = 0;
    memcpy(&theta0, &theta, sizeof(double));

    LEAF_TYPE rlow = rz_low_leaf(zero, theta0);
    TEST_ASSERT_MSG(rlow.pImpl == NULL, "rz_low of 0 must be NULL");
    LEAF_TYPE rhigh = rz_high_leaf(zero, theta0);
    TEST_ASSERT_MSG(rhigh.pImpl == NULL, "rz_high of 0 must be NULL");

    /* re==0, im!=0: first && clause true, second false */
    LEAF_TYPE imag = make_leaf(0.0, 1.0);
    LEAF_TYPE keep = rz_low_leaf(imag, theta0);
    TEST_ASSERT(keep.pImpl != NULL);
    TEST_ASSERT_NEAR(to_double_generic(keep.pImpl->im), 1.0, UNIT_EPS(1e-12));
    buddy_free_unused_result(wrap_owned(keep));

    LEAF_TYPE keep_h = rz_high_leaf(imag, theta0);
    TEST_ASSERT(keep_h.pImpl != NULL);
    buddy_free_unused_result(wrap_owned(keep_h));

    destroy_owned_leaf(&zero);
    destroy_owned_leaf(&imag);
}

static void test_medusa_mem_get_null_args(void) {
    TEST_SECTION("medusa_mem_get tolerates NULL out-params");

    medusa_mem_reset();
    medusa_mem_note_pimpl_alloc();
    medusa_mem_note_pimpl_free();
    medusa_mem_note_wrap_alloc();

    size_t a = 99, f = 99, w = 99;
    medusa_mem_get(NULL, &f, &w);
    TEST_ASSERT(f == 1 && w == 1);
    medusa_mem_get(&a, NULL, &w);
    TEST_ASSERT(a == 1 && w == 1);
    medusa_mem_get(&a, &f, NULL);
    TEST_ASSERT(a == 1 && f == 1);
    medusa_mem_get(NULL, NULL, NULL);
}

static void test_snap_nan_aborts(void) {
    TEST_SECTION("snap(NaN) prints and exits");

    /* Fork+exit leaves reachable mallocs; valgrind --error-exitcode rewrites
     * the child's exit(1) to 42 and fails this suite. Coverage CI still hits
     * the NaN path; leak CI skips the death-test. */
    {
        const char *preload = getenv("LD_PRELOAD");
        if (preload && strstr(preload, "vgpreload")) {
            return;
        }
    }

    pid_t pid = fork();
    TEST_ASSERT_MSG(pid >= 0, "fork failed");
    if (pid == 0) {
        /* Production snap_pimpl path (coverage attributed to leaf sources). */
        if (freopen("/dev/null", "w", stdout) == NULL) { /* keep going */ }
        if (freopen("/dev/null", "w", stderr) == NULL) { /* keep going */ }
        LEAF_TYPE nan_leaf = make_leaf(NAN, 0.0);
        LEAF_TYPE other = make_leaf(1.0, 0.0);
        (void)addLeaf(nan_leaf, other);
        _exit(0); /* unreachable if snap aborts */
    }

    int status = 0;
    TEST_ASSERT(waitpid(pid, &status, 0) == pid);
    TEST_ASSERT_MSG(WIFEXITED(status) && WEXITSTATUS(status) == 1,
        "snap(NaN) must exit(1)");
}

static void test_maketerminal_dedup_preserves_stored_value(void) {
    TEST_SECTION("maketerminal dedup frees unused without corrupting store");

    setup_pkg();

    LEAF_TYPE *first = heap_leaf(0.3, 0.4);
    qBDD t = qBDD_maketerminal(qBDD_classicLType(), first);
    qBDD_protect(t);
    TEST_ASSERT(qBDD_isTerminal(t));

    /* Many equal inserts - each unused copy must be freed; stored value stays */
    for (int i = 0; i < 32; i++) {
        LEAF_TYPE *dup = heap_leaf(0.3, 0.4);
        qBDD t2 = qBDD_maketerminal(qBDD_classicLType(), dup);
        TEST_ASSERT(t2 == t);
    }

    forceGC();
    LEAF_TYPE v = qBDD_getTerminalValue(t);
    TEST_ASSERT(v.pImpl != NULL);
    TEST_ASSERT_NEAR(to_double_generic(v.pImpl->re), 0.3, UNIT_EPS(1e-12));
    TEST_ASSERT_NEAR(to_double_generic(v.pImpl->im), 0.4, UNIT_EPS(1e-12));

    /* Distinct value must allocate a new terminal */
    LEAF_TYPE *other = heap_leaf(-0.3, 0.4);
    qBDD t3 = qBDD_maketerminal(qBDD_classicLType(), other);
    qBDD_protect(t3);
    TEST_ASSERT(t3 != t);
    LEAF_TYPE v3 = qBDD_getTerminalValue(t3);
    TEST_ASSERT_NEAR(to_double_generic(v3.pImpl->re), -0.3, UNIT_EPS(1e-12));

    /* Original still intact after peer creation */
    v = qBDD_getTerminalValue(t);
    TEST_ASSERT_NEAR(to_double_generic(v.pImpl->re), 0.3, UNIT_EPS(1e-12));

    qBDD_unprotect(t3);
    qBDD_unprotect(t);
    freePackage();
}

/**
 * MoToBuddy grows customPointers when mtbddTerminalUsed hits INITIAL_TERMINAL_SIZE
 * (10000). Past bugs corrupted or lost earlier terminal payloads across that realloc.
 */
static void test_terminal_table_realloc_preserves_values(void) {
    TEST_SECTION("terminal table realloc keeps early terminals readable");

    setup_pkg();
    const unsigned boundary = (unsigned)INITIAL_TERMINAL_SIZE;
    const unsigned N = boundary + 128;
    TEST_ASSERT(N > boundary);

    qBDD first = 0, early = 0, at_boundary_prev = 0, at_boundary = 0, last = 0;
    int size0 = mtbddmaxTerminalSize;
    int saw_realloc = 0;

    for (unsigned i = 0; i < N; i++) {
        double re = (double)i + 0.125;
        double im = -((double)i) * 0.03125;
        LEAF_TYPE *leaf = heap_leaf(re, im);
        qBDD t = qBDD_maketerminal(qBDD_classicLType(), leaf);
        TEST_ASSERT(qBDD_isTerminal(t));

        if (mtbddmaxTerminalSize > size0) {
            saw_realloc = 1;
            size0 = mtbddmaxTerminalSize;
            /* Values inserted before growth must still be intact. */
            if (first) {
                LEAF_TYPE v = qBDD_getTerminalValue(first);
                TEST_ASSERT(v.pImpl != NULL);
                TEST_ASSERT_NEAR(to_double_generic(v.pImpl->re), 0.125, UNIT_EPS(1e-12));
            }
            if (early) {
                LEAF_TYPE v = qBDD_getTerminalValue(early);
                TEST_ASSERT_NEAR(to_double_generic(v.pImpl->re), 1.125, UNIT_EPS(1e-12));
                TEST_ASSERT_NEAR(to_double_generic(v.pImpl->im), -0.03125, UNIT_EPS(1e-12));
            }
            if (at_boundary_prev) {
                LEAF_TYPE v = qBDD_getTerminalValue(at_boundary_prev);
                TEST_ASSERT_NEAR(to_double_generic(v.pImpl->re),
                                 (double)(boundary - 1) + 0.125, UNIT_EPS(1e-9));
            }
        }

        if (i == 0) {
            first = qBDD_protect(t);
        } else if (i == 1) {
            early = qBDD_protect(t);
        } else if (i == boundary - 1) {
            at_boundary_prev = qBDD_protect(t);
        } else if (i == boundary) {
            at_boundary = qBDD_protect(t);
            /* Dedup across the realloc edge (same bit-pattern as stored leaf). */
            LEAF_TYPE *dup = heap_leaf(re, im);
            qBDD t2 = qBDD_maketerminal(qBDD_classicLType(), dup);
            TEST_ASSERT(t2 == t);
        } else if (i == N - 1) {
            last = qBDD_protect(t);
        }
    }

    TEST_ASSERT_MSG(saw_realloc, "expected customPointers realloc past INITIAL_TERMINAL_SIZE");
    TEST_ASSERT(mtbddmaxTerminalSize >= (int)N);

    /* Dedup a pre-realloc terminal after the table has already grown. */
    {
        LEAF_TYPE *dup = heap_leaf(1.125, -0.03125);
        qBDD t2 = qBDD_maketerminal(qBDD_classicLType(), dup);
        TEST_ASSERT(t2 == early);
        LEAF_TYPE v = qBDD_getTerminalValue(early);
        TEST_ASSERT_NEAR(to_double_generic(v.pImpl->re), 1.125, UNIT_EPS(1e-12));
        TEST_ASSERT_NEAR(to_double_generic(v.pImpl->im), -0.03125, UNIT_EPS(1e-12));
    }

    forceGC();
    forceGC();

    {
        LEAF_TYPE v = qBDD_getTerminalValue(first);
        TEST_ASSERT_NEAR(to_double_generic(v.pImpl->re), 0.125, UNIT_EPS(1e-12));
    }
    {
        LEAF_TYPE v = qBDD_getTerminalValue(early);
        TEST_ASSERT_NEAR(to_double_generic(v.pImpl->re), 1.125, UNIT_EPS(1e-12));
        TEST_ASSERT_NEAR(to_double_generic(v.pImpl->im), -0.03125, UNIT_EPS(1e-12));
    }
    {
        LEAF_TYPE v = qBDD_getTerminalValue(at_boundary_prev);
        TEST_ASSERT_NEAR(to_double_generic(v.pImpl->re),
                         (double)(boundary - 1) + 0.125, UNIT_EPS(1e-9));
    }
    {
        LEAF_TYPE v = qBDD_getTerminalValue(at_boundary);
        TEST_ASSERT_NEAR(to_double_generic(v.pImpl->re),
                         (double)boundary + 0.125, UNIT_EPS(1e-9));
    }
    {
        LEAF_TYPE v = qBDD_getTerminalValue(last);
        TEST_ASSERT_NEAR(to_double_generic(v.pImpl->re),
                         (double)(N - 1) + 0.125, UNIT_EPS(1e-9));
    }

    qBDD_unprotect(first);
    qBDD_unprotect(early);
    qBDD_unprotect(at_boundary_prev);
    qBDD_unprotect(at_boundary);
    qBDD_unprotect(last);
    freePackage();
}

static void test_apply_cancel_and_reuse_terminals(void) {
    TEST_SECTION("binary_apply cancel + reuse live terminal after free-of-unused");

    setup_pkg();
    qBDD circ;
    circuit_init_interface(&circ, 1);

    qBDD leaf = circ;
    while (qBDD_isInternal(leaf))
        leaf = qBDD_getLow(leaf);
    qBDD_protect(leaf);

    qBDD neg = unary_apply(leaf, invertLeaf);
    qBDD_protect(neg);
    qBDD zero = binary_apply(leaf, neg, addLeaf);
    forceGC();
    TEST_ASSERT(qBDD_isFalse(zero));

    /* Live leaf must still be readable after cancel produced unused temps */
    LEAF_TYPE v = qBDD_getTerminalValue(leaf);
    TEST_ASSERT(v.pImpl != NULL);
    TEST_ASSERT_NEAR(to_double_generic(v.pImpl->re), 1.0, UNIT_EPS(1e-12));

    /* add(leaf, false) returns same terminal (equal-result free path) */
    qBDD same = binary_apply(leaf, qBDD_false(), addLeaf);
    qBDD_protect(same);
    forceGC();
    TEST_ASSERT(same == leaf);
    v = qBDD_getTerminalValue(leaf);
    TEST_ASSERT_NEAR(to_double_generic(v.pImpl->re), 1.0, UNIT_EPS(1e-12));

    qBDD_unprotect(same);
    qBDD_unprotect(neg);
    qBDD_unprotect(leaf);
    qBDD_unprotect(circ);
    freePackage();
}

static void test_unary_apply_identity_free_path(void) {
    TEST_SECTION("unary_apply free-of-unused when result equals input");

    setup_pkg();
    qBDD circ;
    circuit_init_interface(&circ, 1);

    qBDD leaf = circ;
    while (qBDD_isInternal(leaf))
        leaf = qBDD_getLow(leaf);
    qBDD_protect(leaf);

    /* invert twice → back to original value; second invert of invert may dedup */
    qBDD n1 = qBDD_protect(unary_apply(leaf, invertLeaf));
    qBDD n2 = qBDD_protect(unary_apply(n1, invertLeaf));
    forceGC();

    TEST_ASSERT(qBDD_isTerminal(n2));
    LEAF_TYPE v = qBDD_getTerminalValue(n2);
    TEST_ASSERT_NEAR(to_double_generic(v.pImpl->re), 1.0, UNIT_EPS(1e-12));

    /* Original leaf still valid */
    v = qBDD_getTerminalValue(leaf);
    TEST_ASSERT_NEAR(to_double_generic(v.pImpl->re), 1.0, UNIT_EPS(1e-12));

    qBDD_unprotect(n2);
    qBDD_unprotect(n1);
    qBDD_unprotect(leaf);
    qBDD_unprotect(circ);
    freePackage();
}

static void test_many_terminals_survive_gc_when_protected(void) {
    TEST_SECTION("many distinct terminals survive GC while rooted");

    setup_pkg();
    qBDD circ;
    circuit_init_interface(&circ, 3);

    /* Create a spread of leaf values via gates */
    gate_h(&circ, 0);
    gate_h(&circ, 1);
    gate_x(&circ, 2);
    gate_s(&circ, 0);
    gate_t(&circ, 1);
    forceGC();
    TEST_ASSERT_NEAR(PROB_TO_D(qBDD_total_prob(circ, 3)), 1.0, UNIT_EPS(1e-8));

    /* Walk all terminals reachable from root - none may have NULL pImpl */
    qBDD stack[64];
    int sp = 0;
    stack[sp++] = circ;
    int terminals = 0;
    while (sp > 0) {
        qBDD n = stack[--sp];
        if (qBDD_isFalse(n)) continue;
        if (qBDD_isTerminal(n)) {
            LEAF_TYPE v = qBDD_getTerminalValue(n);
            TEST_ASSERT_MSG(v.pImpl != NULL, "protected terminal has NULL pImpl after GC");
            terminals++;
            continue;
        }
        if (qBDD_isInternal(n) && sp + 2 < 64) {
            stack[sp++] = qBDD_getLow(n);
            stack[sp++] = qBDD_getHigh(n);
        }
    }
    TEST_ASSERT(terminals >= 1);

    qBDD_unprotect(circ);
    freePackage();
}

static void test_stress_gates_with_gc_terminals_intact(void) {
    TEST_SECTION("stress gates + GC: terminals stay readable");

    setup_pkg();
    qBDD circ;
    circuit_init_interface(&circ, 4);

    for (int round = 0; round < 8; round++) {
        gate_h(&circ, (uint32_t)(round % 4));
        gate_x(&circ, (uint32_t)((round + 1) % 4));
        gate_z(&circ, (uint32_t)((round + 2) % 4));
        if (round % 2 == 0)
            gate_cnot(&circ, (uint32_t)(round % 4), (uint32_t)((round + 1) % 4));
        forceGC();
        TEST_ASSERT_NEAR(PROB_TO_D(qBDD_total_prob(circ, 4)), 1.0, UNIT_EPS(1e-7));

        qBDD walk = circ;
        int steps = 0;
        while (qBDD_isInternal(walk) && steps++ < 16)
            walk = qBDD_getLow(walk);
        if (qBDD_isTerminal(walk) && !qBDD_isFalse(walk)) {
            LEAF_TYPE v = qBDD_getTerminalValue(walk);
            TEST_ASSERT(v.pImpl != NULL);
        }
    }

    qBDD_unprotect(circ);
    freePackage();
}

static void test_terminal_hash_compare_consistency(void) {
    TEST_SECTION("terminal hash/compare consistency for equal/unequal");

    LEAF_TYPE *a = heap_leaf(1.0, 2.0);
    LEAF_TYPE *b = heap_leaf(1.0, 2.0);
    LEAF_TYPE *c = heap_leaf(1.0, 2.0000001);

    TEST_ASSERT(terminal_compare_generic(a, b));
    TEST_ASSERT(terminal_hash_generic(a) == terminal_hash_generic(b));

    /* Very close but not equal under exact float compare used by cmp_generic */
    int eq = terminal_compare_generic(a, c);
    if (eq) {
        TEST_ASSERT(terminal_hash_generic(a) == terminal_hash_generic(c));
    }

    TEST_ASSERT(!terminal_compare_generic(a, NULL));
    TEST_ASSERT(terminal_compare_generic(NULL, NULL));

    destroy_owned_leaf(a); free(a);
    destroy_owned_leaf(b); free(b);
    destroy_owned_leaf(c); free(c);
}

/*
 * Regression: the leaf hash must depend on the value, not on the padding bytes
 * of its representation.
 *
 * x86-64 long double is a ten-byte x87 value stored in sixteen bytes, and
 * leaves are malloc'd, so those six padding bytes hold whatever was there
 * before. cmp_generic compares scalars numerically, so folding the padding into
 * the hash lets two leaves that compare equal hash differently - terminal dedup
 * then stores duplicates of the same amplitude, intermittently and depending on
 * heap contents. Only long double is affected; for float, double and
 * __float128 LEAF_SCALAR_HASH_BYTES == sizeof(leaf_scalar_t) and both leaves
 * below end up byte-identical, so the test is trivially satisfied.
 *
 * The neighbouring hash/compare consistency test does not catch this: it builds
 * both leaves the same way, so their padding usually coincides.
 */
static void test_hash_ignores_scalar_padding(void) {
    TEST_SECTION("leaf hash ignores representation padding");

    const leaf_scalar_t v = LEAF_SQRT2INV;

    /* Two scalars holding v, with every non-value byte set differently. */
    leaf_primitive_t p0, p1;
    memset(p0, 0x00, sizeof(leaf_primitive_t));
    memset(p1, 0xAA, sizeof(leaf_primitive_t));
    memcpy(&p0[0], &v, LEAF_SCALAR_HASH_BYTES);
    memcpy(&p1[0], &v, LEAF_SCALAR_HASH_BYTES);

    /* Numerically equal, therefore required to hash identically. */
    TEST_ASSERT(cmp_generic(p0, p1) == 0);
    TEST_ASSERT(hash_comb_generic(p0) == hash_comb_generic(p1));

    /* Same at leaf level, which is what the dedup table actually looks up. */
    LEAF_TYPE *l0 = heap_leaf(0.0, 0.0);
    LEAF_TYPE *l1 = heap_leaf(0.0, 0.0);
    memset(l0->pImpl, 0x00, sizeof(LEAF_TYPE_IMPL));
    memset(l1->pImpl, 0x5C, sizeof(LEAF_TYPE_IMPL));
    memcpy(&l0->pImpl->re[0], &v, LEAF_SCALAR_HASH_BYTES);
    memcpy(&l1->pImpl->re[0], &v, LEAF_SCALAR_HASH_BYTES);
    memcpy(&l0->pImpl->im[0], &v, LEAF_SCALAR_HASH_BYTES);
    memcpy(&l1->pImpl->im[0], &v, LEAF_SCALAR_HASH_BYTES);

    TEST_ASSERT(terminal_compare_generic(l0, l1));
    TEST_ASSERT(terminal_hash_generic(l0) == terminal_hash_generic(l1));

    destroy_owned_leaf(l0); free(l0);
    destroy_owned_leaf(l1); free(l1);
}

/* Paths no circuit in the suites reaches: the 1/sqrt(2)^k and mpz scalings of
 * a primitive (the symbolic results use the unscaled forms), mulPhaseLeaf (only
 * MOSF's phase gates call it), and the probability of the false terminal. */
static void test_leaf_scaling_phase_and_false_prob(void) {
    TEST_SECTION("primitive scaling, mulPhaseLeaf, probability of false");

    leaf_primitive_t x, r;
    init_generic(x);
    init_generic(r);
    set_d_generic(x, 3.0);
    mpz_t k;
    mpz_init_set_si(k, 2);
    mul_inv_sqrt2_pow_generic(r, x, k);            /* 3 / sqrt(2)^2 */
    TEST_ASSERT_NEAR(to_double_generic(r), 1.5, UNIT_EPS(1e-12));
    mpz_set_si(k, -2);
    mul_inv_sqrt2_pow_generic(r, x, k);            /* 3 * sqrt(2)^2 */
    TEST_ASSERT_NEAR(to_double_generic(r), 6.0, UNIT_EPS(1e-12));
    mpz_set_si(k, 5);
    mul_mpz_generic(r, x, k);
    TEST_ASSERT_NEAR(to_double_generic(r), 15.0, UNIT_EPS(1e-12));
    mpz_clear(k);
    clear_generic(x);
    clear_generic(r);

    /* (1 + 2i) * (0.6 + 0.8i) = -1 + 2i */
    PhaseParam ph = { 0.6, 0.8 };
    LEAF_TYPE z = make_leaf(1.0, 2.0);
    LEAF_TYPE zp = mulPhaseLeaf(z, (size_t)(uintptr_t)&ph);
    TEST_ASSERT(zp.pImpl != NULL && zp.pImpl != z.pImpl);
    if (zp.pImpl) {
        TEST_ASSERT_NEAR(to_double_generic(zp.pImpl->re), -1.0, UNIT_EPS(1e-12));
        TEST_ASSERT_NEAR(to_double_generic(zp.pImpl->im), 2.0, UNIT_EPS(1e-12));
        destroy_owned_leaf(&zp);
    }
    destroy_owned_leaf(&z);
    LEAF_TYPE none = { NULL };
    TEST_ASSERT(mulPhaseLeaf(none, (size_t)(uintptr_t)&ph).pImpl == NULL);

    setup_pkg();
    TEST_ASSERT(LEAF_S_TO_DOUBLE(qBDD_calculateProb(qBDD_false())) == 0.0);
    freePackage();
}

static void test_get_terminal_value_null_safe_on_false(void) {
    TEST_SECTION("false terminal / NULL leaf handling in apply");

    setup_pkg();
    qBDD f = qBDD_false();
    TEST_ASSERT(qBDD_isFalse(f));

    qBDD both = binary_apply(f, f, addLeaf);
    TEST_ASSERT(qBDD_isFalse(both));

    LEAF_TYPE *one = heap_leaf(1.0, 0.0);
    qBDD t = qBDD_maketerminal(qBDD_classicLType(), one);
    qBDD_protect(t);

    qBDD sum = binary_apply(t, f, addLeaf);
    qBDD_protect(sum);
    forceGC();
    TEST_ASSERT(sum == t);
    LEAF_TYPE v = qBDD_getTerminalValue(t);
    TEST_ASSERT(v.pImpl != NULL);

    qBDD_unprotect(sum);
    qBDD_unprotect(t);
    freePackage();
}

/* -------------------------------------------------------------------------- */

/* The list cursor stops at the end: next() on an exhausted cursor stays NULL
 * rather than walking off the list (it used to be a double assignment
 * without a sequence point in between). */
static void test_list_cursors_and_empty_copy(void) {
    TEST_SECTION("qparam list: cursor past the end");

    qparam_list_t *q = qparam_list_create();
    qparam_list_insert_first(q, 7);
    qparam_list_first(q);
    TEST_ASSERT(q->active != NULL && q->active->q_index == 7);
    qparam_list_next(q);
    TEST_ASSERT(q->active == NULL);
    qparam_list_next(q);
    TEST_ASSERT(q->active == NULL);
    qparam_list_del(q);
}

/* An operation must be added to the dispatch in unary_apply_param together
 * with a converter of its own; one that is not stops with an error instead of
 * being called with arguments of the wrong kind. Checked in a child process,
 * which must exit through error_exit (status 1) with its message. */
static LEAF_TYPE no_converter_op(LEAF_TYPE a, size_t arg) {
    (void)arg;
    return a;
}

/* Valgrind preloads its own library; under it, the child's exit status is
 * valgrind's error code for the package the child leaves allocated, which
 * would make the check below meaningless. */
static int under_valgrind(void) {
    const char *p = getenv("LD_PRELOAD");
    return p && strstr(p, "vgpreload") != NULL;
}

/* my_malloc, my_calloc and my_realloc must report a failed allocation and
 * exit(1) instead of returning NULL. A request for nearly the whole address
 * space fails without any memory limit set up. kind: 0 malloc, 1 calloc,
 * 2 realloc. */
static bool alloc_failure_exits(int kind) {
    fflush(NULL);
    pid_t pid = fork();
    if (pid == 0) {
        if (freopen("/dev/null", "w", stderr) == NULL) { /* keep going */ }
        volatile size_t huge = SIZE_MAX / 2;    /* volatile: not a constant the compiler rejects */
        void *p = kind == 0 ? my_malloc(huge)
                : kind == 1 ? my_calloc(huge, 2)
                            : my_realloc(NULL, huge);
        /* The pointer goes to a volatile: with link-time optimisation the
         * compiler otherwise drops an allocation whose result is unused. */
        static void *volatile sink;
        sink = p;
        _exit(sink == NULL ? 3 : 0); /* not reached if the failure is reported */
    }
    int status = 0;
    return pid > 0 && waitpid(pid, &status, 0) == pid
           && WIFEXITED(status) && WEXITSTATUS(status) == 1;
}

static void test_alloc_failure_exits(void) {
    TEST_SECTION("my_malloc, my_calloc, my_realloc: a failed allocation exits");
    if (under_valgrind()) {
        printf("  (skipped under valgrind)\n");
        return;
    }
    TEST_ASSERT_MSG(alloc_failure_exits(0), "my_malloc must exit(1)");
    TEST_ASSERT_MSG(alloc_failure_exits(1), "my_calloc must exit(1)");
    TEST_ASSERT_MSG(alloc_failure_exits(2), "my_realloc must exit(1)");
}

static void test_unary_apply_param_without_converter(void) {
    TEST_SECTION("unary_apply_param: an operation without a converter is an error");
    if (under_valgrind()) {
        printf("  (skipped under valgrind)\n");
        return;
    }
    char errlog[] = "/tmp/medusa_unit_api_XXXXXX";
    int fd = mkstemp(errlog);
    TEST_ASSERT(fd >= 0);
    if (fd < 0)
        return;
    fflush(NULL);
    pid_t pid = fork();
    if (pid == 0) {
        dup2(fd, STDERR_FILENO);
        setup_pkg();
        qBDD c;
        circuit_init_interface(&c, 1);
        unary_apply_param(c, no_converter_op, 0);
        _exit(0); /* not reached if the operation is refused */
    }
    int status = 0;
    waitpid(pid, &status, 0);
    char msg[256] = {0};
    lseek(fd, 0, SEEK_SET);
    ssize_t n = read(fd, msg, sizeof(msg) - 1);
    close(fd);
    unlink(errlog);
    TEST_ASSERT(WIFEXITED(status) && WEXITSTATUS(status) == 1);
    TEST_ASSERT(n > 0 && strstr(msg, "no converter for this operation") != NULL);
}

/* #91: qBDD_total_prob's path counts were uint64_t shifts, undefined from 64
 * skipped variables on; they are counts now, applied with prob_mul_pow2.
 * get_skip_count (get_coef, a double factor, before #92) is checked past the
 * 32 skips where its old int shift broke. */
static void test_prob_pow2_and_total_prob_past_64(void) {
    TEST_SECTION("prob_pow2 / get_skip_count / total_prob past 64 skipped variables");

    TEST_ASSERT(PROB_TO_D(prob_pow2(0)) == 1.0);
    TEST_ASSERT(PROB_TO_D(prob_pow2(1)) == 2.0);
    TEST_ASSERT(PROB_TO_D(prob_pow2(10)) == 1024.0);
    TEST_ASSERT_NEAR(PROB_TO_D(prob_pow2(70)) / ldexp(1.0, 70), 1.0, 0.0);

    char st[41];
    memset(st, NOT_MEASURED_CHAR, 40);
    st[40] = '\0';
    /* variables 0..39 skipped, the target 39 not counted: 39 */
    TEST_ASSERT(get_skip_count(0, 40, 39, st) == 39);
    /* the same with target 0 */
    TEST_ASSERT(get_skip_count(0, 40, 0, st) == 39);
    st[5] = '1';   /* a measured qubit before the target is not a skip */
    TEST_ASSERT(get_skip_count(0, 40, 39, st) == 38);
    /* prob_mul_pow2 in steps of 2^64: exact, and in range where 2^k is not */
    TEST_ASSERT(PROB_EQ(prob_mul_pow2(PROB_ONE, 70), prob_pow2(70)));
    TEST_ASSERT(PROB_EQ(prob_mul_pow2(PROB_FROM_I(3), 0), PROB_FROM_I(3)));
    TEST_ASSERT(PROB_EQ(prob_mul_pow2(prob_pow2(64), 64), prob_pow2(128)));
    {   /* 2^-140 * 2^141 = 2, also on f32, whose 2^141 is infinite (and
         * 2^-140 subnormal, but exact) */
        prob_t tiny = PROB_ONE;
        for (int i = 0; i < 140; i++) tiny = PROB_DIV(tiny, PROB_FROM_I(2));
        TEST_ASSERT(PROB_EQ(prob_mul_pow2(tiny, 141), PROB_FROM_I(2)));
    }

    /* A 70-qubit uniform state is one terminal with |amp|^2 = 2^-70 below 2^70
     * equal paths: the total is 1 (it was 2^-70 * 2^6). */
    setup_pkg();
    LEAF_TYPE *amp = heap_leaf(ldexp(1.0, -35), 0.0);
    qBDD t = qBDD_maketerminal(qBDD_classicLType(), amp);
    qBDD_protect(t);
    TEST_ASSERT_NEAR(PROB_TO_D(qBDD_total_prob(t, 70)), 1.0, UNIT_EPS(1e-12));
    TEST_ASSERT_NEAR(PROB_TO_D(qBDD_total_prob(t, 64)), ldexp(1.0, -6), UNIT_EPS(1e-12));
    qBDD_unprotect(t);
    freePackage();
}

/* s-jobra on #76, CodeRabbit on #92: the factor 2^k for k skipped unmeasured
 * qubits overflows (a double from k = 1024) where the probability it scales
 * is in range. A uniform state on N qubits, built as one terminal with
 * |amp|^2 = 2^-N (the gates would snap such an amplitude to zero, below
 * LEAF_ABS_EPS):
 * - where prob_t holds 2^-N (N = 1040 on f64; 1100 on f80/f128): the total
 *   is 1, q[0] is 1 with probability 1/2, and sampling gives both outcomes.
 *   With 2^k formed first, 1040 on f64 gave inf; and a double factor did on
 *   f80/f128;
 * - where 2^-N underflows (f32; f64 at 1100): measure_all returns
 *   SIM_ERR_RANGE. It aborted on an assert, or with NDEBUG sampled from NaN;
 *   with the factor in range, it would sample probability 0. */
static void measure_uniform(int N) {
    static char st[1101];
    static int bits[1100];
    if (N > 1100) abort();
    memset(st, NOT_MEASURED_CHAR, (size_t)N);
    st[N] = '\0';
    TEST_ASSERT(get_skip_count(0, (uint32_t)N, 0, st) == (uint32_t)N - 1);

    setup_pkg();
    /* |amp|^2 = 2^-N: amp = 2^-N/2, a double; squared in prob_t */
    LEAF_TYPE *amp = heap_leaf(ldexp(1.0, -N / 2), 0.0);
    qBDD t = qBDD_maketerminal(qBDD_classicLType(), amp);
    qBDD_protect(t);
    bool fits = !PROB_EQ(qBDD_calculateProb(t), PROB_ZERO);
    if (fits) {
        TEST_ASSERT_NEAR(PROB_TO_D(qBDD_total_prob(t, N)), 1.0, 1e-12);
        TEST_ASSERT_NEAR(PROB_TO_D(measure(&t, 0, st, N)), 0.5, 1e-12);
    }

    for (int b = 0; b < N; b++) bits[b] = Q_NOT_MEASURED;
    bits[0] = 0;
    sim_samples_t s = { (sim_sample_t *)1, 7 };       /* overwritten either way */
    sim_status_t got = measure_all(200, 1, t, N, bits, &s);
    if (fits) {
        TEST_ASSERT(got == SIM_OK && s.n == 2);
        unsigned long total = 0;
        for (size_t k = 0; k < s.n; k++) {
            total += s.v[k].count;
            TEST_ASSERT(s.v[k].count > 50);           /* about 100 each */
        }
        TEST_ASSERT(total == 200);
        free_samples(&s);
    } else {
        TEST_ASSERT(got == SIM_ERR_RANGE && s.n == 0 && s.v == NULL);
    }
    qBDD_unprotect(t);
    freePackage();
}

static void test_measure_past_1023_skipped(void) {
    TEST_SECTION("total_prob / measure / measure_all past 1023 skipped qubits");
    measure_uniform(1040);
    measure_uniform(1100);
}

/* #91: max_dev is reset per norm-tracking run, not carried over from the last. */
static void test_norm_track_max_dev_reset(void) {
    TEST_SECTION("norm_track: max_norm_dev starts afresh in each run");

    char path[] = "/tmp/medusa_unit_norm_XXXXXX";
    int fd = mkstemp(path);
    TEST_ASSERT(fd >= 0);
    if (fd < 0)
        return;
    close(fd);

    setup_pkg();
    LEAF_TYPE *half = heap_leaf(0.5, 0.0);   /* |amp|^2 = 1/4 on 1 qubit: 1/2 */
    qBDD t = qBDD_maketerminal(qBDD_classicLType(), half);
    qBDD_protect(t);
    TEST_ASSERT(norm_track_init(path) == 0);
    norm_track_record("off", t, 1);           /* deviation 1/2 */
    norm_track_close();

    LEAF_TYPE *one = heap_leaf(sqrt(0.5), 0.0);
    qBDD u = qBDD_maketerminal(qBDD_classicLType(), one);
    qBDD_protect(u);
    TEST_ASSERT(norm_track_init(path) == 0);
    norm_track_record("exact", u, 1);         /* deviation 0, or nearly */
    norm_track_close();
    qBDD_unprotect(u);
    qBDD_unprotect(t);
    freePackage();

    char buf[4096] = {0};
    FILE *f = fopen(path, "r");
    TEST_ASSERT(f != NULL);
    if (f) {
        size_t r = fread(buf, 1, sizeof buf - 1, f);
        buf[r] = '\0';
        fclose(f);
    }
    unlink(path);
    const char *m = strstr(buf, "# max_norm_dev:");
    TEST_ASSERT(m != NULL);
    if (m)
        TEST_ASSERT_NEAR(strtod(m + strlen("# max_norm_dev:"), NULL), 0.0, UNIT_EPS(1e-12));
}

int main(void) {
    printf("MEDUSA MoToBuddy API tests\n");

    test_init_package_sizes();
    test_list_cursors_and_empty_copy();
    test_unary_apply_param_without_converter();
    test_leaf_print_prob();
    test_leaf_add_does_not_alias();
    test_freepimpl_registered_with_motobuddy();
    test_motobuddy_freepimpl_frees_unused_pimpl();
    test_free_package_releases_leaf_cache();
    test_maketerminal_dedup_frees_via_freepimpl();
    test_cancel_apply_no_pimpl_leak();
    test_freepimpl_contract();
    test_clone_independent_of_source();
    test_apply_equal_result_free_does_not_touch_live();
    test_leaf_ops_null_and_cancel();
    test_rz_leaf_zero_result();
    test_medusa_mem_get_null_args();
    test_snap_nan_aborts();
    test_alloc_failure_exits();
    test_terminal_hash_compare_consistency();
    test_hash_ignores_scalar_padding();
    test_terminal_compare_and_maketerminal();
    test_maketerminal_dedup_preserves_stored_value();
    test_terminal_table_realloc_preserves_values();
    test_node_classification();
    test_protect_unprotect_refcount();
    test_apply_free_unused_preserves_terminals();
    test_binary_apply_with_false();
    test_apply_cancel_and_reuse_terminals();
    test_unary_apply_identity_free_path();
    test_get_terminal_value_null_safe_on_false();
    test_leaf_scaling_phase_and_false_prob();
    test_many_terminals_survive_gc_when_protected();
    test_stress_gates_with_gc_terminals_intact();
    test_gates_norm_and_idempotence();
    test_x_flips_computational_basis();
    test_grover_2q_marks_11();
    test_bell_state();
    test_prob_pow2_and_total_prob_past_64();
    test_measure_past_1023_skipped();
    test_norm_track_max_dev_reset();
    test_cnot_protect_balance();
    test_toffoli_norm_regression();

    return test_report("test_unit_api");
}
