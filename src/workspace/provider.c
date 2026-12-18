#include "module/model_writer.h"
#include "module/sdk.h"
#include "workspace/machine.h"
#include "workspace/terminal.h"
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>

enum phase {
    OFF,
    CLOCK,
    GEOMETRY,
    FIRMWARE,
    KERNEL,
    RUNNING,
    PAUSED,
    STOPPING,
    SYNCING,
    HALTED,
    FAILED
};
static const char *const phase_names[] = {"off",     "clock",   "volume", "firmware",
                                          "kernel",  "running", "paused", "stopping",
                                          "syncing", "halted",  "failed"};
enum {
    REPORT_BYTES = GB_COMPUTE_REPORT_RECORD,
    MIN_RESIZE_COLS = 20,
    MAX_RESIZE_COLS = 500,
    MIN_RESIZE_ROWS = 4,
    MAX_RESIZE_ROWS = 200,
    SNAPSHOT_HEADER_BYTES = 36
};
static const uint8_t snapshot_magic[8] = {'G', 'W', 'S', 'P', 0, 2, 0, 0};

static struct {
    struct gb_module_grant disk, time, images[2];
    struct gb_clock_observation clock;
    struct gb_block_info volume;
    uint64_t clock_op, disk_op, file_op, last_op, disk_ticket;
    uint64_t host_now, virtual_ns, anchor, epoch, boots, attempts, published, interval;
    uint32_t ram, max_attempts, input_limit, scrollback, read_bytes, file_at, frame_budget;
    uint16_t columns, rows;
    uint8_t file_role;
    enum gb_block_command disk_command;
    enum phase phase;
    uint8_t *image, *input;
    uint32_t input_head, input_size, input_capacity;
    int error;
    bool auto_start, board, terminal, screen_dirty, status_dirty, unclean, quitting,
        screen_priority, immediate_screen, terminal_preserved;
} ws;
static bool same(struct gb_bytes name, const char *s)
{
    return name.length == strlen(s) && !memcmp(name.data, s, name.length);
}
static int read_config(void)
{
    ws.ram = 256u << 20;
    ws.columns = 80;
    ws.rows = 24;
    ws.input_limit = 64u << 10;
    ws.scrollback = 4u << 20;
    ws.max_attempts = UINT32_MAX;
    ws.interval = 33333333;
    const struct gb_config *c = gb_module_configuration();
    struct gb_config_value root;
    int r = gb_config_get(c, 0, &root);
    if (r || root.kind != GB_CONFIG_TABLE)
        return -GB_EINVAL;
    for (uint32_t i = 0; i < root.children.count; ++i) {
        uint32_t index = root.children.first + i;
        struct gb_config_value v;
        if ((r = gb_config_get(c, index, &v)))
            return r;
        uint64_t n;
        if (same(v.key, "auto_start")) {
            if (v.kind != GB_CONFIG_BOOL)
                return -GB_EINVAL;
            ws.auto_start = v.bits != 0;
        } else if (same(v.key, "memory_profile")) {
            if (v.kind != GB_CONFIG_STRING || !same(v.text, "wasm32"))
                return -GB_ENOTSUP;
        } else if (same(v.key, "publish_interval")) {
            if ((r = gb_config_duration_ns(c, index, &ws.interval)))
                return r;
        } else if (same(v.key, "rows") || same(v.key, "columns")) {
            if (gb_config_u64(c, index, &n) || !n || n > UINT16_MAX)
                return -GB_ERANGE;
            if (same(v.key, "rows"))
                ws.rows = (uint16_t)n;
            else
                ws.columns = (uint16_t)n;
        } else if (same(v.key, "max_attempts")) {
            if (gb_config_u64(c, index, &n) || !n || n > UINT32_MAX)
                return -GB_ERANGE;
            ws.max_attempts = (uint32_t)n;
        } else if (same(v.key, "guest_memory") || same(v.key, "input_bytes") ||
                   same(v.key, "scrollback_bytes")) {
            if (gb_config_size_bytes(c, index, &n) || n > UINT32_MAX)
                return -GB_ERANGE;
            if (same(v.key, "guest_memory")) {
                if (n <= (2u << 20) || n % 4096)
                    return -GB_ERANGE;
                ws.ram = (uint32_t)n;
            } else if (same(v.key, "input_bytes")) {
                if (!n)
                    return -GB_ERANGE;
                ws.input_limit = (uint32_t)n;
            } else
                ws.scrollback = (uint32_t)n;
        } else
            return -GB_EINVAL;
    }
    return 0;
}
static void phase(enum phase next)
{
    ws.phase = next;
    ws.status_dirty = true;
}
static void discard_machine(void)
{
    if (ws.board)
        workspace_close();
    ws.board = false;
    ws.image = nullptr;
    ws.input_head = ws.input_size = 0;
}
static int start(void)
{
    if (ws.phase != OFF && ws.phase != HALTED && ws.phase != FAILED)
        return -GB_EALREADY;
    if (ws.disk_op || ws.file_op)
        return -GB_EBUSY;
    if (ws.boots == UINT64_MAX)
        return -GB_EOVERFLOW;
    discard_machine();
    if (!ws.terminal_preserved) {
        if (ws.terminal)
            gb_workspace_terminal_close();
        ws.terminal = false;
        int r = gb_workspace_terminal_open(ws.columns, ws.rows, ws.scrollback, ws.frame_budget);
        if (r)
            return r;
        ws.terminal = true;
    }
    ws.terminal_preserved = false;
    ++ws.boots;
    ws.error = 0;
    ws.unclean = false;
    ws.virtual_ns = ws.attempts = ws.published = 0;
    ws.anchor = ws.host_now;
    ws.file_at = 0;
    ws.screen_dirty = true;
    phase(ws.clock.generation ? GEOMETRY : CLOCK);
    return 0;
}
static void fault(int r)
{
    ws.error = r;
    phase(FAILED);
}
uint64_t workspace_rtc_seconds(void)
{
    uint64_t delta =
        ws.host_now >= ws.clock.monotonic_after ? ws.host_now - ws.clock.monotonic_after : 0;
    uint64_t wall;
    if (ckd_add(&wall, ws.clock.realtime, delta))
        wall = UINT64_MAX;
    return wall / UINT64_C(1000000000);
}
void workspace_console(uint32_t channel, const void *data, uint32_t length)
{
    if (!channel && ws.terminal && length) {
        gb_workspace_terminal_write(data, length);
        ws.screen_dirty = true;
    }
}
int gb_workspace_uart_enqueue(const uint8_t *p, uint32_t n)
{
    if (!n)
        return 0;
    uint32_t need;
    if (!p || ckd_add(&need, ws.input_size, n) || need > ws.input_limit)
        return -GB_ENOSPC;
    if (need > ws.input_capacity) {
        uint32_t cap = ws.input_capacity ? ws.input_capacity : 256;
        while (cap < need)
            cap = cap > ws.input_limit / 2 ? ws.input_limit : cap * 2;
        if (cap > ws.input_limit)
            cap = ws.input_limit;
        uint8_t *next = malloc(cap);
        if (!next)
            return -GB_ENOMEM;
        if (ws.input_size) {
            uint32_t first = ws.input_capacity - ws.input_head;
            if (first > ws.input_size)
                first = ws.input_size;
            memcpy(next, ws.input + ws.input_head, first);
            memcpy(next + first, ws.input, ws.input_size - first);
        }
        free(ws.input);
        ws.input = next;
        ws.input_capacity = cap;
        ws.input_head = 0;
    }
    uint32_t tail = (uint32_t)(((uint64_t)ws.input_head + ws.input_size) % ws.input_capacity);
    uint32_t first = ws.input_capacity - tail;
    if (first > n)
        first = n;
    memcpy(ws.input + tail, p, first);
    memcpy(ws.input, p + first, n - first);
    ws.input_size = need;
    return 0;
}
static void feed_uart(void)
{
    while (ws.input_size) {
        uint32_t n = ws.input_capacity - ws.input_head;
        if (n > ws.input_size)
            n = ws.input_size;
        uint32_t copied = workspace_input_bytes(ws.input + ws.input_head, n);
        ws.input_size -= copied;
        ws.input_head = (ws.input_head + copied) % ws.input_capacity;
        if (copied < n)
            break;
    }
}
static uint64_t operation(void)
{
    return ws.last_op == UINT64_MAX ? 0 : ++ws.last_op;
}
static int image_begin(unsigned role)
{
    uint64_t length = ws.images[role].limit;
    if (length > UINT32_MAX)
        return -GB_EOVERFLOW;
    ws.image = workspace_image_destination(role, (uint32_t)length);
    if (!ws.image)
        return -GB_EINVAL;
    ws.file_at = 0;
    phase(role ? KERNEL : FIRMWARE);
    return 0;
}
static int asset_event(const struct gb_record_view *record)
{
    if (!ws.file_op || record->operation != ws.file_op)
        return 0;
    unsigned role = ws.file_role;
    const struct gb_module_grant *asset = &ws.images[role];
    struct gb_module_storage_result reply;
    int r = gb_module_asset_event(record, asset, ws.file_op, ws.file_at, UINT32_MAX, &reply);
    if (r == -GB_ESTALE)
        return 0;
    if (r)
        return r;
    ws.file_op = 0;
    if (ws.phase == FAILED)
        return 0;
    if (ws.phase != (role ? KERNEL : FIRMWARE))
        return -GB_EPROTO;
    if (reply.status)
        return reply.status;
    struct gb_bytes bytes = reply.bytes;
    memcpy(ws.image + ws.file_at, bytes.data, bytes.length);
    ws.file_at += bytes.length;
    if (ws.file_at < asset->limit)
        return 0;
    if (!workspace_image_commit(role, ws.file_at))
        return -GB_EINVAL;
    ws.image = nullptr;
    if (!role)
        return image_begin(1);
    if (workspace_boot())
        return -GB_EIO;
    ws.anchor = ws.host_now;
    phase(RUNNING);
    return 0;
}
static int block_event(const struct gb_record_view *record)
{
    if (!ws.disk_op || ws.disk_op != record->operation)
        return 0;
    struct gb_module_storage_result reply;
    int r =
        gb_module_block_reply(record, &ws.disk, ws.disk_op, ws.disk_command, ws.read_bytes, &reply);
    if (r == -GB_ESTALE)
        return 0;
    if (r)
        return r;
    struct gb_bytes bytes = reply.bytes;
    int status = reply.status;
    uint64_t ticket = ws.disk_ticket;
    ws.disk_op = ws.disk_ticket = 0;
    if (ws.phase == FAILED)
        return 0;
    if (ticket) {
        if (!workspace_finish_disk(ticket, status, bytes.data, bytes.length))
            return -GB_EPROTO;
        return 0;
    }
    if (status)
        return status;
    if (ws.phase == SYNCING) {
        if (ws.unclean)
            return -GB_EIO;
        discard_machine();
        phase(HALTED);
        return 0;
    }
    if (ws.phase != GEOMETRY || gb_block_info_read(&ws.volume, bytes) ||
        ws.volume.chunk_bytes != ws.disk.limit)
        return -GB_EPROTO;
    if (!ws.volume.writable)
        return -GB_EROFS;
    if (workspace_prepare(ws.ram, ws.volume.capacity))
        return -GB_ENOMEM;
    ws.board = true;
    workspace_request_resize(ws.columns, ws.rows);
    return image_begin(0);
}
static int send_disk(void)
{
    bool device = ws.phase == RUNNING || ws.phase == STOPPING;
    struct workspace_request work = {};
    if (ws.disk_op || !gb_module_request_credits()) {
        if (device)
            (void)workspace_next_disk(0, &work);
        return 0;
    }
    if (device) {
        uint32_t available = gb_module_output_available();
        uint32_t overhead = GB_RECORD_HEADER + GB_BLOCK_HEADER + REPORT_BYTES;
        uint32_t credit = available > overhead ? available - overhead : 0;
        if (credit > ws.volume.chunk_bytes)
            credit = ws.volume.chunk_bytes;
        if (!workspace_next_disk(credit, &work))
            return 0;
    } else if (ws.phase != GEOMETRY && ws.phase != SYNCING)
        return 0;
    else if (gb_module_output_available() < GB_RECORD_HEADER + GB_BLOCK_HEADER + REPORT_BYTES)
        return -GB_EAGAIN;
    enum gb_block_command command = device                 ? (enum gb_block_command)work.command
                                    : ws.phase == GEOMETRY ? GB_BLOCK_INFO
                                                           : GB_BLOCK_FLUSH;
    static_assert((int)GB_BLOCK_READ == (int)WORKSPACE_READ &&
                  (int)GB_BLOCK_WRITE == (int)WORKSPACE_WRITE &&
                  (int)GB_BLOCK_FLUSH == (int)WORKSPACE_FLUSH &&
                  (int)GB_BLOCK_DISCARD == (int)WORKSPACE_TRIM);
    uint64_t op = operation();
    if (!op)
        return -GB_EOVERFLOW;
    struct gb_module_mark mark = gb_module_mark();
    int r;
    if (command == GB_BLOCK_WRITE) {
        uint8_t *out;
        r = gb_module_block_write_begin(ws.disk.capability, op, work.offset, (uint32_t)work.length,
                                        work.fua ? GB_BLOCK_FUA : 0, &out);
        if (!r && !workspace_copy_write(work.ticket, out, (uint32_t)work.length)) {
            gb_module_rollback(mark);
            return workspace_finish_disk(work.ticket, -GB_EIO, nullptr, 0) ? 0 : -GB_EPROTO;
        }
    } else {
        const struct gb_block_request req = {
            ws.disk.capability, work.offset, work.length, command, 0, {}};
        r = gb_module_block(op, &req);
    }
    if (r) {
        if (device && !workspace_finish_disk(work.ticket, r, nullptr, 0))
            return -GB_EPROTO;
        return r;
    }
    ws.disk_op = op;
    ws.disk_command = command;
    ws.disk_ticket = work.ticket;
    ws.read_bytes = command == GB_BLOCK_READ ? (uint32_t)work.length : 0;
    return 0;
}
static int read_positive_u32(const struct gb_config *args, struct gb_bytes key, bool optional,
                             uint32_t *out)
{
    uint32_t id;
    int r = gb_config_find(args, 0, key, &id);
    if (r == -GB_ENOENT && optional) {
        *out = 0;
        return 0;
    }
    if (r)
        return r;
    struct gb_config_value v;
    r = gb_config_get(args, id, &v);
    if (r)
        return r;
    uint64_t val = 0;
    if (v.kind == GB_CONFIG_U64)
        val = v.bits;
    else if (v.kind == GB_CONFIG_I64) {
        if ((int64_t)v.bits < 0)
            return -GB_ERANGE;
        val = v.bits;
    } else
        return -GB_EINVAL;
    if ((!optional && !val) || val > UINT32_MAX)
        return -GB_ERANGE;
    *out = (uint32_t)val;
    return 0;
}
static int handle_resize_action(const struct gb_config *args, uint64_t *detail)
{
    uint32_t raw_cols = 0, raw_rows = 0, cell_w = 0, cell_h = 0;
    int r = read_positive_u32(args, GB_BYTES_LITERAL("columns"), false, &raw_cols);
    if (!r)
        r = read_positive_u32(args, GB_BYTES_LITERAL("rows"), false, &raw_rows);
    if (!r)
        r = read_positive_u32(args, GB_BYTES_LITERAL("cell_width"), true, &cell_w);
    if (!r)
        r = read_positive_u32(args, GB_BYTES_LITERAL("cell_height"), true, &cell_h);
    if (r)
        return r;
    uint16_t cols = raw_cols < MIN_RESIZE_COLS   ? MIN_RESIZE_COLS
                    : raw_cols > MAX_RESIZE_COLS ? MAX_RESIZE_COLS
                                                 : (uint16_t)raw_cols;
    uint16_t rows = raw_rows < MIN_RESIZE_ROWS   ? MIN_RESIZE_ROWS
                    : raw_rows > MAX_RESIZE_ROWS ? MAX_RESIZE_ROWS
                                                 : (uint16_t)raw_rows;
    if (ws.terminal) {
        r = gb_workspace_terminal_resize(cols, rows, cell_w, cell_h);
        if (r)
            return r;
        ws.screen_dirty = true;
        ws.immediate_screen = true;
    }
    ws.columns = cols;
    ws.rows = rows;
    if (ws.board)
        workspace_request_resize(cols, rows);
    *detail = ((uint64_t)cols << 16) | rows;
    return 0;
}
static int action(const struct gb_record_view *record)
{
    struct gb_action a;
    int r = gb_module_action_event(record, &a);
    if (r)
        return r;
    uint64_t detail = 0;
    if (ws.quitting)
        r = -GB_ESHUTDOWN;
    else if (same(a.name, "start"))
        r = start();
    else if (same(a.name, "pause") && ws.phase == RUNNING)
        phase(PAUSED);
    else if (same(a.name, "resume") && ws.phase == PAUSED) {
        ws.anchor = ws.host_now;
        phase(RUNNING);
    } else if (same(a.name, "shutdown") && (ws.phase == PAUSED || ws.phase == RUNNING)) {
        ws.anchor = ws.host_now;
        workspace_request_poweroff();
        phase(STOPPING);
    } else if (same(a.name, "resize")) {
        r = handle_resize_action(&a.arguments, &detail);
    } else if (same(a.name, "select") && ws.terminal) {
        r = gb_workspace_terminal_select(&a.arguments, &detail);
        if (!r) {
            ws.screen_dirty = true;
            ws.immediate_screen = true;
        }
    } else if (same(a.name, "copy_selection") && ws.terminal) {
        r = gb_workspace_terminal_copy(&a.arguments, &detail);
        if (!r) {
            ws.screen_dirty = true;
            ws.immediate_screen = true;
        }
    } else if (same(a.name, "key") && (ws.phase == RUNNING || ws.phase == PAUSED)) {
        r = gb_workspace_terminal_key(&a.arguments, ws.input_limit - ws.input_size, &detail);
    } else if (same(a.name, "input") && (ws.phase == RUNNING || ws.phase == PAUSED)) {
        uint32_t id;
        struct gb_config_value text;
        r = gb_config_find(&a.arguments, 0, GB_BYTES_LITERAL("text"), &id);
        if (!r)
            r = gb_config_get(&a.arguments, id, &text);
        if (!r && text.kind != GB_CONFIG_STRING)
            r = -GB_EINVAL;
        if (!r)
            r = gb_workspace_uart_enqueue(text.text.data, text.text.length);
        if (!r)
            detail = text.text.length;
    } else if (same(a.name, "scroll") && ws.terminal) {
        uint32_t id;
        int64_t lines = 0;
        r = gb_config_find(&a.arguments, 0, GB_BYTES_LITERAL("lines"), &id);
        if (!r) {
            struct gb_config_value v;
            r = gb_config_get(&a.arguments, id, &v);
            if (!r && v.kind == GB_CONFIG_I64)
                lines = (int64_t)v.bits;
            else if (!r && v.kind == GB_CONFIG_U64 && v.bits <= INT64_MAX)
                lines = (int64_t)v.bits;
            else if (!r)
                r = -GB_EINVAL;
        }
        if (!r && (lines < INTPTR_MIN || lines > INTPTR_MAX))
            r = -GB_ERANGE;
        if (!r)
            r = gb_workspace_terminal_scroll((intptr_t)lines);
        if (!r) {
            ws.screen_dirty = true;
            ws.immediate_screen = true;
        }
    } else
        r = -GB_ENOTSUP;
    return gb_module_action_result(
        record->operation,
        &(struct gb_action_result){r ? GB_ACTION_NOT_SENT : GB_ACTION_SUCCEEDED, r, detail});
}
static int summary_budget(uint32_t reserve_bytes)
{
    const struct gb_column_spec spec[] = {{GB_BYTES_LITERAL("phase"), {}, GB_VALUE_TEXT, false},
                                          {GB_BYTES_LITERAL("boot"), {}, GB_VALUE_U64, false},
                                          {GB_BYTES_LITERAL("attempts"), {}, GB_VALUE_U64, false},
                                          {GB_BYTES_LITERAL("disk_bytes"), {}, GB_VALUE_U64, false},
                                          {GB_BYTES_LITERAL("errno"), {}, GB_VALUE_U64, false}};
    struct gb_bytes label = {(const uint8_t *)phase_names[ws.phase],
                             (uint32_t)strlen(phase_names[ws.phase])};
    uint32_t size;
    uint8_t *bytes;
    struct gb_model_writer writer;
    struct gb_write_column fields[5];
    int r = gb_model_size(spec, 5, 1, label.length, &size);
    if (!r &&
        (uint64_t)size + GB_RECORD_HEADER + 4 + 7 + reserve_bytes > gb_module_output_available())
        return -GB_EAGAIN;
    if (!r)
        r = gb_module_model(GB_BYTES_LITERAL("summary"), size, &bytes);
    if (!r)
        r = gb_model_write_begin(&writer, bytes, size, spec, fields, 5, 1, label.length,
                                 ws.host_now, ws.epoch);
    if (!r)
        r = gb_model_write_id(&writer, 0, 0);
    if (!r)
        r = gb_model_write_text(&writer, 0, 0, label);
    if (!r)
        r = gb_model_write_u64(&writer, 0, 1, ws.boots);
    if (!r)
        r = gb_model_write_u64(&writer, 0, 2, ws.attempts);
    if (!r)
        r = gb_model_write_u64(&writer, 0, 3, ws.volume.capacity);
    if (!r)
        r = gb_model_write_u64(&writer, 0, 4, (uint64_t)-(int64_t)ws.error);
    return r;
}
static int summary(void)
{
    return summary_budget(REPORT_BYTES);
}
static uint64_t after(uint64_t now, uint64_t delta)
{
    uint64_t at;
    return ckd_add(&at, now, delta) || at == UINT64_MAX ? UINT64_MAX - 1 : at;
}
/* A full reply can displace a screen publication once. Give its pending
 * snapshot first use of output space on the next turn. The terminal retains
 * the grid even if the declared model budget cannot represent this viewport. */
static bool publish_screen_budget(uint32_t reserve_bytes)
{
    uint32_t available = gb_module_output_available();
    struct gb_module_mark mark = gb_module_mark();
    int r = gb_workspace_terminal_publish(
        ws.host_now, ws.boots, available > reserve_bytes ? available - reserve_bytes : 0);
    if (r < 0)
        gb_module_rollback(mark);
    ws.screen_priority = r == -GB_EAGAIN || r > 0;
    if (ws.screen_priority)
        return true;
    ws.screen_dirty = false;
    ws.immediate_screen = false;
    if (r) {
        ws.error = r;
        ws.status_dirty = true;
    } else
        ws.published = ws.host_now;
    return false;
}
static bool publish_screen(void)
{
    return publish_screen_budget(REPORT_BYTES);
}
static int save_state(const struct gb_module_call *call)
{
    (void)call;
    uint64_t revision = 0;
    struct gb_bytes clip =
        ws.terminal ? gb_workspace_terminal_clipboard(&revision) : (struct gb_bytes){};
    uint32_t prefix;
    if (ckd_add(&prefix, SNAPSHOT_HEADER_BYTES, clip.length))
        return -GB_EOVERFLOW;
    uint8_t *out;
    int r = gb_module_record(GB_COMMAND_STATE, 0, prefix, &out);
    if (r)
        return r;
    memcpy(out, snapshot_magic, 8);
    gb_put_u64(out + 8, ws.boots);
    gb_put_u32(out + 16, (uint32_t)ws.columns | ((uint32_t)ws.rows << 16));
    out[20] = (uint8_t)ws.phase;
    out[21] = ws.terminal;
    out[22] = out[23] = 0;
    gb_put_u64(out + 24, revision);
    gb_put_u32(out + 32, clip.length);
    if (clip.length)
        memcpy(out + SNAPSHOT_HEADER_BYTES, clip.data, clip.length);
    return ws.terminal ? gb_workspace_terminal_snapshot_write() : 0;
}
static int restore_state(const struct gb_module_call *call)
{
    if (call->header.records != 2 || call->records[1].kind != GB_COMMAND_STATE)
        return -GB_EPROTO;
    struct gb_bytes payload = call->records[1].payload;
    if (payload.length < 4)
        return -GB_EPROTO;
    if (memcmp(payload.data, snapshot_magic, 4) ||
        (payload.length >= 8 && memcmp(payload.data + 4, snapshot_magic + 4, 4)))
        return -GB_ENOTSUP;
    if (payload.length < SNAPSHOT_HEADER_BYTES)
        return -GB_EPROTO;
    const uint8_t *p = payload.data;
    uint64_t saved_boots = gb_get_u64(p + 8);
    uint32_t packed_dims = gb_get_u32(p + 16);
    uint16_t saved_cols = (uint16_t)(packed_dims & 0xffffu);
    uint16_t saved_rows = (uint16_t)(packed_dims >> 16);
    uint8_t saved_phase = p[20];
    uint8_t has_terminal = p[21];
    if (p[22] || p[23] || saved_phase > FAILED || has_terminal > 1 || !saved_cols || !saved_rows)
        return -GB_EPROTO;
    uint64_t clip_rev = gb_get_u64(p + 24);
    uint32_t clip_len = gb_get_u32(p + 32);
    if (clip_len > payload.length - SNAPSHOT_HEADER_BYTES)
        return -GB_EPROTO;
    uint32_t vt_len = payload.length - SNAPSHOT_HEADER_BYTES - clip_len;
    bool was_active = saved_phase >= CLOCK && saved_phase <= PAUSED;
    bool starting = ws.phase >= CLOCK && ws.phase <= PAUSED;
    if ((has_terminal && vt_len < 10) ||
        (!has_terminal && (was_active || vt_len || clip_len || clip_rev)) ||
        (clip_len && !clip_rev))
        return -GB_EPROTO;
    if ((starting || was_active) && saved_boots == UINT64_MAX)
        return -GB_EOVERFLOW;

    ws.host_now = gb_module_monotonic();
    if (has_terminal) {
        struct gb_bytes clip = {clip_len ? p + SNAPSHOT_HEADER_BYTES : nullptr, clip_len};
        const uint8_t *vt_bytes = p + SNAPSHOT_HEADER_BYTES + clip_len;
        int r = gb_workspace_terminal_snapshot_restore(
            vt_bytes, vt_len, ws.columns, ws.rows, ws.scrollback, ws.frame_budget, clip, clip_rev);
        if (r)
            return r;
        ws.terminal = true;
        ws.terminal_preserved = true;
        ws.screen_dirty = true;
        ws.immediate_screen = true;
    }

    if (starting) {
        ws.boots = saved_boots + 1;
    } else if (was_active) {
        ws.boots = saved_boots;
        int r = start();
        if (r)
            return r;
    } else {
        ws.boots = saved_boots;
        if (saved_phase == HALTED)
            phase(HALTED);
        else
            phase(OFF);
    }

    ws.status_dirty = true;
    bool need_more = ws.phase >= CLOCK && ws.phase <= PAUSED;
    int r = summary_budget(16);
    if (!r)
        ws.status_dirty = false;
    else if (r == -GB_EAGAIN)
        need_more = true;
    else
        return r;
    if (ws.terminal && ws.screen_dirty)
        need_more |= publish_screen_budget(16);
    if (need_more) {
        r = gb_module_more();
        if (r)
            return r;
    }
    return 0;
}
static int drive(const struct gb_module_call *call)
{
    ws.host_now = gb_module_monotonic();
    bool executing = ws.phase == RUNNING || ws.phase == STOPPING;
    if (executing) {
        if (ws.host_now < ws.anchor ||
            ckd_add(&ws.virtual_ns, ws.virtual_ns, ws.host_now - ws.anchor))
            return -GB_EOVERFLOW;
        ws.anchor = ws.host_now;
    }
    for (uint32_t i = 1; i < call->header.records; ++i) {
        const struct gb_record_view *v = &call->records[i];
        int r = 0;
        if (v->kind == GB_EVENT_ASSET)
            r = asset_event(v);
        else if (v->kind == GB_EVENT_BLOCK)
            r = block_event(v);
        else if (v->kind == GB_EVENT_ACTION)
            r = action(v);
        else if (v->kind == GB_EVENT_CLOCK) {
            if (!ws.clock_op || v->operation != ws.clock_op)
                continue;
            struct gb_module_clock_result clock;
            r = gb_module_clock_event(v, &clock);
            if (!r && (clock.operation != ws.clock_op || clock.capability != ws.time.capability ||
                       clock.source != ws.time.source))
                continue;
            if (!r) {
                ws.clock_op = 0;
                r = clock.status;
            }
            if (!r) {
                ws.clock = clock.observation;
                if (ws.phase == CLOCK)
                    phase(GEOMETRY);
            }
        } else if (call->header.call != GB_PROVIDER_INIT)
            r = -GB_EPROTO;
        if (r)
            fault(r);
    }
    if (call->header.call == GB_PROVIDER_QUIESCE) {
        ws.quitting = true;
        if (ws.phase == RUNNING || ws.phase == PAUSED) {
            ws.anchor = ws.host_now;
            workspace_request_poweroff();
            phase(STOPPING);
        }
    }
    if (ws.quitting && (ws.phase < RUNNING || ws.phase == HALTED || ws.phase == FAILED)) {
        int r = gb_module_compute(0, 0, 0);
        return r ? r : gb_module_quiesced(ws.phase == FAILED ? ws.error : 0);
    }
    uint32_t used = 0, budget = gb_module_step_budget(call);
    executing = ws.phase == RUNNING || ws.phase == STOPPING;
    if (executing) {
        feed_uart();
        if (budget) {
            used = workspace_step(budget, ws.virtual_ns);
            if (used > budget || ckd_add(&ws.attempts, ws.attempts, used))
                return -GB_EOVERFLOW;
            uint32_t power = workspace_power();
            if (power != 1) {
                ws.unclean = ws.disk_op != 0 || power != 0;
                phase(SYNCING);
            }
        }
    }
    bool more = false;
    int r = 0;
    if (!ws.quitting && ws.status_dirty) {
        r = summary();
        if (!r)
            ws.status_dirty = false;
        else if (r == -GB_EAGAIN && gb_module_mark().records)
            more = true;
        else
            return r == -GB_EAGAIN ? -GB_EMSGSIZE : r;
    }
    uint64_t publish = after(ws.published, ws.interval);
    bool display_due =
        !ws.quitting && ws.screen_dirty &&
        (!ws.published || ws.immediate_screen || ws.host_now >= publish || ws.phase == HALTED);
    bool first = display_due && ws.screen_priority;
    if (first)
        more |= publish_screen();
    r = send_disk();
    if (r == -GB_EAGAIN)
        more = true;
    else if (r)
        fault(r);
    if ((ws.phase == KERNEL || ws.phase == FIRMWARE) && !ws.file_op) {
        if (gb_module_output_available() < REPORT_BYTES + GB_RECORD_HEADER + 20)
            more = true;
        else {
            uint64_t op = operation();
            if (!op)
                return -GB_EOVERFLOW;
            r = gb_module_asset_read(ws.images[ws.phase == KERNEL].capability, op, ws.file_at,
                                     UINT32_MAX);
            if (!r) {
                ws.file_op = op;
                ws.file_role = ws.phase == KERNEL;
            } else if (r == -GB_EAGAIN)
                more = true;
            else
                fault(r);
        }
    }
    if (!ws.quitting && !ws.clock_op && ws.phase != OFF && ws.phase != HALTED &&
        ws.phase != FAILED) {
        if (gb_module_output_available() < REPORT_BYTES + GB_RECORD_HEADER + 32)
            more = true;
        else {
            uint64_t op = operation();
            if (!op)
                return -GB_EOVERFLOW;
            r = gb_module_clock(ws.time.capability, op, ws.time.source, ws.clock.generation,
                                UINT64_MAX);
            if (!r)
                ws.clock_op = op;
            else if (r == -GB_EAGAIN)
                more = true;
            else
                fault(r);
        }
    }
    if ((ws.phase == GEOMETRY || ws.phase == SYNCING) && !ws.disk_op)
        more = true;
    if (display_due && !first)
        more |= publish_screen();
    if (!ws.quitting && ws.status_dirty)
        more = true;
    uint64_t wake = UINT64_MAX;
    if (ws.phase == RUNNING || ws.phase == STOPPING) {
        uint64_t delay = workspace_wait();
        if (delay != UINT64_MAX)
            wake = delay ? after(ws.host_now, delay) : 0;
    }
    if (!ws.quitting && ws.screen_dirty && publish < wake)
        wake = publish;
    if (!ws.quitting && ws.screen_priority &&
        gb_module_output_available() >= REPORT_BYTES + GB_RECORD_HEADER + 4) {
        r = gb_module_continue(false);
        if (r)
            return r;
    }
    if (more || (ws.quitting && ws.phase == FAILED))
        wake = 0;
    return gb_module_compute(used, wake == UINT64_MAX ? 0 : ws.max_attempts,
                             wake == UINT64_MAX ? 0 : wake);
}
static int init(const struct gb_module_call *call)
{
    ws.epoch = call->header.epoch;
    ws.host_now = gb_module_monotonic();
    uint32_t available = gb_module_output_available();
    if (available <= REPORT_BYTES)
        return -GB_EMSGSIZE;
    ws.frame_budget = available - REPORT_BYTES;
    int r = read_config();
    if (!r)
        r = gb_module_grant(call, GB_BYTES_LITERAL("disk"), GB_CAP_BLOCK, &ws.disk);
    if (!r)
        r = gb_module_grant(call, GB_BYTES_LITERAL("time"), GB_CAP_CLOCK, &ws.time);
    if (!r)
        r = gb_module_grant(call, GB_BYTES_LITERAL("firmware"), GB_CAP_ASSET, &ws.images[0]);
    if (!r)
        r = gb_module_grant(call, GB_BYTES_LITERAL("kernel"), GB_CAP_ASSET, &ws.images[1]);
    ws.status_dirty = true;
    if (!r && ws.auto_start)
        r = start();
    return r ? r : drive(call);
}
static int shutdown(const struct gb_module_call *call)
{
    (void)call;
    discard_machine();
    if (ws.terminal)
        gb_workspace_terminal_close();
    free(ws.input);
    return 0;
}
const struct gb_module_hooks gb_module_hooks = {.init = init,
                                                .events = drive,
                                                .save = save_state,
                                                .restore = restore_state,
                                                .step = drive,
                                                .quiesce = drive,
                                                .shutdown = shutdown};
