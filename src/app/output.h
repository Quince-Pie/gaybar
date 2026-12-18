#ifndef GAYBAR_APP_OUTPUT_H
#define GAYBAR_APP_OUTPUT_H
#include "config/schema.h"
#include "wayland/shell.h"
/* Layer-shell geometry is integral logical pixels. Quantize nearest, with ties
 * away from zero; scene layout inside that rectangle remains fractional. */
int gb_output_surface_config(const struct gb_output_effective *effective,
                             struct gb_surface_config *config);
int gb_output_bars(const struct gb_declarations *declarations, const char *filter,
                   struct gb_bytes **names, uint32_t *count);
/* qsort-compatible comparison of two gb_bytes bar names. */
int gb_output_bar_order(const void *left, const void *right);
enum gb_output_change { GB_OUTPUT_UNCHANGED, GB_OUTPUT_UPDATE, GB_OUTPUT_RECREATE };
enum gb_output_change gb_output_compare(const struct gb_output_effective *a,
                                        const struct gb_output_effective *b);
#endif
