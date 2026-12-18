#include "reactor_internal.h"
#include "syscalls.h"
#include <linux/falloc.h>
#include <linux/openat2.h>
#include <sys/stat.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static constexpr uint32_t no_slot = UINT32_MAX;
static thread_local unsigned char reactor_cookie;

static int check_owner(const struct gb_reactor *reactor)
{
    if (!reactor)
        return -EINVAL;
    if (reactor->owner_thread != &reactor_cookie)
        return -EXDEV;
    return reactor->broken;
}

static uint64_t ticket_for(const struct gb_slot *slot, uint32_t index)
{
    return ((uint64_t)slot->generation << 32) | index;
}

static struct gb_slot *find_operation(struct gb_reactor *reactor, gb_ticket ticket)
{
    uint32_t index = (uint32_t)ticket;
    if (index >= reactor->unused_slot)
        return nullptr;
    struct gb_slot *slot = gb_slot_at(reactor, index);
    if (!ticket || slot->generation != ticket >> 32 || slot->phase == GB_SLOT_FREE ||
        slot->phase == GB_SLOT_RETIRED)
        return nullptr;
    return slot;
}

static struct gb_source_slot *find_source(struct gb_reactor *reactor, gb_source source)
{
    uint32_t index = (uint32_t)source;
    if (index >= reactor->unused_source)
        return nullptr;
    struct gb_source_slot *slot = &reactor->sources[index];
    if (!source || slot->generation != source >> 32 || slot->phase == GB_SOURCE_FREE ||
        slot->phase == GB_SOURCE_RETIRED)
        return nullptr;
    return slot;
}

static int next_capacity(uint32_t previous, uint32_t *next)
{
    if (previous == UINT32_MAX)
        return -EOVERFLOW;
    *next = previous ? (previous > UINT32_MAX / 2 ? UINT32_MAX : previous * 2) : 64;
    return 0;
}

static int grow_operations(struct gb_reactor *reactor)
{
    uint32_t capacity;
    int result = next_capacity(reactor->operation_capacity, &capacity);
    if (result < 0)
        return result;
    size_t bytes, payload_bytes;
    if (ckd_mul(&bytes, capacity, sizeof(struct gb_slot)) ||
        ckd_mul(&payload_bytes, capacity, sizeof(union gb_payload)))
        return -EOVERFLOW;
    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0 || ((unsigned long)page & ((unsigned long)page - 1)))
        return -EINVAL;
    if (ckd_add(&bytes, bytes, (size_t)page - 1))
        return -EOVERFLOW;
    bytes &= ~((size_t)page - 1);
    if (ckd_add(&payload_bytes, payload_bytes, (size_t)page - 1))
        return -EOVERFLOW;
    payload_bytes &= ~((size_t)page - 1);
    void *metadata = reactor->slots;
    if (!metadata)
        metadata = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    else if (bytes != reactor->metadata_map_bytes)
        metadata = mremap(metadata, reactor->metadata_map_bytes, bytes, MREMAP_MAYMOVE);
    if (metadata == MAP_FAILED)
        return -errno;
    reactor->slots = metadata;
    reactor->metadata_map_bytes = bytes;
    reactor->operation_bytes = bytes + reactor->payload_map_bytes;
    void *payloads = reactor->payloads;
    if (!payloads)
        payloads = mmap(nullptr, payload_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS,
                        -1, 0);
    else if (payload_bytes != reactor->payload_map_bytes)
        payloads = mremap(payloads, reactor->payload_map_bytes, payload_bytes, MREMAP_MAYMOVE);
    if (payloads == MAP_FAILED)
        return -errno;
    reactor->payloads = payloads;
    reactor->payload_map_bytes = payload_bytes;
    reactor->operation_bytes = bytes + payload_bytes;
    reactor->operation_capacity = capacity;
    /* A failure growing the second plane preserves every live identity. The
     * first plane's actual mapping size is retained for cleanup and retry;
     * logical admission capacity advances only after both mappings succeed. */
    return 0;
}

static int grow_sources(struct gb_reactor *reactor)
{
    uint32_t capacity;
    int result = next_capacity(reactor->source_capacity, &capacity);
    if (result < 0)
        return result;
    size_t bytes;
    if (ckd_mul(&bytes, capacity, sizeof(struct gb_source_slot)))
        return -EOVERFLOW;
    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0 || ((unsigned long)page & ((unsigned long)page - 1)))
        return -EINVAL;
    if (ckd_add(&bytes, bytes, (size_t)page - 1))
        return -EOVERFLOW;
    bytes &= ~((size_t)page - 1);
    void *sources = reactor->sources;
    if (!sources)
        sources = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    else if (bytes != reactor->source_bytes)
        sources = mremap(sources, reactor->source_bytes, bytes, MREMAP_MAYMOVE);
    if (sources == MAP_FAILED)
        return -errno;
    reactor->sources = sources;
    reactor->source_bytes = bytes;
    reactor->source_capacity = capacity;
    return 0;
}

static int allocate_operation(struct gb_reactor *reactor, uint64_t owner, enum gb_io_kind kind,
                              uint32_t source, void *context, uint32_t *index)
{
    bool fresh = false;
    if (reactor->free_slot == no_slot) {
        if (reactor->unused_slot == reactor->operation_capacity) {
            int result = grow_operations(reactor);
            if (result < 0)
                return result;
        }
        *index = reactor->unused_slot++;
        fresh = true;
    } else {
        *index = reactor->free_slot;
    }
    struct gb_slot *slot = gb_slot_at(reactor, *index);
    if (fresh) {
        slot->generation = 1;
    } else {
        reactor->free_slot = slot->next;
    }
    slot->owner = owner;
    slot->context = context;
    slot->source = source;
    slot->next = no_slot;
    slot->phase = GB_SLOT_QUEUED;
    slot->kind = kind;
    slot->flags = 0;
    /* Each kind initializes exactly its live payload fields before enqueue.
     * NOP has no payload; completion dispatch does not touch submission data. */
    ++reactor->operation_count;
    if (reactor->operation_count > reactor->operations_high_water)
        reactor->operations_high_water = reactor->operation_count;
    if (source != no_slot)
        ++reactor->sources[source].references;
    return 0;
}

static void enqueue(struct gb_reactor *reactor, uint32_t index, uint32_t *head, uint32_t *tail)
{
    gb_slot_at(reactor, index)->next = no_slot;
    if (*tail == no_slot)
        *head = index;
    else
        gb_slot_at(reactor, *tail)->next = index;
    *tail = index;
}

static void queue_operation(struct gb_reactor *reactor, uint32_t index)
{
    enqueue(reactor, index, &reactor->pending_head, &reactor->pending_tail);
    ++reactor->pending_count;
    if (reactor->pending_count > reactor->pending_high_water)
        reactor->pending_high_water = reactor->pending_count;
}

#include "counters_private.h"
static void local_completion(struct gb_reactor *reactor, uint32_t index, int32_t result)
{
    if (gb_slot_at(reactor, index)->kind == GB_IO_COUNTER_MULTI)
        counter_terminal(reactor, index);
    gb_slot_at(reactor, index)->phase = GB_SLOT_TERMINAL;
    payload_at(reactor, index)->ready.result = result;
    payload_at(reactor, index)->ready.flags = 0;
    enqueue(reactor, index, &reactor->ready_head, &reactor->ready_tail);
}

int gb_reactor_create(struct gb_reactor **out, const struct gb_ring_config *config,
                      struct gb_ring_diagnostic *diagnostic)
{
    if (!out || !config || !diagnostic)
        return -EINVAL;
    *out = nullptr;
    *diagnostic = (struct gb_ring_diagnostic){.stage = GB_RING_ALLOCATION};
    struct gb_reactor *reactor = calloc(1, sizeof(*reactor));
    if (!reactor) {
        diagnostic->error = -ENOMEM;
        return -ENOMEM;
    }
    int result = gb_ring_open(&reactor->ring, config, diagnostic);
    if (result < 0) {
        free_sized(reactor, sizeof(*reactor));
        return result;
    }
    reactor->owner_thread = &reactor_cookie;
    reactor->free_slot = reactor->free_source = no_slot;
    reactor->pending_head = reactor->pending_tail = no_slot;
    reactor->ready_head = reactor->ready_tail = no_slot;
    gb_deadline_init(reactor);
    *out = reactor;
    return 0;
}

int gb_reactor_source_adopt(struct gb_reactor *reactor, uint64_t owner, int fd, gb_source *out)
{
    int result = check_owner(reactor);
    if (result < 0 || !out)
        return result < 0 ? result : -EINVAL;
    *out = 0;
    if (reactor->stopping)
        return -ESHUTDOWN;
    if (fd < 0)
        return -EBADF;
    int descriptor_flags = fcntl(fd, F_GETFD);
    if (descriptor_flags < 0)
        return -errno;
    bool fresh = reactor->free_source == no_slot;
    if (fresh && reactor->unused_source == reactor->source_capacity) {
        result = grow_sources(reactor);
        if (result < 0)
            return result;
    }
    if (!(descriptor_flags & FD_CLOEXEC) && fcntl(fd, F_SETFD, descriptor_flags | FD_CLOEXEC) < 0)
        return -errno;
    uint32_t index = fresh ? reactor->unused_source++ : reactor->free_source;
    struct gb_source_slot *slot = &reactor->sources[index];
    uint32_t generation = fresh ? 1 : slot->generation;
    if (!fresh)
        reactor->free_source = slot->next;
    *slot = (struct gb_source_slot){.owner = owner,
                                    .fd = fd,
                                    .generation = generation,
                                    .next = no_slot,
                                    .phase = GB_SOURCE_OPEN};
    ++reactor->source_count;
    if (reactor->source_count > reactor->sources_high_water)
        reactor->sources_high_water = reactor->source_count;
    *out = ((uint64_t)slot->generation << 32) | index;
    return 0;
}

int gb_reactor_source_duplicate(struct gb_reactor *reactor, uint64_t owner, int fd, gb_source *out)
{
    int result = check_owner(reactor);
    if (result < 0 || !out)
        return result < 0 ? result : -EINVAL;
    *out = 0;
    if (reactor->stopping)
        return -ESHUTDOWN;
    int copy = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (copy < 0)
        return -errno;
    result = gb_reactor_source_adopt(reactor, owner, copy, out);
    if (result < 0)
        (void)close(copy);
    return result;
}

static void forget_source(struct gb_reactor *reactor, uint32_t index)
{
    struct gb_source_slot *source = &reactor->sources[index];
    source->fd = -1;
    source->phase = GB_SOURCE_RETIRED;
    --reactor->source_count;
    if (source->generation != UINT32_MAX) {
        ++source->generation;
        source->phase = GB_SOURCE_FREE;
        source->next = reactor->free_source;
        reactor->free_source = index;
    }
}
static int retire_source(struct gb_reactor *reactor, uint32_t index)
{
    int result = close(reactor->sources[index].fd) < 0 ? -errno : 0;
    forget_source(reactor, index);
    return result;
}
int gb_reactor_source_take(struct gb_reactor *reactor, uint64_t owner, gb_source source, int *out)
{
    int result = check_owner(reactor);
    if (result < 0 || !out)
        return result < 0 ? result : -EINVAL;
    struct gb_source_slot *slot = find_source(reactor, source);
    if (!slot)
        return -ESTALE;
    if (slot->owner != owner)
        return -EPERM;
    if (slot->phase != GB_SOURCE_OPEN)
        return -ESHUTDOWN;
    if (slot->references)
        return -EBUSY;
    *out = slot->fd;
    forget_source(reactor, (uint32_t)source);
    return 0;
}
int gb_reactor_source_borrow(struct gb_reactor *reactor, uint64_t owner, gb_source source, int *out)
{
    int r = check_owner(reactor);
    if (r || !out)
        return r ? r : -EINVAL;
    struct gb_source_slot *slot = find_source(reactor, source);
    if (!slot)
        return -ESTALE;
    if (slot->owner != owner)
        return -EPERM;
    if (reactor->stopping || slot->phase != GB_SOURCE_OPEN)
        return -ESHUTDOWN;
    *out = slot->fd;
    return 0;
}

int gb_reactor_source_release(struct gb_reactor *reactor, uint64_t owner, gb_source source)
{
    int result = check_owner(reactor);
    if (result < 0)
        return result;
    struct gb_source_slot *slot = find_source(reactor, source);
    if (!slot)
        return -ESTALE;
    if (slot->owner != owner)
        return -EPERM;
    if (slot->phase != GB_SOURCE_OPEN)
        return -EALREADY;
    slot->phase = GB_SOURCE_CLOSING;
    return slot->references ? 0 : retire_source(reactor, (uint32_t)source);
}

static int check_source(struct gb_reactor *reactor, uint64_t owner, gb_source source)
{
    struct gb_source_slot *slot = find_source(reactor, source);
    if (!slot)
        return -ESTALE;
    if (slot->owner != owner)
        return -EPERM;
    if (slot->phase != GB_SOURCE_OPEN)
        return -ESHUTDOWN;
    if (slot->references == UINT64_MAX)
        return -EOVERFLOW;
    return 0;
}

static int submit_io(struct gb_reactor *reactor, uint64_t owner, gb_source source,
                     enum gb_io_kind kind, void *buffer, uint32_t length, uint64_t offset,
                     uint32_t flags, void *context, gb_ticket *out, bool message)
{
    int result = check_owner(reactor);
    if (result < 0 || !out || (length && !buffer))
        return result < 0 ? result : -EINVAL;
    *out = 0;
    if (reactor->stopping)
        return -ESHUTDOWN;
    if (message ? kind != GB_IO_RECVMSG && kind != GB_IO_SENDMSG
                : kind != GB_IO_READ && kind != GB_IO_WRITE && kind != GB_IO_RECV &&
                      kind != GB_IO_SEND && kind != GB_IO_READ_ASYNC && kind != GB_IO_WRITE_ASYNC &&
                      kind != GB_IO_FSYNC)
        return -EINVAL;
    if (kind == GB_IO_FSYNC &&
        (buffer || length || offset || (flags & ~(uint32_t)IORING_FSYNC_DATASYNC)))
        return -EINVAL;
    if ((kind == GB_IO_RECV || kind == GB_IO_SEND) && offset)
        return -EINVAL;
    if ((kind == GB_IO_SEND || kind == GB_IO_SENDMSG) && (flags & MSG_ZEROCOPY))
        return -EOPNOTSUPP; /* A send CQE alone would not release that buffer. */
    result = check_source(reactor, owner, source);
    if (result < 0)
        return result;
    uint32_t index;
    result = allocate_operation(reactor, owner, kind, (uint32_t)source, context, &index);
    if (result < 0)
        return result;
    payload_at(reactor, index)->io = (typeof(payload_at(reactor, index)->io)){
        .buffer = buffer, .length = length, .offset = offset, .flags = flags};
    *out = ticket_for(gb_slot_at(reactor, index), index);
    queue_operation(reactor, index);
    return 0;
}
int gb_reactor_io(struct gb_reactor *reactor, uint64_t owner, gb_source source,
                  enum gb_io_kind kind, void *buffer, uint32_t length, uint64_t offset,
                  uint32_t flags, void *context, gb_ticket *out)
{
    return submit_io(reactor, owner, source, kind, buffer, length, offset, flags, context, out,
                     false);
}
int gb_reactor_message(struct gb_reactor *reactor, uint64_t owner, gb_source source,
                       enum gb_io_kind kind, struct msghdr *message, uint32_t flags, void *context,
                       gb_ticket *out)
{
    if (kind == GB_IO_RECVMSG)
        flags |= MSG_CMSG_CLOEXEC;
    return submit_io(reactor, owner, source, kind, message, 1, 0, flags, context, out, true);
}
static int submit_path(struct gb_reactor *reactor, uint64_t owner, gb_source directory,
                       enum gb_io_kind kind, const char *path, const void *data, uint32_t length,
                       uint32_t flags, void *context, gb_ticket *out)
{
    int result = check_owner(reactor);
    if (result < 0 || !out)
        return result < 0 ? result : -EINVAL;
    *out = 0;
    if (reactor->stopping)
        return -ESHUTDOWN;
    if (!directory && (!path || path[0] != '/'))
        return -EINVAL;
    if (!path && !(kind == GB_IO_STATX && (flags & AT_EMPTY_PATH)))
        return -EINVAL;
    if (directory && (result = check_source(reactor, owner, directory)) < 0)
        return result;
    uint32_t index;
    result = allocate_operation(reactor, owner, kind, directory ? (uint32_t)directory : no_slot,
                                context, &index);
    if (result < 0)
        return result;
    payload_at(reactor, index)->path = (typeof(payload_at(reactor, index)->path)){
        .name = path, .data = data, .length = length, .flags = flags};
    *out = ticket_for(gb_slot_at(reactor, index), index);
    queue_operation(reactor, index);
    return 0;
}
int gb_reactor_openat2(struct gb_reactor *reactor, uint64_t owner, gb_source directory,
                       const char *path, const struct open_how *how, bool force_async,
                       void *context, gb_ticket *out)
{
    if (!how || !(how->flags & O_CLOEXEC)) {
        if (out)
            *out = 0;
        return -EINVAL;
    }
    return submit_path(reactor, owner, directory, GB_IO_OPENAT2, path, how, sizeof(*how),
                       force_async, context, out);
}
int gb_reactor_statx(struct gb_reactor *reactor, uint64_t owner, gb_source directory,
                     const char *path, uint32_t flags, uint32_t mask, struct statx *metadata,
                     void *context, gb_ticket *out)
{
    if (!metadata) {
        if (out)
            *out = 0;
        return -EINVAL;
    }
    return submit_path(reactor, owner, directory, GB_IO_STATX, path, metadata, mask, flags, context,
                       out);
}
int gb_reactor_mkdirat(struct gb_reactor *reactor, uint64_t owner, gb_source directory,
                       const char *path, uint32_t mode, void *context, gb_ticket *out)
{
    return submit_path(reactor, owner, directory, GB_IO_MKDIRAT, path, nullptr, mode, 0, context,
                       out);
}
int gb_reactor_socket(struct gb_reactor *r, uint64_t owner, int domain, int type, int protocol,
                      void *context, gb_ticket *out)
{
    int result = check_owner(r);
    if (result || !out)
        return result ? result : -EINVAL;
    *out = 0;
    if (domain < 0 || type < 0 || protocol < 0 || !(type & SOCK_CLOEXEC))
        return -EINVAL;
    if (r->stopping)
        return -ESHUTDOWN;
    uint32_t index;
    result = allocate_operation(r, owner, GB_IO_SOCKET, no_slot, context, &index);
    if (result)
        return result;
    payload_at(r, index)->io = (typeof(payload_at(r, index)->io)){
        .offset = (uint32_t)type, .length = (uint32_t)protocol, .flags = (uint32_t)domain};
    *out = ticket_for(gb_slot_at(r, index), index);
    queue_operation(r, index);
    return 0;
}
int gb_reactor_punch(struct gb_reactor *r, uint64_t owner, gb_source source, uint64_t offset,
                     uint64_t length, void *context, gb_ticket *out)
{
    int status = check_owner(r);
    if (status || !out)
        return status ? status : -EINVAL;
    *out = 0;
    if (!length || offset > INT64_MAX || length > (uint64_t)INT64_MAX - offset)
        return -EINVAL;
    if (r->stopping)
        return -ESHUTDOWN;
    uint32_t index;
    status = check_source(r, owner, source);
    if (!status)
        status = allocate_operation(r, owner, GB_IO_PUNCH, (uint32_t)source, context, &index);
    if (status)
        return status;
    payload_at(r, index)->range = (typeof(payload_at(r, index)->range)){offset, length};
    *out = ticket_for(gb_slot_at(r, index), index);
    queue_operation(r, index);
    return 0;
}
int gb_reactor_connect(struct gb_reactor *r, uint64_t owner, gb_source source,
                       const struct sockaddr *address, uint32_t length, void *context,
                       gb_ticket *out)
{
    int result = check_owner(r);
    if (result || !out)
        return result ? result : -EINVAL;
    *out = 0;
    if (!address || !length || length > INT_MAX)
        return -EINVAL;
    if (r->stopping)
        return -ESHUTDOWN;
    result = check_source(r, owner, source);
    if (result)
        return result;
    uint32_t index;
    result = allocate_operation(r, owner, GB_IO_CONNECT, (uint32_t)source, context, &index);
    if (result)
        return result;
    payload_at(r, index)->path =
        (typeof(payload_at(r, index)->path)){.data = address, .length = length};
    *out = ticket_for(gb_slot_at(r, index), index);
    queue_operation(r, index);
    return 0;
}
int gb_reactor_take_descriptor(struct gb_reactor *reactor, uint64_t owner, gb_ticket ticket,
                               int *out)
{
    int result = check_owner(reactor);
    if (result < 0 || !out)
        return result < 0 ? result : -EINVAL;
    struct gb_slot *slot = find_operation(reactor, ticket);
    if (!slot)
        return -ESTALE;
    if (slot->owner != owner)
        return -EPERM;
    if (slot->kind != GB_IO_OPENAT2 && slot->kind != GB_IO_SOCKET)
        return -EINVAL;
    if (slot->phase != GB_SLOT_TERMINAL || !(slot->flags & GB_SLOT_DELIVERED))
        return -EBUSY;
    if (!(slot->flags & GB_SLOT_DESCRIPTOR))
        return -ENODATA;
    *out = payload_at(reactor, (uint32_t)ticket)->ready.result;
    slot->flags &= (uint16_t)~GB_SLOT_DESCRIPTOR;
    return 0;
}

int gb_reactor_nop(struct gb_reactor *reactor, uint64_t owner, void *context, gb_ticket *out)
{
    int result = check_owner(reactor);
    if (result < 0 || !out)
        return result < 0 ? result : -EINVAL;
    *out = 0;
    if (reactor->stopping)
        return -ESHUTDOWN;
    uint32_t index;
    result = allocate_operation(reactor, owner, GB_IO_NOP, no_slot, context, &index);
    if (result < 0)
        return result;
    *out = ticket_for(gb_slot_at(reactor, index), index);
    queue_operation(reactor, index);
    return 0;
}

int gb_reactor_watch(struct gb_reactor *reactor, uint64_t owner, gb_source source, uint32_t events,
                     bool multishot, void *context, gb_ticket *out)
{
    int result = check_owner(reactor);
    if (result < 0 || !out)
        return result < 0 ? result : -EINVAL;
    *out = 0;
    if (reactor->stopping)
        return -ESHUTDOWN;
    result = check_source(reactor, owner, source);
    if (result < 0)
        return result;
    uint32_t index;
    result = allocate_operation(reactor, owner, multishot ? GB_IO_POLL_MULTI : GB_IO_POLL,
                                (uint32_t)source, context, &index);
    if (result < 0)
        return result;
    payload_at(reactor, index)->io.flags = events;
    *out = ticket_for(gb_slot_at(reactor, index), index);
    queue_operation(reactor, index);
    return 0;
}

int gb_reactor_watch_counter(struct gb_reactor *r, uint64_t owner, gb_source source, uint32_t burst,
                             void *context, gb_ticket *out)
{
    int e = check_owner(r);
    if (e || !out)
        return e ? e : -EINVAL;
    *out = 0;
    if (r->stopping)
        return -ESHUTDOWN;
    if ((e = check_source(r, owner, source)))
        return e;
    struct gb_counter_group *g;
    e = counter_group(r, burst, &g);
    if (e)
        return e;
    uint32_t index;
    e = allocate_operation(r, owner, GB_IO_COUNTER_MULTI, (uint32_t)source, context, &index);
    if (e)
        return e;
    union gb_payload *p = payload_at(r, index);
    p->io.buffer = g;
    p->io.length = burst;
    g->reserved += burst;
    *out = ticket_for(gb_slot_at(r, index), index);
    queue_operation(r, index);
    return 0;
}
int gb_reactor_at(struct gb_reactor *reactor, uint64_t owner, uint64_t when_ns, void *context,
                  gb_ticket *out)
{
    int result = check_owner(reactor);
    if (result < 0 || !out)
        return result < 0 ? result : -EINVAL;
    *out = 0;
    if (reactor->stopping)
        return -ESHUTDOWN;
    result = gb_deadline_reserve(reactor);
    if (result < 0)
        return result;
    uint32_t index;
    result = allocate_operation(reactor, owner, GB_IO_TIMER, no_slot, context, &index);
    if (result < 0)
        return result;
    gb_deadline_insert(reactor, index, when_ns);
    struct gb_slot *slot = gb_slot_at(reactor, index);
    slot->phase = GB_SLOT_TIMER;
    *out = ticket_for(slot, index);
    return 0;
}

int gb_reactor_reschedule(struct gb_reactor *reactor, uint64_t owner, gb_ticket timer,
                          uint64_t when_ns)
{
    int result = check_owner(reactor);
    if (result < 0)
        return result;
    struct gb_slot *slot = find_operation(reactor, timer);
    if (!slot)
        return -ESTALE;
    if (slot->owner != owner)
        return -EPERM;
    if (slot->kind != GB_IO_TIMER)
        return -EINVAL;
    if (slot->phase != GB_SLOT_TIMER)
        return -EALREADY;
    if (reactor->stopping)
        return -ESHUTDOWN;
    gb_deadline_update(reactor, (uint32_t)timer, when_ns);
    return 0;
}

int gb_reactor_next_deadline(const struct gb_reactor *reactor, uint64_t *when_ns)
{
    int result = check_owner(reactor);
    if (result < 0 || !when_ns)
        return result < 0 ? result : -EINVAL;
    *when_ns = UINT64_MAX;
    return gb_deadline_first(reactor, when_ns) != no_slot;
}

int gb_reactor_cancel(struct gb_reactor *reactor, uint64_t owner, gb_ticket target, void *context,
                      gb_ticket *out)
{
    int result = check_owner(reactor);
    if (result < 0 || !out)
        return result < 0 ? result : -EINVAL;
    *out = 0;
    struct gb_slot *target_slot = find_operation(reactor, target);
    if (!target_slot)
        return -ESTALE;
    if (target_slot->owner != owner)
        return -EPERM;
    uint32_t index;
    result = allocate_operation(reactor, owner, GB_IO_CANCEL, no_slot, context, &index);
    if (result < 0)
        return result;
    /* Mapping growth may relocate the metadata plane. */
    target_slot = gb_slot_at(reactor, (uint32_t)target);
    *out = ticket_for(gb_slot_at(reactor, index), index);
    if (target_slot->phase == GB_SLOT_QUEUED) {
        bool already = (target_slot->flags & GB_SLOT_CANCELLED) != 0 ||
                       (reactor->stopping && target_slot->kind != GB_IO_CANCEL);
        target_slot->flags |= GB_SLOT_CANCELLED;
        local_completion(reactor, index, already ? -EALREADY : 0);
    } else if (target_slot->phase == GB_SLOT_TERMINAL) {
        local_completion(reactor, index, -ENOENT);
    } else if (target_slot->phase == GB_SLOT_TIMER) {
        gb_deadline_remove(reactor, (uint32_t)target);
        local_completion(reactor, (uint32_t)target, -ECANCELED);
        local_completion(reactor, index, 0);
    } else {
        payload_at(reactor, index)->cancel_target = target;
        queue_operation(reactor, index);
    }
    return 0;
}

static int prepare(struct gb_reactor *reactor)
{
    for (uint32_t prepared = 0; prepared < reactor->ring.sq_entries; ++prepared) {
        uint32_t index = reactor->pending_head;
        if (index == no_slot)
            break;
        struct gb_slot *slot = gb_slot_at(reactor, index);
        struct io_uring_sqe *sqe = nullptr;
        if (reactor->stopping && slot->kind != GB_IO_CANCEL)
            slot->flags |= GB_SLOT_CANCELLED;
        if (!(slot->flags & GB_SLOT_CANCELLED)) {
            int result = gb_ring_reserve(&reactor->ring, &sqe);
            if (result == -EAGAIN)
                break;
            if (result < 0)
                return result;
        }
        reactor->pending_head = slot->next;
        if (reactor->pending_head == no_slot)
            reactor->pending_tail = no_slot;
        slot->next = no_slot;
        --reactor->pending_count;
        if (slot->flags & GB_SLOT_CANCELLED) {
            local_completion(reactor, index, -ECANCELED);
            continue;
        }
        const union gb_payload *payload = payload_at(reactor, index);
        sqe->user_data = ticket_for(slot, index);
        if (slot->source != no_slot)
            sqe->fd = reactor->sources[slot->source].fd;
        switch (slot->kind) {
        case GB_IO_TIMER:
            return reactor->broken = -EPROTO; /* Scheduled timers never enter the SQ. */
        case GB_IO_NOP:
            sqe->opcode = IORING_OP_NOP;
            break;
        case GB_IO_FSYNC:
            sqe->opcode = IORING_OP_FSYNC;
            sqe->fsync_flags = payload->io.flags;
            break;
        case GB_IO_PUNCH:
            sqe->opcode = IORING_OP_FALLOCATE;
            sqe->off = payload->range.offset;
            sqe->addr = payload->range.length;
            sqe->len = FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE;
            break;
        case GB_IO_CANCEL:
            sqe->opcode = IORING_OP_ASYNC_CANCEL;
            sqe->addr = payload->cancel_target;
            break;
        case GB_IO_SOCKET:
            sqe->opcode = IORING_OP_SOCKET;
            sqe->fd = (int32_t)payload->io.flags;
            sqe->off = payload->io.offset;
            sqe->len = payload->io.length;
            break;
        case GB_IO_CONNECT:
            sqe->opcode = IORING_OP_CONNECT;
            sqe->addr = (uintptr_t)payload->path.data;
            sqe->addr2 = payload->path.length;
            break;
        case GB_IO_OPENAT2:
        case GB_IO_STATX:
        case GB_IO_MKDIRAT:
            sqe->fd = slot->source == no_slot ? AT_FDCWD : reactor->sources[slot->source].fd;
            sqe->addr = (uintptr_t)payload->path.name;
            sqe->len = payload->path.length;
            if (slot->kind == GB_IO_OPENAT2) {
                sqe->opcode = IORING_OP_OPENAT2;
                sqe->addr2 = (uintptr_t)payload->path.data;
                if (payload->path.flags)
                    sqe->flags |= IOSQE_ASYNC;
            } else if (slot->kind == GB_IO_STATX) {
                sqe->opcode = IORING_OP_STATX;
                sqe->addr2 = (uintptr_t)payload->path.data;
                sqe->statx_flags = payload->path.flags;
            } else
                sqe->opcode = IORING_OP_MKDIRAT;
            break;
        case GB_IO_COUNTER_MULTI: {
            struct gb_counter_group *g = payload->io.buffer;
            sqe->opcode = IORING_OP_READ_MULTISHOT;
            sqe->flags = IOSQE_BUFFER_SELECT;
            sqe->buf_group = g->id;
            sqe->off = UINT64_MAX;
            break;
        }
        case GB_IO_POLL:
        case GB_IO_POLL_MULTI:
            sqe->opcode = IORING_OP_POLL_ADD;
            sqe->poll32_events = payload->io.flags;
            sqe->len = slot->kind == GB_IO_POLL_MULTI ? IORING_POLL_ADD_MULTI : 0;
            break;
        case GB_IO_READ:
        case GB_IO_WRITE:
        case GB_IO_READ_ASYNC:
        case GB_IO_WRITE_ASYNC:
        case GB_IO_RECV:
        case GB_IO_SEND:
        case GB_IO_RECVMSG:
        case GB_IO_SENDMSG:
            sqe->opcode =
                slot->kind == GB_IO_READ || slot->kind == GB_IO_READ_ASYNC     ? IORING_OP_READ
                : slot->kind == GB_IO_WRITE || slot->kind == GB_IO_WRITE_ASYNC ? IORING_OP_WRITE
                : slot->kind == GB_IO_RECV                                     ? IORING_OP_RECV
                : slot->kind == GB_IO_SEND                                     ? IORING_OP_SEND
                : slot->kind == GB_IO_RECVMSG                                  ? IORING_OP_RECVMSG
                                                                               : IORING_OP_SENDMSG;
            sqe->addr = (uintptr_t)payload->io.buffer;
            sqe->len = payload->io.length;
            sqe->off = payload->io.offset;
            sqe->rw_flags = payload->io.flags;
            if (slot->kind == GB_IO_READ_ASYNC || slot->kind == GB_IO_WRITE_ASYNC)
                sqe->flags |= IOSQE_ASYNC;
            if (slot->kind == GB_IO_SEND || slot->kind == GB_IO_SENDMSG)
                sqe->msg_flags |= MSG_NOSIGNAL;
            break;
        }
        slot->phase = GB_SLOT_KERNEL;
    }
    return 0;
}

int gb_reactor_flush(struct gb_reactor *reactor)
{
    int result = check_owner(reactor);
    if (result < 0)
        return result;
    result = prepare(reactor);
    if (result < 0)
        return result;
    result = gb_ring_needs_progress(&reactor->ring);
    return result <= 0 ? result : gb_ring_enter(&reactor->ring, 0, 0);
}

static void drain_local(struct gb_reactor *reactor, struct gb_io_event *events, size_t capacity,
                        size_t *count)
{
    while (*count < capacity && reactor->ready_head != no_slot) {
        uint32_t index = reactor->ready_head;
        struct gb_slot *slot = gb_slot_at(reactor, index);
        reactor->ready_head = slot->next;
        if (reactor->ready_head == no_slot)
            reactor->ready_tail = no_slot;
        slot->next = no_slot;
        slot->flags |= GB_SLOT_DELIVERED;
        events[(*count)++] =
            (struct gb_io_event){.ticket = ticket_for(slot, index),
                                 .owner = slot->owner,
                                 .context = slot->context,
                                 .result = payload_at(reactor, index)->ready.result,
                                 .flags = payload_at(reactor, index)->ready.flags};
    }
}

static int drain_kernel(struct gb_reactor *reactor, struct gb_io_event *events, size_t capacity,
                        size_t *count)
{
    while (*count < capacity) {
        struct gb_cqe batch[32];
        size_t limit = capacity - *count;
        if (limit > 32)
            limit = 32;
        size_t n = 0;
        int result = gb_ring_reap(&reactor->ring, batch, limit, &n);
        if (result < 0)
            return result;
        struct gb_counter_group *writing = nullptr;
        for (size_t i = 0; i < n; ++i) {
            struct gb_slot *slot = find_operation(reactor, batch[i].token);
            if (!slot || slot->phase != GB_SLOT_KERNEL)
                return reactor->broken = -EPROTO;
            if (slot->kind == GB_IO_COUNTER_MULTI) {
                int e = counter_complete(reactor, (uint32_t)batch[i].token, batch + i, &writing);
                if (e)
                    return reactor->broken = e;
            }
            if (!(batch[i].flags & IORING_CQE_F_MORE)) {
                slot->phase = GB_SLOT_TERMINAL;
                slot->flags |= GB_SLOT_DELIVERED;
                if ((slot->kind == GB_IO_OPENAT2 || slot->kind == GB_IO_SOCKET) &&
                    batch[i].result >= 0) {
                    payload_at(reactor, (uint32_t)batch[i].token)->ready.result = batch[i].result;
                    slot->flags |= GB_SLOT_DESCRIPTOR;
                }
            }
            events[(*count)++] = (struct gb_io_event){.ticket = batch[i].token,
                                                      .owner = slot->owner,
                                                      .context = slot->context,
                                                      .result = batch[i].result,
                                                      .flags = batch[i].flags};
        }
        if (writing)
            __atomic_store_n(&writing->ring->tail, writing->tail, __ATOMIC_RELEASE);
        if (n < limit)
            break;
    }
    return 0;
}

static int drain_fair(struct gb_reactor *reactor, struct gb_io_event *events, size_t capacity,
                      size_t *count, bool kernel_first)
{
    size_t remaining = capacity - *count;
    if (!remaining)
        return 0;
    size_t first_limit = *count + remaining / 2 + remaining % 2;
    int result;
    if (kernel_first) {
        result = drain_kernel(reactor, events, first_limit, count);
        if (result < 0)
            return result;
        drain_local(reactor, events, capacity, count);
        return drain_kernel(reactor, events, capacity, count);
    }
    drain_local(reactor, events, first_limit, count);
    result = drain_kernel(reactor, events, capacity, count);
    if (result < 0)
        return result;
    drain_local(reactor, events, capacity, count);
    return 0;
}

static int expire_deadlines(struct gb_reactor *reactor, size_t *budget)
{
    if (!reactor->deadline_count || !*budget)
        return 0;
    uint64_t now = 0;
    if (!reactor->stopping) {
        int result = gb_sys_monotonic(&now);
        if (result < 0)
            return result;
    }
    while (*budget && reactor->deadline_count) {
        uint64_t when;
        uint32_t slot = gb_deadline_first(reactor, &when);
        if (!reactor->stopping && when > now)
            break;
        gb_deadline_remove(reactor, slot);
        local_completion(reactor, slot, reactor->stopping ? -ECANCELED : 0);
        --*budget;
    }
    return 0;
}

int gb_reactor_poll(struct gb_reactor *reactor, struct gb_io_event *events, size_t capacity,
                    uint64_t deadline_ns, size_t *count)
{
    int result = check_owner(reactor);
    if (count)
        *count = 0;
    if (result < 0 || !events || !capacity || !count)
        return result < 0 ? result : -EINVAL;
    bool kernel_first = reactor->kernel_first;
    reactor->kernel_first = !kernel_first;
    size_t expiry_budget =
        capacity < reactor->ring.sq_entries ? capacity : reactor->ring.sq_entries;
    for (;;) {
        int expired = expire_deadlines(reactor, &expiry_budget);
        result = drain_fair(reactor, events, capacity, count, kernel_first);
        if (result < 0)
            return result;
        if (expired < 0)
            return expired; /* Preserve independently completed I/O above. */
        result = prepare(reactor);
        if (result < 0)
            return result;
        result = drain_fair(reactor, events, capacity, count, kernel_first);
        if (result < 0)
            return result;
        uint32_t wait = *count || !deadline_ns ? 0 : 1;
        uint64_t limit = deadline_ns, when;
        if (gb_deadline_first(reactor, &when) != no_slot && when < limit)
            limit = when;
        int progress = gb_ring_needs_progress(&reactor->ring);
        if (progress < 0)
            return progress;
        result = wait || progress ? gb_ring_enter(&reactor->ring, wait, limit) : 0;
        if (result < 0 && result != -ETIME && result != -EINTR)
            return result;
        expired = expire_deadlines(reactor, &expiry_budget);
        int reaped = drain_fair(reactor, events, capacity, count, kernel_first);
        if (reaped < 0)
            return reaped;
        if (expired < 0)
            return expired;
        if (*count || !wait || result == -ETIME || result == -EINTR)
            return 0;
        /* A short submission may return before waiting. Continue with the same
         * absolute deadline and the still-published suffix, never duplicate it. */
    }
}

int gb_reactor_retire(struct gb_reactor *reactor, uint64_t owner, gb_ticket ticket)
{
    int result = check_owner(reactor);
    if (result < 0)
        return result;
    struct gb_slot *slot = find_operation(reactor, ticket);
    if (!slot)
        return -ESTALE;
    if (slot->owner != owner)
        return -EPERM;
    if (slot->phase != GB_SLOT_TERMINAL || !(slot->flags & GB_SLOT_DELIVERED))
        return -EBUSY;
    int source_error = 0;
    if (slot->flags & GB_SLOT_DESCRIPTOR) {
        if (close(payload_at(reactor, (uint32_t)ticket)->ready.result) < 0)
            source_error = -errno;
        slot->flags &= (uint16_t)~GB_SLOT_DESCRIPTOR;
    }
    if (slot->source != no_slot) {
        struct gb_source_slot *source = &reactor->sources[slot->source];
        --source->references;
        if (!source->references && source->phase == GB_SOURCE_CLOSING) {
            int error = retire_source(reactor, slot->source);
            if (!source_error)
                source_error = error;
        }
    }
    slot->phase = GB_SLOT_RETIRED;
    --reactor->operation_count;
    if (slot->generation != UINT32_MAX) {
        ++slot->generation;
        slot->phase = GB_SLOT_FREE;
        slot->next = reactor->free_slot;
        reactor->free_slot = (uint32_t)ticket;
    }
    return source_error;
}

int gb_reactor_stop(struct gb_reactor *reactor)
{
    int result = check_owner(reactor);
    if (result < 0)
        return result;
    reactor->stopping = true;
    /* Preparation/expiry convert pending work in bounded turns. Stop itself
     * does not walk an unbounded queue; cancellation controls remain usable. */
    return 0;
}

int gb_reactor_cancel_kernel(struct gb_reactor *reactor, uint64_t timeout_ns)
{
    int result = check_owner(reactor);
    if (result < 0)
        return result;
    if (!reactor->stopping)
        return -EINVAL;
    result = gb_ring_cancel_all(&reactor->ring, timeout_ns);
    return result == -ENOENT ? 0 : result;
}

int gb_reactor_get_stats(const struct gb_reactor *reactor, struct gb_reactor_stats *out)
{
    int result = check_owner(reactor);
    if (result < 0 || !out)
        return result < 0 ? result : -EINVAL;
    *out = (struct gb_reactor_stats){.operations = reactor->operation_count,
                                     .sources = reactor->source_count,
                                     .kernel_requests = reactor->ring.live,
                                     .pending_operations = reactor->pending_count,
                                     .operations_high_water = reactor->operations_high_water,
                                     .sources_high_water = reactor->sources_high_water,
                                     .kernel_high_water = reactor->ring.live_high_water,
                                     .pending_high_water = reactor->pending_high_water,
                                     .sq_high_water = reactor->ring.sq_high_water,
                                     .cq_high_water = reactor->ring.cq_high_water,
                                     .operation_storage_bytes = reactor->operation_bytes,
                                     .source_storage_bytes = reactor->source_bytes};
    out->timers = reactor->deadline_count;
    out->deadline_storage_bytes = reactor->deadline_bytes;
    out->counter_storage_bytes = reactor->counter_bytes;
    return 0;
}

int gb_reactor_destroy(struct gb_reactor **handle)
{
    if (!handle)
        return -EINVAL;
    struct gb_reactor *reactor = *handle;
    if (!reactor)
        return 0;
    int result = check_owner(reactor);
    if (result < 0)
        return result;
    if (reactor->operation_count)
        return -EBUSY;
    result = counter_destroy(reactor);
    if (result)
        return result;
    result = gb_ring_close(&reactor->ring);
    if (result < 0 && reactor->ring.fd >= 0)
        return result;
    int source_error = result;
    gb_deadline_destroy(reactor);
    for (uint32_t i = 0; i < reactor->unused_source; ++i) {
        if (reactor->sources[i].phase == GB_SOURCE_OPEN ||
            reactor->sources[i].phase == GB_SOURCE_CLOSING) {
            int error = retire_source(reactor, i);
            if (error < 0)
                source_error = error;
        }
    }
    if (reactor->slots)
        (void)munmap(reactor->slots, reactor->metadata_map_bytes);
    if (reactor->payloads)
        (void)munmap(reactor->payloads, reactor->payload_map_bytes);
    if (reactor->sources)
        (void)munmap(reactor->sources, reactor->source_bytes);
    free_sized(reactor, sizeof(*reactor));
    *handle = nullptr;
    return source_error;
}
