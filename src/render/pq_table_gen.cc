/* Build-time, read-only ST 2084 f64 codebook. Hexadecimal literals preserve
 * the generator's exact IEEE values across host/target compilation. */
#include "protocol/pq_math.h"
#include <cstdio>
#include <string_view>

int main(int argc, char **argv)
{
    if (argc > 2 || (argc == 2 && std::string_view(argv[1]) != "f64"))
        return 2;
    for (unsigned i = 0; i < 65536; ++i) {
        double v = gb_pq_code_nits(i) / 203.0;
        std::printf("%a,%s", v, i % 8 == 7 ? "\n" : "");
    }
    return std::ferror(stdout) != 0;
}
