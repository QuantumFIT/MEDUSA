#include <limits.h>
#include <string.h>
#include "symb_utils.h"
#include "mtbdd_symb_val.h"
#include "error.h"
#include "interface.h"
#include "medusa_debug.h"
#include "medusa_mem_track.h"

/// Coefficient for resizing refine data's update array
#define UPDATE_RESIZE_COEF 2
/// Initial number of buckets of the refine list's hash (a power of two)
#define REF_BUCKETS_INIT 64
/// Largest |coefficient| symb_eval_expr passes to GMP as an unsigned long
#ifndef EVAL_COEF_UI_MAX
#define EVAL_COEF_UI_MAX ((int64_t)LONG_MAX)
#endif
/// Largest |coefficient| up to which every int64_t is exact as a double
#define EVAL_COEF_D_MAX (INT64_C(1) << 53)

// =================
// Refine internal:
// =================

rdata_t* rdata_create(vmap_t *vm)
{
    rdata_t *rd = my_malloc(sizeof(rdata_t));

    rd->ref = my_malloc(sizeof(ref_list_t));
    rd->ref->first = NULL;
    rd->ref->count = 0;
    rd->ref->mask = REF_BUCKETS_INIT - 1;
    rd->ref->buckets = my_calloc(REF_BUCKETS_INIT, sizeof(ref_elem_t *));

    rd->upd = my_malloc(sizeof(upd_list_t));
    rd->upd->size = vm->msize;
    rd->upd->arr = my_malloc(sizeof(upd_elem_t) * rd->upd->size);
    memset(rd->upd->arr, 0, sizeof(upd_elem_t) * rd->upd->size);

    rd->vm = vm;
    return rd;
}

void rdata_delete(rdata_t *rd)
{
    ref_elem_t *temp;
    while (rd->ref->first != NULL) {
        temp = rd->ref->first;
        rd->ref->first = temp->next;
        free(temp);
    }

    free(rd->upd->arr); // stores only stree*, trees are freed when the value MTBDD is deleted
    free(rd->upd);
    free(rd->ref->buckets);
    free(rd->ref);
    free(rd);
}

/**
 * Algebraic-zero expressions (NULL from cancelled symexp_op) must not be stored
 * as NULL in upd[] - that collides with "slot unset". Use SYMEXP_NULL instead
 * (same meaning as a false-leaf refine for eval / can_be_reduced).
 */
static inline symexp_t *upd_norm(symexp_t *data)
{
    return (data == NULL) ? (symexp_t *)SYMEXP_NULL : data;
}

/**
 * Hash of a split: the variable it splits off and the update of the new
 * variable (an interned expression or SYMEXP_NULL, so its address will do).
 */
static inline size_t ref_hash(vars_t old, const symexp_t *data)
{
    uint64_t h = ((uint64_t)old * UINT64_C(0x9e3779b97f4a7c15)) ^ (uint64_t)(uintptr_t)data;
    h *= UINT64_C(0xbf58476d1ce4e5b9);
    return (size_t)(h ^ (h >> 29));
}

static void ref_grow(rdata_t *rd)
{
    ref_list_t *ref = rd->ref;
    size_t n = (ref->mask + 1) * 2;
    ref_elem_t **nb = my_calloc(n, sizeof(ref_elem_t *));
    for (ref_elem_t *e = ref->first; e != NULL; e = e->next) {
        size_t idx = ref_hash(e->old, rd->upd->arr[e->new_elem]) & (n - 1);
        e->hnext = nb[idx];
        nb[idx] = e;
    }
    free(ref->buckets);
    ref->buckets = nb;
    ref->mask = n - 1;
}

/**
 * Adds new variable and its value to the update array, refine list and vmap array
 */
static void rdata_add(rdata_t *rd, vars_t old, vars_t new, symexp_t *data)
{
    ref_elem_t *new_ref_elem = my_malloc(sizeof(ref_elem_t));
    new_ref_elem->old = old;
    new_ref_elem->new_elem = new;
    new_ref_elem->next = rd->ref->first;
    rd->ref->first = new_ref_elem;

    if (new >= rd->upd->size) {
        size_t old_size = rd->upd->size;
        rd->upd->size *= UPDATE_RESIZE_COEF;
        if (rd->upd->size <= new) {
            rd->upd->size = new + 1;
        }
        rd->upd->arr = my_realloc(rd->upd->arr, sizeof(upd_elem_t) * (rd->upd->size));
        /* realloc does not zero the new tail; NULL means "unset" in refine_var_check */
        memset(rd->upd->arr + old_size, 0, sizeof(upd_elem_t) * (rd->upd->size - old_size));
    }
    rd->upd->arr[new] = upd_norm(data);

    /* upd[new] never changes from here on (refine_var_check writes only
     * unset slots), so the element's hash stays valid. */
    if (++rd->ref->count > rd->ref->mask + 1) {
        ref_grow(rd);   /* rehashes the whole list, the new element included */
    }
    else {
        size_t idx = ref_hash(old, rd->upd->arr[new]) & rd->ref->mask;
        new_ref_elem->hnext = rd->ref->buckets[idx];
        rd->ref->buckets[idx] = new_ref_elem;
    }

    vmap_add(rd->vm, old);
}

/**
 * Returns the refined variable for the given data
 */
vars_t refine_var_check(vars_t var, symexp_t *data, rdata_t *rd)
{
    data = upd_norm(data);

    if (rd->upd->arr[var] == NULL) {
        rd->upd->arr[var] = data;
        return var;
    }

    if ((data == SYMEXP_NULL && rd->upd->arr[var] == SYMEXP_NULL) ||
        (data != SYMEXP_NULL && symexp_cmp(data, rd->upd->arr[var]))) {
        return var;
    }

    // check if the same update already doesn't exist: a split of var whose
    // new variable has this update (data is interned or SYMEXP_NULL, so equal
    // updates are equal pointers)
    for (ref_elem_t *e = rd->ref->buckets[ref_hash(var, data) & rd->ref->mask]; e != NULL; e = e->hnext) {
        if (e->old == var && rd->upd->arr[e->new_elem] == data) {
            return e->new_elem;
        }
    }

    vars_t new = rd->vm->next_var; // next_var is incremented during rdata_add when adding into vmap
    rdata_add(rd, var, new, data);
    return new;
}

qBDD my_mtbdd_symb_refine_i(qBDD p_map, qBDD p_val, size_t rdata) {
    /* Side-effecting apply: must not reuse cached results from a prior refine
     * with a different (or recycled) rdata pointer. Cache keys use (int)param. */
    clearOpCache();
    return binary_apply_guarded_param(
        p_map, 
        p_val, 
        mtbdd_symb_refine_i, 
        rdata);
}

void symb_eval_expr(coef_t res, const symexp_t *expr, coef_t *map)
{
    set_ui_generic(res, 0);
    if (expr == NULL) {
        return;
    }

    coef_t imm_res;
    // cppcheck-suppress uninitvar ; init_generic is what initialises it
    init_generic(imm_res);

    const bool big = (expr->flags & SYMEXP_F_BIG) != 0;
    for (size_t i = 0; i < expr->nterms; i++) {
        const symexp_term_t *t = &expr->terms[i];
        const int64_t c = t->coef; // 0 in a big expression
#if defined(LEAF_BACKEND_GMP)
        /* Straight into the sum, without a temporary. long is 32 bits on
         * Wasm32: what does not fit goes through the mpz_t below. */
        if (!big && c >= -EVAL_COEF_UI_MAX && c <= EVAL_COEF_UI_MAX) {
            if (c == 1) {
                mpz_add(res, res, map[t->var]);
            }
            else if (c == -1) {
                mpz_sub(res, res, map[t->var]);
            }
            else if (c > 0) {
                mpz_addmul_ui(res, map[t->var], (unsigned long)c);
            }
            else {
                mpz_submul_ui(res, map[t->var], (unsigned long)-c);
            }
            continue;
        }
#endif
        // gets the value of variable before loop
        set_generic(imm_res, map[t->var]);
        // multiplies by the coefficient in the expression
#if !defined(LEAF_BACKEND_GMP)
        if (!big && c >= -EVAL_COEF_D_MAX && c <= EVAL_COEF_D_MAX) {
            if (c != 1) {
                mul_d_generic(imm_res, imm_res, (double)c);
            }
        }
        else
#endif
        {
            mpz_t coef;
            mpz_init(coef);
            symexp_coef_get(expr, i, coef);
            mul_mpz_generic(imm_res, imm_res, coef);
            mpz_clear(coef);
        }
#if !defined(LEAF_BACKEND_GMP)
        /* Per-term 1/√2 from float-symbolic T/Tdg (not the global H scale). */
        for (uint32_t s = 0; s < t->sqrt2_inv; s++) {
            mul_sqrt2inv_generic(imm_res, imm_res);
        }
#endif
        // adds to the result map
        add_generic(res, res, imm_res);
    }
    clear_generic(imm_res);
}

/**
 * Evaluates the given variable according to the rdata expression and the map, saves the value into new_map
 */
static void eval_var(size_t var, rdata_t *rdata, coef_t *map, coef_t *new_map)
{
    symexp_t *expr = (symexp_t*)rdata->upd->arr[var];
    if (expr == SYMEXP_NULL) {
        expr = NULL;    // the zero update
    }
    symb_eval_expr(new_map[var], expr, map);
}

// ========================================

void init_symb_backend()
{
    init_terminal_symb_val_i();
    init_terminal_symb_map_i();
}



/**
 * Returns true if no errors will occur during evaluation (for value MTBDDs with reduced 0 leaves)
 */

bool symb_refine(mtbdd_symb_t *symbc, rdata_t *rdata)
{
    qBDD refined = my_mtbdd_symb_refine_i(symbc->map, symbc->val,
                                          (size_t)(uintptr_t)rdata);
    qBDD_protect(refined);
    bool is_finished = (rdata->ref->first == NULL);

    // Check if the MTBDD can truly be reduced (= all 0 leafs remain unchanged)
    if (!symbc->is_refined && symbc->is_reduced) {
        is_finished = can_be_reduced(symbc, rdata) && is_finished; // In this order so can_be_reduced() is always called 230
        symbc->is_refined = true; // Reduce errors would already appear, so don't check again
                                  // (can be in this if because first refine is always reduced)
    }

    MEDUSA_DBG(.cat = MEDUSA_DBG_SYMB, .evt = "refine", .where = "symb_refine",
               .use_bdd = 1, .bdd = (int)refined, .ref = medusa_dbg_bdd_ref((int)refined),
               .is_false = qBDD_isFalse(refined), .leaves = qBDD_leafcount(refined),
               .note = is_finished ? "finished" : "continue");

    if (!is_finished) {
        // Reset symbolic simulation and replace map/val (drop old protects)
        resetInvSqrtCoeffSymb();
        qBDD_unprotect(symbc->map);
        qBDD_unprotect(symbc->val);
        symbc->map = refined;
        symbc->val = my_mtbdd_map_to_symb_val_i(refined,
                                                (size_t)(uintptr_t)symbc->vm->map,
                                                symbc->is_reduced);
        qBDD_protect(symbc->val);
        return is_finished;
    }

    qBDD_unprotect(refined);
    return is_finished;
}

/**
 * Releases what symb_init set up for a symbolic loop - at the end of the loop
 * (symb_eval) or when it is abandoned (symb_abort).
 *
 * The forced GC empties the operation and node caches: the symbolic
 * operations are cached under the vmap's address, which the next loop's vmap
 * can get again, so without it the next loop could be served this one's
 * results.
 */
static void symb_release(mtbdd_symb_t *symbc)
{
    vmap_delete(symbc->vm);
    symbc->vm = NULL;
    qBDD_unprotect(symbc->map);
    qBDD_unprotect(symbc->val);
    clearInvSqrtCoeffSymb();
    forceGC();
}

void symb_eval(qBDD *circ,  mtbdd_symb_t *symbc, uint64_t iters, rdata_t *rdata)
{
#ifdef MEDUSA_DEBUG
    size_t pa = 0, pf = 0, wa = 0;
    medusa_mem_get(&pa, &pf, &wa);
    MEDUSA_DBG(.cat = MEDUSA_DBG_SYMB, .evt = "eval_enter", .where = "symb_eval",
               .use_bdd = 1, .bdd = (int)*circ, .ref = medusa_dbg_bdd_ref((int)*circ),
               .is_false = qBDD_isFalse(*circ), .leaves = qBDD_leafcount(*circ),
               .use_iters = 1, .iters = iters,
               .use_mem = 1, .pimpl_live = pa - pf, .wrap_allocs = wa);
#endif

    coef_t *new_map = my_malloc(sizeof(coef_t) * symbc->vm->msize);

    for (size_t i = 0; i < symbc->vm->msize; i++) {
        init_generic(new_map[i]);
    }
    coef_t *temp_map;

#if !defined(LEAF_BACKEND_GMP)
    leaf_primitive_t scale_primitive;
    init_generic(scale_primitive);
    inv_sqrt2_pow_generic(scale_primitive, globalSquareRootCoeffSymb);
#endif 
    for (uint64_t i = 0; i < iters; i++) {
        // update new_map
        for (vars_t v = 0; v < symbc->vm->next_var; v++) {
            eval_var(v, rdata, symbc->vm->map, new_map);
        }

#if !defined(LEAF_BACKEND_GMP)
        // mul by the inverse sqrt coeff per iteration
        for (vars_t v = 0; v < symbc->vm->next_var; v++)
            mul_generic(new_map[v], new_map[v], scale_primitive);
#endif
        // swap maps
        temp_map = symbc->vm->map;
        symbc->vm->map = new_map;
        new_map = temp_map;
    }

    qBDD next = my_mtbdd_from_symb_i(symbc->map, (size_t)symbc->vm->map);
    MEDUSA_DBG(.cat = MEDUSA_DBG_SYMB, .evt = "from_symb", .where = "symb_eval",
               .use_bdd = 1, .bdd = (int)next, .ref = medusa_dbg_bdd_ref((int)next),
               .is_false = qBDD_isFalse(next), .leaves = qBDD_leafcount(next),
               .use_iters = 1, .iters = iters);

    qBDD_protect(next);
    qBDD_unprotect(*circ);
    *circ = next;

#if defined(LEAF_BACKEND_GMP)
    mulInvSqrtSymbCoeff((unsigned long)iters);
    addInvSqrtCoeffs();
#endif
    // dealloc aux variable
    for (size_t i = 0; i < symbc->vm->msize; i++) {
        clear_generic(new_map[i]);
    }
    free(new_map);

    MEDUSA_DBG(.cat = MEDUSA_DBG_GC, .evt = "forceGC_before", .where = "symb_eval",
               .use_bdd = 1, .bdd = (int)*circ, .ref = medusa_dbg_bdd_ref((int)*circ),
               .is_false = qBDD_isFalse(*circ), .leaves = qBDD_leafcount(*circ),
               .use_iters = 1, .iters = iters);
    symb_release(symbc);
    MEDUSA_DBG(.cat = MEDUSA_DBG_GC, .evt = "forceGC_after", .where = "symb_eval",
               .use_bdd = 1, .bdd = (int)*circ, .ref = medusa_dbg_bdd_ref((int)*circ),
               .is_false = qBDD_isFalse(*circ), .leaves = qBDD_leafcount(*circ),
               .use_iters = 1, .iters = iters);
}

void symb_abort(mtbdd_symb_t *symbc)
{
    symb_release(symbc);
}

/* end of "symb_utils.c" */