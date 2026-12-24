#ifndef INTERFACE_NORM_H
#define INTERFACE_NORM_H

#include <stddef.h>   /* size_t (leafCacheCount) */

#ifdef __cplusplus
#include <gmp.h>
extern "C" {
#endif


/* *************************************************************************
 * Inverse square root coefficient management
 * ************************************************************************* */

/**
 * @brief Increments the global inverse square root coefficient by one step.
 */
void incInvSqrtCoeff();

/**
 * @brief Increments the symbolic inverse square root coefficient by one step.
 */
void incInvSqrtCoeffSymb();

/**
 * @brief Initialises the symbolic inverse square root coefficient to its base value.
 */
void initInvSqrtCoeffSymb();

/**
 * @brief Resets and frees the normal inverse square root coefficient.
 */
void clearInvSqrtCoeffNormal();
/** Frees the leaf's cached value blocks (see leaf_reim_double.c). Both
 *  backends' freePackage call it once the terminals are gone (after bdd_done /
 *  sylvan_quit); it also runs at exit. */
void leafCacheRelease(void);
/** For tests: the number of blocks on that list, and whether the list is on
 *  for this run (it is off on Sylvan, under ASan, with -DMEDUSA_NO_LEAF_CACHE
 *  and with MEDUSA_NO_LEAF_CACHE set in the environment). Both are 0 for a
 *  leaf without a list. */
size_t leafCacheCount(void);
int leafCacheActive(void);

/**
 * @brief Resets and frees the symbolic inverse square root coefficient.
 */
void clearInvSqrtCoeffSymb();

/**
 * @brief Multiplies the symbolic inverse square root coefficient by an unsigned integer.
 * @param mul The multiplier to apply
 */
void mulInvSqrtSymbCoeff(unsigned long mul);

/**
 * @brief Adds the symbolic coefficient into the normal coefficient accumulator.
 */
void addInvSqrtCoeffs();

/**
 * @brief Resets the symbolic coefficient back to its initial state without freeing.
 */
void resetInvSqrtCoeffSymb();


#ifdef __cplusplus
}
#endif

#endif /* INTERFACE_NORM_H */
