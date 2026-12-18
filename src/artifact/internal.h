#ifndef GAYBAR_ARTIFACT_INTERNAL_H
#define GAYBAR_ARTIFACT_INTERNAL_H
#include "artifact.h"
int gb_artifact_parse(const uint8_t *bytes, size_t length, struct gb_artifact_view *view);
int gb_artifact_cpu_domain(const uint8_t *policy, uint32_t length, uint32_t *count);
#endif
