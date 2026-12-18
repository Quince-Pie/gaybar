#ifndef GAYBAR_MPD_MODEL_H
#define GAYBAR_MPD_MODEL_H
static const struct gb_column_spec player_columns[] = {
    {GB_BYTES_INITIALIZER("health"), {}, GB_VALUE_TEXT, false},
    {GB_BYTES_INITIALIZER("state"), {}, GB_VALUE_TEXT, true},
    {GB_BYTES_INITIALIZER("stale"), {}, GB_VALUE_BOOL, false},
    {GB_BYTES_INITIALIZER("metadata_valid"), {}, GB_VALUE_BOOL, false},
    {GB_BYTES_INITIALIZER("session"), {}, GB_VALUE_U64, false},
    {GB_BYTES_INITIALIZER("data_session"), {}, GB_VALUE_U64, false},
    {GB_BYTES_INITIALIZER("last_success_ns"), GB_BYTES_INITIALIZER("ns"), GB_VALUE_U64, false},
    {GB_BYTES_INITIALIZER("error"), {}, GB_VALUE_U64, false},
    {GB_BYTES_INITIALIZER("server_error"), {}, GB_VALUE_U64, false},
    {GB_BYTES_INITIALIZER("song_id"), {}, GB_VALUE_U64, true},
    {GB_BYTES_INITIALIZER("position"), {}, GB_VALUE_U64, true},
    {GB_BYTES_INITIALIZER("queue_version"), {}, GB_VALUE_U64, true},
    {GB_BYTES_INITIALIZER("queue_length"), {}, GB_VALUE_U64, true},
    {GB_BYTES_INITIALIZER("volume"), GB_BYTES_INITIALIZER("percent"), GB_VALUE_U64, true},
    {GB_BYTES_INITIALIZER("elapsed_ns"), GB_BYTES_INITIALIZER("ns"), GB_VALUE_U64, true},
    {GB_BYTES_INITIALIZER("duration_ns"), GB_BYTES_INITIALIZER("ns"), GB_VALUE_U64, true},
    {GB_BYTES_INITIALIZER("anchor_ns"), GB_BYTES_INITIALIZER("ns"), GB_VALUE_U64, true},
    {GB_BYTES_INITIALIZER("progress_running"), {}, GB_VALUE_BOOL, false},
    {GB_BYTES_INITIALIZER("repeat"), {}, GB_VALUE_BOOL, true},
    {GB_BYTES_INITIALIZER("random"), {}, GB_VALUE_BOOL, true},
    {GB_BYTES_INITIALIZER("single"), {}, GB_VALUE_U64, true},
    {GB_BYTES_INITIALIZER("consume"), {}, GB_VALUE_U64, true},
    {GB_BYTES_INITIALIZER("reconnects"), {}, GB_VALUE_U64, false},
    {GB_BYTES_INITIALIZER("notification_epoch"), {}, GB_VALUE_U64, false},
    {GB_BYTES_INITIALIZER("player_error"), {}, GB_VALUE_TEXT, true},
    {GB_BYTES_INITIALIZER("connection"), {}, GB_VALUE_U64, false},
    {GB_BYTES_INITIALIZER("data_connection"), {}, GB_VALUE_U64, false},
    {GB_BYTES_INITIALIZER("progress_permille"), GB_BYTES_INITIALIZER("permille"), GB_VALUE_U64,
     true},
    {GB_BYTES_INITIALIZER("elapsed_text"), {}, GB_VALUE_TEXT, true},
    {GB_BYTES_INITIALIZER("duration_text"), {}, GB_VALUE_TEXT, true},
    {GB_BYTES_INITIALIZER("playing"), {}, GB_VALUE_BOOL, false}};
static const struct gb_column_spec song_columns[] = {
    {GB_BYTES_INITIALIZER("id"), {}, GB_VALUE_U64, true},
    {GB_BYTES_INITIALIZER("file"), {}, GB_VALUE_TEXT, true},
    {GB_BYTES_INITIALIZER("title"), {}, GB_VALUE_TEXT, true},
    {GB_BYTES_INITIALIZER("artist"), {}, GB_VALUE_TEXT, true},
    {GB_BYTES_INITIALIZER("album"), {}, GB_VALUE_TEXT, true},
    {GB_BYTES_INITIALIZER("invalid_utf8"), {}, GB_VALUE_U64, false},
    {GB_BYTES_INITIALIZER("artwork"), {}, GB_VALUE_IMAGE, true},
    {GB_BYTES_INITIALIZER("artwork_state"), {}, GB_VALUE_TEXT, false},
    {GB_BYTES_INITIALIZER("artwork_source"), {}, GB_VALUE_TEXT, true},
    {GB_BYTES_INITIALIZER("artwork_error"), {}, GB_VALUE_U64, true},
    {GB_BYTES_INITIALIZER("artwork_server_error"), {}, GB_VALUE_U64, true},
    {GB_BYTES_INITIALIZER("artwork_bytes"), GB_BYTES_INITIALIZER("bytes"), GB_VALUE_U64, true}};
static const char *const art_states[] = {"idle", "loading", "ready", "missing", "error"};
static const struct gb_column_spec tag_columns[] = {
    {GB_BYTES_INITIALIZER("key"), {}, GB_VALUE_TEXT, false},
    {GB_BYTES_INITIALIZER("value"), {}, GB_VALUE_TEXT, false}};
static const struct gb_column_spec queue_columns[] = {
    {GB_BYTES_INITIALIZER("position"), {}, GB_VALUE_U64, false},
    {GB_BYTES_INITIALIZER("song_id"), {}, GB_VALUE_U64, false},
    {GB_BYTES_INITIALIZER("current"), {}, GB_VALUE_BOOL, false},
    {GB_BYTES_INITIALIZER("file"), {}, GB_VALUE_TEXT, false},
    {GB_BYTES_INITIALIZER("title"), {}, GB_VALUE_TEXT, true},
    {GB_BYTES_INITIALIZER("artist"), {}, GB_VALUE_TEXT, true},
    {GB_BYTES_INITIALIZER("album"), {}, GB_VALUE_TEXT, true},
    {GB_BYTES_INITIALIZER("duration_ns"), GB_BYTES_INITIALIZER("ns"), GB_VALUE_U64, true}};
static const struct gb_column_spec output_columns[] = {
    {GB_BYTES_INITIALIZER("output_id"), {}, GB_VALUE_U64, false},
    {GB_BYTES_INITIALIZER("name"), {}, GB_VALUE_TEXT, false},
    {GB_BYTES_INITIALIZER("plugin"), {}, GB_VALUE_TEXT, true},
    {GB_BYTES_INITIALIZER("enabled"), {}, GB_VALUE_BOOL, false}};
static const char *const health_names[] = {"connecting",     "ready",       "converging",
                                           "disconnected",   "auth_failed", "unsupported",
                                           "resource_limit", "bad_protocol"};
static struct gb_bytes literal(const char *text)
{
    return (struct gb_bytes){(const uint8_t *)text, (uint32_t)strlen(text)};
}
static struct gb_bytes song_uri(const struct gb_mpd_song *s)
{
    return gb_mpd_song_tag(s, s->file);
}
static struct gb_bytes song_title(const struct gb_mpd_song *s, bool *present_out)
{
    struct gb_bytes tagged = gb_mpd_song_tag(s, s->title);
    if (tagged.length) {
        if (present_out)
            *present_out = true;
        return tagged;
    }
    if (s->present & GB_MPD_META_URI) {
        struct gb_bytes fallback = gb_mpd_uri_basename(song_uri(s));
        if (fallback.length) {
            if (present_out)
                *present_out = true;
            return fallback;
        }
    }
    if (present_out)
        *present_out = s->title != 0;
    return tagged;
}
static struct gb_bytes format_mmss(uint8_t buf[32], uint64_t ns)
{
    uint64_t total_sec = ns / UINT64_C(1'000'000'000);
    uint64_t sec = total_sec % 60;
    uint64_t min = (total_sec / 60) % 60;
    uint64_t hrs = total_sec / 3600;
    uint32_t pos = 0;
    if (hrs) {
        uint8_t h_tmp[32];
        struct gb_bytes hb = gb_mpd_decimal(h_tmp, hrs);
        memcpy(buf, hb.data, hb.length);
        pos += hb.length;
        buf[pos++] = ':';
    }
    buf[pos++] = (uint8_t)('0' + (min / 10));
    buf[pos++] = (uint8_t)('0' + (min % 10));
    buf[pos++] = ':';
    buf[pos++] = (uint8_t)('0' + (sec / 10));
    buf[pos++] = (uint8_t)('0' + (sec % 10));
    return (struct gb_bytes){buf, pos};
}
struct player_fields {
    struct gb_bytes health, state;
    uint64_t elapsed;
    uint32_t size, text, elapsed_length, duration_length;
    bool running;
    uint8_t elapsed_text[32], duration_text[32];
};
static int prepare_player(const struct gb_mpd_status_data *s, bool stale, enum health health,
                          uint64_t now, struct player_fields *f)
{
    f->health = literal(health_names[health]);
    f->state = !(s->present & GB_MPD_STATE) ? (struct gb_bytes){}
               : s->state == GB_MPD_PLAYING ? GB_BYTES_LITERAL("play")
               : s->state == GB_MPD_PAUSED  ? GB_BYTES_LITERAL("pause")
                                            : GB_BYTES_LITERAL("stop");
    f->running = !stale && (s->present & GB_MPD_ELAPSED) && s->state == GB_MPD_PLAYING;
    f->elapsed = f->running ? gb_mpd_elapsed(s, now) : s->elapsed_ns;
    f->elapsed_length =
        s->present & GB_MPD_ELAPSED ? format_mmss(f->elapsed_text, f->elapsed).length : 0;
    f->duration_length =
        s->present & GB_MPD_DURATION ? format_mmss(f->duration_text, s->duration_ns).length : 0;
    if (ckd_add(&f->text, s->error.length,
                f->health.length + f->state.length + f->elapsed_length + f->duration_length))
        return -GB_EOVERFLOW;
    return gb_model_size(player_columns, sizeof(player_columns) / sizeof(*player_columns), 1,
                         f->text, &f->size);
}
static int write_player(const struct gb_mpd_status_data *s, bool metadata, bool stale,
                        const struct player_fields *f, uint64_t data_session,
                        uint64_t data_connection, uint64_t success, uint64_t now)
{
    enum { COLUMNS = sizeof(player_columns) / sizeof(*player_columns) };
    uint8_t *bytes;
    int r = gb_module_model(GB_BYTES_LITERAL("player"), f->size, &bytes);
    struct gb_model_writer w;
    struct gb_write_column fields[COLUMNS];
    if (!r)
        r = gb_model_write_begin(&w, bytes, f->size, player_columns, fields, COLUMNS, 1, f->text,
                                 now, data_session);
    if (!r)
        r = gb_model_write_text(&w, 0, 0, f->health);
    if (!r && f->state.length)
        r = gb_model_write_text(&w, 0, 1, f->state);
    if (!r)
        r = gb_model_write_bool(&w, 0, 2, stale);
    if (!r)
        r = gb_model_write_bool(&w, 0, 3, metadata);
    uint64_t fixed[] = {client.session, data_session, success, (uint64_t)(-(int64_t)client.error),
                        client.ack_error};
    for (unsigned i = 0; !r && i < 5; ++i)
        r = gb_model_write_u64(&w, 0, 4 + i, fixed[i]);
    bool running = f->running;
    uint64_t live_elapsed = f->elapsed;
    uint64_t live_anchor = running && now > s->observed_ns ? now : s->observed_ns;
    const uint32_t bits[] = {GB_MPD_SONG_ID, GB_MPD_POSITION, GB_MPD_QUEUE,    GB_MPD_QUEUE_LENGTH,
                             GB_MPD_VOLUME,  GB_MPD_ELAPSED,  GB_MPD_DURATION, GB_MPD_ELAPSED};
    uint64_t values[] = {s->song_id, s->position,  s->queue,       s->queue_length,
                         s->volume,  live_elapsed, s->duration_ns, live_anchor};
    for (unsigned i = 0; !r && i < 8; ++i)
        if (s->present & bits[i])
            r = gb_model_write_u64(&w, 0, 9 + i, values[i]);
    if (!r)
        r = gb_model_write_bool(&w, 0, 17, running);
    if (!r && (s->present & GB_MPD_REPEAT))
        r = gb_model_write_bool(&w, 0, 18, s->repeat);
    if (!r && (s->present & GB_MPD_RANDOM))
        r = gb_model_write_bool(&w, 0, 19, s->random);
    if (!r && (s->present & GB_MPD_SINGLE_MODE))
        r = gb_model_write_u64(&w, 0, 20, s->single);
    if (!r && (s->present & GB_MPD_CONSUME))
        r = gb_model_write_u64(&w, 0, 21, s->consume);
    if (!r)
        r = gb_model_write_u64(&w, 0, 22, client.reconnects);
    if (!r)
        r = gb_model_write_u64(&w, 0, 23, client.notification_epoch);
    if (!r && (s->present & GB_MPD_PLAYER_ERROR))
        r = gb_model_write_text(&w, 0, 24, (struct gb_bytes){s->error.data, s->error.length});
    if (!r) {
        const struct link *command = &client.links[COMMAND];
        r = gb_model_write_u64(
            &w, 0, 25, command->phase == LIVE && command->setup ? command->connection.control : 0);
    }
    if (!r)
        r = gb_model_write_u64(&w, 0, 26, data_connection);
    if (!r &&
        (s->present & (GB_MPD_ELAPSED | GB_MPD_DURATION)) == (GB_MPD_ELAPSED | GB_MPD_DURATION) &&
        s->duration_ns > 0) {
        uint64_t permille = live_elapsed >= s->duration_ns
                                ? 1000u
                                : (uint64_t)(((__uint128_t)live_elapsed * 1000u) / s->duration_ns);
        r = gb_model_write_u64(&w, 0, 27, permille);
    }
    if (!r && f->elapsed_length)
        r = gb_model_write_text(&w, 0, 28, (struct gb_bytes){f->elapsed_text, f->elapsed_length});
    if (!r && f->duration_length)
        r = gb_model_write_text(&w, 0, 29, (struct gb_bytes){f->duration_text, f->duration_length});
    if (!r)
        r = gb_model_write_bool(
            &w, 0, 30, !stale && (s->present & GB_MPD_STATE) && s->state == GB_MPD_PLAYING);
    return r;
}
struct metadata_extent {
    uint32_t song_size, tag_size, song_text, tag_text;
    struct art_view art;
    uint32_t columns;
};
static const char *art_method(uint32_t method)
{
    return method == HAVE_PICTURE ? "readpicture" : method == HAVE_ALBUMART ? "albumart" : "";
}
static int metadata_sizes(const struct gb_mpd_song *s, uint64_t session, bool tags,
                          struct metadata_extent *out)
{
    struct gb_bytes text[] = {song_uri(s), song_title(s, nullptr), gb_mpd_song_tag(s, s->artist),
                              gb_mpd_song_tag(s, s->album)};
    struct metadata_extent extent = {.tag_text = s->text.length};
    if (s->file && s->uri.offset != s->tags[s->file - 1].value.offset)
        extent.tag_text -= s->uri.length; /* The only non-display bytes in the arena. */
    for (unsigned i = 0; i < 4; ++i)
        if (ckd_add(&extent.song_text, extent.song_text, text[i].length))
            return -GB_EOVERFLOW;
    extent.columns = 6;
    if (client.art.grant.capability) {
        extent.columns = sizeof(song_columns) / sizeof(*song_columns);
        extent.art = artwork_for(s, session);
        uint32_t n = (uint32_t)(strlen(art_states[extent.art.state]) +
                                strlen(art_method(extent.art.method)));
        if (ckd_add(&extent.song_text, extent.song_text, n))
            return -GB_EOVERFLOW;
    }
    struct gb_model_image_group group = {client.art.grant.capability, &extent.art.handle, 1};
    int r = gb_model_size_images(song_columns, extent.columns, 1, extent.song_text, &group,
                                 extent.art.handle != 0, &extent.song_size);
    if (!r && tags)
        r = gb_model_size(tag_columns, 2, s->count, extent.tag_text, &extent.tag_size);
    if (!r)
        *out = extent;
    return r;
}
static int write_metadata(const struct gb_mpd_song *s, uint64_t session, uint64_t now,
                          const struct metadata_extent *extent)
{
    uint8_t *bytes;
    struct gb_model_writer w;
    struct gb_write_column fields[sizeof(song_columns) / sizeof(*song_columns)];
    const struct art_view *art = &extent->art;
    struct gb_model_image_group group = {client.art.grant.capability, &art->handle, 1};
    int r = gb_module_model(GB_BYTES_LITERAL("song"), extent->song_size, &bytes);
    if (!r)
        r = gb_model_write_begin_images(&w, bytes, extent->song_size, song_columns, fields,
                                        extent->columns, 1, extent->song_text, &group,
                                        art->handle != 0, now, session);
    if (!r && (s->present & GB_MPD_META_ID))
        r = gb_model_write_u64(&w, 0, 0, s->id);
    bool has_title = false;
    struct gb_bytes text[] = {song_uri(s), song_title(s, &has_title), gb_mpd_song_tag(s, s->artist),
                              gb_mpd_song_tag(s, s->album)};
    bool present[] = {(s->present & GB_MPD_META_URI) != 0, has_title, s->artist != 0,
                      s->album != 0};
    for (unsigned i = 0; !r && i < 4; ++i)
        if (present[i])
            r = gb_model_write_text(&w, 0, i + 1, text[i]);
    if (!r)
        r = gb_model_write_u64(&w, 0, 5, s->invalid_utf8);
    if (!r && art->handle)
        r = gb_model_write_image(&w, 0, 6, 0);
    if (!r && client.art.grant.capability)
        r = gb_model_write_text(&w, 0, 7, literal(art_states[art->state]));
    if (!r && art->method)
        r = gb_model_write_text(&w, 0, 8, literal(art_method(art->method)));
    if (!r && art->error)
        r = gb_model_write_u64(&w, 0, 9, (uint64_t)-(int64_t)art->error);
    if (!r && art->ack)
        r = gb_model_write_u64(&w, 0, 10, art->ack);
    if (!r && art->size)
        r = gb_model_write_u64(&w, 0, 11, art->size);
    if (!extent->tag_size)
        return r;
    if (!r)
        r = gb_module_model(GB_BYTES_LITERAL("tags"), extent->tag_size, &bytes);
    if (!r)
        r = gb_model_write_begin(&w, bytes, extent->tag_size, tag_columns, fields, 2, s->count,
                                 extent->tag_text, now, session);
    for (uint32_t i = 0; !r && i < s->count; ++i) {
        r = gb_model_write_id(&w, i, i);
        if (!r)
            r = gb_model_write_text(&w, i, 0, gb_mpd_song_text(s, s->tags[i].key));
        if (!r)
            r = gb_model_write_text(&w, i, 1, gb_mpd_song_text(s, s->tags[i].value));
    }
    return r;
}
static int write_queue(const struct gb_mpd_queue *q, const struct gb_mpd_status_data *s,
                       uint64_t session, uint64_t now, uint32_t size, uint32_t text)
{
    enum { COLS = sizeof(queue_columns) / sizeof(*queue_columns) };
    uint8_t *bytes;
    int r = gb_module_model(GB_BYTES_LITERAL("queue"), size, &bytes);
    struct gb_model_writer w;
    struct gb_write_column fields[COLS];
    if (!r)
        r = gb_model_write_begin(&w, bytes, size, queue_columns, fields, COLS, q->count, text, now,
                                 session);
    bool have_cur = (s->present & GB_MPD_SONG_ID) != 0;
    for (uint32_t i = 0; !r && i < q->count; ++i) {
        const struct gb_mpd_queue_item *it = &q->items[i];
        struct gb_bytes qtitle = gb_mpd_queue_text(q, it->title);
        r = gb_model_write_id(&w, i, it->position + 1);
        if (!r)
            r = gb_model_write_u64(&w, i, 0, it->position);
        if (!r)
            r = gb_model_write_u64(&w, i, 1, it->song_id);
        if (!r)
            r = gb_model_write_bool(&w, i, 2, have_cur && it->song_id == s->song_id);
        if (!r)
            r = gb_model_write_text(&w, i, 3, gb_mpd_queue_text(q, it->uri));
        if (!r && ((it->present & GB_MPD_QUEUE_TITLE) || qtitle.length))
            r = gb_model_write_text(&w, i, 4, qtitle);
        if (!r && (it->present & GB_MPD_QUEUE_ARTIST))
            r = gb_model_write_text(&w, i, 5, gb_mpd_queue_text(q, it->artist));
        if (!r && (it->present & GB_MPD_QUEUE_ALBUM))
            r = gb_model_write_text(&w, i, 6, gb_mpd_queue_text(q, it->album));
        if (!r && (it->present & GB_MPD_META_DURATION))
            r = gb_model_write_u64(&w, i, 7, it->duration_ns);
    }
    return r;
}
static int outputs_model_size(const struct gb_mpd_outputs *o, uint32_t *size)
{
    enum { COLS = sizeof(output_columns) / sizeof(*output_columns) };
    return gb_model_size(output_columns, COLS, o->count, o->text.length, size);
}
static int write_outputs(const struct gb_mpd_outputs *o, uint64_t session, uint64_t now,
                         uint32_t size)
{
    enum { COLS = sizeof(output_columns) / sizeof(*output_columns) };
    uint8_t *bytes;
    int r = gb_module_model(GB_BYTES_LITERAL("outputs"), size, &bytes);
    struct gb_model_writer w;
    struct gb_write_column fields[COLS];
    if (!r)
        r = gb_model_write_begin(&w, bytes, size, output_columns, fields, COLS, o->count,
                                 o->text.length, now, session);
    for (uint32_t i = 0; !r && i < o->count; ++i) {
        const struct gb_mpd_output_item *it = &o->items[i];
        r = gb_model_write_id(&w, i, it->id + 1);
        if (!r)
            r = gb_model_write_u64(&w, i, 0, it->id);
        if (!r)
            r = gb_model_write_text(&w, i, 1, gb_mpd_outputs_text(o, it->name));
        if (!r && (it->present & GB_MPD_OUT_PLUGIN))
            r = gb_model_write_text(&w, i, 2, gb_mpd_outputs_text(o, it->plugin));
        if (!r)
            r = gb_model_write_bool(&w, i, 3, it->enabled);
    }
    return r;
}
static bool desired_queue_window(const struct gb_mpd_status_data *s, uint64_t *start, uint64_t *end)
{
    if (!client.queue_window || !(client.links[COMMAND].commands & HAVE_PLAYLISTINFO))
        return false;
    if (!s->queue_length) {
        *start = *end = 0;
        return true;
    }
    uint64_t len = s->queue_length, win = client.queue_window;
    if (len <= win) {
        *start = 0;
        *end = len;
        return true;
    }
    uint64_t pos = (s->present & GB_MPD_POSITION) ? s->position : 0;
    uint64_t half = win / 2;
    uint64_t st = pos > half ? pos - half : 0;
    if (st + win > len)
        st = len - win;
    *start = st;
    *end = st + win;
    return true;
}
enum {
    TRANSPORT_PLAYING = 1,
    TRANSPORT_TOGGLE = 2,
    TRANSPORT_PREVIOUS = 4,
    TRANSPORT_NEXT = 8,
    TRANSPORT_SET_VOLUME = 16
};
static struct transport_state current_transport(void)
{
    const struct link *command = &client.links[COMMAND];
    const struct gb_mpd_status_data *s = &client.current_status;
    struct transport_state t = {.session = client.session, .volume = -1};
    if (client.blocked || !client.status_valid || command->phase != LIVE || !command->setup ||
        client.data_session != client.session ||
        client.data_connection != command->connection.control)
        return t;
    t.connection = command->connection.control;
    if (s->present & GB_MPD_VOLUME) {
        t.volume = s->volume;
        if (command->commands & (1u << (GB_MPD_SET_VOLUME + 4)))
            t.flags |= TRANSPORT_SET_VOLUME;
    }
    if (s->present & GB_MPD_STATE) {
        if (s->state == GB_MPD_PLAYING)
            t.flags |= TRANSPORT_PLAYING;
        enum gb_mpd_control_kind toggle = s->state == GB_MPD_STOPPED ? GB_MPD_TOGGLE : GB_MPD_PAUSE;
        if (s->queue_length && (command->commands & (1u << (toggle + 4))))
            t.flags |= TRANSPORT_TOGGLE;
    }
    if (s->queue_length && (command->commands & (1u << (GB_MPD_PREVIOUS + 4))))
        t.flags |= TRANSPORT_PREVIOUS;
    if (s->queue_length && (command->commands & (1u << (GB_MPD_NEXT + 4))))
        t.flags |= TRANSPORT_NEXT;
    return t;
}
static int publish_transport(uint64_t now)
{
    static const struct gb_column_spec columns[] = {
        {GB_BYTES_INITIALIZER("session"), {}, GB_VALUE_U64, false},
        {GB_BYTES_INITIALIZER("connection"), {}, GB_VALUE_U64, false},
        {GB_BYTES_INITIALIZER("volume"), GB_BYTES_INITIALIZER("percent"), GB_VALUE_U64, true},
        {GB_BYTES_INITIALIZER("has_volume"), {}, GB_VALUE_BOOL, false},
        {GB_BYTES_INITIALIZER("playing"), {}, GB_VALUE_BOOL, false},
        {GB_BYTES_INITIALIZER("can_toggle"), {}, GB_VALUE_BOOL, false},
        {GB_BYTES_INITIALIZER("can_previous"), {}, GB_VALUE_BOOL, false},
        {GB_BYTES_INITIALIZER("can_next"), {}, GB_VALUE_BOOL, false},
        {GB_BYTES_INITIALIZER("can_set_volume"), {}, GB_VALUE_BOOL, false},
        {GB_BYTES_INITIALIZER("has_controls"), {}, GB_VALUE_BOOL, false}};
    enum { COUNT = sizeof(columns) / sizeof(*columns) };
    struct transport_state t = current_transport();
    if (client.have_transport && !memcmp(&client.transport, &t, sizeof(t))) {
        client.transport_dirty = false;
        return 0;
    }
    uint32_t size;
    int r = gb_model_size(columns, COUNT, 1, 0, &size);
    if (r)
        return r;
    uint64_t need = (uint64_t)size + GB_RECORD_HEADER + 4 + sizeof("transport") - 1 + 20;
    if (need > gb_module_output_available()) {
        uint64_t fresh =
            (uint64_t)gb_module_output_available() + gb_module_mark().length - GB_PROVIDER_HEADER;
        if (need > fresh)
            return -GB_EMSGSIZE;
        if (client.more_requested)
            return 0;
        r = gb_module_continue(false);
        client.more_requested = client.publication_deferred = !r;
        return r;
    }
    struct gb_module_mark mark = gb_module_mark();
    uint8_t *bytes;
    r = gb_module_model(GB_BYTES_LITERAL("transport"), size, &bytes);
    struct gb_model_writer w;
    struct gb_write_column fields[COUNT];
    if (!r)
        r = gb_model_write_begin(&w, bytes, size, columns, fields, COUNT, 1, 0, now, t.session);
    if (!r)
        r = gb_model_write_u64(&w, 0, 0, t.session);
    if (!r)
        r = gb_model_write_u64(&w, 0, 1, t.connection);
    if (!r && t.volume >= 0)
        r = gb_model_write_u64(&w, 0, 2, (uint64_t)t.volume);
    if (!r)
        r = gb_model_write_bool(&w, 0, 3, t.volume >= 0);
    if (!r)
        r = gb_model_write_bool(&w, 0, 4, t.flags & TRANSPORT_PLAYING);
    if (!r)
        r = gb_model_write_bool(&w, 0, 5, t.flags & TRANSPORT_TOGGLE);
    if (!r)
        r = gb_model_write_bool(&w, 0, 6, t.flags & TRANSPORT_PREVIOUS);
    if (!r)
        r = gb_model_write_bool(&w, 0, 7, t.flags & TRANSPORT_NEXT);
    if (!r)
        r = gb_model_write_bool(&w, 0, 8, t.flags & TRANSPORT_SET_VOLUME);
    if (!r)
        r = gb_model_write_bool(&w, 0, 9,
                                t.flags & (TRANSPORT_TOGGLE | TRANSPORT_PREVIOUS | TRANSPORT_NEXT));
    if (r) {
        gb_module_rollback(mark);
        return r;
    }
    client.transport = t;
    client.have_transport = true;
    client.transport_dirty = false;
    return 0;
}
static int publish_aux(uint64_t now)
{
    if (client.transport_dirty) {
        int r = publish_transport(now);
        if (r || client.transport_dirty)
            return r;
    }
    if (!client.queue_changed && !client.outputs_changed)
        return 0;
    if (client.queue_changed && client.queue_valid) {
        uint32_t qsize, text;
        if (ckd_add(&text, client.queue.text.length, client.queue.fallback_bytes))
            return -GB_EOVERFLOW;
        int r = gb_model_size(queue_columns, sizeof(queue_columns) / sizeof(*queue_columns),
                              client.queue.count, text, &qsize);
        if (r)
            return r;
        uint64_t need = (uint64_t)qsize + 28;
        if (need > gb_module_output_available()) {
            uint64_t fresh = (uint64_t)gb_module_output_available() + gb_module_mark().length -
                             GB_PROVIDER_HEADER;
            if (need <= fresh) {
                if (!client.more_requested) {
                    r = gb_module_continue(false);
                    client.publication_deferred = !r;
                    client.more_requested = !r;
                    return r;
                }
                return 0;
            }
            client.queue_changed = false;
            return 0;
        }
        r = write_queue(&client.queue, &client.current_status, client.queue_session, now, qsize,
                        text);
        if (r)
            return r;
        client.queue_changed = false;
    }
    if (client.outputs_changed && client.outputs_valid) {
        uint32_t osize = 0;
        int r = outputs_model_size(&client.outputs, &osize);
        if (r)
            return r;
        uint64_t need = (uint64_t)osize + 30;
        if (need > gb_module_output_available()) {
            uint64_t fresh = (uint64_t)gb_module_output_available() + gb_module_mark().length -
                             GB_PROVIDER_HEADER;
            if (need <= fresh) {
                if (!client.more_requested) {
                    r = gb_module_continue(false);
                    client.publication_deferred = !r;
                    client.more_requested = !r;
                    return r;
                }
                return 0;
            }
            client.outputs_changed = false;
            return 0;
        }
        r = write_outputs(&client.outputs, client.outputs_session, now, osize);
        if (r)
            return r;
        client.outputs_changed = false;
    }
    return 0;
}
static int publish(uint64_t now)
{
    bool player_changed = client.changed || client.candidate_ready;
    if (!player_changed && !client.art.changed)
        return publish_aux(now);
    bool candidate = client.candidate_ready;
    bool coherent = client.metadata_valid;
    const struct gb_mpd_song empty = {};
    const struct gb_mpd_song *song = client.metadata_valid ? &client.current_song : &empty;
    const struct gb_mpd_status_data *status = &client.current_status;
    enum health health = client.health;
    bool stale = client.stale;
    uint64_t session = client.data_session, data_connection = client.data_connection,
             success = client.last_success;
    bool metadata_changed = !client.status_valid;
    if (candidate) {
        status = &client.last;
        coherent = client.candidate_full
                       ? gb_mpd_snapshot_coherent(&client.first, &client.candidate, &client.last)
                       : client.metadata_valid &&
                             gb_mpd_snapshot_coherent(&client.current_status, &client.current_song,
                                                      &client.last);
        song =
            coherent ? (client.candidate_full ? &client.candidate : &client.current_song) : &empty;
        metadata_changed =
            !client.status_valid || client.metadata_valid != coherent ||
            client.data_session != client.session ||
            (coherent && client.candidate_full && !gb_mpd_song_equal(&client.current_song, song));
        stale = !coherent || (client.dirty & (DIRTY_STATUS | DIRTY_FULL)) ||
                !client.links[NOTIFY].idle_written;
        health = stale ? CONVERGING : HEALTHY;
        session = client.session;
        data_connection = client.links[COMMAND].connection.control;
        if (!stale)
            success = now;
        if (client.art.local_error && client.art.revision != UINT64_MAX) {
            struct gb_bytes old = gb_mpd_song_text(&client.current_song, client.current_song.uri);
            struct gb_bytes uri = gb_mpd_song_text(song, song->uri);
            if (data_connection != client.data_connection || old.length != uri.length ||
                (uri.length && memcmp(old.data, uri.data, uri.length)))
                client.art.local_error = 0;
        }
    }
    struct gb_module_mark mark = gb_module_mark();
    struct player_fields player = {};
    /* Zero extent means no metadata update; even an empty table has an encoded
     * header. Preparation publishes all four size facts together on success. */
    struct metadata_extent metadata = {};
    int r = player_changed ? prepare_player(status, stale, health, now, &player) : 0;
    if (r)
        goto failed;
    uint64_t required = (player_changed ? (uint64_t)player.size + 26 : 0) + 20;
    if (metadata_changed || client.art.changed) {
        r = metadata_sizes(song, session, metadata_changed, &metadata);
        if (r)
            goto failed;
        required += (uint64_t)metadata.song_size + 24;
        if (metadata.tag_size)
            required += (uint64_t)metadata.tag_size + 24;
    }
    if (required > gb_module_output_available()) {
        uint64_t fresh =
            (uint64_t)gb_module_output_available() + gb_module_mark().length - GB_PROVIDER_HEADER;
        if (required <= fresh) {
            if (client.more_requested)
                return 0;
            r = gb_module_continue(false);
            client.publication_deferred = !r;
            client.more_requested = !r;
            return r;
        }
        r = -GB_EMSGSIZE;
        goto failed;
    }
    if (candidate && !stale) {
        client.error = 0;
        client.ack_error = 0;
    }
    if (player_changed)
        r = write_player(status, coherent, stale, &player, session, data_connection, success, now);
    if (r)
        goto failed;
    if (metadata.song_size)
        r = write_metadata(song, session, now, &metadata);
    if (r)
        goto failed;
    if (candidate) {
        struct gb_mpd_status_data previous = client.current_status;
        if (metadata_changed || stale != client.stale || data_connection != client.data_connection)
            client.art.settled = false;
        client.current_status = client.last;
        client.last = previous;
        client.status_valid = true;
        client.metadata_valid = coherent;
        client.data_session = session;
        client.data_connection = data_connection;
        client.last_success = success;
        client.stale = stale;
        client.health = health;
        if (coherent && client.candidate_full) {
            struct gb_mpd_song old = client.current_song;
            client.current_song = client.candidate;
            client.candidate = old;
            gb_mpd_song_reset(&client.candidate);
        }
        if (!coherent)
            client.dirty |= DIRTY_FULL;
        client.snapshot_due = stale ? after(now, client.snapshot_retry) : 0;
        if (!stale) {
            client.error = 0;
            client.ack_error = 0;
            uint64_t w_start = 0, w_end = 0;
            if (desired_queue_window(&client.current_status, &w_start, &w_end)) {
                if (!w_end) {
                    if (!client.queue_valid || client.queue_session != client.data_session ||
                        client.queue.count != 0 ||
                        client.queue.version != client.current_status.queue) {
                        gb_mpd_queue_reset(&client.queue);
                        client.queue.version = client.current_status.queue;
                        client.queue_session = client.data_session;
                        client.queue_valid = true;
                        client.queue_changed = true;
                    }
                } else if (!client.queue_valid || client.queue_session != client.data_session ||
                           client.queue.version != client.current_status.queue ||
                           client.queue.start != w_start || client.queue.end != w_end) {
                    client.dirty |= DIRTY_QUEUE;
                } else {
                    bool prev_has = (client.last.present & GB_MPD_SONG_ID) != 0;
                    bool cur_has = (client.current_status.present & GB_MPD_SONG_ID) != 0;
                    if (prev_has != cur_has ||
                        (cur_has && client.last.song_id != client.current_status.song_id))
                        client.queue_changed = true;
                }
            }
        }
        client.candidate_ready = false;
    }
    client.transport_dirty |= player_changed;
    client.changed = false;
    client.art.changed = false;
    client.publication_deferred = false;
    return publish_aux(now);
failed:
    gb_module_rollback(mark);
    if (!client.status_valid)
        return r;
    block(RESOURCE_LIMIT, r, 0, now);
    gb_mpd_song_destroy(&client.candidate);
    gb_mpd_song_init(&client.candidate, client.response_bytes);
    client.candidate_ready = false;
    r = prepare_player(&client.current_status, true, RESOURCE_LIMIT, now, &player);
    if (!r)
        r = write_player(&client.current_status, client.metadata_valid, true, &player,
                         client.data_session, client.data_connection, client.last_success, now);
    if (!r) {
        client.changed = false;
        client.publication_deferred = false;
        client.transport_dirty = true;
        r = publish_transport(now);
    }
    return r;
}
#endif
