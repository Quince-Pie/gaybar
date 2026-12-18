#ifndef GAYBAR_CONFIG_GLOB_PRIVATE_H
#define GAYBAR_CONFIG_GLOB_PRIVATE_H
#include "glob.h"
struct interval {
    uint32_t first, last;
};
struct pattern {
    uint32_t first, words, states;
    enum gb_glob_kind kind;
};
static_assert(sizeof(struct pattern) == 16);
struct gb_globs {
    uint32_t *code;
    struct interval *ranges;
    struct pattern *patterns;
    uint32_t words, word_capacity, range_count, range_capacity, count, capacity;
    size_t allocation;
    bool borrowed;
};
#endif
