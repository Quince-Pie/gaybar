#ifndef GAYBAR_CONFIG_TEMPLATES_H
#define GAYBAR_CONFIG_TEMPLATES_H

#include "protocol/value.h"
#include <stdbool.h>
#include <stdint.h>

enum gb_config_template : uint8_t {
    GB_TEMPLATE_DEFAULT = 0,
    GB_TEMPLATE_MPD = 1,
    GB_TEMPLATE_WORKSPACE = 2,
    GB_TEMPLATE_MINIMAL = 3,
    GB_TEMPLATE_COUNT = 4
};

struct gb_bytes gb_config_template_source(enum gb_config_template kind);
const char *gb_config_template_name(enum gb_config_template kind);
const char *gb_config_template_summary(enum gb_config_template kind);
bool gb_config_template_parse(const char *name, enum gb_config_template *out);

#endif
