#include "cpu.h"
#include "host_cpu.h"
#include "system/affinity.h"

#include <errno.h>
#include <limits.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>

static int feature_order(const struct gb_host_feature *a, const struct gb_host_feature *b)
{
    uint32_t length = a->length < b->length ? a->length : b->length;
    int order = memcmp(a->name, b->name, length);
    return order ? order : (a->length > b->length) - (a->length < b->length);
}

static bool features_equal(const struct gb_host_cpu *a, const struct gb_host_cpu *b)
{
    if (a->count != b->count)
        return false;
    for (uint32_t i = 0; i < a->count; ++i)
        if (feature_order(&a->features[i], &b->features[i]) ||
            a->features[i].enabled != b->features[i].enabled)
            return false;
    return true;
}

static void intersect(struct gb_host_cpu *common, const struct gb_host_cpu *next)
{
    uint32_t b = 0;
    for (uint32_t a = 0; a < common->count; ++a) {
        while (b < next->count && feature_order(&next->features[b], &common->features[a]) < 0)
            ++b;
        if (b == next->count || feature_order(&next->features[b], &common->features[a]) ||
            !next->features[b].enabled)
            common->features[a].enabled = false;
    }
}

static int features_encode(const struct gb_host_cpu *set, bool positives_only, char **out)
{
    size_t bytes = 1;
    uint32_t emitted = 0;
    for (uint32_t i = 0; i < set->count; ++i) {
        if (positives_only && !set->features[i].enabled)
            continue;
        if (ckd_add(&bytes, bytes, set->features[i].length) ||
            ckd_add(&bytes, bytes, emitted ? 2 : 1))
            return -EOVERFLOW;
        ++emitted;
    }
    char *text = malloc(bytes);
    if (!text)
        return -ENOMEM;
    size_t position = 0;
    for (uint32_t i = 0; i < set->count; ++i) {
        if (positives_only && !set->features[i].enabled)
            continue;
        if (position)
            text[position++] = ',';
        text[position++] = set->features[i].enabled ? '+' : '-';
        memcpy(text + position, set->features[i].name, set->features[i].length);
        position += set->features[i].length;
    }
    text[position] = 0;
    *out = text;
    return 0;
}

void gb_cpu_profile_free(struct gb_cpu_profile *profile)
{
    if (profile) {
        free(profile->name);
        free(profile->features);
        free(profile->cpus);
        *profile = (struct gb_cpu_profile){};
    }
}

int gb_cpu_profile_create(struct gb_cpu_profile *profile)
{
    if (!profile)
        return -EINVAL;
    *profile = (struct gb_cpu_profile){};
    struct gb_affinity original;
    int result = gb_affinity_get(&original);
    if (result < 0)
        return result;
    cpu_set_t *one = calloc(1, original.bytes);
    struct gb_host_cpu *common = nullptr;
    int count = CPU_COUNT_S(original.bytes, original.mask);
    bool uniform = true;
    size_t capacity;
    if (count <= 0) {
        result = -EAGAIN;
        goto done;
    }
    if (ckd_mul(&capacity, count, sizeof(*profile->cpus))) {
        result = -EOVERFLOW;
        goto done;
    }
    profile->cpus = malloc(capacity);
    if (!one || !profile->cpus) {
        result = -ENOMEM;
        goto done;
    }
    size_t bits;
    if (ckd_mul(&bits, original.bytes, CHAR_BIT) || bits > (size_t)INT_MAX + 1) {
        result = -EOVERFLOW;
        goto done;
    }
    for (size_t cpu = 0; cpu < bits; ++cpu) {
        if (!CPU_ISSET_S(cpu, original.bytes, original.mask))
            continue;
        CPU_ZERO_S(original.bytes, one);
        CPU_SET_S(cpu, original.bytes, one);
        if (sched_setaffinity(0, original.bytes, one) < 0) {
            result = -errno;
            goto done;
        }
        if (sched_getcpu() != (int)cpu) {
            result = -EAGAIN;
            goto done;
        }
        struct gb_host_cpu *next = gb_host_cpu_probe();
        if (!next) {
            result = errno ? -errno : -EIO;
            goto done;
        }
        if (!common)
            common = next;
        else {
            if (strcmp(next->name, common->name) || !features_equal(common, next))
                uniform = false;
            intersect(common, next);
            gb_host_cpu_free(next);
        }
        if (sched_getcpu() != (int)cpu) {
            result = -EAGAIN;
            goto done;
        }
        profile->cpus[profile->count++] = (uint32_t)cpu;
    }
    if (!common) {
        result = -EINVAL;
        goto done;
    }
#if defined(__aarch64__)
    /* Do not infer optional Arm instructions from a model name when LLVM's
     * host feature map does not explicitly disable every absent extension. */
    uniform = false;
#endif
    profile->name = strdup(uniform ? common->name : "generic");
    result = profile->name ? features_encode(common, !uniform, &profile->features) : -ENOMEM;
done:
    if (sched_setaffinity(0, original.bytes, original.mask) < 0)
        result = -errno;
    free(one);
    gb_host_cpu_free(common);
    gb_affinity_free(&original);
    if (result < 0)
        gb_cpu_profile_free(profile);
    return result;
}
