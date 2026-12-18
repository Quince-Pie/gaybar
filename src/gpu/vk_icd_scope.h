#ifndef GAYBAR_GPU_VK_ICD_SCOPE_H
#define GAYBAR_GPU_VK_ICD_SCOPE_H

#include <dirent.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

/* Hardware-first Vulkan Loader ICD scoping derived from active Linux DRM nodes.
 *
 * Distributions install software rasterizers (lavapipe -> libLLVM) and foreign
 * hardware ICDs in /run/opengl-driver/share/vulkan/icd.d. Unscoped
 * vkCreateInstance dlopens every manifest, faulting ~35 MiB of unused driver
 * and LLVM pages.
 *
 * When no explicit VK_* driver override is set in the environment and no
 * CPU/index device selector was requested, inspect /sys/class/drm to scope Pass
 * 1 to matching hardware ICDs. Callers MUST retry unscoped if Pass 1 yields no
 * qualifying VkPhysicalDevice (preserving headless lavapipe and custom ICDs). */

struct gb_vk_icd_scope {
    const char *env_name;
    bool active;
};

static inline bool gb_vk_env_nonempty(const char *name)
{
    const char *v = getenv(name);
    return v != nullptr && v[0] != '\0';
}

static inline bool gb_vk_digits_only(const char *s)
{
    if (!s || *s == '\0')
        return false;
    for (const char *p = s; *p != '\0'; ++p) {
        if (*p < '0' || *p > '9')
            return false;
    }
    return true;
}

static inline bool gb_vk_selector_allows_hw_scope(const char *selector)
{
    if (!selector || selector[0] == '\0')
        return true;
    return strcasecmp(selector, "auto") == 0 || strcasecmp(selector, "discrete") == 0 ||
           strcasecmp(selector, "integrated") == 0 || strcasecmp(selector, "virtual") == 0;
}

static inline uint32_t gb_vk_driver_bit(const char *drv, bool *known)
{
    *known = true;
    if (strcmp(drv, "amdgpu") == 0 || strcmp(drv, "radeon") == 0)
        return 1u << 0;
    if (strcmp(drv, "i915") == 0 || strcmp(drv, "xe") == 0)
        return 1u << 1;
    if (strcmp(drv, "nouveau") == 0 || strcmp(drv, "nova_core") == 0 ||
        strcmp(drv, "nvidia") == 0 || strcmp(drv, "nvidia-drm") == 0 || strcmp(drv, "tegra") == 0)
        return 1u << 2;
    if (strcmp(drv, "virtio-pci") == 0 || strcmp(drv, "virtio_gpu") == 0)
        return 1u << 3;
    if (strcmp(drv, "msm") == 0)
        return 1u << 4;
    if (strcmp(drv, "panfrost") == 0 || strcmp(drv, "panthor") == 0 || strcmp(drv, "lima") == 0)
        return 1u << 5;
    if (strcmp(drv, "v3d") == 0 || strcmp(drv, "vc4") == 0)
        return 1u << 6;
    if (strcmp(drv, "asahi") == 0)
        return 1u << 7;
    if (strcmp(drv, "powervr") == 0 || strcmp(drv, "imagination") == 0)
        return 1u << 8;
    if (strcmp(drv, "vmwgfx") == 0)
        return 1u << 9;
    if (strcmp(drv, "etnaviv") == 0)
        return 1u << 10;
    *known = false;
    return 0u;
}

static inline void gb_vk_scan_drm_pass(DIR *dir, int dfd, const char *prefix, uint32_t *mask,
                                       bool *any_node, bool *unknown_driver)
{
    const size_t plen = strlen(prefix);
    rewinddir(dir);
    for (;;) {
        struct dirent *de = readdir(dir);
        if (!de)
            break;
        if (strncmp(de->d_name, prefix, plen) != 0 || !gb_vk_digits_only(de->d_name + plen))
            continue;
        char rel[96];
        int n = snprintf(rel, sizeof(rel), "%s/device/driver", de->d_name);
        if (n <= 0 || (size_t)n >= sizeof(rel))
            continue;
        char link_buf[256];
        ssize_t llen = readlinkat(dfd, rel, link_buf, sizeof(link_buf) - 1);
        if (llen <= 0)
            continue;
        link_buf[llen] = '\0';
        const char *slash = strrchr(link_buf, '/');
        const char *drv = slash ? slash + 1 : link_buf;
        if (drv[0] == '\0')
            continue;
        *any_node = true;
        bool known = false;
        uint32_t bit = gb_vk_driver_bit(drv, &known);
        if (known)
            *mask |= bit;
        else
            *unknown_driver = true;
    }
}

static inline bool gb_vk_icd_scope_begin(struct gb_vk_icd_scope *scope, const char *device_selector)
{
    if (!scope)
        return false;
    scope->env_name = nullptr;
    scope->active = false;

    if (!gb_vk_selector_allows_hw_scope(device_selector))
        return false;

    if (gb_vk_env_nonempty("VK_ICD_FILENAMES") || gb_vk_env_nonempty("VK_DRIVER_FILES") ||
        gb_vk_env_nonempty("VK_ADD_DRIVER_FILES") ||
        gb_vk_env_nonempty("VK_LOADER_DRIVERS_SELECT") ||
        gb_vk_env_nonempty("VK_LOADER_DRIVERS_DISABLE"))
        return false;

    DIR *dir = opendir("/sys/class/drm");
    if (!dir)
        return false;
    int dfd = dirfd(dir);
    uint32_t mask = 0;
    bool any_node = false;
    bool unknown_driver = false;
    if (dfd >= 0) {
        gb_vk_scan_drm_pass(dir, dfd, "renderD", &mask, &any_node, &unknown_driver);
        if (!any_node)
            gb_vk_scan_drm_pass(dir, dfd, "card", &mask, &any_node, &unknown_driver);
    }
    closedir(dir);

    if (!any_node)
        return false;

    if (!unknown_driver && mask != 0) {
        static const char *const globs[11] = {
            "*radeon*,*amdvlk*", "*intel*",     "*nvidia*,*nouveau*,*nv*",
            "*virtio*",          "*freedreno*", "*panfrost*,*mali*",
            "*broadcom*",        "*asahi*",     "*powervr*",
            "*vmwgfx*",          "*etnaviv*",
        };
        char buf[256];
        size_t pos = 0;
        buf[0] = '\0';
        for (unsigned i = 0; i < 11u; ++i) {
            if (!(mask & (1u << i)))
                continue;
            size_t glen = strlen(globs[i]);
            size_t sep = pos > 0 ? 1u : 0u;
            if (pos + sep + glen >= sizeof(buf))
                return false;
            if (sep)
                buf[pos++] = ',';
            memcpy(buf + pos, globs[i], glen);
            pos += glen;
            buf[pos] = '\0';
        }
        if (setenv("VK_LOADER_DRIVERS_SELECT", buf, 1) == 0) {
            scope->env_name = "VK_LOADER_DRIVERS_SELECT";
            scope->active = true;
            return true;
        }
        return false;
    }

    if (setenv("VK_LOADER_DRIVERS_DISABLE", "*lvp*,*dzn*,*gfxstream*", 1) == 0) {
        scope->env_name = "VK_LOADER_DRIVERS_DISABLE";
        scope->active = true;
        return true;
    }
    return false;
}

static inline void gb_vk_icd_scope_end(struct gb_vk_icd_scope *scope)
{
    if (scope && scope->active && scope->env_name) {
        (void)unsetenv(scope->env_name);
        scope->env_name = nullptr;
        scope->active = false;
    }
}

/* Scoped bypass of Mesa's redundant physical-device disk_cache initialization.
 *
 * Gaybar persists its own UUID-keyed VkPipelineCache per Vulkan subsystem.
 * Unless MESA_SHADER_CACHE_DISABLE is set across physical-device creation
 * (vkEnumeratePhysicalDevices), Mesa spawns 4+ background "disk$" worker
 * threads, mmaps multi-MiB index files per GPU, and re-serializes every warm
 * VkPipelineCache object back into its own disk cache on vkCreatePipelineCache.
 * Respect any explicit MESA_SHADER_CACHE* or MESA_GLSL_CACHE* user override. */
struct gb_vk_mesa_cache_scope {
    bool active;
};

static inline bool gb_vk_has_cache_dir(void)
{
    const char *xdg = getenv("XDG_CACHE_HOME");
    if (xdg && xdg[0] == '/')
        return true;
    const char *home = getenv("HOME");
    return home && home[0] == '/';
}

static inline void gb_vk_mesa_cache_scope_begin(struct gb_vk_mesa_cache_scope *scope)
{
    if (!scope)
        return;
    scope->active = false;
    if (!gb_vk_has_cache_dir())
        return;
    if (gb_vk_env_nonempty("MESA_SHADER_CACHE_DISABLE") ||
        gb_vk_env_nonempty("MESA_SHADER_CACHE_DIR") ||
        gb_vk_env_nonempty("MESA_GLSL_CACHE_DISABLE") || gb_vk_env_nonempty("MESA_GLSL_CACHE_DIR"))
        return;
    if (setenv("MESA_SHADER_CACHE_DISABLE", "true", 1) == 0)
        scope->active = true;
}

static inline void gb_vk_mesa_cache_scope_end(struct gb_vk_mesa_cache_scope *scope)
{
    if (scope && scope->active) {
        (void)unsetenv("MESA_SHADER_CACHE_DISABLE");
        scope->active = false;
    }
}

#endif
