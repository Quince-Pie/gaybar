#ifndef GAYBAR_CLI_ARGS_H
#define GAYBAR_CLI_ARGS_H

#include "help.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct gb_cli_opt_spec {
    uint16_t id;
    char short_name;
    const char *long_name;
    const char *value_name;
    bool takes_value;
};

enum gb_cli_step : int8_t {
    GB_CLI_ERR = -1,
    GB_CLI_END = 0,
    GB_CLI_OPT = 1,
    GB_CLI_POS = 2,
    GB_CLI_HELP_SHORT = 3,
    GB_CLI_HELP_LONG = 4,
    GB_CLI_VERSION = 5
};

struct gb_cli_cursor {
    int argc;
    char *const *argv;
    int index;
    const char *cluster;
    bool dashdash;
    enum gb_cli_cmd cmd;
    const char *cmd_label;
    const char *usage_line;
    const struct gb_cli_opt_spec *specs;
    size_t spec_count;
};

void gb_cli_cursor_init(struct gb_cli_cursor *cur, int argc, char *const *argv, int start_index,
                        enum gb_cli_cmd cmd, const char *cmd_label, const char *usage_line,
                        const struct gb_cli_opt_spec *specs, size_t spec_count);

enum gb_cli_step gb_cli_next(struct gb_cli_cursor *cur, uint16_t *out_id, const char **out_opt_str,
                             const char **out_val);

bool gb_cli_parse_u64(const char *flag, const char *text, bool allow_zero, uint64_t max_val,
                      uint64_t *out);
bool gb_cli_parse_bytes(const char *flag, const char *text, bool allow_zero, uint64_t min_val,
                        uint64_t max_val, uint64_t *out);
bool gb_cli_parse_duration_unit(const char *flag, const char *text, uint64_t plain_unit_ns,
                                bool allow_zero, uint64_t *out_ns);

#endif
