/* Configure-time check (CMakeLists.txt): does the f128 leaf header take the
 * libquadmath route (no glibc *f128 functions, __float128 with quadmath.h)?
 * Compiles only where it does. Decided from the header rather than from a
 * failed link, so it also holds where try_compile does not link at all
 * (CMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY). */
#include "leaf_primitive_double.h"
#ifndef LEAF_QUAD_LIBQUADMATH
#error "the f128 leaf header does not use libquadmath here"
#endif
int main(void) { return 0; }
