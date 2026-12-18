#ifndef GAYBAR_SOURCE_PROOF_H
#define GAYBAR_SOURCE_PROOF_H

#include "source/content.h"
#include "worker/supervisor.h"

enum : uint32_t {
    GB_SOURCE_PROOF_MAGIC = 0x31525347,
    GB_SOURCE_REQUEST = 16,
    GB_SOURCE_REPLY = 48
};
enum gb_source_operation { GB_SOURCE_IDENTIFY, GB_SOURCE_CAPTURE, GB_SOURCE_CAPTURE_CLONE };

struct gb_source_proof {
    struct gb_worker *worker;
    int input;
    uint64_t limit, deadline, sequence;
    enum gb_source_operation operation;
    bool ready, pending, closing;
};

/* Each proof worker belongs to one reactor epoch, capture directory, executable
 * and wake owner until close. Only input, operation and deadlines vary across uses. */
int gb_source_proof_begin(struct gb_source_proof *proof, struct gb_reactor *reactor, uint64_t epoch,
                          const char *executable, int input, int directory,
                          enum gb_source_operation operation, uint64_t limit, uint64_t deadline,
                          void (*wake)(void *), void *owner);
int gb_source_proof_poll(struct gb_source_proof *proof, struct gb_content_id *content,
                         int *snapshot);
int gb_source_proof_close(struct gb_source_proof *proof, uint64_t deadline, bool aborting);
struct gb_source_pool;
struct gb_source_lane;
struct gb_source_turn {
    struct gb_source_turn *next;
    struct gb_source_lane *lane;
    void *owner;
};
struct gb_source_lane {
    struct gb_source_proof proof;
    struct gb_source_pool *pool;
    struct gb_source_lane *next;
    struct gb_source_turn *turn;
    bool reserved;
};
struct gb_source_pool {
    void *array;
    struct gb_source_lane *idle;
    struct gb_source_turn *head[2], *tail[2], *small;
    size_t stride, offset;
    uint32_t count, visited, workers, active, reserved, allowed;
    bool blocked;
    void (*wake)(void *, void *);
    void *owner;
};
void gb_source_pool_init(struct gb_source_pool *pool, void *array, size_t offset, size_t stride,
                         uint32_t count, void (*wake)(void *, void *), void *owner);
void gb_source_pool_limit(struct gb_source_pool *pool, size_t available, size_t control_bytes,
                          bool blocked);
void gb_source_pool_enter(struct gb_source_pool *pool, struct gb_source_turn *turn, void *owner,
                          uint64_t size, bool capture);
int gb_source_pool_poll(struct gb_source_turn *turn, struct gb_reactor *reactor, uint64_t epoch,
                        const char *executable, int input, int directory,
                        enum gb_source_operation op, uint64_t limit, uint64_t deadline,
                        struct gb_content_id *id, int *snapshot);
int gb_source_pool_close(struct gb_source_pool *pool, uint64_t deadline, bool aborting);

#endif
