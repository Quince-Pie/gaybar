#include "init.h"
#include "args.h"
#include "color.h"
#include "config/templates.h"
#include "diag.h"
#include "help.h"
#include "suggest.h"
#include "system/paths.h"
#include "system/publication.h"
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

enum { OPT_TEMPLATE = 1, OPT_FORCE = 2, OPT_PRINT = 3, OPT_RESET_DISK = 4 };

static int mkdir_parents(const char *dir_path)
{
    if (!dir_path || !*dir_path)
        return -EINVAL;
    char *copy = strdup(dir_path);
    if (!copy)
        return -ENOMEM;
    size_t len = strlen(copy);
    while (len > 1 && copy[len - 1] == '/')
        copy[--len] = '\0';

    for (char *p = copy + 1; *p; ++p) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(copy, 0755) < 0 && errno != EEXIST) {
                int r = -errno;
                free(copy);
                return r;
            }
            *p = '/';
        }
    }
    /* Leaf directory (e.g. ~/.config/gaybar) uses mode 0700 when newly created. */
    if (mkdir(copy, 0700) < 0 && errno != EEXIST) {
        int r = -errno;
        free(copy);
        return r;
    }
    free(copy);
    return 0;
}

/* Retain the exact destination directory through preparation and publish. */
static int config_destination(const char *target, char **storage, const char **leaf)
{
    *storage = strdup(target);
    if (!*storage)
        return -ENOMEM;
    char *last = strrchr(*storage, '/');
    *leaf = last ? last + 1 : *storage;
    if (!**leaf || !strcmp(*leaf, ".") || !strcmp(*leaf, ".."))
        return -EISDIR;
    const char *dir = ".";
    if (last) {
        *last = 0;
        dir = last == *storage ? "/" : *storage;
        int r = mkdir_parents(dir);
        if (r < 0)
            return r;
    }
    int fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    return fd < 0 ? -errno : fd;
}

/* Report the size of the regular inode which actually won publication. */
static int workspace_size(int directory, uint64_t *bytes)
{
    struct stat st;
    if (fstatat(directory, "workspace.ext4", &st, AT_SYMLINK_NOFOLLOW) < 0)
        return -errno;
    if (!S_ISREG(st.st_mode))
        return -EPERM;
    *bytes = (uint64_t)st.st_size;
    return 0;
}

static int provision_workspace_disk(int config_directory, const char *seed, bool replace,
                                    bool *created, uint64_t *bytes, bool *source_error)
{
    bool new_directory = mkdirat(config_directory, "guest", 0700) == 0;
    if (!new_directory && errno != EEXIST)
        return -errno;
    int dir = openat(config_directory, "guest", O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (dir < 0)
        return -errno;
    int r = 0;
    if (new_directory)
        r = gb_directory_sync(config_directory);
    if (!r && !replace) {
        r = workspace_size(dir, bytes);
        if (r != -ENOENT)
            goto done;
        r = 0;
    }
    if (r)
        goto done;
    int source = open(seed, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (source < 0) {
        *source_error = true;
        r = -errno;
        goto done;
    }
    struct stat st;
    r = fstat(source, &st) < 0 ? -errno : 0;
    *source_error = r < 0;
    struct gb_pending_file file = {.fd = -1};
    if (!r)
        r = gb_pending_open(&file, dir);
    if (!r)
        r = gb_pending_copy_seed(&file, source, st.st_size, source_error);
    close(source);
    if (!r)
        r = gb_pending_sync(&file);
    if (!r) {
        r = gb_pending_publish(&file, "workspace.ext4", replace);
        if (!r) {
            *created = true;
            *bytes = (uint64_t)st.st_size;
            r = gb_directory_sync(dir);
        } else if (!replace && r == -EEXIST) {
            r = workspace_size(dir, bytes);
        }
    }
    gb_pending_discard(&file);
done:
    close(dir);
    return r;
}
int gb_cli_init_command(int argc, char *const *argv)
{
    static const struct gb_cli_opt_spec specs[] = {
        {OPT_TEMPLATE, 't', "--template", "<NAME>", true},
        {OPT_FORCE, 'f', "--force", nullptr, false},
        {OPT_PRINT, 'p', "--print", nullptr, false},
        {OPT_RESET_DISK, 0, "--reset-disk", nullptr, false},
    };
    struct gb_cli_cursor cur;
    gb_cli_cursor_init(&cur, argc, argv, 2, GB_CMD_INIT, "gaybar init",
                       "gaybar init [OPTIONS] [PATH]", specs, sizeof(specs) / sizeof(specs[0]));

    enum gb_config_template tpl = GB_TEMPLATE_DEFAULT;
    bool force = false, print_stdout = false, reset_disk = false;
    const char *explicit_path = nullptr;

    for (;;) {
        uint16_t id = 0;
        const char *opt = nullptr, *val = nullptr;
        enum gb_cli_step st = gb_cli_next(&cur, &id, &opt, &val);
        if (st == GB_CLI_END)
            break;
        if (st == GB_CLI_ERR)
            return 2;
        if (st == GB_CLI_HELP_SHORT || st == GB_CLI_HELP_LONG) {
            gb_cli_print_help(stdout, GB_CMD_INIT, st == GB_CLI_HELP_LONG);
            return 0;
        }
        if (st == GB_CLI_POS) {
            if (explicit_path) {
                gb_diag_error("unexpected extra argument '%s' for 'gaybar init'", val);
                return 2;
            }
            explicit_path = val;
            continue;
        }
        switch (id) {
        case OPT_TEMPLATE:
            if (!gb_config_template_parse(val, &tpl)) {
                static const char *const names[] = {"default", "mpd", "workspace", "minimal"};
                const char *hint = gb_cli_suggest(val, names, 4);
                gb_diag_error("unknown template '%s' [possible values: default, mpd, workspace, "
                              "minimal]",
                              val);
                if (hint)
                    gb_diag_tip("did you mean '%s'?", hint);
                return 2;
            }
            break;
        case OPT_FORCE:
            force = true;
            break;
        case OPT_PRINT:
            print_stdout = true;
            break;
        case OPT_RESET_DISK:
            reset_disk = true;
            break;
        }
    }

    struct gb_bytes content = gb_config_template_source(tpl);
    if (print_stdout) {
        if (fwrite(content.data, 1, content.length, stdout) != content.length ||
            fflush(stdout) == EOF || ferror(stdout)) {
            gb_diag_error("failed to write template to stdout");
            return 1;
        }
        return 0;
    }

    char *owned_target = nullptr;
    const char *target = explicit_path;
    if (!target) {
        int r = gb_xdg_config_write_path(&owned_target);
        if (r < 0) {
            gb_diag_error("cannot determine default XDG configuration path (neither "
                          "$XDG_CONFIG_HOME nor $HOME is set to an absolute path)");
            gb_diag_tip("pass an explicit destination path: 'gaybar init ./config.kdl'");
            return 1;
        }
        target = owned_target;
    }

    char *dir_name = nullptr;
    const char *leaf = nullptr;
    int dir = config_destination(target, &dir_name, &leaf);
    int wr = dir < 0 ? dir : 0;
    struct gb_pending_file pending = {.fd = -1};
    bool created = false, have_disk = false, disk_error = false, source_error = false;
    uint64_t disk_bytes = 0;
    if (!wr) {
        int l;
        do
            l = flock(dir, LOCK_EX);
        while (l < 0 && errno == EINTR);
        if (l < 0)
            wr = -errno;
    }
    if (!wr) {
        struct stat existing;
        if (!fstatat(dir, leaf, &existing, AT_SYMLINK_NOFOLLOW)) {
            if (!force)
                wr = -EEXIST;
            else if (S_ISDIR(existing.st_mode))
                wr = -EISDIR;
        } else if (errno != ENOENT)
            wr = -errno;
    }
    if (!wr)
        wr = gb_pending_open(&pending, dir);
    if (!wr)
        wr = gb_pending_write(&pending, content.data, content.length);
    if (!wr)
        wr = gb_pending_sync(&pending);
    if (!wr && tpl == GB_TEMPLATE_WORKSPACE) {
        char *seed = nullptr;
        int sr = gb_bundle_asset_path("workspace/workspace.ext4", &seed);
        if (sr == 0)
            sr = provision_workspace_disk(dir, seed, reset_disk, &created, &disk_bytes,
                                          &source_error);
        else if (sr == -ENOENT && !reset_disk)
            sr = 0;
        have_disk = seed != nullptr && !sr;
        free(seed);
        if (sr < 0) {
            wr = sr;
            disk_error = true;
        }
    }
    if (!wr)
        wr = gb_pending_publish(&pending, leaf, force);
    if (!wr)
        wr = gb_directory_sync(dir);
    gb_pending_discard(&pending);
    if (dir >= 0)
        close(dir);
    if (wr < 0) {
        if (source_error)
            gb_diag_error("cannot read the workspace seed for '%s': %s (%d)", target, strerror(-wr),
                          wr);
        else if (disk_error)
            gb_diag_error("cannot provision the workspace disk for '%s': %s (%d)", target,
                          strerror(-wr), wr);
        else if (wr == -EEXIST) {
            gb_diag_error("configuration file '%s' already exists", target);
            gb_diag_tip("pass '--force' to overwrite it, or '--print' to preview the template");
        } else
            gb_diag_error("cannot write configuration file '%s': %s (%d)", target, strerror(-wr),
                          wr);
        free(dir_name);
        free(owned_target);
        return 1;
    }
    bool c = gb_cli_use_color(stdout);
    printf("%s✓%s Created '%s' (template: %s)\n", gb_ansi_tip(c), gb_ansi_reset(c), target,
           gb_config_template_name(tpl));
    if (have_disk) {
        const char *slash = strrchr(target, '/');
        int n = slash ? (int)(slash - target + 1) : 0;
        if (created)
            printf("  %s✓%s Provisioned sparse guest disk '%.*sguest/workspace.ext4' (%llu MiB "
                   "logical)\n",
                   gb_ansi_tip(c), gb_ansi_reset(c), n, target,
                   (unsigned long long)(disk_bytes >> 20));
        else
            printf("  %s•%s Preserved existing guest disk '%.*sguest/workspace.ext4' (pass "
                   "'%s--reset-disk%s' to re-initialize)\n",
                   gb_ansi_note(c), gb_ansi_reset(c), n, target, gb_ansi_bold(c), gb_ansi_reset(c));
    }
    printf("  Run '%sgaybar%s' to launch, '%sgaybar check%s' to validate, or '%sgaybar reload%s' "
           "to update a running bar.\n",
           gb_ansi_bold(c), gb_ansi_reset(c), gb_ansi_bold(c), gb_ansi_reset(c), gb_ansi_bold(c),
           gb_ansi_reset(c));
    free(dir_name);
    free(owned_target);
    return (fflush(stdout) == EOF || ferror(stdout)) ? 1 : 0;
}
