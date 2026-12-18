#include "backend.h"
#include "domain.h"

const struct gb_civil_backend_api gb_civil_backend_v1 = {
    GB_CIVIL_BACKEND_ABI,    sizeof(struct gb_civil_backend_api),
    gb_civil_domain_start,   gb_civil_client_create,
    gb_civil_client_destroy, gb_civil_client_call};
