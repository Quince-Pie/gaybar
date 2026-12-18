#ifndef GAYBAR_PROTOCOL_PQ_MATH_H
#define GAYBAR_PROTOCOL_PQ_MATH_H
#include <math.h>
static inline double gb_pq_code_nits(double code)
{
    double p = pow(code / 65535.0, 32.0 / 2523.0);
    return 10000.0 * pow(fmax(p - 3424.0 / 4096.0, 0.0) / (2413.0 / 128.0 - (2392.0 / 128.0) * p),
                         16384.0 / 2610.0);
}
#endif
