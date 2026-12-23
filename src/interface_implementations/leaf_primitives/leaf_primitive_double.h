/* leaf_primitive_double.h */
#ifndef LEAF_PRIMITIVE_DOUBLE_H
#define LEAF_PRIMITIVE_DOUBLE_H

/* glibc's _Float128 functions (roundf128, sqrtf128, powf128, strfromf128),
 * which f128 uses instead of libquadmath. Must precede <math.h>/<stdlib.h>. */
#ifndef __STDC_WANT_IEC_60559_TYPES_EXT__
#define __STDC_WANT_IEC_60559_TYPES_EXT__ 1
#endif
#include <float.h>
#include <math.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>

#ifndef LEAF_PRIMITIVE_DEFINED
#define LEAF_PRIMITIVE_DEFINED

/* Select type via -DLEAF_FLOAT_TYPE=0/1/2/3 */
#define LEAF_TYPE_FLOAT       0
#define LEAF_TYPE_DOUBLE      1
#define LEAF_TYPE_LONGDOUBLE  2
#define LEAF_TYPE_QUAD        3

#ifndef LEAF_FLOAT_TYPE
#define LEAF_FLOAT_TYPE LEAF_TYPE_DOUBLE   // default
#endif

/*  float  */
#if LEAF_FLOAT_TYPE == LEAF_TYPE_FLOAT
typedef float           leaf_primitive_t[1];
typedef float           leaf_scalar_t;
#define LEAF_ROUND      roundf
#define LEAF_ZERO       0.0f
#define LEAF_ONE        1.0f
#define LEAF_ABS        fabsf
#define LEAF_SQRT       sqrtf
#define LEAF_POW        powf
#define LEAF_ISNAN(x)   ((x) != (x))
#ifndef LEAF_REL_EPS
#define LEAF_REL_EPS    1e-6f
#endif
#ifndef LEAF_ABS_EPS
#define LEAF_ABS_EPS    1e-6f
#endif
#define LEAF_INV_ABS_EPS (LEAF_ONE / LEAF_ABS_EPS)
#define LEAF_SQRT2INV   0.707106781f                // 1/sqrt(2), ~7 sig. digits

/*  double  */
#elif LEAF_FLOAT_TYPE == LEAF_TYPE_DOUBLE
typedef double          leaf_primitive_t[1];
typedef double          leaf_scalar_t;
#define LEAF_ROUND      round
#define LEAF_ZERO       0.0
#define LEAF_ONE        1.0
#define LEAF_ABS        fabs
#define LEAF_SQRT       sqrt
#define LEAF_POW        pow
#define LEAF_ISNAN(x)   ((x) != (x))
#ifndef LEAF_REL_EPS
#define LEAF_REL_EPS    1e-9
#endif
#ifndef LEAF_ABS_EPS
#define LEAF_ABS_EPS    1e-9
#endif
#define LEAF_INV_ABS_EPS (LEAF_ONE / LEAF_ABS_EPS)
#define LEAF_SQRT2INV   M_SQRT1_2                   // 0.7071067811865475... from <math.h>

/*  long double  */
#elif LEAF_FLOAT_TYPE == LEAF_TYPE_LONGDOUBLE
typedef long double     leaf_primitive_t[1];
typedef long double     leaf_scalar_t;
#define LEAF_ROUND      roundl
#define LEAF_ZERO       0.0L
#define LEAF_ONE        1.0L
#define LEAF_ABS        fabsl
#define LEAF_SQRT       sqrtl
#define LEAF_POW        powl
#define LEAF_ISNAN(x)   ((x) != (x))
#ifndef LEAF_REL_EPS
#define LEAF_REL_EPS    1e-12L
#endif
#ifndef LEAF_ABS_EPS
#define LEAF_ABS_EPS    1e-12L
#endif
#define LEAF_INV_ABS_EPS (LEAF_ONE / LEAF_ABS_EPS)
#define LEAF_SQRT2INV   0.707106781186547524400844362104849039L  // 80-bit full precision

/*  IEEE binary128 (f128)
 *
 * On x86_64 and aarch64 binary128 is emulated in software (soft-float calls)
 * whichever type carries it; POWER9 and s390x have it in hardware. What differs
 * is the type's name: where long double already is
 * binary128 (aarch64, riscv64 and s390x Linux) it is used directly, otherwise
 * __float128 (x86_64, ppc64le) with glibc's *f128 functions, so neither
 * needs GCC's libquadmath and clang works too. Without glibc (musl, FreeBSD,
 * macOS on x86_64 with GCC), __float128 falls back to libquadmath
 * (LEAF_QUAD_LIBQUADMATH; the build links it). arm64 macOS has neither type;
 * there (and on any other target, with SOFTFLOAT=1) f128 runs on Berkeley
 * SoftFloat, see leaf_f128_soft.h.
 * LEAF_QUAD_TO_STR(buf, size, x) prints a value with 30 significant digits. */
#elif LEAF_FLOAT_TYPE == LEAF_TYPE_QUAD
#if defined(LEAF_F128_SOFTFLOAT)
#include "leaf_f128_soft.h"

#elif LDBL_MANT_DIG == 113
#define LEAF_QUAD_IS_LONG_DOUBLE 1
typedef long double     leaf_primitive_t[1];
typedef long double     leaf_scalar_t;
#define LEAF_ROUND      roundl
#define LEAF_ZERO       0.0L
#define LEAF_ONE        1.0L
#define LEAF_ABS        fabsl
#define LEAF_SQRT       sqrtl
#define LEAF_POW        powl
#define LEAF_ISNAN(x)   ((x) != (x))
#ifndef LEAF_REL_EPS
#define LEAF_REL_EPS    1e-28L
#endif
#ifndef LEAF_ABS_EPS
#define LEAF_ABS_EPS    1e-32L
#endif
#define LEAF_INV_ABS_EPS (LEAF_ONE / LEAF_ABS_EPS)
#define LEAF_SQRT2INV   0.707106781186547524400844362104849039L
#define LEAF_QUAD_TO_STR(buf, size, x) snprintf((buf), (size), "%.30Lg", (x))

#elif defined(__SIZEOF_FLOAT128__)
/* __float128 with glibc's *f128 functions (2.26 on), else with GCC's
 * libquadmath (musl, FreeBSD, macOS on x86_64 with GCC), which the build then
 * links. With neither, the build would only fail at link time, on an undefined
 * roundf128; say so here instead. */
#if defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 26))
#define LEAF_QUAD_GLIBC 1
#elif defined(__has_include)
#if __has_include(<quadmath.h>)
#define LEAF_QUAD_LIBQUADMATH 1
#endif
#endif
#if !defined(LEAF_QUAD_GLIBC) && !defined(LEAF_QUAD_LIBQUADMATH)
#error "LEAF_FLOAT_TYPE=3 (f128) needs glibc's roundf128/sqrtf128/powf128/strfromf128 (glibc 2.26 or newer is needed) or GCC's libquadmath (quadmath.h), and this platform has neither: use f128 on SoftFloat (SOFTFLOAT=1 with the Makefile, which builds SoftFloat itself; CMake takes it by itself), or build another leaf type, e.g. f64 (make buddy_doubles_f64, or -DMEDUSA_FLOAT_TYPES=f64 with CMake)"
#endif

#ifdef LEAF_QUAD_LIBQUADMATH
#include <quadmath.h>
typedef __float128      leaf_primitive_t[1];
typedef __float128      leaf_scalar_t;
#define LEAF_ROUND      roundq
#define LEAF_SQRT       sqrtq
#define LEAF_POW        powq
#define LEAF_ABS        fabsq
#define LEAF_QUAD_TO_STR(buf, size, x) quadmath_snprintf((buf), (size), "%.30Qg", (x))
#else
/* Declared here, not left to glibc's headers, for two reasons: glibc declares
 * its *f128 functions only for compilers it trusts with _Float128, which
 * excludes clang; and only where __STDC_WANT_IEC_60559_TYPES_EXT__ (defined at
 * the top of this header) came before the first libc header, which a file that
 * includes <stdlib.h> before this header breaks. libm and libc export them
 * regardless, and on these targets _Float128 and __float128 share one ABI. In
 * C, GCC's _Float128 and __float128 are one type, so repeating glibc's own
 * declarations is harmless; in C++ they are distinct types, so only clang's
 * case (no glibc declarations at all) is covered there. */
#if !__HAVE_FLOAT128 || !defined(__cplusplus)
#ifdef __cplusplus
extern "C" {
#endif
extern __float128 roundf128(__float128);
extern __float128 sqrtf128(__float128);
extern __float128 powf128(__float128, __float128);
extern int strfromf128(char *, size_t, const char *, __float128);
#ifdef __cplusplus
}
#endif
#endif
typedef __float128      leaf_primitive_t[1];
typedef __float128      leaf_scalar_t;
#define LEAF_ROUND      roundf128
#define LEAF_SQRT       sqrtf128
#define LEAF_POW        powf128
#define LEAF_QUAD_TO_STR(buf, size, x) strfromf128((buf), (size), "%.30g", (x))

/* Clear sign bit; avoids a fabsf128 call on the hot snap path.
 * {lo, hi} is little-endian binary128: x86_64 and ppc64le, the only glibc
 * targets that take this branch. */
static inline leaf_scalar_t leaf_abs_q(leaf_scalar_t x) {
    union { __float128 f; struct { uint64_t lo, hi; } u; } v = { .f = x };
    v.u.hi &= ~((uint64_t)1 << 63);
    return v.f;
}
#define LEAF_ABS(x) leaf_abs_q(x)
#endif
#define LEAF_ZERO       0.0q
#define LEAF_ONE        1.0q
#define LEAF_ISNAN(x)   ((x) != (x))
#ifndef LEAF_REL_EPS
#define LEAF_REL_EPS    1e-28q
#endif
#ifndef LEAF_ABS_EPS
#define LEAF_ABS_EPS    1e-32q
#endif
#define LEAF_INV_ABS_EPS (LEAF_ONE / LEAF_ABS_EPS)
#define LEAF_SQRT2INV   0.707106781186547524400844362104849039q

#else
#error "LEAF_FLOAT_TYPE=3 (f128, the default) needs an IEEE binary128 type: __float128 or a 128-bit long double. This target has neither (e.g. arm64 macOS): use f128 on SoftFloat (SOFTFLOAT=1 with the Makefile, the default on macOS, which builds SoftFloat itself; CMake takes it by itself), or build another leaf type, e.g. f64 (make buddy_doubles_f64, or -DMEDUSA_FLOAT_TYPES=f64 with CMake)"
#endif

#else
#error "Unknown LEAF_FLOAT_TYPE"
#endif

/*
 * Bytes of leaf_scalar_t that actually carry the value.
 *
 * This is not always sizeof(leaf_scalar_t). The x87 80-bit long double is ten
 * bytes of value padded out to sixteen for alignment, and the six padding bytes
 * are indeterminate - they hold whatever was in the storage beforehand, since
 * leaves are malloc'd rather than zeroed.
 *
 * That matters because cmp_generic compares scalars numerically (a[0] == b[0])
 * while hash_comb_generic hashes their representation. Folding the padding into
 * the hash breaks the hash/equality contract: two leaves that compare equal can
 * hash differently depending on leftover heap contents, so terminal dedup starts
 * storing duplicates of the same amplitude. Symptoms are intermittent and
 * load-dependent, and only long double is affected - float, double and
 * __float128 have no padding.
 *
 * LDBL_MANT_DIG identifies the representation: 64 is the x87 extended format,
 * 113 IEEE binary128, 53 a long double that is really a double.
 */
#include <float.h>

#ifndef LEAF_SCALAR_IS_SOFT   /* leaf_f128_soft.h defines all of the below itself */

/* Operators for the few call sites outside the leaf primitives; they exist
 * so the same code also builds on the SoftFloat scalar. */
#define LEAF_S_ADD(a, b)      ((a) + (b))
#define LEAF_S_SUB(a, b)      ((a) - (b))
#define LEAF_S_MUL(a, b)      ((a) * (b))
#define LEAF_S_LT(a, b)       ((a) < (b))
#define LEAF_S_LE(a, b)       ((a) <= (b))
#define LEAF_S_IS_ZERO(x)     ((x) == LEAF_ZERO)
#define LEAF_S_TO_DOUBLE(x)   ((double)(x))
#define LEAF_S_FROM_DOUBLE(d) ((leaf_scalar_t)(d))

static inline leaf_scalar_t leaf_sqrt2inv_pow(long k) {
    return LEAF_POW(LEAF_SQRT2INV, (leaf_scalar_t)k);
}

#if LEAF_FLOAT_TYPE == LEAF_TYPE_LONGDOUBLE && LDBL_MANT_DIG == 64
#define LEAF_SCALAR_HASH_BYTES 10
#else
#define LEAF_SCALAR_HASH_BYTES sizeof(leaf_scalar_t)
#endif

/* Hot float ops are header-inlined, GMP/MPFR keep out-of-line defs. */
#define LEAF_PRIMITIVE_OPS_INLINED 1

static inline int cmp_generic(leaf_primitive_t a, leaf_primitive_t b) {
    return !(a[0] == b[0]);
}

static inline void init_generic(leaf_primitive_t x) {
    x[0] = LEAF_ZERO;
}

static inline void init_set_generic(leaf_primitive_t dst, leaf_primitive_t src) {
    dst[0] = src[0];
}

static inline void clear_generic(leaf_primitive_t x) {
    x[0] = LEAF_ZERO;
}

static inline void mul_ui_generic(leaf_primitive_t r, leaf_primitive_t x, unsigned long c) {
    r[0] = x[0] * (leaf_scalar_t)c;
}

static inline void neg_generic(leaf_primitive_t r, leaf_primitive_t x) {
    r[0] = -x[0];
}

static inline void add_generic(leaf_primitive_t r, leaf_primitive_t a, leaf_primitive_t b) {
    r[0] = a[0] + b[0];
}

static inline void init_set_ui_generic(leaf_primitive_t x, unsigned long v) {
    x[0] = (leaf_scalar_t)v;
}

static inline int sgn_generic(leaf_primitive_t x) {
    leaf_scalar_t s = x[0];
    if (s > LEAF_ZERO) return 1;
    if (s < LEAF_ZERO) return -1;
    return 0;
}

static inline void set_ui_generic(leaf_primitive_t x, unsigned long v) {
    x[0] = (leaf_scalar_t)v;
}

static inline void set_generic(leaf_primitive_t dst, leaf_primitive_t src) {
    dst[0] = src[0];
}

static inline void mul_generic(leaf_primitive_t r, leaf_primitive_t a, leaf_primitive_t b) {
    r[0] = a[0] * b[0];
}

static inline void set_d_generic(leaf_primitive_t x, double v) {
    x[0] = (leaf_scalar_t)v;
}

static inline void sub_generic(leaf_primitive_t r, leaf_primitive_t a, leaf_primitive_t b) {
    r[0] = a[0] - b[0];
}

static inline void div_generic(leaf_primitive_t r, leaf_primitive_t a, leaf_primitive_t b) {
    r[0] = a[0] / b[0];
}

static inline void mul_d_generic(leaf_primitive_t r, leaf_primitive_t x, double s) {
    r[0] = x[0] * (leaf_scalar_t)s;
}

static inline void mul_sqrt2inv_generic(leaf_primitive_t r, leaf_primitive_t x) {
    r[0] = x[0] * (leaf_scalar_t)LEAF_SQRT2INV;
}

static inline double to_double_generic(leaf_primitive_t x) {
    return (double)x[0];
}

#endif /* !LEAF_SCALAR_IS_SOFT */

#endif /* LEAF_PRIMITIVE_DEFINED */

#ifndef LEAF_SCALAR_IS_SOFT
static inline leaf_scalar_t snap(leaf_scalar_t x) {
    if (LEAF_ISNAN(x)) {
        printf("ERROR: NaN detected. Possible numerical instability.\n");
        exit(1);
    }
    if (LEAF_ABS(x) < LEAF_ABS_EPS) return LEAF_ZERO;
    /* Multiply by a precomputed reciprocal to avoid soft-float __divtf3 on f128.
     * LEAF_INV_ABS_EPS is 1/fl(eps) rounded, so near a grid boundary this can
     * snap to a different point than LEAF_ROUND(x / LEAF_ABS_EPS) would. */
    return LEAF_ROUND(x * LEAF_INV_ABS_EPS) * LEAF_ABS_EPS;
}

#endif /* !LEAF_SCALAR_IS_SOFT */

#endif /* LEAF_PRIMITIVE_DOUBLE_H */
