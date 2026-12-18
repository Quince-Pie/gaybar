#include "host_cpu.h"

#include <llvm/ADT/StringMap.h>
#include <llvm/TargetParser/Host.h>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <new>

namespace
{
bool add_size(size_t &size, size_t added)
{
    if (added > std::numeric_limits<size_t>::max() - size)
        return false;
    size += added;
    return true;
}

int compare_name(const gb_host_feature &a, const gb_host_feature &b)
{
    int order = std::memcmp(a.name, b.name, std::min(a.length, b.length));
    return order ? order : (a.length > b.length) - (a.length < b.length);
}
} // namespace

extern "C" gb_host_cpu *gb_host_cpu_probe(void)
{
    try {
        auto name = llvm::sys::getHostCPUName();
        auto features = llvm::sys::getHostCPUFeatures();
        if (name.empty() || features.empty()) {
            errno = ENOTSUP;
            return nullptr;
        }
        constexpr size_t offset =
            (sizeof(gb_host_cpu) + alignof(gb_host_feature) - 1) & ~(alignof(gb_host_feature) - 1);
        if (features.size() > UINT32_MAX ||
            features.size() >
                (std::numeric_limits<size_t>::max() - offset) / sizeof(gb_host_feature)) {
            errno = EOVERFLOW;
            return nullptr;
        }
        size_t bytes = offset + features.size() * sizeof(gb_host_feature);
        if (!add_size(bytes, name.size()) || !add_size(bytes, 1)) {
            errno = EOVERFLOW;
            return nullptr;
        }
        for (const auto &feature : features) {
            auto key = feature.getKey();
            if (key.empty() || key.size() > UINT32_MAX || !add_size(bytes, key.size()) ||
                !add_size(bytes, 1)) {
                errno = EOVERFLOW;
                return nullptr;
            }
        }
        auto *cpu = static_cast<gb_host_cpu *>(std::malloc(bytes));
        if (!cpu)
            return nullptr;
        auto *records = reinterpret_cast<gb_host_feature *>(reinterpret_cast<char *>(cpu) + offset);
        char *text = reinterpret_cast<char *>(records + features.size());
        *cpu = {text, records, static_cast<uint32_t>(features.size())};
        std::memcpy(text, name.data(), name.size());
        text[name.size()] = 0;
        text += name.size() + 1;
        size_t i = 0;
        for (const auto &feature : features) {
            auto key = feature.getKey();
            records[i++] = {text, static_cast<uint32_t>(key.size()), feature.getValue()};
            std::memcpy(text, key.data(), key.size());
            text[key.size()] = 0;
            text += key.size() + 1;
        }
        std::sort(records, records + cpu->count,
                  [](const gb_host_feature &a, const gb_host_feature &b) {
                      return compare_name(a, b) < 0;
                  });
        return cpu;
    } catch (const std::bad_alloc &) {
        errno = ENOMEM;
        return nullptr;
    }
}

extern "C" void gb_host_cpu_free(gb_host_cpu *cpu)
{
    std::free(cpu);
}

extern "C" char *gb_host_target_triple(void)
{
    try {
        auto triple = llvm::sys::getDefaultTargetTriple();
        return ::strdup(triple.c_str());
    } catch (const std::bad_alloc &) {
        errno = ENOMEM;
        return nullptr;
    }
}
