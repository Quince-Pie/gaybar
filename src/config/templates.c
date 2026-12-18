#include "templates.h"
#include "system/paths.h"
#include "system/publication.h"
#include <errno.h>
#include <fcntl.h>
#include <stdckdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Compile the same editable KDL bytes used by init directly into read-only data. */
static const uint8_t default_source[] = {
#embed "templates/default.kdl" suffix(, )
    0};
static const uint8_t minimal_source[] = {
#embed "templates/minimal.kdl" suffix(, )
    0};
static const uint8_t mpd_source[] = {
#embed "templates/mpd.kdl" suffix(, )
    0};
static const uint8_t workspace_source[] = {
#embed "templates/workspace.kdl" suffix(, )
    0};

struct gb_bytes gb_config_template_source(enum gb_config_template kind)
{
    static const struct gb_bytes sources[GB_TEMPLATE_COUNT] = {
        [GB_TEMPLATE_DEFAULT] = {default_source, sizeof(default_source) - 1},
        [GB_TEMPLATE_MINIMAL] = {minimal_source, sizeof(minimal_source) - 1},
        [GB_TEMPLATE_MPD] = {mpd_source, sizeof(mpd_source) - 1},
        [GB_TEMPLATE_WORKSPACE] = {workspace_source, sizeof(workspace_source) - 1},
    };
    return kind < GB_TEMPLATE_COUNT ? sources[kind] : (struct gb_bytes){};
}

const char *gb_config_template_name(enum gb_config_template kind)
{
    static const char *const names[GB_TEMPLATE_COUNT] = {"default", "mpd", "workspace", "minimal"};
    return kind < GB_TEMPLATE_COUNT ? names[kind] : "default";
}

const char *gb_config_template_summary(enum gb_config_template kind)
{
    static const char *const summaries[GB_TEMPLATE_COUNT] = {
        "CPU, memory, ambient clock + calendar popup, and StatusNotifier tray + DBusMenu",
        "CPU, memory, MPD playback + cover art popup, SNI tray, and ambient clock",
        "CPU, memory, clock + calendar, SNI tray, and RV64GC Linux 6.18 WAMR terminal popup",
        "Compact CPU, memory, and ambient clock bar"};
    return kind < GB_TEMPLATE_COUNT ? summaries[kind] : "";
}

bool gb_config_template_parse(const char *name, enum gb_config_template *out)
{
    if (!name || !out)
        return false;
    for (uint8_t i = 0; i < GB_TEMPLATE_COUNT; ++i) {
        if (!strcmp(name, gb_config_template_name((enum gb_config_template)i))) {
            *out = (enum gb_config_template)i;
            return true;
        }
    }
    return false;
}

int gb_builtin_config_path(char **out_path)
{
    if (!out_path)
        return -EINVAL;
    *out_path = nullptr;
    char *rdir = nullptr;
    int r = gb_user_runtime_dir(&rdir);
    if (r < 0)
        return r;
    int dfd = open(rdir, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (dfd < 0) {
        r = -errno;
        free(rdir);
        return r;
    }
    struct gb_pending_file file;
    r = gb_pending_open(&file, dfd);
    struct gb_bytes tpl = gb_config_template_source(GB_TEMPLATE_DEFAULT);
    if (!r)
        r = gb_pending_write(&file, tpl.data, tpl.length);
    if (!r)
        r = gb_pending_publish(&file, "builtin-default.kdl", true);
    gb_pending_discard(&file);
    (void)close(dfd);
    if (r < 0) {
        free(rdir);
        return r;
    }
    static constexpr char suffix[] = "/builtin-default.kdl";
    size_t dlen = strlen(rdir), total;
    if (ckd_add(&total, dlen, sizeof(suffix))) {
        free(rdir);
        return -EOVERFLOW;
    }
    char *full = malloc(total);
    if (!full) {
        free(rdir);
        return -ENOMEM;
    }
    memcpy(full, rdir, dlen);
    memcpy(full + dlen, suffix, sizeof(suffix));
    free(rdir);
    *out_path = full;
    return 0;
}
