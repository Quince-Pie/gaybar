#define main fixed_decode_main
#include "fixed_decoder.c"
#undef main
int main(void)
{
    enum { MAX = 4096 };
    unsigned char actual[MAX * 4 + 64], expected[MAX * 4 + 64];
    for (size_t off = 0; off < 32; ++off) {
        for (size_t n = 0; n <= MAX; ++n) {
            memset(actual, 0x7d, sizeof actual);
            memset(expected, 0x7d, sizeof expected);
            for (size_t i = 0; i < n; i++) {
                for (size_t c = 0; c < 3; c++)
                    expected[off + i * 4 + c] = actual[off + n + i * 3 + c] =
                        (unsigned char)(i * (c + 13) + 7 * c + off + n % 51);
                expected[off + i * 4 + 3] = 255;
            }
            expand_tail(actual + off, n);
            if (memcmp(actual, expected, sizeof actual))
                return 1;
        }
    }
    puts("131104 different alignments and lengths matched every output and "
         "canary byte");
    return 0;
}
