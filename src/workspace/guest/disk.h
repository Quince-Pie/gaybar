#ifndef GAYBAR_WORKSPACE_GUEST_DISK_H
#define GAYBAR_WORKSPACE_GUEST_DISK_H
#include <stdbool.h>
#include <stdint.h>
enum { WORKSPACE_READ = 1, WORKSPACE_WRITE, WORKSPACE_FLUSH, WORKSPACE_TRIM };
enum { WORKSPACE_IO_QUANTUM = 65536 };
struct workspace_request {
    uint64_t ticket, offset, length;
    uint32_t command;
    bool fua;
};
#endif
