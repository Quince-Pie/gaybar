#include "args.h"
#include "color.h"
#include "diag.h"
#include "protocol/configuration.h"
#include "suggest.h"
#include <errno.h>
#include <stdckdint.h>
#include <stdio.h>
#include <string.h>

void gb_cli_cursor_init(struct gb_cli_cursor *cur, int argc, char *const *argv, int start_index,
                        enum gb_cli_cmd cmd, const char *cmd_label, const char *usage_line,
                        const struct gb_cli_opt_spec *specs, size_t spec_count)
{
    *cur = (struct gb_cli_cursor){.argc = argc,
                                  .argv = argv,
                                  .index = start_index,
                                  .cluster = nullptr,
                                  .dashdash = false,
                                  .cmd = cmd,
                                  .cmd_label = cmd_label,
                                  .usage_line = usage_line,
                                  .specs = specs,
                                  .spec_count = spec_count};
}

static void print_usage_footer(const struct gb_cli_cursor *cur)
{
    bool color = gb_cli_use_color(stderr);
    if (cur->usage_line && *cur->usage_line) {
        fprintf(stderr, "\n%sUsage:%s %s\n", gb_ansi_bold(color), gb_ansi_reset(color),
                cur->usage_line);
    }
    fprintf(stderr, "For more information, try '%s--help%s'.\n", gb_ansi_bold(color),
            gb_ansi_reset(color));
}

static void report_unknown_option(const struct gb_cli_cursor *cur, const char *bad_opt)
{
    gb_diag_error("unexpected option '%s' for '%s'", bad_opt, cur->cmd_label);

    const char *cands[64];
    size_t n = 0;
    cands[n++] = "--help";
    cands[n++] = "--color";
    if (cur->cmd == GB_CMD_ROOT)
        cands[n++] = "--version";
    for (size_t i = 0; i < cur->spec_count && n < 64; ++i) {
        if (cur->specs[i].long_name)
            cands[n++] = cur->specs[i].long_name;
    }
    const char *hint = gb_cli_suggest(bad_opt, cands, n);
    if (hint)
        gb_diag_tip("a similar option exists: '%s'", hint);
    print_usage_footer(cur);
}

enum gb_cli_step gb_cli_next(struct gb_cli_cursor *cur, uint16_t *out_id, const char **out_opt_str,
                             const char **out_val)
{
    *out_id = 0;
    *out_opt_str = nullptr;
    *out_val = nullptr;

    for (;;) {
        if (cur->cluster && *cur->cluster) {
            char ch = *cur->cluster++;
            if (!*cur->cluster)
                cur->cluster = nullptr;

            if (ch == 'h')
                return GB_CLI_HELP_SHORT;
            if (ch == 'V' && cur->cmd == GB_CMD_ROOT)
                return GB_CLI_VERSION;

            const struct gb_cli_opt_spec *matched = nullptr;
            for (size_t i = 0; i < cur->spec_count; ++i) {
                if (cur->specs[i].short_name == ch) {
                    matched = &cur->specs[i];
                    break;
                }
            }
            if (!matched) {
                char bad[3] = {'-', ch, '\0'};
                report_unknown_option(cur, bad);
                return GB_CLI_ERR;
            }
            *out_id = matched->id;
            *out_opt_str = matched->long_name ? matched->long_name : "-?";
            if (!matched->takes_value)
                return GB_CLI_OPT;

            if (cur->cluster && *cur->cluster) {
                *out_val = cur->cluster;
                cur->cluster = nullptr;
                return GB_CLI_OPT;
            }
            if (cur->index >= cur->argc || !cur->argv[cur->index]) {
                gb_diag_error("option '-%c' requires a value (%s)", ch,
                              matched->value_name ? matched->value_name : "<VALUE>");
                print_usage_footer(cur);
                return GB_CLI_ERR;
            }
            *out_val = cur->argv[cur->index++];
            return GB_CLI_OPT;
        }

        if (cur->index >= cur->argc || !cur->argv[cur->index])
            return GB_CLI_END;

        const char *arg = cur->argv[cur->index++];
        if (cur->dashdash || arg[0] != '-' || arg[1] == '\0') {
            *out_val = arg;
            return GB_CLI_POS;
        }
        if (!strcmp(arg, "--")) {
            cur->dashdash = true;
            continue;
        }

        if (arg[1] != '-') {
            /* Short option or cluster (e.g. -h, -c file, -cfile). */
            cur->cluster = arg + 1;
            continue;
        }

        /* Long option (--flag or --flag=value). */
        if (!strcmp(arg, "--help"))
            return GB_CLI_HELP_LONG;
        if (!strcmp(arg, "--version") && cur->cmd == GB_CMD_ROOT)
            return GB_CLI_VERSION;
        if (!strcmp(arg, "--no-color")) {
            gb_cli_set_color_when(GB_COLOR_WHEN_NEVER);
            continue;
        }
        if (!strcmp(arg, "--color") || !strncmp(arg, "--color=", 8)) {
            const char *val = nullptr;
            if (arg[7] == '=') {
                val = arg + 8;
            } else {
                if (cur->index >= cur->argc || !cur->argv[cur->index]) {
                    gb_diag_error("option '--color' requires a value (<auto|always|never>)");
                    print_usage_footer(cur);
                    return GB_CLI_ERR;
                }
                val = cur->argv[cur->index++];
            }
            enum gb_color_when when;
            if (!gb_cli_parse_color_when(val, &when)) {
                gb_diag_error("invalid value '%s' for '--color' [possible values: auto, always, "
                              "never]",
                              val);
                return GB_CLI_ERR;
            }
            gb_cli_set_color_when(when);
            continue;
        }

        const char *eq = strchr(arg + 2, '=');
        size_t name_len = eq ? (size_t)(eq - arg) : strlen(arg);

        const struct gb_cli_opt_spec *matched = nullptr;
        for (size_t i = 0; i < cur->spec_count; ++i) {
            const char *ln = cur->specs[i].long_name;
            if (ln && strlen(ln) == name_len && !memcmp(ln, arg, name_len)) {
                matched = &cur->specs[i];
                break;
            }
        }
        if (!matched) {
            report_unknown_option(cur, arg);
            return GB_CLI_ERR;
        }

        *out_id = matched->id;
        *out_opt_str = matched->long_name;
        if (!matched->takes_value) {
            if (eq) {
                gb_diag_error("option '%s' does not accept a value (got '%s')", matched->long_name,
                              eq + 1);
                print_usage_footer(cur);
                return GB_CLI_ERR;
            }
            return GB_CLI_OPT;
        }

        if (eq) {
            *out_val = eq + 1;
            return GB_CLI_OPT;
        }
        if (cur->index >= cur->argc || !cur->argv[cur->index]) {
            gb_diag_error("option '%s' requires a value (%s)", matched->long_name,
                          matched->value_name ? matched->value_name : "<VALUE>");
            print_usage_footer(cur);
            return GB_CLI_ERR;
        }
        *out_val = cur->argv[cur->index++];
        return GB_CLI_OPT;
    }
}

static bool plain_u64(const char *text, uint64_t *out, bool *has_non_digit)
{
    *has_non_digit = false;
    if (!text || !*text)
        return false;
    uint64_t parsed = 0;
    for (const unsigned char *p = (const unsigned char *)text; *p; ++p) {
        if (*p < '0' || *p > '9') {
            *has_non_digit = true;
            return false;
        }
        if (ckd_mul(&parsed, parsed, 10) || ckd_add(&parsed, parsed, (uint64_t)(*p - '0')))
            return false;
    }
    *out = parsed;
    return true;
}

bool gb_cli_parse_u64(const char *flag, const char *text, bool allow_zero, uint64_t max_val,
                      uint64_t *out)
{
    uint64_t v = 0;
    bool non_digit = false;
    if (!plain_u64(text, &v, &non_digit)) {
        gb_diag_error("invalid integer '%s' for '%s'%s", text ? text : "", flag,
                      non_digit ? " (expected a positive whole number)" : " (numeric overflow)");
        return false;
    }
    if (!allow_zero && v == 0) {
        gb_diag_error("value for '%s' must be greater than zero", flag);
        return false;
    }
    if (v > max_val) {
        gb_diag_error("value '%s' for '%s' exceeds maximum allowed (%llu)", text, flag,
                      (unsigned long long)max_val);
        return false;
    }
    *out = v;
    return true;
}

bool gb_cli_parse_bytes(const char *flag, const char *text, bool allow_zero, uint64_t min_val,
                        uint64_t max_val, uint64_t *out)
{
    if (!text || !*text) {
        gb_diag_error("empty size value for '%s' (examples: '64MiB', '512KiB', '1048576')", flag);
        return false;
    }
    uint64_t v = 0;
    bool non_digit = false;
    if (!plain_u64(text, &v, &non_digit)) {
        size_t len = strlen(text);
        if (len > UINT32_MAX) {
            gb_diag_error("size value for '%s' is too long", flag);
            return false;
        }
        int r =
            gb_parse_size_bytes((struct gb_bytes){(const uint8_t *)text, (uint32_t)len}, true, &v);
        if (r < 0) {
            if (r == -ERANGE) {
                gb_diag_error("size '%s' for '%s' overflows 64-bit byte count or has fractional "
                              "bytes",
                              text, flag);
            } else {
                gb_diag_error("invalid size '%s' for '%s' (expected bytes or suffix B, KiB, MiB, "
                              "GiB, kB, MB, GB)",
                              text, flag);
            }
            return false;
        }
    }
    if (!allow_zero && v == 0) {
        gb_diag_error("size for '%s' must be greater than zero", flag);
        return false;
    }
    if (v < min_val || v > max_val) {
        gb_diag_error("size '%s' (%llu B) for '%s' is out of valid range [%llu..%llu]", text,
                      (unsigned long long)v, flag, (unsigned long long)min_val,
                      (unsigned long long)max_val);
        return false;
    }
    *out = v;
    return true;
}

bool gb_cli_parse_duration_unit(const char *flag, const char *text, uint64_t plain_unit_ns,
                                bool allow_zero, uint64_t *out_ns)
{
    if (!text || !*text) {
        gb_diag_error("empty duration value for '%s' (examples: '5s', '500ms', '100us')", flag);
        return false;
    }
    uint64_t v = 0;
    bool non_digit = false;
    if (plain_u64(text, &v, &non_digit)) {
        if (!allow_zero && v == 0) {
            gb_diag_error("duration for '%s' must be greater than zero", flag);
            return false;
        }
        if (ckd_mul(&v, v, plain_unit_ns)) {
            gb_diag_error("duration '%s' for '%s' overflows nanosecond range", text, flag);
            return false;
        }
        *out_ns = v;
        return true;
    }
    size_t len = strlen(text);
    if (len > UINT32_MAX) {
        gb_diag_error("duration value for '%s' is too long", flag);
        return false;
    }
    int r = gb_parse_duration_ns((struct gb_bytes){(const uint8_t *)text, (uint32_t)len}, true, &v);
    if (r < 0) {
        if (r == -ERANGE) {
            gb_diag_error("duration '%s' for '%s' overflows 64-bit nanoseconds or has sub-ns "
                          "fraction",
                          text, flag);
        } else {
            gb_diag_error("invalid duration '%s' for '%s' (expected number or unit ns, us, ms, s, "
                          "min, h, d)",
                          text, flag);
        }
        return false;
    }
    if (!allow_zero && v == 0) {
        gb_diag_error("duration for '%s' must be greater than zero", flag);
        return false;
    }
    *out_ns = v;
    return true;
}
