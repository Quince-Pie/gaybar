#include "module/model_writer.h"
#include "module/sdk.h"

static struct gb_module_grant disk;
static struct gb_block_info info;
static constexpr uint64_t base = UINT64_C(1) << 32;
enum { count = 98305, start = 7, hole = 16384, hole_bytes = 4096 };
static uint8_t pattern[count];
static uint64_t operation;
static enum gb_block_command command;
static uint32_t expected_read;

static int issue(enum gb_block_command next, uint64_t offset, uint64_t length, uint32_t flags)
{
    struct gb_block_request request = {.capability = disk.capability,
                                       .offset = offset,
                                       .length = length,
                                       .command = next,
                                       .flags = flags};
    if (next == GB_BLOCK_WRITE)
        request.bytes = (struct gb_bytes){pattern, (uint32_t)length};
    command = next;
    expected_read = next == GB_BLOCK_READ ? (uint32_t)length : 0;
    return gb_module_block(++operation, &request);
}
static int init(const struct gb_module_call *call)
{
    int r = gb_module_grant(call, GB_BYTES_LITERAL("disk"), GB_CAP_BLOCK, &disk);
    if (r)
        return r;
    for (uint32_t i = 0; i < count; ++i)
        pattern[i] = (uint8_t)((i >> 7) ^ (i * 13u + 19u));
    return issue(GB_BLOCK_INFO, 0, 0, 0);
}
static bool matches(struct gb_bytes bytes, bool discarded)
{
    if (bytes.length != count)
        return false;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t at = i + start;
        uint8_t expected = discarded && at >= hole && at - hole < hole_bytes ? 0 : pattern[i];
        if (bytes.data[i] != expected)
            return false;
    }
    return true;
}
static int publish(void)
{
    const struct gb_column_spec spec = {GB_BYTES_LITERAL("capacity"), {}, GB_VALUE_U64, false};
    uint32_t length;
    int r = gb_model_size(&spec, 1, 1, 0, &length);
    uint8_t *p;
    struct gb_model_writer writer;
    struct gb_write_column column;
    if (!r)
        r = gb_module_model(GB_BYTES_LITERAL("summary"), length, &p);
    if (!r)
        r = gb_model_write_begin(&writer, p, length, &spec, &column, 1, 1, 0, 0, disk.source);
    if (!r)
        r = gb_model_write_id(&writer, 0, 1);
    if (!r)
        r = gb_model_write_u64(&writer, 0, 0, info.capacity);
    return r;
}
static int events(const struct gb_module_call *call)
{
    if (call->header.records != 2)
        return -GB_EPROTO;
    struct gb_bytes bytes = {};
    int r =
        gb_module_block_event(&call->records[1], &disk, operation, command, expected_read, &bytes);
    switch (operation) {
    case 1:
        if (r || gb_block_info_read(&info, bytes) || info.chunk_bytes != disk.limit ||
            info.chunk_bytes != count || info.capacity != base + (1u << 20))
            return -GB_EPROTO;
        return issue(GB_BLOCK_WRITE, base + start, count, GB_BLOCK_FUA);
    case 2:
        if (r != (info.writable ? 0 : -GB_EROFS))
            return -GB_EPROTO;
        return issue(GB_BLOCK_READ, base + start, count, 0);
    case 3:
        if (r || !matches(bytes, !info.writable))
            return -GB_EPROTO;
        return issue(GB_BLOCK_DISCARD, base + hole, hole_bytes, 0);
    case 4:
        if (r != (info.writable ? 0 : -GB_EROFS))
            return -GB_EPROTO;
        return issue(GB_BLOCK_FLUSH, 0, 0, 0);
    case 5:
        if (r)
            return r;
        return issue(GB_BLOCK_READ, base + start, count, 0);
    case 6:
        if (r || !matches(bytes, true))
            return -GB_EPROTO;
        return issue(GB_BLOCK_READ, info.capacity - 1, 2, 0);
    case 7:
        if (r != -GB_ERANGE)
            return -GB_EPROTO;
        return issue(GB_BLOCK_READ, 0, count + 1, 0);
    case 8:
        return r == -GB_EMSGSIZE ? publish() : -GB_EPROTO;
    default:
        return -GB_EPROTO;
    }
}
/* A live worker that parks without acknowledging its opt-in drain. */
static int hold_quiesce(const struct gb_module_call *call)
{
    (void)call;
    return 0;
}
const struct gb_module_hooks gb_module_hooks = {
    .init = init, .events = events, .quiesce = hold_quiesce};
