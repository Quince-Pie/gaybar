#ifndef GAYBAR_BROKER_SERVICE_BLOCKS_H
#define GAYBAR_BROKER_SERVICE_BLOCKS_H

/* Linux CQEs use a signed byte count. Split exceptionally large inline
 * transfers below MAX_RW_COUNT on both supported architectures. */
static uint32_t block_io_length(const struct gb_block_storage *b)
{
    uint32_t left = b->length - b->cursor;
    return left < (1u << 30) ? left : (1u << 30);
}
static int block_io(struct capability *cap)
{
    struct gb_block_storage *b = cap->block.storage;
    return gb_reactor_io(cap->services->reactor, cap->domain->id, cap->block.source,
                         b->command == GB_BLOCK_WRITE ? GB_IO_WRITE_ASYNC : GB_IO_READ_ASYNC,
                         b->data + b->cursor, block_io_length(b), b->offset + b->cursor,
                         b->fua ? RWF_DSYNC : 0, cap, &cap->target);
}
static bool block_complete(struct capability *cap, int result)
{
    struct gb_block_storage *b = cap->block.storage;
    if (b->command == GB_BLOCK_READ || b->command == GB_BLOCK_WRITE) {
        if ((uint32_t)result != block_io_length(b))
            cap->status = -EIO;
        else {
            b->cursor += (uint32_t)result;
            if (b->cursor < b->length) {
                cap->status = block_io(cap);
                return cap->status != 0;
            }
        }
    } else if (result)
        cap->status = -EIO;
    return true;
}
static int grant_storage(struct gb_services *s, uint64_t owner, int fd,
                         enum gb_capability_kind kind, const struct gb_block_info *info,
                         uint64_t source, gb_capability *out)
{
    int r = owned(s);
    if (r || !out || !info || fd < 0 || !source || !info->chunk_bytes ||
        info->capacity > INT64_MAX ||
        (kind == GB_CAP_BLOCK && (!info->capacity || info->capacity % 512)))
        return r ? r : -EINVAL;
    *out = 0;
    uint64_t storage_bytes = gb_block_storage_bytes(info->chunk_bytes), total;
    if (storage_bytes > SIZE_MAX || ckd_add(&total, s->buffer_bytes, storage_bytes))
        return -EOVERFLOW;
    struct capability *cap;
    r = allocate(s, owner, kind, &cap);
    if (r)
        return r;
    struct gb_block_storage *b = malloc((size_t)storage_bytes);
    if (!b) {
        (void)release(cap);
        return -ENOMEM;
    }
    *b = (struct gb_block_storage){
        .capacity = info->capacity, .chunk = info->chunk_bytes, .writable = info->writable};
    cap->block.storage = b;
    s->buffer_bytes = total;
    r = gb_reactor_source_adopt(s->reactor, owner, fd, &cap->block.source);
    if (r) {
        (void)release(cap);
        return r;
    }
    cap->block.identity = source;
    *out = cap->handle;
    return 0;
}
int gb_services_grant_prepared_block(struct gb_services *s, uint64_t owner, int fd,
                                     const struct gb_block_info *info, uint64_t source,
                                     gb_capability *out)
{
    return grant_storage(s, owner, fd, GB_CAP_BLOCK, info, source, out);
}
int gb_services_queue_block(struct gb_services *s, uint64_t owner, uint64_t predecessor,
                            gb_capability disk, const struct gb_block_info *info, uint64_t source,
                            const struct gb_service_drain_watch *watch, gb_capability *out)
{
    if (!info || !info->writable || !watch || !watch->notify || !out || !owner || !predecessor ||
        owner == predecessor)
        return -EINVAL;
    *out = 0;
    struct capability *before;
    int r = lookup(s, predecessor, disk, &before);
    if (r)
        return r;
    if (before->kind != GB_CAP_BLOCK || !before->block.storage->writable)
        return -EPERM;
    if (revoked(before) || before->block.storage->capacity != info->capacity)
        return -ESTALE;
    if (before->block.after)
        return -EBUSY;
    int held;
    r = gb_reactor_source_borrow(s->reactor, predecessor, before->block.source, &held);
    if (r)
        return r;
    int copy = fcntl(held, F_DUPFD_CLOEXEC, 3);
    if (copy < 0)
        return -errno;
    r = grant_storage(s, owner, copy, GB_CAP_BLOCK, info, source, out);
    if (r) {
        (void)close(copy);
        return r;
    }
    struct capability *next = at(s, (uint32_t)*out);
    next->block.storage->predecessor_drained = watch;
    next->block.before = (uint32_t)disk + 1;
    before->block.after = (uint32_t)*out + 1;
    return 0;
}
int gb_services_grant_prepared_asset(struct gb_services *s, uint64_t owner, int fd, uint64_t size,
                                     uint32_t chunk, uint64_t source, gb_capability *out)
{
    const struct gb_block_info info = {size, chunk, false};
    return grant_storage(s, owner, fd, GB_CAP_ASSET, &info, source, out);
}
static void storage_begin(struct capability *cap, uint64_t operation)
{
    cap->operation = operation;
    cap->status = 0;
    cap->observed = 0;
    cap->flags &= (uint16_t)~CANCELLED;
    cap->phase = ACTIVE;
    ++cap->services->operations;
}
int gb_services_asset_read(struct gb_services *s, uint64_t owner, gb_capability handle,
                           uint64_t operation, uint64_t offset, uint32_t requested)
{
    struct capability *cap;
    int r = lookup(s, owner, handle, &cap);
    if (r || (r = admit(cap, GB_CAP_ASSET, operation)))
        return r;
    struct gb_block_storage *b = cap->block.storage;
    if (!requested || offset > b->capacity)
        return !requested ? -EINVAL : -ERANGE;
    uint64_t left = b->capacity - offset;
    uint32_t n = requested < b->chunk ? requested : b->chunk;
    b->command = GB_BLOCK_READ;
    b->length = left < n ? (uint32_t)left : n;
    b->offset = offset;
    b->cursor = 0;
    if (b->length && (r = block_io(cap)))
        return r;
    storage_begin(cap, operation);
    if (!b->length) {
        cap->status = gb_sys_monotonic(&cap->observed);
        publish(cap);
    }
    return 0;
}
int gb_services_block_prepare(struct gb_services *s, uint64_t owner, uint64_t operation,
                              const struct gb_block_request *request)
{
    uint32_t bytes;
    int r = gb_block_request_size(request, &bytes);
    if (r)
        return r;
    struct capability *cap;
    r = lookup(s, owner, request->capability, &cap);
    if (r)
        return r;
    if (cap->kind == GB_CAP_BLOCK && cap->block.before && !revoked(cap))
        return -EAGAIN;
    if ((r = admit(cap, GB_CAP_BLOCK, operation)))
        return r;
    struct gb_block_storage *b = cap->block.storage;
    if (request->offset > b->capacity || request->length > b->capacity - request->offset)
        return -ERANGE;
    bool transfer = request->command == GB_BLOCK_READ || request->command == GB_BLOCK_WRITE;
    if (transfer && request->length > b->chunk)
        return -EMSGSIZE;
    if (!b->writable &&
        (request->command == GB_BLOCK_WRITE || request->command == GB_BLOCK_DISCARD))
        return -EROFS;
    b->command = (uint8_t)request->command;
    b->offset = request->offset;
    b->length = transfer ? (uint32_t)request->length : 0;
    b->cursor = 0;
    b->fua = request->flags == GB_BLOCK_FUA;
    switch (request->command) {
    case GB_BLOCK_READ:
        r = block_io(cap);
        break;
    case GB_BLOCK_WRITE:
        break;
    case GB_BLOCK_DISCARD:
        r = gb_reactor_punch(s->reactor, owner, cap->block.source, b->offset, request->length, cap,
                             &cap->target);
        break;
    case GB_BLOCK_FLUSH:
        r = gb_reactor_sync(s->reactor, owner, cap->block.source, false, cap, &cap->target);
        break;
    case GB_BLOCK_INFO: {
        struct gb_block_info info = {b->capacity, b->chunk, b->writable};
        gb_block_info_write(b->data, &info);
        b->length = GB_BLOCK_INFO_BYTES;
        break;
    }
    }
    if (r)
        return r;
    storage_begin(cap, operation);
    if (request->command == GB_BLOCK_INFO) {
        cap->status = gb_sys_monotonic(&cap->observed);
        publish(cap);
    }
    return 0;
}
int gb_services_block_part(struct gb_services *s, uint64_t owner, gb_capability capability,
                           uint64_t operation, struct gb_bytes bytes)
{
    struct capability *cap;
    int r = lookup(s, owner, capability, &cap);
    if (r)
        return r;
    if (cap->kind != GB_CAP_BLOCK)
        return -EPERM;
    if (cap->operation != operation)
        return -ESTALE;
    if (cap->phase != ACTIVE || revoked(cap) || (cap->flags & CANCELLED))
        return -ECANCELED;
    struct gb_block_storage *b = cap->block.storage;
    if (b->command != GB_BLOCK_WRITE || cap->target || !bytes.data || !bytes.length ||
        bytes.length > b->length - b->cursor)
        return -EINVAL;
    memcpy(b->data + b->cursor, bytes.data, bytes.length);
    b->cursor += bytes.length;
    if (b->cursor == b->length) {
        b->cursor = 0;
        cap->status = block_io(cap);
        if (cap->status)
            publish(cap);
    }
    return 0;
}
#endif
