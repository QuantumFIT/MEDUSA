#include "mtbdd_symb_map.h"
#include <inttypes.h>
#include "error.h"
#include "interface.h"
#include "mtbdd.h"

/// Realloc step for vmap
#define REALLOC_COEF 2
/// Initial number of buckets of the terminal mapping (a power of two)
#define MAP_BUCKETS_INIT 64
/// The terminal mapping grows when it holds more entries per bucket than this
#define MAP_AVG_LEN_MAX 2

static inline size_t map_hash(qBDD a)
{
    uint64_t h = (uint64_t)a * UINT64_C(0x9e3779b97f4a7c15);
    return (size_t)(h ^ (h >> 32));
}

void vmap_init(vmap_t **vm, size_t size)
{
    *vm = my_malloc(sizeof(vmap_t));
    (*vm)->msize = size;
    (*vm)->map = my_malloc(sizeof(coef_t) * size);
    (*vm)->next_var = 0;
    (*vm)->buckets = my_calloc(MAP_BUCKETS_INIT, sizeof(mapping_entry_t *));
    (*vm)->mask = MAP_BUCKETS_INIT - 1;
    (*vm)->count = 0;
}

void vmap_check_new_vars(const vmap_t *vm, vars_t n)
{
    if (n > VARS_MAX - vm->next_var) {
        error_exit("Too many symbolic variables (at most %" PRIu32 ").\n", VARS_MAX);
    }
}

void vmap_add(vmap_t *vm, vars_t old)
{
    vmap_check_new_vars(vm, 1);
    if (vm->next_var >= vm->msize) {
        size_t old_msize = vm->msize;
        vm->msize *= REALLOC_COEF;
        vm->map = my_realloc(vm->map, sizeof(coef_t) * vm->msize);

        for (size_t i = old_msize; i < vm->msize; i++) {
            init_generic(vm->map[i]);
        }
    }

    init_set_generic(vm->map[vm->next_var], vm->map[old]);
    vm->next_var++;
}


void vmap_clear(vmap_t *vm)
{
    for (size_t i = 0; i < vm->next_var; i++) {
        clear_generic(vm->map[i]);
    }
    free(vm->map);
    vm->msize = 0;
}

void vmap_delete(vmap_t *vm)
{
    for (size_t b = 0; b <= vm->mask; b++) {
        mapping_entry_t *e = vm->buckets[b];
        while (e != NULL) {
            mapping_entry_t *next = e->next;
            free(e);
            e = next;
        }
    }
    free(vm->buckets);
    vmap_clear(vm);
    free(vm);
}

qBDD vmap_lookup(vmap_t *m, qBDD a) {
    for (mapping_entry_t *e = m->buckets[map_hash(a) & m->mask]; e; e = e->next) {
        if (e->original == a) return e->mapped;
    }
    return 0;
}

static void map_grow(vmap_t *m)
{
    size_t n = (m->mask + 1) * 2;
    mapping_entry_t **nb = my_calloc(n, sizeof(mapping_entry_t *));
    for (size_t b = 0; b <= m->mask; b++) {
        mapping_entry_t *e = m->buckets[b];
        while (e != NULL) {
            mapping_entry_t *next = e->next;
            size_t idx = map_hash(e->original) & (n - 1);
            e->next = nb[idx];
            nb[idx] = e;
            e = next;
        }
    }
    free(m->buckets);
    m->buckets = nb;
    m->mask = n - 1;
}

void vmap_insert(vmap_t *m, qBDD orig, qBDD mapped) {
    mapping_entry_t *e = my_malloc(sizeof(mapping_entry_t));
    e->original = orig;
    e->mapped = mapped;
    mapping_entry_t **slot = &m->buckets[map_hash(orig) & m->mask];
    e->next = *slot;
    *slot = e;
    m->count++;
    if (m->count > MAP_AVG_LEN_MAX * (m->mask + 1)) {
        map_grow(m);
    }
}

qBDD my_mtbdd_to_symb_map_i(qBDD t, size_t m) {
    return unary_apply_guarded(t, mtbdd_to_symb_map_i, m);
}

/* end of "mtbdd_symb_map.c" */
