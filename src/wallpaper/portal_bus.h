#ifndef GAYBAR_WALLPAPER_PORTAL_BUS_H
#define GAYBAR_WALLPAPER_PORTAL_BUS_H

#include "reactor/dispatch.h"
#include <stdbool.h>
#include <stdint.h>

struct gb_wall_portal_bus;

typedef void (*gb_wall_gamemode_cb)(void *ctx, bool active);
typedef void (*gb_wall_appearance_cb)(void *ctx, bool dark);

/* Nonblocking pure-C23 session D-Bus client attached directly to Gaybar's
 * io_uring reactor. Subscribes to org.freedesktop.portal.GameMode.Active and
 * org.freedesktop.portal.Settings (org.freedesktop.appearance / color-scheme)
 * with zero external D-Bus library dependencies. Missing or disconnected buses
 * degrade cleanly. */
int gb_wall_portal_bus_start(struct gb_wall_portal_bus **out, struct gb_reactor *reactor,
                             uint64_t owner, bool watch_gamemode, gb_wall_gamemode_cb on_gamemode,
                             gb_wall_appearance_cb on_appearance, void *ctx);
void gb_wall_portal_bus_stop(struct gb_wall_portal_bus *bus);
bool gb_wall_portal_bus_closed(const struct gb_wall_portal_bus *bus);
void gb_wall_portal_bus_destroy(struct gb_wall_portal_bus **bus);

#endif
