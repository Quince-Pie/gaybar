#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

/* Only the first selected program waits. The test controls the result
 * explicitly. All other compiler and GPU calls go through the real loader. */
VKAPI_ATTR VkResult VKAPI_CALL vkCreateGraphicsPipelines(VkDevice d, VkPipelineCache cache,
                                                         uint32_t n,
                                                         const VkGraphicsPipelineCreateInfo *ci,
                                                         const VkAllocationCallbacks *alloc,
                                                         VkPipeline *pipelines)
{
    PFN_vkCreateGraphicsPipelines real =
        (PFN_vkCreateGraphicsPipelines)dlsym(RTLD_NEXT, "vkCreateGraphicsPipelines");
    const char *dir = getenv("GAYBAR_COMPILE_TEST_DIR");
    const char *shader = getenv("GAYBAR_COMPILE_TEST_SHADER");
    if (dir && shader && n == 1 && ci[0].stageCount == 2 &&
        !strcmp(ci[0].pStages[1].pName, shader)) {
        int root = open(dir, O_DIRECTORY | O_CLOEXEC | O_RDONLY);
        if (root >= 0) {
            int marker = openat(root, "holding", O_CREAT | O_EXCL | O_CLOEXEC | O_WRONLY, 0600);
            if (marker >= 0) {
                close(marker);
                int gate = openat(root, "gate", O_CLOEXEC | O_RDONLY);
                char answer = 'F';
                if (gate >= 0) {
                    char response;
                    if (read(gate, &response, 1) == 1)
                        answer = response;
                    close(gate);
                }
                close(root);
                if (answer == 'F') {
                    *pipelines = VK_NULL_HANDLE;
                    return VK_ERROR_OUT_OF_HOST_MEMORY;
                }
                return real(d, cache, n, ci, alloc, pipelines);
            }
            close(root);
        }
    }
    return real(d, cache, n, ci, alloc, pipelines);
}
