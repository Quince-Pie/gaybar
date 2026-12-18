#include "plan_build.h"
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool parse_u32(const char *s, uint32_t *out)
{
    if (!s || !*s || *s == '-' || *s == '+')
        return false;
    char *end = nullptr;
    errno = 0;
    unsigned long v = strtoul(s, &end, 10);
    if (errno || !end || *end || v > UINT32_MAX)
        return false;
    *out = (uint32_t)v;
    return true;
}

static bool parse_f64(const char *s, double *out)
{
    if (!s || !*s)
        return false;
    char *end = nullptr;
    errno = 0;
    double v = strtod(s, &end);
    if (errno || !end || *end)
        return false;
    *out = v;
    return true;
}

int main(int argc, char **argv)
{
    uint32_t width = 0, height = 0;
    bool have_size = false;
    struct gb_glass_element *rects = nullptr;
    size_t rect_count = 0, rect_cap = 0;
    bool have_radius = false, have_spacing = false;
    double radius = 0.0, spacing = 0.0, backing_scale = 1.0;
    uint8_t style = 0;
    bool dark = false, inactive = false;
    const char *output_path = nullptr;

    for (int i = 1; i < argc; ++i) {
        const char *arg = argv[i];
        if (!strcmp(arg, "--size")) {
            if (i + 2 >= argc || !parse_u32(argv[i + 1], &width) ||
                !parse_u32(argv[i + 2], &height)) {
                fprintf(stderr, "gaybar-glass-prepare: invalid --size\n");
                free(rects);
                return 2;
            }
            have_size = true;
            i += 2;
        } else if (!strcmp(arg, "--rect")) {
            if (i + 4 >= argc) {
                fprintf(stderr, "gaybar-glass-prepare: truncated --rect\n");
                free(rects);
                return 2;
            }
            double r[4];
            if (!parse_f64(argv[i + 1], &r[0]) || !parse_f64(argv[i + 2], &r[1]) ||
                !parse_f64(argv[i + 3], &r[2]) || !parse_f64(argv[i + 4], &r[3])) {
                fprintf(stderr, "gaybar-glass-prepare: invalid --rect\n");
                free(rects);
                return 2;
            }
            if (rect_count == rect_cap) {
                size_t next = rect_cap ? rect_cap * 2u : 8u;
                struct gb_glass_element *grown = realloc(rects, next * sizeof(*grown));
                if (!grown) {
                    free(rects);
                    return 1;
                }
                rects = grown;
                rect_cap = next;
            }
            rects[rect_count++] =
                (struct gb_glass_element){.x = r[0], .y = r[1], .w = r[2], .h = r[3]};
            i += 4;
        } else if (!strcmp(arg, "--radius")) {
            if (i + 1 >= argc || !parse_f64(argv[++i], &radius)) {
                fprintf(stderr, "gaybar-glass-prepare: invalid --radius\n");
                free(rects);
                return 2;
            }
            have_radius = true;
        } else if (!strcmp(arg, "--spacing")) {
            if (i + 1 >= argc || !parse_f64(argv[++i], &spacing)) {
                fprintf(stderr, "gaybar-glass-prepare: invalid --spacing\n");
                free(rects);
                return 2;
            }
            have_spacing = true;
        } else if (!strcmp(arg, "--backing-scale")) {
            if (i + 1 >= argc || !parse_f64(argv[++i], &backing_scale)) {
                fprintf(stderr, "gaybar-glass-prepare: invalid --backing-scale\n");
                free(rects);
                return 2;
            }
        } else if (!strcmp(arg, "--style")) {
            if (i + 1 >= argc) {
                free(rects);
                return 2;
            }
            const char *v = argv[++i];
            if (!strcmp(v, "regular"))
                style = 0;
            else if (!strcmp(v, "clear"))
                style = 1;
            else {
                fprintf(stderr, "gaybar-glass-prepare: unknown --style %s\n", v);
                free(rects);
                return 2;
            }
        } else if (!strcmp(arg, "--appearance")) {
            if (i + 1 >= argc) {
                free(rects);
                return 2;
            }
            const char *v = argv[++i];
            if (!strcmp(v, "light"))
                dark = false;
            else if (!strcmp(v, "dark"))
                dark = true;
            else {
                fprintf(stderr, "gaybar-glass-prepare: unknown --appearance %s\n", v);
                free(rects);
                return 2;
            }
        } else if (!strcmp(arg, "--inactive")) {
            inactive = true;
        } else if (!strcmp(arg, "--output")) {
            if (i + 1 >= argc) {
                free(rects);
                return 2;
            }
            output_path = argv[++i];
        } else {
            fprintf(stderr, "gaybar-glass-prepare: unknown option %s\n", arg);
            free(rects);
            return 2;
        }
    }

    if (!have_size || !isfinite(backing_scale) || backing_scale <= 0.0) {
        fprintf(stderr, "gaybar-glass-prepare: --size and positive --backing-scale required\n");
        free(rects);
        return 2;
    }

    struct gb_glass_element fallback;
    if (!rect_count) {
        fallback =
            (struct gb_glass_element){.x = 0.0, .y = 0.0, .w = (double)width, .h = (double)height};
        rects = &fallback;
        rect_count = 1;
    }

    if (!have_radius) {
        double min_dim = fmin(rects[0].w, rects[0].h);
        for (size_t i = 1; i < rect_count; ++i)
            min_dim = fmin(min_dim, fmin(rects[i].w, rects[i].h));
        radius = min_dim * 0.5;
    }
    for (size_t i = 0; i < rect_count; ++i)
        rects[i].radius = radius;

    struct gb_glass_build plan = {};
    int rc;
    if (rect_count > 1 || have_spacing) {
        rc = gb_glass_build_group(&plan, width, height, rects, rect_count, radius, style, dark,
                                  !inactive, have_spacing ? spacing : 0.0, backing_scale);
    } else {
        const double f[4] = {rects[0].x, rects[0].y, rects[0].w, rects[0].h};
        rc = gb_glass_build_element(&plan, width, height, f, radius, style, dark, !inactive,
                                    backing_scale);
    }
    if (rects != &fallback)
        free(rects);
    if (rc) {
        fprintf(stderr, "gaybar-glass-prepare: %s\n", strerror(-rc));
        return 1;
    }

    uint8_t *bytes = nullptr;
    size_t size = 0;
    rc = gb_glass_build_pack(&plan, &bytes, &size);
    gb_glass_build_free(&plan);
    if (rc) {
        fprintf(stderr, "gaybar-glass-prepare: %s\n", strerror(-rc));
        return 1;
    }

    FILE *out = output_path ? fopen(output_path, "wb") : stdout;
    if (!out || fwrite(bytes, 1, size, out) != size || (output_path && fclose(out) != 0) ||
        (!output_path && fflush(stdout) != 0)) {
        perror("gaybar-glass-prepare");
        free(bytes);
        return 1;
    }
    free(bytes);
    return 0;
}
