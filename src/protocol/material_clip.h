#ifndef GAYBAR_PROTOCOL_MATERIAL_CLIP_H
#define GAYBAR_PROTOCOL_MATERIAL_CLIP_H
#include "material.h"
#include <float.h>

/* Clip distant circular caps in viewport coordinates before narrowing to
 * SkScalar or integer cells. Binary64 inputs can square to exponents ±2150. */
static_assert(LDBL_MAX_EXP > 2200 && LDBL_MIN_EXP < -2200);
struct gb_cap_circle {
    long double x, y, constant;
};
struct gb_pane_clip {
    long double x[4], y[4], radius;
    struct gb_cap_circle caps[2][2];
};

/* Error-free grow-expansion and product. A cap constant sums at most 19
 * products (two three-term center squares and -r²), two components each. */
struct gb_cap_sum {
    long double terms[40];
    unsigned count;
};
static inline void gb_cap_add(struct gb_cap_sum *s, long double q)
{
    unsigned used = 0;
    for (unsigned i = 0; i < s->count; ++i) {
        long double v = s->terms[i], sum = q + v, b = sum - q;
        long double tail = (q - (sum - b)) + (v - b);
        if (tail != 0)
            s->terms[used++] = tail;
        q = sum;
    }
    if (q != 0 || !used)
        s->terms[used++] = q;
    s->count = used;
}
static inline void gb_cap_product(struct gb_cap_sum *s, long double a, long double b)
{
    long double product = a * b;
    gb_cap_add(s, fmal(a, b, -product));
    gb_cap_add(s, product);
}
static inline struct gb_cap_sum gb_cap_center(double start, double length, double radius, bool far)
{
    struct gb_cap_sum s = {};
    gb_cap_add(&s, (long double)start);
    if (far)
        gb_cap_add(&s, (long double)length);
    gb_cap_add(&s, far ? -(long double)radius : (long double)radius);
    return s;
}
static inline struct gb_pane_clip gb_pane_clip_make(struct gb_material_rect b, double radius)
{
    struct gb_pane_clip out = {};
    struct gb_cap_sum xx[2], yy[2];
    out.radius = (long double)radius;
    out.x[0] = (long double)b.x;
    out.y[0] = (long double)b.y;
    out.x[3] = (long double)b.x + (long double)b.width;
    out.y[3] = (long double)b.y + (long double)b.height;
    for (unsigned i = 0; i < 2; ++i) {
        xx[i] = gb_cap_center(b.x, b.width, radius, i != 0);
        yy[i] = gb_cap_center(b.y, b.height, radius, i != 0);
        out.x[i + 1] = xx[i].terms[xx[i].count - 1];
        out.y[i + 1] = yy[i].terms[yy[i].count - 1];
    }
    for (unsigned x = 0; x < 2; ++x)
        for (unsigned y = 0; y < 2; ++y) {
            struct gb_cap_sum sum = {};
            gb_cap_product(&sum, -out.radius, out.radius);
            for (unsigned i = 0; i < xx[x].count; ++i)
                for (unsigned j = 0; j < xx[x].count; ++j)
                    gb_cap_product(&sum, xx[x].terms[i], xx[x].terms[j]);
            for (unsigned i = 0; i < yy[y].count; ++i)
                for (unsigned j = 0; j < yy[y].count; ++j)
                    gb_cap_product(&sum, yy[y].terms[i], yy[y].terms[j]);
            out.caps[x][y] =
                (struct gb_cap_circle){out.x[x + 1], out.y[y + 1], sum.terms[sum.count - 1]};
        }
    return out;
}
static inline bool gb_cap_inside(struct gb_cap_circle c, long double x, long double y)
{
    /* x and y are viewport-local. Cancellation in the constant was resolved
     * before evaluation, so boundary error scales with viewport precision. */
    return fmal(x, x, fmal(y, y, fmal(-2 * c.x, x, fmal(-2 * c.y, y, c.constant)))) <= 0;
}
#endif
