#ifndef GAYBAR_CLI_SUGGEST_H
#define GAYBAR_CLI_SUGGEST_H

#include <stddef.h>

/* Stack-only restricted Damerau-Levenshtein (Optimal String Alignment) typo
 * matcher over bounded CLI option/subcommand names. Zero heap allocation. */
unsigned gb_cli_edit_distance(const char *a, size_t a_len, const char *b, size_t b_len);
const char *gb_cli_suggest(const char *input, const char *const *candidates, size_t count);

#endif
