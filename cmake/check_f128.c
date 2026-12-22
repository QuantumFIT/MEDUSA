/* Configure-time check (CMakeLists.txt): does f128 compile and link here?
 * The same calls as the f128 leaf: round, sqrt, pow and the decimal output,
 * from glibc's *f128 functions, from long double where that is binary128, or
 * from libquadmath (CMakeLists.txt retries with it when the first link fails). */
#include "leaf_primitive_double.h"

int main(int argc, char **argv)
{
    char buf[64];
    leaf_scalar_t x = (leaf_scalar_t)argc;
    (void)argv;
    x = LEAF_POW(LEAF_SQRT(LEAF_ROUND(x)), x);
    LEAF_QUAD_TO_STR(buf, sizeof buf, x);
    return buf[0] == '\0';
}
