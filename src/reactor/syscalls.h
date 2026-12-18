#ifndef GAYBAR_REACTOR_SYSCALLS_H
#define GAYBAR_REACTOR_SYSCALLS_H

#include <stddef.h>
#include <stdint.h>

#include <linux-6.18/io_uring.h>

/* Negative errno convention. Separate symbols allow real-kernel fault injection
 * with --wrap in tests; production uses direct calls without a hook table. */
[[nodiscard]] int gb_sys_ring_setup(uint32_t entries, struct io_uring_params *params);
[[nodiscard]] int gb_sys_ring_enter(int fd, uint32_t submit, uint32_t complete, uint32_t flags,
                                    const void *argument, size_t argument_size);
[[nodiscard]] int gb_sys_ring_register(int fd, uint32_t opcode, const void *argument,
                                       uint32_t count);

[[nodiscard]] int gb_sys_monotonic(uint64_t *now_ns);

#endif
