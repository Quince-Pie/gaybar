#ifndef GAYBAR_FOLLOWER_BENCH_CHECK_H
#define GAYBAR_FOLLOWER_BENCH_CHECK_H
#include <stdio.h>
#include <stdlib.h>

#define BENCH_CHECK(expr)                                                                          \
    do {                                                                                           \
        if (!(expr)) {                                                                             \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr);                             \
            abort();                                                                               \
        }                                                                                          \
    } while (0)

#endif
