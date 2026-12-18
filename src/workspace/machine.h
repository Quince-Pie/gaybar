#ifndef GAYBAR_WORKSPACE_MACHINE_H
#define GAYBAR_WORKSPACE_MACHINE_H
#include "disk.h"
int workspace_prepare(uint32_t ram, uint64_t capacity);
void *workspace_image_destination(uint32_t kind, uint32_t length);
bool workspace_image_commit(uint32_t kind, uint32_t length);
int workspace_boot(void);
uint32_t workspace_step(uint32_t attempts, uint64_t virtual_ns);
uint64_t workspace_wait(void);
uint32_t workspace_power(void);
void workspace_close(void);
void workspace_request_poweroff(void);
void workspace_request_resize(uint16_t columns, uint16_t rows);
uint32_t workspace_input_bytes(const uint8_t *data, uint32_t length);
bool workspace_next_disk(uint32_t credit, struct workspace_request *request);
bool workspace_copy_write(uint64_t ticket, void *data, uint32_t length);
bool workspace_finish_disk(uint64_t ticket, int status, const void *data, uint32_t length);
void workspace_console(uint32_t channel, const void *data, uint32_t length);
uint64_t workspace_rtc_seconds(void);
#endif
