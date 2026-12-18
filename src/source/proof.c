#include "source/proof.h"
#include "worker/wire.h"

#include <errno.h>
#include <string.h>
#include <unistd.h>

int gb_source_proof_begin(struct gb_source_proof *p, struct gb_reactor *r, uint64_t epoch,
                          const char *executable, int input, int directory,
                          enum gb_source_operation op, uint64_t limit, uint64_t deadline,
                          void (*wake)(void *), void *owner)
{
    if (!p || !r || !epoch || input < 0 || directory < -1 || !executable ||
        (op != GB_SOURCE_IDENTIFY && op != GB_SOURCE_CAPTURE))
        return -EINVAL;
    if (p->pending || p->closing)
        return -EBUSY;
    p->input = input; /* Borrowed until the caller observes the result or full closure. */
    p->operation = op == GB_SOURCE_CAPTURE && directory >= 0 ? GB_SOURCE_CAPTURE_CLONE : op;
    p->limit = limit;
    p->deadline = deadline;
    p->sequence = 0;
    p->pending = true;
    if (!p->worker) {
        const struct gb_preparer_limits limits = {.artifact_bytes = SIZE_MAX,
                                                  .max_input_bytes = GB_SOURCE_REQUEST,
                                                  .max_output_bytes = GB_SOURCE_REPLY};
        int err = gb_worker_start_file_preparer(&p->worker, r, epoch, executable, directory,
                                                &limits, deadline);
        if (p->worker && wake) {
            int observe = gb_worker_observe(p->worker, wake, owner);
            if (!err)
                err = observe;
        }
        if (err) {
            p->pending = false;
            return err;
        }
    }
    return 0;
}

static int drain(struct gb_source_proof *p, struct gb_content_id *id, int *snapshot)
{
    int r = gb_worker_progress(p->worker);
    if (r < 0)
        return r;
    struct gb_worker_notice n;
    while ((r = gb_worker_next(p->worker, &n)) > 0) {
        if (n.kind == GB_WORKER_NOTICE_CLOSED) {
            r = gb_worker_destroy(&p->worker);
            bool stopping = p->closing;
            p->pending = p->ready = p->closing = false;
            return r < 0 ? r : stopping ? 0 : -EPIPE;
        }
        if (p->closing)
            continue;
        if (n.status)
            return n.status;
        if (n.kind == GB_WORKER_NOTICE_READY) {
            if (p->ready || n.length || n.has_resource)
                return -EPROTO;
            p->ready = true;
            continue;
        }
        if (n.kind != GB_WORKER_NOTICE_RESULT || !p->pending || !p->sequence ||
            n.sequence != p->sequence || n.records != 1 || n.length != GB_SOURCE_REPLY ||
            gb_get_u32(n.bytes) != GB_SOURCE_REPLY - 4)
            return -EPROTO;
        int error = (int32_t)gb_get_u32(n.bytes + 4);
        if (error > 0 || error < -4095 ||
            n.has_resource != (!error && p->operation != GB_SOURCE_IDENTIFY))
            return -EPROTO;
        if (error)
            return error;
        struct gb_content_id result = {.size = gb_get_u64(n.bytes + 8)};
        if (result.size > p->limit)
            return -EPROTO;
        if (n.has_resource) {
            int res_fd = -1;
            if ((r = gb_worker_take_resource(p->worker, n.sequence, &res_fd)) < 0)
                return r;
            if (snapshot)
                *snapshot = res_fd;
            else if (res_fd >= 0)
                (void)close(res_fd);
        }
        memcpy(result.bytes, n.bytes + 16, sizeof(result.bytes));
        if (id)
            *id = result;
        p->pending = false;
        return 1;
    }
    return r;
}
int gb_source_proof_poll(struct gb_source_proof *p, struct gb_content_id *id, int *snapshot)
{
    if (!p || !p->worker || !p->pending || p->closing || !id || !snapshot)
        return -EINVAL;
    *snapshot = -1;
    int r = drain(p, id, snapshot);
    if (r || !p->ready || p->sequence)
        return r;
    uint8_t request[GB_SOURCE_REQUEST];
    gb_put_u32(request, GB_SOURCE_PROOF_MAGIC);
    gb_put_u32(request + 4, p->operation);
    gb_put_u64(request + 8, p->limit);
    return gb_worker_invoke_resource(p->worker, request, sizeof(request), p->input, p->deadline,
                                     &p->sequence);
}
int gb_source_proof_close(struct gb_source_proof *p, uint64_t deadline, bool aborting)
{
    if (!p->worker)
        return 0;
    if (!p->closing) {
        p->closing = true;
        int r = aborting ? gb_worker_abort(p->worker, -ECANCELED)
                         : gb_worker_shutdown(p->worker, deadline);
        if (r < 0 && !aborting)
            r = gb_worker_abort(p->worker, r);
        if (r < 0)
            return r;
    }
    return drain(p, nullptr, nullptr);
}

/* Stat/open tickets keep their individual lanes and deadlines. Small ready files share one
 * running worker. Large independent streams may occupy the remaining admitted workers. */
void gb_source_pool_init(struct gb_source_pool *p, void *array, size_t offset, size_t stride,
                         uint32_t count, void (*wake)(void *, void *), void *owner)
{
    *p = (struct gb_source_pool){.array = array,
                                 .offset = offset,
                                 .stride = stride,
                                 .count = count,
                                 .allowed = count,
                                 .wake = wake,
                                 .owner = owner};
}
static struct gb_source_lane *source_lane(struct gb_source_pool *p, uint32_t slot)
{
    return (void *)((unsigned char *)p->array + p->offset + (size_t)slot * p->stride);
}
static void pump_sources(struct gb_source_pool *p, struct gb_source_turn *current)
{
    while (!p->blocked && p->active < p->allowed && (p->idle || p->visited < p->count)) {
        unsigned queue = !p->small && p->head[0] ? 0 : 1;
        struct gb_source_turn *turn = p->head[queue];
        if (!turn)
            break;
        if ((!p->idle || !p->idle->reserved) && p->reserved >= p->allowed)
            break;
        p->head[queue] = turn->next;
        if (!p->head[queue])
            p->tail[queue] = nullptr;
        struct gb_source_lane *lane = p->idle;
        if (lane)
            p->idle = lane->next;
        else {
            lane = source_lane(p, p->visited++);
            lane->pool = p;
        }
        if (!lane->reserved) {
            lane->reserved = true;
            ++p->reserved;
        }
        ++p->active;
        if (!queue)
            p->small = turn;
        lane->turn = turn;
        turn->lane = lane;
        if (current != turn && p->wake)
            p->wake(p->owner, turn->owner);
    }
}
void gb_source_pool_limit(struct gb_source_pool *p, size_t available, size_t control_bytes,
                          bool blocked)
{
    size_t fit = available / control_bytes;
    p->allowed = fit < p->count ? (uint32_t)fit : p->count;
    p->blocked = blocked;
    pump_sources(p, nullptr);
}
void gb_source_pool_enter(struct gb_source_pool *p, struct gb_source_turn *turn, void *owner,
                          uint64_t size, bool capture)
{
    unsigned queue = p->count == 1 || size >= (capture ? UINT64_C(131072) : UINT64_C(262144));
    *turn = (struct gb_source_turn){.owner = owner};
    if (p->tail[queue])
        p->tail[queue]->next = turn;
    else
        p->head[queue] = turn;
    p->tail[queue] = turn;
    pump_sources(p, turn);
}
static void lane_ready(void *context)
{
    struct gb_source_lane *lane = context;
    if (lane->pool->wake)
        lane->pool->wake(lane->pool->owner, lane->turn ? lane->turn->owner : nullptr);
}
int gb_source_pool_poll(struct gb_source_turn *turn, struct gb_reactor *r, uint64_t epoch,
                        const char *executable, int input, int directory,
                        enum gb_source_operation op, uint64_t limit, uint64_t deadline,
                        struct gb_content_id *id, int *snapshot)
{
    struct gb_source_lane *lane = turn->lane;
    if (!lane)
        return 0;
    struct gb_source_pool *p = lane->pool;
    struct gb_source_proof *proof = &lane->proof;
    if (!proof->pending) {
        bool created = !proof->worker;
        int result = gb_source_proof_begin(proof, r, epoch, executable, input, directory, op, limit,
                                           deadline, lane_ready, lane);
        if (created && proof->worker)
            ++p->workers;
        if (result < 0)
            return result;
    }
    int result = gb_source_proof_poll(proof, id, snapshot);
    if (!proof->worker) {
        --p->workers;
        --p->reserved;
        lane->reserved = false;
    }
    if (result > 0) {
        --p->active;
        turn->lane = nullptr;
        lane->turn = nullptr;
        lane->next = p->idle;
        p->idle = lane;
        if (p->small == turn)
            p->small = nullptr;
        pump_sources(p, nullptr);
    }
    return result;
}
int gb_source_pool_close(struct gb_source_pool *p, uint64_t deadline, bool aborting)
{
    for (uint32_t i = 0; p->reserved && i < p->visited; ++i) {
        struct gb_source_lane *lane = source_lane(p, i);
        if (!lane->reserved)
            continue;
        if (lane->proof.worker) {
            int result = gb_source_proof_close(
                &lane->proof, deadline ? deadline : lane->proof.deadline, aborting);
            if (result < 0)
                return result;
            if (lane->proof.worker)
                continue;
            --p->workers;
        }
        {
            lane->reserved = false;
            --p->reserved;
            if (lane->turn) {
                --p->active;
                struct gb_source_turn *turn = lane->turn;
                if (p->small == turn)
                    p->small = nullptr;
                turn->lane = nullptr;
                lane->turn = nullptr;
                if (p->wake)
                    p->wake(p->owner, turn->owner);
            }
        }
    }
    return 0;
}
