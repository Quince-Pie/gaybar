#include "suggest.h"
#include <stdint.h>
#include <string.h>

static constexpr size_t max_token_len = 64;

static uint8_t lower_ascii(char c)
{
    unsigned char u = (unsigned char)c;
    return (u >= 'A' && u <= 'Z') ? (uint8_t)(u + ('a' - 'A')) : u;
}

unsigned gb_cli_edit_distance(const char *a, size_t a_len, const char *b, size_t b_len)
{
    if (a_len > max_token_len || b_len > max_token_len)
        return 255u;
    uint8_t buf0[max_token_len + 1] = {};
    uint8_t buf1[max_token_len + 1] = {};
    uint8_t buf2[max_token_len + 1] = {};
    uint8_t *row0 = buf0, *row1 = buf1, *row2 = buf2;

    for (size_t j = 0; j <= b_len; ++j)
        row1[j] = (uint8_t)j;

    for (size_t i = 1; i <= a_len; ++i) {
        row2[0] = (uint8_t)i;
        uint8_t ai = lower_ascii(a[i - 1]);
        for (size_t j = 1; j <= b_len; ++j) {
            uint8_t bj = lower_ascii(b[j - 1]);
            unsigned cost = ai == bj ? 0u : 1u;
            unsigned del = (unsigned)row1[j] + 1u;
            unsigned ins = (unsigned)row2[j - 1] + 1u;
            unsigned sub = (unsigned)row1[j - 1] + cost;
            unsigned best = del < ins ? del : ins;
            if (sub < best)
                best = sub;
            if (i > 1 && j > 1 && ai == lower_ascii(b[j - 2]) && lower_ascii(a[i - 2]) == bj) {
                unsigned trans = (unsigned)row0[j - 2] + 1u;
                if (trans < best)
                    best = trans;
            }
            row2[j] = (uint8_t)best;
        }
        uint8_t *tmp = row0;
        row0 = row1;
        row1 = row2;
        row2 = tmp;
    }
    return row1[b_len];
}

static const char *strip_dashes(const char *s, size_t *out_len)
{
    while (*s == '-')
        ++s;
    const char *eq = strchr(s, '=');
    *out_len = eq ? (size_t)(eq - s) : strlen(s);
    return s;
}

const char *gb_cli_suggest(const char *input, const char *const *candidates, size_t count)
{
    if (!input || !*input || !candidates || !count)
        return nullptr;
    size_t in_len = 0;
    const char *in_stem = strip_dashes(input, &in_len);
    if (!in_len || in_len > max_token_len)
        return nullptr;

    unsigned max_allowed = in_len <= 3 ? 1u : in_len <= 6 ? 2u : 3u;
    unsigned best_score = 255u;
    const char *best = nullptr;

    for (size_t i = 0; i < count; ++i) {
        const char *cand = candidates[i];
        if (!cand || !*cand)
            continue;
        size_t cand_len = 0;
        const char *cand_stem = strip_dashes(cand, &cand_len);
        if (!cand_len || cand_len > max_token_len)
            continue;

        /* Unambiguous prefix of length >= 3 (e.g. '--outp' -> '--output'). */
        if (in_len >= 3 && in_len < cand_len && !strncmp(in_stem, cand_stem, in_len)) {
            unsigned pref_cost = cand_len - in_len <= 4 ? 1u : 2u;
            if (pref_cost < best_score) {
                best_score = pref_cost;
                best = cand;
                continue;
            }
        }

        unsigned dist = gb_cli_edit_distance(in_stem, in_len, cand_stem, cand_len);
        if (dist <= max_allowed && dist < best_score) {
            best_score = dist;
            best = cand;
        }
    }
    return best;
}
