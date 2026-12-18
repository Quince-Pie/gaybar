#ifndef GAYBAR_BROKER_CONFIGURED_INTERNAL_H
#define GAYBAR_BROKER_CONFIGURED_INTERNAL_H

#include "broker/configured.h"
#include "broker/files.h"
#include "reactor/dispatch.h"
#include "source/proof.h"
#include <linux/openat2.h>
#include <sys/stat.h>

enum { NO_JOB = UINT32_MAX, STEPS = 64 };
enum file_phase {
    FILE_FREE,
    FILE_OPEN,
    FILE_OPENED,
    FILE_STAT,
    FILE_VERIFIED,
    FILE_PROVING,
    FILE_SEED_CREDIT,
    FILE_SEEDING
};

struct file_job {
    struct gb_event_sink sink;
    struct gb_configured_module *parent;
    struct seed_job *seed;
    struct open_how how;
    struct statx metadata;
    struct gb_source_lane lane;
    struct gb_source_turn turn;
    gb_source source;
    gb_ticket io, cancel;
    uint32_t index, next, grant, origin, file_index;
    int fd, error;
    enum file_phase phase;
    bool queued, cancel_sent, locked_elsewhere, seeded;
};

struct gb_configured_module {
    /* sink must remain first for gb_event_dispatch. */
    struct gb_event_sink sink;
    uint64_t quiesce_end;
    const void *owner;
    struct gb_reactor *reactor;
    struct gb_services *services;
    const struct gb_declarations *declarations;
    const struct gb_decl_provider_plan *plan;
    struct gb_module *module;
    struct gb_module_spec spec;
    struct gb_configured_status status;
    struct gb_service_owner_lease lease;
    struct gb_service_drain_watch drain_watch;
    struct gb_service_drain_watch disk_watch;
    struct gb_configured_options options;
    struct gb_provider_grant *grants;
    struct file_job *jobs;
    struct gb_file_stamp *files;
    gb_source directories[2];
    gb_ticket deadline, deadline_cancel;
    uint64_t retry_at, retry_delay;
    size_t allocation, seed_bytes, proof_bytes;
    uint32_t waiting_seeds;
    uint64_t extra_service_bytes;
    uint32_t provider, jobs_count, initialized_jobs, validated, next_grant, close_cursor,
        files_issued, files_ready, waiting_disks;
    struct gb_source_pool pool;
    uint32_t free_head, ready_head, ready_tail, busy_files;
    int config_fd, bundle_fd, cache_fd, module_fd;
    bool module_issued, admitted, roots_released, deadline_cancel_sent, drain_watched, file_check;
};

const void *gb_configured__owner_cookie(void);
int gb_configured__file_event(void *context, const struct gb_io_event *event);

#endif
