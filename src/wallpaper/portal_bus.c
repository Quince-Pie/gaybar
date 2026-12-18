#include "wallpaper/portal_bus.h"

#include <errno.h>
#include <poll.h>
#include <stdckdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

enum portal_phase : uint8_t {
    PORTAL_AUTH_WAIT_OK = 0,
    PORTAL_DBUS_FRAMED = 1,
    PORTAL_DEAD = 2,
};

enum : uint32_t {
    SERIAL_HELLO = 1u,
    SERIAL_MATCH_GAMEMODE = 2u,
    SERIAL_GET_GAMEMODE = 3u,
    SERIAL_MATCH_APPEARANCE = 4u,
    SERIAL_READ_APPEARANCE = 5u,
};

struct gb_wall_portal_bus {
    struct gb_event_sink sink;
    struct gb_reactor *reactor;
    uint64_t owner;
    gb_source source;
    gb_ticket watch, cancel;
    int fd;
    enum portal_phase phase;
    bool watch_gamemode, stopping, cancel_sent, gamemode_reported;
    gb_wall_gamemode_cb on_gamemode;
    gb_wall_appearance_cb on_appearance;
    void *ctx;
    uint8_t tx[4096];
    size_t tx_off, tx_len;
    uint8_t rx[16384];
    size_t rx_len;
};

static int hex_nibble_val(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F')
        return 10 + (c - 'A');
    return -1;
}

static bool parse_dbus_unix_sockaddr(struct sockaddr_un *addr, socklen_t *addr_len)
{
    *addr = (struct sockaddr_un){.sun_family = AF_UNIX};
    const char *env = getenv("DBUS_SESSION_BUS_ADDRESS");
    if (env && strncmp(env, "unix:", 5) == 0) {
        const char *p = env + 5;
        while (*p && *p != ';') {
            const char *key_end = strchr(p, '=');
            if (!key_end)
                break;
            size_t key_len = (size_t)(key_end - p);
            const char *val = key_end + 1;
            const char *val_end = val;
            while (*val_end && *val_end != ',' && *val_end != ';')
                ++val_end;
            bool is_path = (key_len == 4 && memcmp(p, "path", 4) == 0);
            bool is_abstract = (key_len == 8 && memcmp(p, "abstract", 8) == 0);
            if (is_path || is_abstract) {
                size_t dst_idx = is_abstract ? 1u : 0u;
                size_t cap = sizeof(addr->sun_path) - (is_abstract ? 0u : 1u);
                const char *cur = val;
                bool ok = true;
                while (cur < val_end) {
                    if (dst_idx >= cap) {
                        ok = false;
                        break;
                    }
                    char ch = *cur++;
                    if (ch == '%') {
                        if (val_end - cur < 2) {
                            ok = false;
                            break;
                        }
                        int hi = hex_nibble_val(cur[0]);
                        int lo = hex_nibble_val(cur[1]);
                        if (hi < 0 || lo < 0) {
                            ok = false;
                            break;
                        }
                        ch = (char)((hi << 4) | lo);
                        cur += 2;
                    }
                    addr->sun_path[dst_idx++] = ch;
                }
                if (ok && dst_idx > (is_abstract ? 1u : 0u)) {
                    if (is_abstract) {
                        *addr_len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + dst_idx);
                    } else {
                        addr->sun_path[dst_idx] = '\0';
                        *addr_len =
                            (socklen_t)(offsetof(struct sockaddr_un, sun_path) + dst_idx + 1u);
                    }
                    return true;
                }
            }
            p = (*val_end == ',') ? val_end + 1 : val_end;
        }
        return false;
    }
    const char *xdg = getenv("XDG_RUNTIME_DIR");
    if (!xdg || xdg[0] != '/')
        return false;
    int n = snprintf(addr->sun_path, sizeof addr->sun_path, "%s/bus", xdg);
    if (n <= 0 || (size_t)n >= sizeof addr->sun_path)
        return false;
    *addr_len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + (size_t)n + 1u);
    return true;
}

static void put_u32_le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static uint32_t get_u32_le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static size_t align_up(size_t off, size_t align)
{
    return (off + align - 1u) & ~(align - 1u);
}

static void append_field_str(uint8_t *buf, size_t *off, uint8_t field_code, const char *sig,
                             const char *str)
{
    *off = align_up(*off, 8u);
    buf[(*off)++] = field_code;
    buf[(*off)++] = 1u;
    buf[(*off)++] = (uint8_t)sig[0];
    buf[(*off)++] = 0u;
    size_t slen = strlen(str);
    if (sig[0] == 'g') {
        buf[(*off)++] = (uint8_t)slen;
        memcpy(buf + *off, str, slen + 1u);
        *off += slen + 1u;
    } else {
        *off = align_up(*off, 4u);
        put_u32_le(buf + *off, (uint32_t)slen);
        *off += 4u;
        memcpy(buf + *off, str, slen + 1u);
        *off += slen + 1u;
    }
}

static void append_body_str(uint8_t *body, size_t *off, const char *s)
{
    *off = align_up(*off, 4u);
    size_t slen = strlen(s);
    put_u32_le(body + *off, (uint32_t)slen);
    *off += 4u;
    memcpy(body + *off, s, slen + 1u);
    *off += slen + 1u;
}

static bool queue_dbus_call(struct gb_wall_portal_bus *b, uint32_t serial, bool no_reply,
                            const char *dest, const char *path, const char *iface,
                            const char *member, const char *sig, const char *arg0, const char *arg1)
{
    uint8_t body[1024] = {};
    size_t body_len = 0;
    if (arg0)
        append_body_str(body, &body_len, arg0);
    if (arg1)
        append_body_str(body, &body_len, arg1);

    uint8_t hdr[1024] = {};
    hdr[0] = 'l';
    hdr[1] = 1u; /* METHOD_CALL */
    hdr[2] = no_reply ? 1u : 0u;
    hdr[3] = 1u; /* protocol v1 */
    put_u32_le(hdr + 4, (uint32_t)body_len);
    put_u32_le(hdr + 8, serial);
    size_t fields_off = 16u;
    append_field_str(hdr, &fields_off, 1u, "o", path);
    append_field_str(hdr, &fields_off, 2u, "s", iface);
    append_field_str(hdr, &fields_off, 3u, "s", member);
    append_field_str(hdr, &fields_off, 6u, "s", dest);
    if (sig && *sig)
        append_field_str(hdr, &fields_off, 8u, "g", sig);
    put_u32_le(hdr + 12, (uint32_t)(fields_off - 16u));
    size_t padded_hdr = align_up(fields_off, 8u);

    if (b->tx_len + padded_hdr + body_len > sizeof b->tx)
        return false;
    memcpy(b->tx + b->tx_len, hdr, padded_hdr);
    b->tx_len += padded_hdr;
    if (body_len) {
        memcpy(b->tx + b->tx_len, body, body_len);
        b->tx_len += body_len;
    }
    return true;
}

static bool queue_initial_dbus_messages(struct gb_wall_portal_bus *b)
{
    static const char begin_cmd[] = "BEGIN\r\n";
    if (b->tx_len + sizeof(begin_cmd) - 1u > sizeof b->tx)
        return false;
    memcpy(b->tx + b->tx_len, begin_cmd, sizeof(begin_cmd) - 1u);
    b->tx_len += sizeof(begin_cmd) - 1u;

    if (!queue_dbus_call(b, SERIAL_HELLO, false, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                         "org.freedesktop.DBus", "Hello", nullptr, nullptr, nullptr))
        return false;

    if (b->watch_gamemode) {
        if (!queue_dbus_call(b, SERIAL_MATCH_GAMEMODE, true, "org.freedesktop.DBus",
                             "/org/freedesktop/DBus", "org.freedesktop.DBus", "AddMatch", "s",
                             "type='signal',sender='org.freedesktop.portal.Desktop',"
                             "path='/org/freedesktop/portal/desktop',"
                             "interface='org.freedesktop.DBus.Properties',"
                             "member='PropertiesChanged',arg0='org.freedesktop.portal.GameMode'",
                             nullptr))
            return false;
        if (!queue_dbus_call(b, SERIAL_GET_GAMEMODE, false, "org.freedesktop.portal.Desktop",
                             "/org/freedesktop/portal/desktop", "org.freedesktop.DBus.Properties",
                             "Get", "ss", "org.freedesktop.portal.GameMode", "Active"))
            return false;
    }

    if (!queue_dbus_call(b, SERIAL_MATCH_APPEARANCE, true, "org.freedesktop.DBus",
                         "/org/freedesktop/DBus", "org.freedesktop.DBus", "AddMatch", "s",
                         "type='signal',sender='org.freedesktop.portal.Desktop',"
                         "path='/org/freedesktop/portal/desktop',"
                         "interface='org.freedesktop.portal.Settings',"
                         "member='SettingChanged',arg0='org.freedesktop.appearance',"
                         "arg1='color-scheme'",
                         nullptr))
        return false;

    return queue_dbus_call(b, SERIAL_READ_APPEARANCE, false, "org.freedesktop.portal.Desktop",
                           "/org/freedesktop/portal/desktop", "org.freedesktop.portal.Settings",
                           "ReadOne", "ss", "org.freedesktop.appearance", "color-scheme");
}

static bool read_dbus_str(const uint8_t *base, size_t base_off, size_t end, size_t *pos,
                          const char **out)
{
    size_t p = base_off + align_up(*pos - base_off, 4u);
    if (p + 4u > end)
        return false;
    uint32_t slen = get_u32_le(base + p);
    p += 4u;
    if (slen > end - p || end - p - slen < 1u || base[p + slen] != '\0')
        return false;
    *out = (const char *)(base + p);
    *pos = p + slen + 1u;
    return true;
}

static bool read_dbus_sig(const uint8_t *base, size_t end, size_t *pos, const char **out)
{
    if (*pos >= end)
        return false;
    uint8_t slen = base[(*pos)++];
    if ((size_t)slen > end - *pos || end - *pos - slen < 1u || base[*pos + slen] != '\0')
        return false;
    *out = (const char *)(base + *pos);
    *pos += (size_t)slen + 1u;
    return true;
}

static bool skip_dbus_value(const uint8_t *base, size_t base_off, size_t end, size_t *pos,
                            const char **sig_cursor);

static bool skip_dbus_single(const uint8_t *base, size_t base_off, size_t end, size_t *pos,
                             const char **sig_cursor)
{
    char c = *(*sig_cursor)++;
    switch (c) {
    case 'y':
        if (*pos + 1u > end)
            return false;
        *pos += 1u;
        return true;
    case 'n':
    case 'q': {
        size_t p = base_off + align_up(*pos - base_off, 2u);
        if (p + 2u > end)
            return false;
        *pos = p + 2u;
        return true;
    }
    case 'b':
    case 'i':
    case 'u':
    case 'h': {
        size_t p = base_off + align_up(*pos - base_off, 4u);
        if (p + 4u > end)
            return false;
        *pos = p + 4u;
        return true;
    }
    case 'x':
    case 't':
    case 'd': {
        size_t p = base_off + align_up(*pos - base_off, 8u);
        if (p + 8u > end)
            return false;
        *pos = p + 8u;
        return true;
    }
    case 's':
    case 'o': {
        const char *unused = nullptr;
        return read_dbus_str(base, base_off, end, pos, &unused);
    }
    case 'g': {
        const char *unused = nullptr;
        return read_dbus_sig(base, end, pos, &unused);
    }
    case 'v': {
        const char *vsig = nullptr;
        if (!read_dbus_sig(base, end, pos, &vsig) || !*vsig)
            return false;
        return skip_dbus_single(base, base_off, end, pos, &vsig);
    }
    case 'a': {
        if (!**sig_cursor)
            return false;
        const char *elem_sig = *sig_cursor;
        /* Advance sig_cursor over the element type signature */
        int depth = 0;
        do {
            char ec = *(*sig_cursor)++;
            if (!ec)
                return false;
            if (ec == '(' || ec == '{')
                ++depth;
            else if (ec == ')' || ec == '}')
                --depth;
            else if (ec == 'a' && depth == 0)
                continue;
        } while (depth > 0);

        size_t p = base_off + align_up(*pos - base_off, 4u);
        if (p + 4u > end)
            return false;
        uint32_t arr_bytes = get_u32_le(base + p);
        p += 4u;
        if (*elem_sig == '(' || *elem_sig == '{' || *elem_sig == 'x' || *elem_sig == 't' ||
            *elem_sig == 'd')
            p = base_off + align_up(p - base_off, 8u);
        if (arr_bytes > end - p)
            return false;
        *pos = p + arr_bytes;
        return true;
    }
    case '(':
    case '{': {
        char close_ch = (c == '(') ? ')' : '}';
        size_t p = base_off + align_up(*pos - base_off, 8u);
        if (p > end)
            return false;
        *pos = p;
        while (**sig_cursor && **sig_cursor != close_ch) {
            if (!skip_dbus_single(base, base_off, end, pos, sig_cursor))
                return false;
        }
        if (**sig_cursor != close_ch)
            return false;
        ++(*sig_cursor);
        return true;
    }
    default:
        return false;
    }
}

static bool skip_dbus_value(const uint8_t *base, size_t base_off, size_t end, size_t *pos,
                            const char **sig_cursor)
{
    return skip_dbus_single(base, base_off, end, pos, sig_cursor);
}

static bool unwrap_variant_u32(const uint8_t *base, size_t base_off, size_t end, size_t *pos,
                               char want_type, uint32_t *val_out)
{
    for (unsigned depth = 0; depth < 4u; ++depth) {
        const char *vsig = nullptr;
        if (!read_dbus_sig(base, end, pos, &vsig))
            return false;
        if (vsig[0] == 'v' && vsig[1] == '\0')
            continue;
        if (vsig[0] == want_type && vsig[1] == '\0') {
            size_t p = base_off + align_up(*pos - base_off, 4u);
            if (p + 4u > end)
                return false;
            *val_out = get_u32_le(base + p);
            *pos = p + 4u;
            return true;
        }
        return false;
    }
    return false;
}

static void dispatch_dbus_frame(struct gb_wall_portal_bus *b, const uint8_t *frame, size_t total,
                                size_t hdr_padded)
{
    uint8_t msg_type = frame[1];
    uint32_t fields_bytes = get_u32_le(frame + 12);
    size_t fpos = 16u, fend = 16u + fields_bytes;
    const char *member = nullptr, *iface = nullptr;
    uint32_t reply_serial = 0;

    while (fpos < fend) {
        fpos = align_up(fpos, 8u);
        if (fpos + 4u > fend)
            break;
        uint8_t fcode = frame[fpos++];
        const char *fsig = nullptr;
        if (!read_dbus_sig(frame, fend, &fpos, &fsig) || !*fsig)
            break;
        if (fcode == 2u && fsig[0] == 's') {
            (void)read_dbus_str(frame, 0u, fend, &fpos, &iface);
        } else if (fcode == 3u && fsig[0] == 's') {
            (void)read_dbus_str(frame, 0u, fend, &fpos, &member);
        } else if (fcode == 5u && fsig[0] == 'u') {
            fpos = align_up(fpos, 4u);
            if (fpos + 4u <= fend) {
                reply_serial = get_u32_le(frame + fpos);
                fpos += 4u;
            }
        } else {
            if (!skip_dbus_value(frame, 0u, fend, &fpos, &fsig))
                break;
        }
    }

    size_t bpos = hdr_padded;
    if (msg_type == 2u) { /* METHOD_RETURN */
        if (reply_serial == SERIAL_GET_GAMEMODE && b->on_gamemode) {
            uint32_t val = 0;
            if (unwrap_variant_u32(frame, hdr_padded, total, &bpos, 'b', &val)) {
                bool active = (val != 0);
                b->gamemode_reported = active;
                b->on_gamemode(b->ctx, active);
            }
        } else if (reply_serial == SERIAL_READ_APPEARANCE && b->on_appearance) {
            uint32_t val = 0;
            if (unwrap_variant_u32(frame, hdr_padded, total, &bpos, 'u', &val))
                b->on_appearance(b->ctx, val == 1u);
        }
        return;
    }

    if (msg_type != 4u || !member || !iface) /* SIGNAL */
        return;

    if (b->watch_gamemode && b->on_gamemode &&
        strcmp(iface, "org.freedesktop.DBus.Properties") == 0 &&
        strcmp(member, "PropertiesChanged") == 0) {
        const char *prop_iface = nullptr;
        if (!read_dbus_str(frame, hdr_padded, total, &bpos, &prop_iface) ||
            strcmp(prop_iface, "org.freedesktop.portal.GameMode") != 0)
            return;
        bpos = hdr_padded + align_up(bpos - hdr_padded, 4u);
        if (bpos + 4u > total)
            return;
        uint32_t dict_bytes = get_u32_le(frame + bpos);
        bpos += 4u;
        bpos = hdr_padded + align_up(bpos - hdr_padded, 8u);
        if (dict_bytes > total - bpos)
            return;
        size_t dend = bpos + dict_bytes;
        while (bpos < dend) {
            bpos = hdr_padded + align_up(bpos - hdr_padded, 8u);
            if (bpos >= dend)
                break;
            const char *key = nullptr;
            if (!read_dbus_str(frame, hdr_padded, dend, &bpos, &key))
                break;
            if (strcmp(key, "Active") == 0) {
                uint32_t val = 0;
                if (unwrap_variant_u32(frame, hdr_padded, dend, &bpos, 'b', &val)) {
                    bool active = (val != 0);
                    if (b->gamemode_reported != active) {
                        b->gamemode_reported = active;
                        b->on_gamemode(b->ctx, active);
                    }
                }
                break;
            }
            const char *vsig = "v";
            if (!skip_dbus_value(frame, hdr_padded, dend, &bpos, &vsig))
                break;
        }
    } else if (b->on_appearance && strcmp(iface, "org.freedesktop.portal.Settings") == 0 &&
               strcmp(member, "SettingChanged") == 0) {
        const char *ns = nullptr, *key = nullptr;
        if (!read_dbus_str(frame, hdr_padded, total, &bpos, &ns) ||
            !read_dbus_str(frame, hdr_padded, total, &bpos, &key) ||
            strcmp(ns, "org.freedesktop.appearance") != 0 || strcmp(key, "color-scheme") != 0)
            return;
        uint32_t val = 0;
        if (unwrap_variant_u32(frame, hdr_padded, total, &bpos, 'u', &val))
            b->on_appearance(b->ctx, val == 1u);
    }
}

static void portal_mark_dead(struct gb_wall_portal_bus *b)
{
    if (b->phase == PORTAL_DEAD)
        return;
    b->phase = PORTAL_DEAD;
    if (b->gamemode_reported && b->on_gamemode) {
        b->gamemode_reported = false;
        b->on_gamemode(b->ctx, false);
    }
    gb_wall_portal_bus_stop(b);
}

static bool flush_tx(struct gb_wall_portal_bus *b)
{
    while (b->tx_off < b->tx_len) {
        ssize_t n =
            send(b->fd, b->tx + b->tx_off, b->tx_len - b->tx_off, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return true;
            return false;
        }
        b->tx_off += (size_t)n;
    }
    b->tx_off = b->tx_len = 0;
    return true;
}

static bool drain_rx(struct gb_wall_portal_bus *b)
{
    for (;;) {
        if (b->rx_len == sizeof b->rx)
            return false;
        struct iovec iov = {.iov_base = b->rx + b->rx_len, .iov_len = sizeof(b->rx) - b->rx_len};
        struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1};
        ssize_t n = recvmsg(b->fd, &msg, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                break;
            return false;
        }
        if (n == 0)
            return false;
        b->rx_len += (size_t)n;

        while (b->rx_len > 0) {
            if (b->phase == PORTAL_AUTH_WAIT_OK) {
                uint8_t *nl = memchr(b->rx, '\n', b->rx_len);
                if (!nl) {
                    if (b->rx_len > 512u)
                        return false;
                    break;
                }
                size_t line_len = (size_t)(nl - b->rx) + 1u;
                if (line_len < 4u || memcmp(b->rx, "OK ", 3) != 0)
                    return false;
                memmove(b->rx, b->rx + line_len, b->rx_len - line_len);
                b->rx_len -= line_len;
                b->phase = PORTAL_DBUS_FRAMED;
                if (!queue_initial_dbus_messages(b) || !flush_tx(b))
                    return false;
            } else if (b->phase == PORTAL_DBUS_FRAMED) {
                if (b->rx_len < 16u)
                    break;
                if (b->rx[0] != 'l' || b->rx[3] != 1u)
                    return false;
                uint32_t body_len = get_u32_le(b->rx + 4);
                uint32_t fields_len = get_u32_le(b->rx + 12);
                if (fields_len > 8192u || body_len > 8192u)
                    return false;
                size_t hdr_padded = align_up(16u + (size_t)fields_len, 8u);
                size_t total = hdr_padded + (size_t)body_len;
                if (total > sizeof b->rx)
                    return false;
                if (b->rx_len < total)
                    break;
                dispatch_dbus_frame(b, b->rx, total, hdr_padded);
                memmove(b->rx, b->rx + total, b->rx_len - total);
                b->rx_len -= total;
            } else {
                return false;
            }
        }
    }
    return true;
}

static int portal_arm_watch(struct gb_wall_portal_bus *b)
{
    uint32_t events = POLLIN | (b->tx_off < b->tx_len ? POLLOUT : 0u);
    bool multishot = (events == POLLIN);
    return gb_reactor_watch(b->reactor, b->owner, b->source, events, multishot, b, &b->watch);
}

static int portal_io_event(void *data, const struct gb_io_event *e)
{
    struct gb_wall_portal_bus *b = data;
    if (e->owner != b->owner)
        return -ESTALE;
    bool terminal = !(e->flags & IORING_CQE_F_MORE);
    if (b->cancel && e->ticket == b->cancel) {
        if (!terminal)
            return -EPROTO;
        int r = gb_reactor_retire(b->reactor, b->owner, b->cancel);
        b->cancel = 0;
        if (!b->watch && b->source) {
            int taken = -1;
            if (!gb_reactor_source_take(b->reactor, b->owner, b->source, &taken) && taken >= 0)
                close(taken);
            b->source = 0;
            b->fd = -1;
        }
        return r;
    }
    if (!b->watch || e->ticket != b->watch)
        return -ESTALE;
    if (terminal) {
        int r = gb_reactor_retire(b->reactor, b->owner, b->watch);
        b->watch = 0;
        if (r)
            return r;
    }
    if (b->stopping || b->phase == PORTAL_DEAD) {
        if (!b->watch && !b->cancel && b->source) {
            int taken = -1;
            if (!gb_reactor_source_take(b->reactor, b->owner, b->source, &taken) && taken >= 0)
                close(taken);
            b->source = 0;
            b->fd = -1;
        }
        return 0;
    }
    if (e->result < 0) {
        if (terminal && e->result == -ENOBUFS)
            return portal_arm_watch(b);
        portal_mark_dead(b);
        return 0;
    }
    uint32_t revents = (uint32_t)e->result;
    if (revents & (POLLERR | POLLHUP | POLLNVAL)) {
        portal_mark_dead(b);
        return 0;
    }
    if ((revents & POLLOUT) && !flush_tx(b)) {
        portal_mark_dead(b);
        return 0;
    }
    if ((revents & POLLIN) && !drain_rx(b)) {
        portal_mark_dead(b);
        return 0;
    }
    if (terminal && !b->stopping && b->phase != PORTAL_DEAD) {
        if (portal_arm_watch(b) != 0)
            portal_mark_dead(b);
    }
    return 0;
}

int gb_wall_portal_bus_start(struct gb_wall_portal_bus **out, struct gb_reactor *reactor,
                             uint64_t owner, bool watch_gamemode, gb_wall_gamemode_cb on_gamemode,
                             gb_wall_appearance_cb on_appearance, void *ctx)
{
    if (!out || !reactor || !owner)
        return -EINVAL;
    *out = nullptr;

    struct sockaddr_un addr = {};
    socklen_t addr_len = 0;
    if (!parse_dbus_unix_sockaddr(&addr, &addr_len))
        return 0; /* Degrade silently when session bus is absent */

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return 0;
    if (connect(fd, (const struct sockaddr *)&addr, addr_len) < 0 && errno != EINPROGRESS) {
        close(fd);
        return 0;
    }

    struct gb_wall_portal_bus *b = calloc(1, sizeof *b);
    if (!b) {
        close(fd);
        return -ENOMEM;
    }
    b->sink.accept = portal_io_event;
    b->reactor = reactor;
    b->owner = owner;
    b->fd = fd;
    b->watch_gamemode = watch_gamemode;
    b->on_gamemode = on_gamemode;
    b->on_appearance = on_appearance;
    b->ctx = ctx;

    char uid_str[32];
    int uid_len = snprintf(uid_str, sizeof uid_str, "%lu", (unsigned long)geteuid());
    b->tx[0] = '\0';
    int hdr_len = snprintf((char *)b->tx + 1, sizeof(b->tx) - 1u, "AUTH EXTERNAL ");
    b->tx_len = 1u + (size_t)hdr_len;
    for (int i = 0; i < uid_len; ++i) {
        snprintf((char *)b->tx + b->tx_len, 3u, "%02x", (unsigned char)uid_str[i]);
        b->tx_len += 2u;
    }
    memcpy(b->tx + b->tx_len, "\r\n", 2u);
    b->tx_len += 2u;
    (void)flush_tx(b);

    int r = gb_reactor_source_adopt(reactor, owner, fd, &b->source);
    if (r) {
        close(fd);
        free(b);
        return r;
    }
    r = portal_arm_watch(b);
    if (r) {
        int taken = -1;
        if (!gb_reactor_source_take(reactor, owner, b->source, &taken) && taken >= 0)
            close(taken);
        free(b);
        return r;
    }
    *out = b;
    return 0;
}

void gb_wall_portal_bus_stop(struct gb_wall_portal_bus *b)
{
    if (!b)
        return;
    b->stopping = true;
    if (b->watch && !b->cancel_sent) {
        if (gb_reactor_cancel(b->reactor, b->owner, b->watch, b, &b->cancel) == 0)
            b->cancel_sent = true;
    } else if (!b->watch && !b->cancel && b->source) {
        int taken = -1;
        if (!gb_reactor_source_take(b->reactor, b->owner, b->source, &taken) && taken >= 0)
            close(taken);
        b->source = 0;
        b->fd = -1;
    }
}

bool gb_wall_portal_bus_closed(const struct gb_wall_portal_bus *b)
{
    return !b || (!b->watch && !b->cancel && !b->source);
}

void gb_wall_portal_bus_destroy(struct gb_wall_portal_bus **bus)
{
    if (!bus || !*bus)
        return;
    struct gb_wall_portal_bus *b = *bus;
    if (b->source) {
        int taken = -1;
        if (!gb_reactor_source_take(b->reactor, b->owner, b->source, &taken) && taken >= 0)
            close(taken);
        b->source = 0;
    }
    free(b);
    *bus = nullptr;
}
