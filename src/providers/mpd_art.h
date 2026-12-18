#ifndef GAYBAR_MPD_ART_H
#define GAYBAR_MPD_ART_H
#include "image/protocol.h"
/* One event-loop owner. A transfer keeps its exact key until all image replies
 * and any required retirement have arrived. Cached handles are native leases;
 * models that already captured an asset own separate leases. */
static bool art_matches(const struct art_entry *entry, uint64_t session, struct gb_bytes uri,
                        struct gb_bytes modified)
{
    return entry && entry->session == session && entry->revision == client.art.revision &&
           entry->length == uri.length && entry->modified_length == modified.length &&
           !memcmp(entry->uri, uri.data, uri.length) &&
           (!modified.length || !memcmp(entry->uri + uri.length, modified.data, modified.length));
}
static struct gb_bytes art_uri(const struct gb_mpd_song *song, uint64_t session)
{
    if (!client.blocked && session && session == client.session &&
        (song->present & GB_MPD_META_URI))
        return gb_mpd_song_text(song, song->uri);
    return (struct gb_bytes){};
}
static struct art_entry **art_find(uint64_t session, struct gb_bytes uri, struct gb_bytes modified)
{
    struct art_entry **p = &client.art.cache;
    while (*p && !art_matches(*p, session, uri, modified))
        p = &(*p)->next;
    return p;
}
struct art_view {
    enum art_state state;
    uint32_t method, ack;
    int error;
    uint64_t handle, size;
};
static struct art_view artwork_for(const struct gb_mpd_song *song, uint64_t session)
{
    struct artwork *a = &client.art;
    struct gb_bytes uri = art_uri(song, session);
    if (!uri.length)
        return (struct art_view){};
    struct gb_bytes modified = gb_mpd_song_tag(song, song->modified);
    const struct art_entry *e = !a->retired && art_matches(a->job, session, uri, modified)
                                    ? a->job
                                    : *art_find(session, uri, modified);
    if (e)
        return (struct art_view){e->state, e->method, e->ack, e->error, e->handle, e->size};
    return (struct art_view){.state = a->local_error ? ART_ERROR : ART_LOADING,
                             .error = a->local_error};
}
static void art_invalidate(void)
{
    struct artwork *a = &client.art;
    if (a->revision != UINT64_MAX)
        ++a->revision;
    a->local_error = a->revision == UINT64_MAX ? -GB_EOVERFLOW : 0;
    a->retired = a->job != nullptr;
    a->peer_session = 0; /* A server may itself reuse a per-client open album-art file. */
    a->settled = false;
    /* The published model keeps its own lease while the same song is
     * revalidated. Publish the new result when the transfer settles. */
    a->changed |= a->local_error != 0;
}
static int art_record(const struct gb_mpd_record *r)
{
    struct artwork *a = &client.art;
    if (!a->job || a->retired)
        return -GB_ESTALE;
    if (r->kind == GB_MPD_ACK) {
        if (!r->error ||
            !equal(r->key, a->job->method == HAVE_PICTURE ? "readpicture" : "albumart"))
            return -GB_EPROTO;
        a->job->ack = r->error;
        return 0;
    }
    if (r->kind == GB_MPD_PAIR) {
        if (!equal(r->key, "size"))
            return 0;
        if (a->have_size)
            return -GB_EPROTO;
        int result = gb_mpd_u64(r->value, &a->reported);
        if (result)
            return result;
        a->have_size = true;
        if (a->reported > a->max_bytes)
            return -GB_EMSGSIZE;
        if ((a->request_offset && a->reported != a->job->size) || a->reported < a->request_offset ||
            a->binary_read > a->reported - a->request_offset)
            return -GB_ESTALE;
        a->job->size = a->reported;
        return 0;
    }
    if (r->kind == GB_MPD_BINARY_BEGIN) {
        if (a->binary)
            return -GB_EPROTO;
        if (r->binary.size > a->wire_limit || r->binary.size > a->max_bytes - a->request_offset)
            return -GB_EMSGSIZE;
        if (a->have_size && r->binary.size > a->reported - a->request_offset)
            return -GB_EPROTO;
        a->binary = true;
        return 0;
    }
    if (r->kind == GB_MPD_BINARY_DATA) {
        if (!a->binary || a->ended || r->binary.offset != a->binary_read)
            return -GB_EPROTO;
        int error = gb_buffer_append(&a->chunk, r->value.data, r->value.length);
        if (!error)
            a->binary_read += r->value.length;
        return error;
    }
    if (r->kind == GB_MPD_BINARY_END) {
        if (!a->binary || a->ended || r->binary.size != a->binary_read)
            return -GB_EPROTO;
        a->ended = true;
        return 0;
    }
    return r->kind == GB_MPD_OK ? 0 : -GB_EPROTO;
}
static int art_finish_response(void)
{
    struct artwork *a = &client.art;
    struct art_entry *e = a->job;
    if (!e || a->retired)
        return -GB_ESTALE;
    if (e->ack && e->ack != 50) {
        art_fail(-GB_EIO, e->ack);
        return 0;
    }
    bool missing = e->ack == 50 || (e->method == HAVE_PICTURE && !a->have_size && !a->binary);
    if (missing || (a->have_size && !a->reported && a->ended && !a->binary_read)) {
        if (a->request_offset || (missing && (a->have_size || a->binary)))
            return -GB_ESTALE;
        e->method = e->ack = 0;
        return 0;
    }
    if (!a->have_size || !a->ended || !a->binary_read ||
        a->binary_read > a->reported - a->request_offset)
        return -GB_EPROTO;
    a->staged = a->chunk.length != 0;
    return 0;
}
static void art_evict(struct art_entry **p)
{
    struct artwork *a = &client.art;
    struct art_entry *e = *p;
    *p = e->next;
    --a->count;
    if (e->handle)
        a->dropping = e;
    else
        free(e);
}
static void art_cache_job(void)
{
    struct artwork *a = &client.art;
    if (a->retired)
        free(a->job);
    else {
        a->job->next = a->cache;
        a->cache = a->job;
        ++a->count;
    }
    a->job = nullptr;
    a->retired = a->staged = a->local_query_active = false;
    a->offset = a->tried = a->chunk.length = a->chunk_at = a->local_query_len = 0;
}
static bool art_prepare_local_query(struct artwork *a, struct gb_bytes uri)
{
    if (!a->music_dir.length || !uri.length || uri.length > 760 || uri.data[0] == '/' ||
        a->music_dir.length > 480)
        return false;
    uint32_t total = GB_ICON_QUERY_HEADER + uri.length + a->music_dir.length;
    if (total > sizeof(a->local_query))
        return false;
    gb_put_u32(a->local_query, GB_ICON_QUERY_MAGIC);
    a->local_query[4] = 24;
    a->local_query[5] = 0;
    a->local_query[6] = 1;
    a->local_query[7] = 0;
    a->local_query[8] = 1; /* flags = 1: cover directory query */
    a->local_query[9] = 0;
    a->local_query[10] = (uint8_t)uri.length;
    a->local_query[11] = (uint8_t)(uri.length >> 8);
    a->local_query[12] = (uint8_t)a->music_dir.length;
    a->local_query[13] = (uint8_t)(a->music_dir.length >> 8);
    a->local_query[14] = a->local_query[15] = 0;
    memcpy(a->local_query + GB_ICON_QUERY_HEADER, uri.data, uri.length);
    memcpy(a->local_query + GB_ICON_QUERY_HEADER + uri.length, a->music_dir.data,
           a->music_dir.length);
    a->local_query_len = total;
    a->local_query_active = true;
    a->job->size = total;
    a->offset = a->chunk_at = 0;
    a->staged = true;
    return true;
}
/* Returns true when a bounded local transition needs another scheduling pass. */
static bool art_advance(uint64_t now)
{
    struct artwork *a = &client.art;
    if (!a->grant.capability || a->settled)
        return false;
    struct link *l = &client.links[ART];
    uint64_t session = client.data_session, connection = client.data_connection;
    struct gb_bytes uri =
        client.metadata_valid ? art_uri(&client.current_song, session) : (struct gb_bytes){};
    struct gb_bytes modified = gb_mpd_song_tag(&client.current_song, client.current_song.modified);
    if (a->job && (!uri.length || !art_matches(a->job, session, uri, modified)))
        a->retired = true;
    if (a->retired && a->job && a->job->handle) {
        a->upload = a->job->handle;
        a->job->handle = 0;
    }
    if (!uri.length || a->peer_session != session ||
        (a->retired && (l->phase == OPENING || l->query != NO_QUERY)) ||
        (a->job && a->job->state != ART_LOADING && l->query == PICTURE))
        stop_link(ART, -GB_ECANCELED, now);
    if (a->pending || a->dropping)
        return false;
    if (a->reclaim_error) {
        if (a->upload)
            return false;
        if (!a->retired) {
            struct art_entry **victim = nullptr;
            for (struct art_entry **p = &a->cache; *p; p = &(*p)->next)
                if ((*p)->handle)
                    victim = p;
            if (victim) {
                art_evict(victim);
                /* A rejected BEGIN still owns its complete first wire chunk.
                 * Later failures require reassembling a fresh native upload. */
                if (!a->staged || a->offset || a->chunk_at) {
                    if (l->query == PICTURE) {
                        /* This provisional upload must start again at wire offset zero. */
                        stop_link(ART, -GB_ECANCELED, now);
                    }
                    a->offset = a->chunk.length = a->chunk_at = 0;
                    a->staged = false;
                }
            } else
                art_fail(a->reclaim_error, 0);
        }
        a->reclaim_error = 0;
        return true;
    }
    if (a->job && (a->retired || a->job->state != ART_LOADING)) {
        if (a->upload)
            return false;
        art_cache_job();
        return true;
    }
    if (!a->job) {
        struct art_entry **tail = &a->cache, **hit = nullptr;
        for (struct art_entry **p = &a->cache; *p; p = &(*p)->next) {
            struct art_entry *e = *p;
            bool same_uri =
                uri.length && e->length == uri.length && !memcmp(e->uri, uri.data, uri.length);
            bool revised_file =
                same_uri &&
                (e->modified_length != modified.length ||
                 (modified.length && memcmp(e->uri + uri.length, modified.data, modified.length)));
            if (e->session != client.session || e->revision != a->revision || revised_file) {
                if (revised_file)
                    a->peer_session = 0;
                art_evict(p);
                return true;
            }
            if (same_uri)
                hit = p;
            tail = p;
        }
        if (!uri.length || client.stale || a->local_error || client.links[COMMAND].phase != LIVE ||
            !client.links[COMMAND].setup ||
            connection != client.links[COMMAND].connection.control) {
            a->settled = true;
            return false;
        }
        if (hit) {
            if (hit != &a->cache) {
                struct art_entry *e = *hit;
                *hit = e->next;
                e->next = a->cache;
                a->cache = e;
            }
            a->settled = true;
            return false;
        }
        if (a->count >= a->limit) {
            art_evict(tail);
            return true;
        }
        size_t length;
        if (ckd_add(&length, sizeof(*a->job), uri.length) ||
            ckd_add(&length, length, modified.length) || !(a->job = malloc(length))) {
            a->local_error = -GB_ENOMEM;
            a->changed = true;
            return false;
        }
        *a->job = (struct art_entry){.state = ART_LOADING,
                                     .session = session,
                                     .revision = a->revision,
                                     .length = uri.length,
                                     .modified_length = modified.length};
        memcpy(a->job->uri, uri.data, uri.length);
        if (modified.length)
            memcpy(a->job->uri + uri.length, modified.data, modified.length);
    }
    if (a->staged)
        return false;
    if (a->offset && a->offset == a->job->size)
        return false;
    uint32_t local_bit = a->music_dir.length ? HAVE_LOCAL_DIR : 0;
    bool want_local_now =
        local_bit && !(a->tried & HAVE_LOCAL_DIR) &&
        (a->policy == LOCAL_ONLY || a->policy == LOCAL_FIRST ||
         (l->phase == LIVE && l->setup &&
          !((l->commands & (a->policy == EMBEDDED_ONLY   ? HAVE_PICTURE
                            : a->policy == EXTERNAL_ONLY ? HAVE_ALBUMART
                                                         : HAVE_PICTURE | HAVE_ALBUMART)) &
            ~a->tried)));
    if (!a->job->method && want_local_now) {
        a->tried |= HAVE_LOCAL_DIR;
        if (art_prepare_local_query(a, uri)) {
            a->job->method = HAVE_LOCAL_DIR;
            return true;
        }
        if (a->policy == LOCAL_ONLY) {
            a->job->state = ART_MISSING;
            a->changed = true;
            return true;
        }
    }
    if (a->policy == LOCAL_ONLY) {
        if (!a->job->method) {
            a->job->state = ART_MISSING;
            a->changed = true;
            return true;
        }
        return false;
    }
    if (l->phase != LIVE || !l->setup || !available(l))
        return false;
    if (!a->job->method) {
        uint32_t wire_allowed = a->policy == EMBEDDED_ONLY   ? HAVE_PICTURE
                                : a->policy == EXTERNAL_ONLY ? HAVE_ALBUMART
                                                             : HAVE_PICTURE | HAVE_ALBUMART;
        uint32_t available = (l->commands & wire_allowed) & ~a->tried;
        uint32_t first = a->policy == EXTERNAL_ONLY || a->policy == EXTERNAL_FIRST ? HAVE_ALBUMART
                                                                                   : HAVE_PICTURE;
        if (!available) {
            if (!a->tried)
                art_fail(-GB_ENOTSUP, 0);
            else {
                a->job->state = ART_MISSING;
                a->changed = true;
            }
            return true;
        }
        a->job->method = available & first ? first : available;
        a->tried |= a->job->method;
    }
    uint64_t quoted = 2 * (uint64_t)uri.length + 64;
    if (quoted > l->output.limit)
        l->output.limit = quoted > UINT32_MAX ? UINT32_MAX : (uint32_t)quoted;
    int r = begin_query(l, PICTURE, now);
    if (r)
        stop_link(ART, r, now);
    return false;
}
static enum gb_image_command art_image_want(uint64_t now)
{
    const struct artwork *a = &client.art;
    if (a->pending || now < a->drop_retry)
        return 0;
    if (a->dropping ||
        (a->upload && (a->retired || a->reclaim_error || a->job->state != ART_LOADING)))
        return GB_IMAGE_DROP;
    if (!a->job || a->retired || a->job->state != ART_LOADING)
        return 0;
    if (a->staged)
        return a->upload ? GB_IMAGE_APPEND : GB_IMAGE_BEGIN_ENCODED;
    return a->offset && a->offset == a->job->size && client.links[ART].query != PICTURE
               ? GB_IMAGE_FINISH
               : 0;
}
static int art_emit(enum gb_image_command command)
{
    struct artwork *a = &client.art;
    struct gb_image_request r = {.capability = a->grant.capability,
                                 .source = a->grant.source,
                                 .command = command,
                                 .resource = a->dropping ? a->dropping->handle : a->upload};
    if (command == GB_IMAGE_BEGIN_ENCODED)
        r.argument = a->job->size;
    else if (command == GB_IMAGE_APPEND) {
        const uint32_t overhead = GB_RECORD_HEADER + GB_IMAGE_REQUEST_HEADER + 20;
        uint32_t space = gb_module_output_available();
        if (space <= overhead)
            return -GB_EAGAIN;
        const uint8_t *src_data = a->local_query_active ? a->local_query : a->chunk.data;
        uint32_t src_len = a->local_query_active ? a->local_query_len : a->chunk.length;
        uint32_t n = src_len - a->chunk_at;
        if (n > a->grant.limit)
            n = (uint32_t)a->grant.limit;
        if (n > space - overhead)
            n = space - overhead;
        r.bytes = (struct gb_bytes){src_data + a->chunk_at, n};
    }
    uint64_t id = next_id();
    if (!id)
        return -GB_EOVERFLOW;
    int error = gb_module_image(id, &r);
    if (!error) {
        a->pending = id;
        a->command = command;
        a->sent = r.bytes.length;
    }
    return error;
}
static int art_result(const struct gb_record_view *record_, uint64_t now)
{
    struct artwork *a = &client.art;
    struct gb_module_image_result r;
    int error = gb_module_image_event(record_, &r);
    uint64_t resource = a->dropping ? a->dropping->handle : a->upload;
    if (error || !a->pending || r.operation != a->pending || r.capability != a->grant.capability ||
        (r.source && r.source != a->grant.source) ||
        (r.image.command && r.image.command != a->command) ||
        (r.image.resource && resource && r.image.resource != resource))
        return error ? error : -GB_EPROTO;
    a->pending = 0;
    if (a->command == GB_IMAGE_DROP) {
        if (r.status && !r.image.command && r.status != -GB_ESTALE && r.status != -GB_ENOENT &&
            r.status != -GB_EPERM) {
            a->drop_retry = after(now, client.retry_min);
            return 0;
        }
        if (a->dropping) {
            free(a->dropping);
            a->dropping = nullptr;
        } else
            a->upload = 0;
        a->drop_retry = 0;
    } else if (!a->job)
        return -GB_EPROTO;
    else if (r.status) {
        if (r.image.command && (a->command == GB_IMAGE_APPEND ||
                                (a->command == GB_IMAGE_FINISH && r.status != -GB_EINPROGRESS)))
            a->upload = 0;
        if (!a->retired && a->local_query_active && a->command == GB_IMAGE_FINISH &&
            r.status == -GB_ENOENT) {
            a->local_query_active = false;
            a->local_query_len = 0;
            a->offset = a->chunk_at = 0;
            a->staged = false;
            a->job->method = 0;
            return 0;
        }
        if (!a->retired &&
            (r.image.catalog_pressure ||
             (!r.image.command && a->command == GB_IMAGE_BEGIN_ENCODED && r.status == -GB_ENOSPC)))
            a->reclaim_error = r.status;
        else
            art_fail(r.status, 0);
    } else if (a->command == GB_IMAGE_BEGIN_ENCODED)
        a->upload = r.image.resource;
    else if (a->command == GB_IMAGE_APPEND) {
        uint32_t target_len = a->local_query_active ? a->local_query_len : a->chunk.length;
        a->chunk_at += a->sent;
        if (a->chunk_at == target_len) {
            a->offset += target_len;
            a->chunk.length = a->chunk_at = 0;
            a->staged = false;
        }
    } else if (a->command == GB_IMAGE_FINISH && !a->retired) {
        a->local_query_active = false;
        a->job->handle = a->upload;
        a->upload = 0;
        a->job->state = ART_READY;
        a->changed = true;
    }
    return 0;
}
static void art_shutdown(void)
{
    struct artwork *a = &client.art;
    while (a->cache) {
        struct art_entry *e = a->cache;
        a->cache = e->next;
        free(e);
    }
    free(a->job);
    free(a->dropping);
    gb_buffer_free(&a->chunk);
}
#endif
