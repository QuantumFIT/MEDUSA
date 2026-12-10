/* Configure-time check (CMakeLists.txt): does f128 compile and link here?
 * The same calls as the f128 leaf: round, sqrt, pow and the decimal output,
 * from glibc's *f128 functions or from long double where that is binary128. */
#include "leaf_primitive_double.h"

int main(int argc, char **argv)
{
    char buf[64];
    leaf_scalar_t x = (leaf_scalar_t)argc;
    (void)argv;
    x = LEAF_POW(LEAF_SQRT(LEAF_ROUND(x)), x);
#if defined(LEAF_QUAD_IS_LONG_DOUBLE)
    snprintf(buf, sizeof buf, "%.30Lg", x);
#else
    strfromf128(buf, sizeof buf, "%.30g", x);
#endif
    return buf[0] == '\0';
}
