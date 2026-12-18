/* Single-hart RVVM execution control compiled into the workspace Wasm module. */
#include "workspace/machine.h"
#include "nvme_work.h"
#include <devices/ns16550a.h>
#include <rvvm/rvvm.h>
#include <rvvm/rvvm_board.h>
#include <rvvm/rvvm_fdt.h>
#include <rvvm/rvvm_pci.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

extern bool gb_rvvm_start(rvvm_machine_t *);
extern uint32_t gb_rvvm_slice(rvvm_machine_t *, uint32_t);
extern uint64_t gb_rvvm_wait_ns(rvvm_machine_t *);
extern uint32_t gb_rvvm_power(rvvm_machine_t *);
extern uint64_t gb_rvvm_detail(rvvm_machine_t *, uint32_t);
__attribute__((import_module("bar"), import_name("entropy"))) extern int
workspace_entropy(void *, uint32_t);

static rvvm_machine_t *machine;
static struct nvme_device *controller;
static uint8_t output[4096], input[1024];
static uint32_t written, head, count;
static uint32_t image_sizes[2], ram_bytes, committed;
static bool running;
uint64_t gb_rvvm_now_ns;
void gb_rvvm_entropy(void *data, size_t bytes)
{
    if (workspace_entropy(data, bytes))
        __builtin_trap();
}
uint64_t gb_rvvm_rtc_seconds(void)
{
    return workspace_rtc_seconds();
}
void gb_rvvm_log(const char *text, size_t length)
{
    workspace_console(1, text, length);
}
static void drain_output(void)
{
    if (written)
        workspace_console(0, output, written);
    written = 0;
}
static size_t serial_write(chardev_t *dev, const void *src, size_t len)
{
    (void)dev;
    size_t done = 0;
    while (done < len) {
        size_t n = sizeof(output) - written;
        if (n > len - done)
            n = len - done;
        memcpy(output + written, (const uint8_t *)src + done, n);
        written += (uint32_t)n;
        done += n;
        if (written == sizeof(output))
            drain_output();
    }
    return done;
}
static size_t serial_read(chardev_t *dev, void *dst, size_t len)
{
    (void)dev;
    if (len > count)
        len = count;
    for (size_t i = 0; i < len; ++i) {
        ((uint8_t *)dst)[i] = input[head];
        head = (head + 1) % sizeof(input);
    }
    count -= (uint32_t)len;
    return len;
}
static uint32_t serial_poll(chardev_t *dev)
{
    (void)dev;
    return CHARDEV_TX | (count ? CHARDEV_RX : 0);
}
static chardev_t uart = {.poll = serial_poll, .read = serial_read, .write = serial_write};
/* A dedicated management UART lets guest init perform a normal shutdown and
 * apply console window-size changes independently of the interactive ttyS0. */
static char mgmt_buf[32];
static uint32_t mgmt_len, mgmt_offset, ready_match;
static uint16_t pending_cols, pending_rows;
static bool power_requested, power_sent, resize_pending, agent_ready;
static uint32_t append_u16(char *dst, uint16_t v)
{
    char tmp[6];
    uint32_t n = 0;
    do {
        tmp[n++] = (char)('0' + (v % 10));
        v /= 10;
    } while (v);
    for (uint32_t i = 0; i < n; ++i)
        dst[i] = tmp[n - 1 - i];
    return n;
}
static void management_fill(void)
{
    if (!agent_ready || mgmt_offset < mgmt_len)
        return;
    if (power_requested && !power_sent) {
        memcpy(mgmt_buf, "POWEROFF\n", 9);
        mgmt_len = 9;
        mgmt_offset = 0;
        power_sent = true;
    } else if (resize_pending && !power_sent) {
        uint32_t p = 7;
        memcpy(mgmt_buf, "RESIZE ", 7);
        p += append_u16(mgmt_buf + p, pending_cols);
        mgmt_buf[p++] = ' ';
        p += append_u16(mgmt_buf + p, pending_rows);
        mgmt_buf[p++] = '\n';
        mgmt_len = p;
        mgmt_offset = 0;
        resize_pending = false;
    }
}
static uint32_t management_poll(chardev_t *dev)
{
    (void)dev;
    management_fill();
    return CHARDEV_TX | (agent_ready && mgmt_offset < mgmt_len ? CHARDEV_RX : 0);
}
static size_t management_read(chardev_t *dev, void *dst, size_t n)
{
    if (!(management_poll(dev) & CHARDEV_RX))
        return 0;
    size_t left = mgmt_len - mgmt_offset;
    if (n > left)
        n = left;
    memcpy(dst, mgmt_buf + mgmt_offset, n);
    mgmt_offset += (uint32_t)n;
    management_fill();
    return n;
}
static size_t management_write(chardev_t *dev, const void *src, size_t n)
{
    static const char ready[] = "GAYBAR-READY\n";
    const uint8_t *p = src;
    for (size_t i = 0; i < n; ++i) {
        ready_match = p[i] == (uint8_t)ready[ready_match] ? ready_match + 1
                                                          : (uint32_t)(p[i] == (uint8_t)ready[0]);
        if (ready_match == sizeof(ready) - 1) {
            agent_ready = true;
            ready_match = 0;
            management_fill();
        }
    }
    chardev_notify(dev, management_poll(dev));
    return n;
}
static chardev_t management = {
    .poll = management_poll, .read = management_read, .write = management_write};
void workspace_request_poweroff(void)
{
    if (machine && !power_requested) {
        power_requested = true;
        chardev_notify(&management, management_poll(&management));
    }
}
void workspace_request_resize(uint16_t columns, uint16_t rows)
{
    if (machine && columns && rows && !power_requested) {
        pending_cols = columns;
        pending_rows = rows;
        resize_pending = true;
        chardev_notify(&management, management_poll(&management));
    }
}
static bool serial_aliases(void)
{
    rvvm_fdt_node_t *root = rvvm_get_fdt_root(machine);
    if (!root)
        return false;
    rvvm_fdt_node_t *aliases = rvvm_fdt_find(root, "aliases");
    if (!aliases) {
        aliases = rvvm_fdt_init("aliases");
        if (!aliases)
            return false;
        rvvm_fdt_attach(root, aliases);
    }
    rvvm_fdt_prop_set_str(aliases, "serial0", "/soc/uart@10000000");
    rvvm_fdt_prop_set_str(aliases, "serial1", "/soc/uart@10001000");
    return true;
}
bool workspace_next_disk(uint32_t credit, struct workspace_request *request)
{
    return controller && gb_nvme_next(controller, credit, request);
}
bool workspace_copy_write(uint64_t ticket, void *bytes, uint32_t length)
{
    return controller && gb_nvme_copy_write(controller, ticket, bytes, length);
}
bool workspace_finish_disk(uint64_t ticket, int status, const void *bytes, uint32_t length)
{
    return controller && gb_nvme_finish(controller, ticket, status, bytes, length);
}
uint32_t workspace_input_bytes(const uint8_t *bytes, uint32_t length)
{
    if (!machine || !bytes || !length || count == sizeof(input))
        return 0;
    if (length > sizeof(input) - count)
        length = (uint32_t)sizeof(input) - count;
    uint32_t tail = (head + count) % sizeof(input);
    uint32_t first = (uint32_t)sizeof(input) - tail;
    if (first > length)
        first = length;
    memcpy(input + tail, bytes, first);
    memcpy(input, bytes + first, length - first);
    count += length;
    chardev_notify(&uart, CHARDEV_RX);
    return length;
}
uint32_t workspace_input(uint32_t byte)
{
    uint8_t value = (uint8_t)byte;
    return byte > 255 ? 0 : workspace_input_bytes(&value, 1);
}
enum { KERNEL_OFFSET = 2u << 20 };
int workspace_prepare(uint32_t ram, uint64_t capacity)
{
    if (machine || ram <= KERNEL_OFFSET || ram % 4096 || !capacity || capacity > INT64_MAX ||
        capacity % 512)
        return -1;
    machine = rvvm_create_machine(ram, 1, "rv64");
    if (!machine)
        return -2;
    if (!rvvm_board_riscv_virt_init(machine, false) || !ns16550a_init_auto(machine, &uart) ||
        !rvvm_ns16550a_init(machine, &management, 0x10001000, 0, NULL, 0) || !serial_aliases() ||
        !(controller = gb_nvme_create(machine, capacity, RVVM_PCI_ADDR_ANY))) {
        rvvm_free_machine(machine);
        machine = NULL;
        return -2;
    }
    ram_bytes = ram;
    agent_ready = power_requested = power_sent = resize_pending = false;
    ready_match = mgmt_len = mgmt_offset = 0;
    pending_cols = pending_rows = 0;
    image_sizes[0] = image_sizes[1] = 0;
    committed = 0;
    return 0;
}
static void *image_data(uint32_t kind, uint32_t length)
{
    if (!machine || running || kind > 1 || (committed & (1u << kind)) ||
        (kind ? length < 64 || length > ram_bytes - KERNEL_OFFSET
              : !length || length > KERNEL_OFFSET))
        return NULL;
    uint64_t base = rvvm_get_opt(machine, RVVM_OPT_MEM_BASE);
    return rvvm_get_dma_ptr(machine, base + (kind ? KERNEL_OFFSET : 0), length);
}
void *workspace_image_destination(uint32_t kind, uint32_t length)
{
    void *p = image_data(kind, length);
    if (p)
        image_sizes[kind] = length;
    return p;
}
bool workspace_image_commit(uint32_t kind, uint32_t length)
{
    uint8_t *image = image_data(kind, length);
    if (!image || length != image_sizes[kind])
        return false;
    if (kind) {
        uint64_t offset, extent, flags;
        memcpy(&offset, image + 8, 8);
        memcpy(&extent, image + 16, 8);
        memcpy(&flags, image + 24, 8);
        if (memcmp(image + 56, "RSC\x05", 4) || (flags & 1) || offset != KERNEL_OFFSET ||
            extent < length || extent > ram_bytes - KERNEL_OFFSET ||
            ((offset + extent + KERNEL_OFFSET - 1) & ~(uint64_t)(KERNEL_OFFSET - 1)) >= ram_bytes)
            return false;
    }
    committed |= 1u << kind;
    return true;
}
int workspace_boot(void)
{
    if (running || committed != 3)
        return -1;
    rvvm_set_cmdline(
        machine,
        "root=/dev/nvme0n1 rootwait rw console=ttyS0,115200 earlycon=uart8250,mmio,0x10000000");
    running = gb_rvvm_start(machine);
    return running ? 0 : -3;
}
uint32_t workspace_step(uint32_t attempts, uint64_t virtual_ns)
{
    if (!running || virtual_ns < gb_rvvm_now_ns)
        __builtin_trap();
    gb_rvvm_now_ns = virtual_ns;
    uint32_t used = gb_rvvm_slice(machine, attempts);
    drain_output();
    return used;
}
uint64_t workspace_wait(void)
{
    return gb_nvme_runnable(controller) ? 0 : gb_rvvm_wait_ns(machine);
}
uint32_t workspace_power(void)
{
    return gb_rvvm_power(machine);
}
uint64_t workspace_detail(uint32_t field)
{
    return gb_rvvm_detail(machine, field);
}
void workspace_close(void)
{
    rvvm_free_machine(machine);
    machine = NULL;
    controller = NULL;
    drain_output();
    running = false;
    committed = head = count = 0;
    gb_rvvm_now_ns = 0;
}
