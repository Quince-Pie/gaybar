#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

/* Benchmark-only interposition. Every row is one application's original
 * Vulkan call with its original device, shader module(s), and cache argument. */
static int logfd = -1;
__attribute__((constructor)) static void trace_init(void)
{
    const char *p = getenv("GAYBAR_PIPELINE_PHASES");
    if (p)
        logfd = open(p, O_CREAT | O_CLOEXEC | O_APPEND | O_WRONLY, 0600);
}
__attribute__((destructor)) static void trace_close(void)
{
    if (logfd >= 0)
        close(logfd);
}
static uint64_t now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * UINT64_C(1000000000) + (uint64_t)t.tv_nsec;
}
static void row(const char *api, const char *stage, uint32_t n, uint64_t begin, uint64_t end,
                VkResult result)
{
    if (logfd >= 0)
        dprintf(logfd, "%ld\t%ld\t%s\t%s\t%u\t%" PRIu64 "\t%" PRIu64 "\t%d\n", (long)getpid(),
                (long)syscall(SYS_gettid), api, stage, n, begin, end, result);
}
VKAPI_ATTR VkResult VKAPI_CALL vkCreateDevice(VkPhysicalDevice physical,
                                              const VkDeviceCreateInfo *ci,
                                              const VkAllocationCallbacks *alloc, VkDevice *device)
{
    PFN_vkCreateDevice f = (PFN_vkCreateDevice)dlsym(RTLD_NEXT, "vkCreateDevice");
    uint64_t t = now();
    VkResult result = f(physical, ci, alloc, device);
    row("device", "-", 1, t, now(), result);
    return result;
}
VKAPI_ATTR VkResult VKAPI_CALL vkCreateGraphicsPipelines(VkDevice d, VkPipelineCache cache,
                                                         uint32_t n,
                                                         const VkGraphicsPipelineCreateInfo *ci,
                                                         const VkAllocationCallbacks *alloc,
                                                         VkPipeline *pipelines)
{
    PFN_vkCreateGraphicsPipelines f =
        (PFN_vkCreateGraphicsPipelines)dlsym(RTLD_NEXT, "vkCreateGraphicsPipelines");
    uint64_t t = now();
    VkResult result = f(d, cache, n, ci, alloc, pipelines);
    row("graphics", n && ci[0].stageCount ? ci[0].pStages[ci[0].stageCount - 1].pName : "-", n, t,
        now(), result);
    return result;
}
VKAPI_ATTR VkResult VKAPI_CALL vkCreateComputePipelines(VkDevice d, VkPipelineCache cache,
                                                        uint32_t n,
                                                        const VkComputePipelineCreateInfo *ci,
                                                        const VkAllocationCallbacks *alloc,
                                                        VkPipeline *pipelines)
{
    PFN_vkCreateComputePipelines f =
        (PFN_vkCreateComputePipelines)dlsym(RTLD_NEXT, "vkCreateComputePipelines");
    uint64_t t = now();
    VkResult result = f(d, cache, n, ci, alloc, pipelines);
    row("compute", n ? ci[0].stage.pName : "-", n, t, now(), result);
    return result;
}
