#ifndef GAYBAR_GPU_REPAINT_H
#define GAYBAR_GPU_REPAINT_H
#include "render/patch.h"
#include <stdbit.h>
#include <string.h>

/* One optional model per output. Tokens survive out-of-order slot releases
 * and distinguish evicted profiles even if the same class returns. */
struct gb_repaint_domain {
    uint64_t device, modifier;
    uint32_t format, width, height, encoding;
};
enum { GB_REPAINT_PROFILES = 8, GB_REPAINT_TRIALS = 3 };
struct gb_repaint_profile {
    uint64_t token, last, elapsed[2][GB_REPAINT_TRIALS];
    uint32_t key, interval, remaining;
    uint8_t complete[2], pending[2], winner;
    bool settled;
};
struct gb_repaint_policy {
    struct gb_repaint_domain domain;
    uint64_t next;
    struct gb_repaint_profile profile[GB_REPAINT_PROFILES];
};
struct gb_repaint_choice {
    uint64_t token;
    uint32_t mode;
};
static inline uint64_t gb_repaint_median(const uint64_t t[3])
{
    if ((t[0] <= t[1] && t[1] <= t[2]) || (t[2] <= t[1] && t[1] <= t[0]))
        return t[1];
    return (t[1] <= t[0] && t[0] <= t[2]) || (t[2] <= t[0] && t[0] <= t[1]) ? t[0] : t[2];
}
static inline struct gb_repaint_choice gb_repaint_choose(struct gb_repaint_policy *p,
                                                         struct gb_repaint_domain d,
                                                         uint64_t sequence, size_t draws,
                                                         uint64_t repair, bool repeat)
{
    struct gb_repaint_choice full = {.mode = GB_REDRAW_PRESENT_FULL};
    if (!p || !repair)
        return full;
    if (p->domain.device != d.device || p->domain.modifier != d.modifier ||
        p->domain.width != d.width || p->domain.height != d.height ||
        p->domain.format != d.format || p->domain.encoding != d.encoding) {
        memset(p->profile, 0, sizeof(p->profile));
        p->domain = d;
    }
    uint32_t fraction = stdc_bit_width((uint64_t)d.width * d.height) - stdc_bit_width(repair);
    uint32_t key = (stdc_bit_width(draws) << 8) | (fraction << 1) | (unsigned)repeat;
    struct gb_repaint_profile *s = p->profile;
    for (unsigned i = 0; i < GB_REPAINT_PROFILES; ++i) {
        struct gb_repaint_profile *v = p->profile + i;
        if (v->token && v->key == key) {
            s = v;
            break;
        }
        if (v->last < s->last)
            s = v;
    }
    if (!s->token || s->key != key) {
        if (p->next == UINT64_MAX)
            return full;
        *s = (struct gb_repaint_profile){.token = ++p->next, .key = key, .interval = 64};
    }
    s->last = sequence;
    uint32_t selected = s->winner ? GB_REDRAW_DRAW_RECTS : GB_REDRAW_PRESENT_FULL;
    if (s->settled) {
        if (s->remaining == UINT32_MAX)
            return (struct gb_repaint_choice){.mode = selected};
        if (s->remaining) {
            --s->remaining;
            return (struct gb_repaint_choice){.mode = selected};
        }
        memset(s->complete, 0, sizeof(s->complete));
        s->settled = false;
        if (s->interval <= UINT32_MAX / 2)
            s->interval *= 2;
    }
    unsigned a = s->complete[0] + s->pending[0], b = s->complete[1] + s->pending[1];
    if (a == GB_REPAINT_TRIALS && b == GB_REPAINT_TRIALS)
        return (struct gb_repaint_choice){.mode = selected};
    /* Counterbalance successive pairs. Frames already in flight have a
     * reservation but never count as completed observations. */
    unsigned arm = a == b ? a % 2 : a > b;
    ++s->pending[arm];
    return (struct gb_repaint_choice){s->token,
                                      arm ? GB_REDRAW_DRAW_RECTS : GB_REDRAW_PRESENT_FULL};
}
static inline void gb_repaint_finish(struct gb_repaint_policy *p, struct gb_repaint_choice choice,
                                     uint64_t elapsed, bool unavailable)
{
    if (!p || !choice.token)
        return;
    for (unsigned i = 0; i < GB_REPAINT_PROFILES; ++i) {
        struct gb_repaint_profile *s = p->profile + i;
        if (s->token != choice.token)
            continue;
        unsigned arm = choice.mode == GB_REDRAW_DRAW_RECTS;
        if (!s->pending[arm])
            return;
        --s->pending[arm];
        if (s->settled)
            return;
        if (unavailable) {
            s->settled = true;
            s->winner = 0;
            s->remaining = UINT32_MAX;
            return;
        }
        if (!elapsed)
            return;
        s->elapsed[arm][s->complete[arm]++] = elapsed;
        if (s->complete[0] == GB_REPAINT_TRIALS && s->complete[1] == GB_REPAINT_TRIALS) {
            s->winner = gb_repaint_median(s->elapsed[1]) < gb_repaint_median(s->elapsed[0]);
            s->settled = true;
            s->remaining = s->interval;
        }
        return;
    }
}
#endif
