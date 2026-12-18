#include "protocol/pq_math.h"
#include <array>
#include <bit>
#include <cstdint>
#include <cstdio>

int main()
{
    constexpr unsigned shift = 47; /* exponent and five leading fraction bits */
    std::array<double, 65535> cut;
    for (unsigned i = 0; i < cut.size(); ++i)
        cut[i] = gb_pq_code_nits(i + .5);
    uint64_t first = std::bit_cast<uint64_t>(cut.front()) >> shift;
    uint64_t last = (std::bit_cast<uint64_t>(10000.0) >> shift) + 1;
    std::printf(
        "constexpr unsigned shift=%u,first=%llu;\nalignas(64) constexpr double thresholds[]={\n",
        shift, (unsigned long long)first);
    for (unsigned i = 0; i < cut.size(); ++i)
        std::printf("%a,%s", cut[i], i % 8 == 7 ? "\n" : "");
    std::puts("};\nalignas(64) constexpr uint16_t bounds[]={");
    unsigned code = 0;
    for (uint64_t key = first; key <= last; ++key) {
        double lower = std::bit_cast<double>(key << shift);
        while (code < cut.size() && lower > cut[code])
            ++code;
        std::printf("%u,%s", code, key % 16 == 15 ? "\n" : "");
    }
    std::puts("};");
    return std::ferror(stdout) != 0;
}
