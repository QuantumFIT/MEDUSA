/**
 * @file mtbdd_symb_map.h
 * @brief Symbolic variable mapping for qBDD terminals
 */

#include "symexp.h"
#include "interface.h"

#ifndef MTBDD_SYMB_MAP_H
#define MTBDD_SYMB_MAP_H

typedef struct mapping_entry {
    qBDD original;
    qBDD mapped;
    /// next entry in the same hash bucket
    struct mapping_entry *next;
} mapping_entry_t;

/// Type for saving and using the symbolic variable to value mapping
typedef struct vmap {
    /// array for saving the variable mapping to their values (complex numbers)
    leaf_primitive_t *map;
    size_t msize; 
    /// next variable index to be assigned
    vars_t next_var;
    /// mapping of original terminals to symbolic ones: a hash table keyed by
    /// the original terminal, with mask + 1 (a power of two) buckets
    mapping_entry_t **buckets;
    size_t mask;
    /// number of entries in the mapping
    size_t count;
} vmap_t;

/**
 * Allocates and initializes the variable mapping structure (the map itself only allocated)
 */
void vmap_init(vmap_t **vm, size_t size);

/**
 * Exits with an error if n more variables would not fit into vars_t. To be
 * called wherever next_var is about to grow.
 */
void vmap_check_new_vars(const vmap_t *vm, vars_t n);

/**
 * Appends the existing map with the next_var (with the same value as the 'old' variable)
 */
void vmap_add(vmap_t *vm, vars_t old);

/**
 * Clears and deallocates the map in the given mapping structure
 */
void vmap_clear(vmap_t *vm);

/**
 * Deallocates the given mapping structure
 */
void vmap_delete(vmap_t *vm);

/**
 * Looks for a mapping original - symbolic terminal
 */
qBDD vmap_lookup(vmap_t *m, qBDD a);

/**
 * Adds a mapping original - symbolic terminal (orig must not be mapped yet).
 */
void vmap_insert(vmap_t *m, qBDD orig, qBDD mapped);

/**
 * Converts the given MTBDD to a symbolic map MTBDD
 *
 * @param t a regular MTBDD
 * @param m pointer to a vmap_t mapping
 */
qBDD my_mtbdd_to_symb_map_i(qBDD t, size_t m);
#endif
/* end of "mtbdd_symb_map.h" */