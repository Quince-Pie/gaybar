#ifndef GAYBAR_CLI_HELP_H
#define GAYBAR_CLI_HELP_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

enum gb_cli_cmd : uint8_t {
    GB_CMD_ROOT = 0,
    GB_CMD_RUN = 1,
    GB_CMD_CHECK = 2,
    GB_CMD_RELOAD = 3,
    GB_CMD_INSPECT = 4,
    GB_CMD_INIT = 5,
    GB_CMD_PREVIEW = 6,
    GB_CMD_COMPLETIONS = 7,
    GB_CMD_WALLPAPER
};

void gb_cli_print_version(FILE *out);
void gb_cli_print_help(FILE *out, enum gb_cli_cmd cmd, bool long_help);
bool gb_cli_find_command(const char *name, enum gb_cli_cmd *out);

#endif
