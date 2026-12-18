#ifndef GAYBAR_WORKSPACE_TERMINAL_H
#define GAYBAR_WORKSPACE_TERMINAL_H
#include "protocol/configuration.h"
#include "protocol/value.h"

int gb_workspace_terminal_open(uint16_t columns, uint16_t rows, uint32_t scrollback,
                               uint32_t frame_budget);
void gb_workspace_terminal_close(void);
void gb_workspace_terminal_write(const uint8_t *p, uint32_t bytes);
int gb_workspace_terminal_publish(uint64_t now, uint64_t source, uint32_t available);
int gb_workspace_terminal_scroll(intptr_t lines);
int gb_workspace_terminal_resize(uint16_t columns, uint16_t rows, uint32_t cell_width,
                                 uint32_t cell_height);
int gb_workspace_terminal_select(const struct gb_config *arguments, uint64_t *selected);
int gb_workspace_terminal_copy(const struct gb_config *arguments, uint64_t *copied_bytes);
int gb_workspace_terminal_key(const struct gb_config *arguments, uint32_t available,
                              uint64_t *written);
struct gb_bytes gb_workspace_terminal_clipboard(uint64_t *revision);
int gb_workspace_terminal_snapshot_write(void);
int gb_workspace_terminal_snapshot_restore(const uint8_t *bytes, uint32_t len, uint16_t columns,
                                           uint16_t rows, uint32_t scrollback,
                                           uint32_t frame_budget, struct gb_bytes clipboard,
                                           uint64_t clipboard_revision);
/* Atomic admission of terminal replies and input into the same UART stream. */
int gb_workspace_uart_enqueue(const uint8_t *p, uint32_t bytes);
#endif
