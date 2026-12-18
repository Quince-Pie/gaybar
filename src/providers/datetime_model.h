#ifndef GAYBAR_PROVIDERS_DATETIME_MODEL_H
#define GAYBAR_PROVIDERS_DATETIME_MODEL_H
enum : uint32_t {
    ERROR,
    ERROR_AT,
    ERROR_DOMAIN,
    ERROR_END,
    ERROR_GENERATION,
    ERROR_PHASE,
    ERROR_STAGE,
    ERROR_START,
    FUTURE,
    GENERATION,
    LIBRARY_ERROR,
    METADATA_ORIGIN,
    SAMPLED_AT,
    STALE,
    TEXT,
    COLUMNS
};
static const struct gb_column_spec columns[COLUMNS] = {
    {GB_BYTES_INITIALIZER("error"), {}, GB_VALUE_U64, false},
    {GB_BYTES_INITIALIZER("error_at"), GB_BYTES_INITIALIZER("ns"), GB_VALUE_U64, true},
    {GB_BYTES_INITIALIZER("error_domain"), {}, GB_VALUE_U64, true},
    {GB_BYTES_INITIALIZER("error_end"), {}, GB_VALUE_U64, true},
    {GB_BYTES_INITIALIZER("error_generation"), {}, GB_VALUE_U64, true},
    {GB_BYTES_INITIALIZER("error_phase"), {}, GB_VALUE_U64, true},
    {GB_BYTES_INITIALIZER("error_stage"), {}, GB_VALUE_U64, true},
    {GB_BYTES_INITIALIZER("error_start"), {}, GB_VALUE_U64, true},
    {GB_BYTES_INITIALIZER("future"), {}, GB_VALUE_BOOL, false},
    {GB_BYTES_INITIALIZER("generation"), {}, GB_VALUE_U64, false},
    {GB_BYTES_INITIALIZER("library_error"), {}, GB_VALUE_TEXT, true},
    {GB_BYTES_INITIALIZER("metadata_origin"), {}, GB_VALUE_U64, true},
    {GB_BYTES_INITIALIZER("sampled_at"), GB_BYTES_INITIALIZER("ns"), GB_VALUE_U64, true},
    {GB_BYTES_INITIALIZER("stale"), {}, GB_VALUE_BOOL, false},
    {GB_BYTES_INITIALIZER("text"), {}, GB_VALUE_TEXT, true}};

enum : uint32_t { GRID_COLUMNS = 14 };
static const struct gb_column_spec grid_columns[GRID_COLUMNS] = {
    {GB_BYTES_INITIALIZER("index"), {}, GB_VALUE_U64, false},
    {GB_BYTES_INITIALIZER("week"), {}, GB_VALUE_U64, false},
    {GB_BYTES_INITIALIZER("weekday"), {}, GB_VALUE_U64, false},
    {GB_BYTES_INITIALIZER("weekday_name"), {}, GB_VALUE_TEXT, false},
    {GB_BYTES_INITIALIZER("year"), {}, GB_VALUE_U64, false},
    {GB_BYTES_INITIALIZER("month"), {}, GB_VALUE_U64, false},
    {GB_BYTES_INITIALIZER("day"), {}, GB_VALUE_U64, false},
    {GB_BYTES_INITIALIZER("in_month"), {}, GB_VALUE_BOOL, false},
    {GB_BYTES_INITIALIZER("is_today"), {}, GB_VALUE_BOOL, false},
    {GB_BYTES_INITIALIZER("is_weekend"), {}, GB_VALUE_BOOL, false},
    {GB_BYTES_INITIALIZER("label"), {}, GB_VALUE_TEXT, false},
    {GB_BYTES_INITIALIZER("date"), {}, GB_VALUE_TEXT, false},
    {GB_BYTES_INITIALIZER("regular_in_month"), {}, GB_VALUE_BOOL, false},
    {GB_BYTES_INITIALIZER("out_of_month"), {}, GB_VALUE_BOOL, false}};

static const struct gb_column_spec grid_header_columns[16] = {
    {GB_BYTES_INITIALIZER("title"), {}, GB_VALUE_TEXT, true},
    {GB_BYTES_INITIALIZER("year"), {}, GB_VALUE_U64, true},
    {GB_BYTES_INITIALIZER("month"), {}, GB_VALUE_U64, true},
    {GB_BYTES_INITIALIZER("month_offset"), {}, GB_VALUE_F64, false},
    {GB_BYTES_INITIALIZER("first_day"), {}, GB_VALUE_U64, true},
    {GB_BYTES_INITIALIZER("weekday_0"), {}, GB_VALUE_TEXT, true},
    {GB_BYTES_INITIALIZER("weekday_1"), {}, GB_VALUE_TEXT, true},
    {GB_BYTES_INITIALIZER("weekday_2"), {}, GB_VALUE_TEXT, true},
    {GB_BYTES_INITIALIZER("weekday_3"), {}, GB_VALUE_TEXT, true},
    {GB_BYTES_INITIALIZER("weekday_4"), {}, GB_VALUE_TEXT, true},
    {GB_BYTES_INITIALIZER("weekday_5"), {}, GB_VALUE_TEXT, true},
    {GB_BYTES_INITIALIZER("weekday_6"), {}, GB_VALUE_TEXT, true},
    {GB_BYTES_INITIALIZER("sampled_at"), GB_BYTES_INITIALIZER("ns"), GB_VALUE_U64, true},
    {GB_BYTES_INITIALIZER("generation"), {}, GB_VALUE_U64, false},
    {GB_BYTES_INITIALIZER("stale"), {}, GB_VALUE_BOOL, false},
    {GB_BYTES_INITIALIZER("error"), {}, GB_VALUE_U64, false}};

static int grid_models_max_size(uint32_t output_bytes, uint32_t *grid_size, uint32_t *hdr_size)
{
    int r = gb_model_size(grid_columns, GRID_COLUMNS, GRID_CELLS, output_bytes * 6, grid_size);
    if (!r)
        r = gb_model_size(grid_header_columns, 16, 1, output_bytes, hdr_size);
    return r;
}

static int picture_model_size(uint32_t text_bytes, uint32_t *size)
{
    return gb_model_size(columns, COLUMNS, 1, text_bytes, size);
}
static struct gb_bytes library_code(int32_t code, uint8_t bytes[11])
{
    uint64_t value = code < 0 ? (uint64_t)(-(int64_t)code) : (uint64_t)code;
    uint32_t at = 11;
    do {
        bytes[--at] = (uint8_t)('0' + value % 10);
        value /= 10;
    } while (value);
    if (code < 0)
        bytes[--at] = '-';
    return (struct gb_bytes){bytes + at, 11 - at};
}
static bool changed(const struct picture *p)
{
    const struct snapshot *a = &p->published, *b = &p->prepared;
    return p->text_changed || a->present != b->present || a->stale != b->stale ||
           a->future != b->future || a->generation != b->generation ||
           !same_error(&a->error, &b->error);
}
static uint16_t grid_u16(const uint8_t *p)
{
    return (uint16_t)p[0] | (uint16_t)((uint16_t)p[1] << 8);
}

static int publish_grid(struct picture *p, uint64_t observed)
{
    struct snapshot *s = &p->prepared;
    struct gb_buffer *raw = p->text_changed ? &p->candidate : &p->current;
    struct gb_bytes title = {};
    struct gb_bytes weekdays[7] = {};
    int32_t hdr_year = 0, hdr_offset = client.month_offset;
    uint32_t hdr_month = 0, hdr_first_dow = 1;
    uint32_t cell_text_bytes = 0, hdr_text_bytes = 0;
    const uint8_t *cell_base = nullptr, *str_cursor = nullptr;

    if (s->present) {
        if (raw->length < GRID_MIN_BYTES || gb_get_u32(raw->data) != GRID_MAGIC)
            return -GB_EPROTO;
        const uint8_t *buf = raw->data;
        hdr_year = (int32_t)gb_get_u32(buf + 4);
        hdr_month = gb_get_u32(buf + 8);
        hdr_offset = (int32_t)gb_get_u32(buf + 12);
        hdr_first_dow = buf[16];
        uint16_t title_len = grid_u16(buf + 20);
        uint32_t cursor = GRID_MIN_BYTES;
        if (title_len > raw->length - cursor)
            return -GB_EPROTO;
        title = (struct gb_bytes){buf + cursor, title_len};
        hdr_text_bytes = title_len;
        cursor += title_len;
        for (unsigned i = 0; i < 7; ++i) {
            uint16_t wlen = grid_u16(buf + 22 + i * 2);
            if (wlen > raw->length - cursor)
                return -GB_EPROTO;
            weekdays[i] = (struct gb_bytes){buf + cursor, wlen};
            hdr_text_bytes += wlen;
            cursor += wlen;
        }
        cell_base = buf + GRID_HEADER_BYTES;
        str_cursor = buf + cursor;
        for (uint32_t i = 0; i < GRID_CELLS; ++i) {
            const uint8_t *cp = cell_base + i * GRID_CELL_BYTES;
            uint16_t llen = grid_u16(cp + 10), dlen = grid_u16(cp + 12);
            if ((uint32_t)llen + dlen > raw->length - cursor)
                return -GB_EPROTO;
            cursor += (uint32_t)llen + dlen;
            cell_text_bytes += (uint32_t)llen + dlen + weekdays[i % 7].length;
        }
        if (cursor != raw->length)
            return -GB_EPROTO;
    }

    uint32_t rows = s->present ? GRID_CELLS : 0, grid_len = 0, hdr_len = 0;
    int r = gb_model_size(grid_columns, GRID_COLUMNS, rows, cell_text_bytes, &grid_len);
    if (!r)
        r = gb_model_size(grid_header_columns, 16, 1, hdr_text_bytes, &hdr_len);
    if (r)
        return r;
    uint8_t *grid_bytes = nullptr, *hdr_bytes = nullptr;
    r = gb_module_model(p->name, grid_len, &grid_bytes);
    if (!r)
        r = gb_module_model(p->secondary_name, hdr_len, &hdr_bytes);
    if (r)
        return r;
    struct gb_model_writer w;
    struct gb_write_column gfields[GRID_COLUMNS];
    r = gb_model_write_begin(&w, grid_bytes, grid_len, grid_columns, gfields, GRID_COLUMNS, rows,
                             cell_text_bytes, observed, client.clock.grants[0].source);
    if (r)
        return r;
    for (uint32_t i = 0; i < rows; ++i) {
        const uint8_t *cp = cell_base + i * GRID_CELL_BYTES;
        int32_t year = (int32_t)gb_get_u32(cp);
        uint16_t month = grid_u16(cp + 4), day = grid_u16(cp + 6);
        uint8_t iso_dow = cp[8], flags = cp[9];
        bool in_month = (flags & 1u) != 0, is_today = (flags & 2u) != 0;
        uint16_t llen = grid_u16(cp + 10), dlen = grid_u16(cp + 12);
        struct gb_bytes lbl = {str_cursor, llen};
        str_cursor += llen;
        struct gb_bytes dt = {str_cursor, dlen};
        str_cursor += dlen;
        r = gb_model_write_id(&w, i, i + 1);
        if (!r)
            r = gb_model_write_u64(&w, i, 0, i);
        if (!r)
            r = gb_model_write_u64(&w, i, 1, i / 7);
        if (!r)
            r = gb_model_write_u64(&w, i, 2, iso_dow);
        if (!r)
            r = gb_model_write_text(&w, i, 3, weekdays[i % 7]);
        if (!r)
            r = gb_model_write_u64(&w, i, 4, year > 0 ? (uint64_t)year : 0);
        if (!r)
            r = gb_model_write_u64(&w, i, 5, month);
        if (!r)
            r = gb_model_write_u64(&w, i, 6, day);
        if (!r)
            r = gb_model_write_bool(&w, i, 7, in_month);
        if (!r)
            r = gb_model_write_bool(&w, i, 8, is_today);
        if (!r)
            r = gb_model_write_bool(&w, i, 9, (flags & 4u) != 0);
        if (!r)
            r = gb_model_write_text(&w, i, 10, lbl);
        if (!r)
            r = gb_model_write_text(&w, i, 11, dt);
        if (!r)
            r = gb_model_write_bool(&w, i, 12, in_month && !is_today);
        if (!r)
            r = gb_model_write_bool(&w, i, 13, !in_month && !is_today);
        if (r)
            return r;
    }

    struct gb_write_column hfields[16];
    r = gb_model_write_begin(&w, hdr_bytes, hdr_len, grid_header_columns, hfields, 16, 1,
                             hdr_text_bytes, observed, client.clock.grants[0].source);
    if (!r)
        r = gb_model_write_id(&w, 0, 0);
    if (!r)
        r = gb_model_write_f64(&w, 0, 3, (double)hdr_offset);
    if (!r)
        r = gb_model_write_u64(&w, 0, 13, s->generation);
    if (!r)
        r = gb_model_write_bool(&w, 0, 14, s->stale);
    if (!r)
        r = gb_model_write_u64(&w, 0, 15, (uint64_t)(-(int64_t)s->error.code));
    if (!r && s->present) {
        r = gb_model_write_text(&w, 0, 0, title);
        if (!r)
            r = gb_model_write_u64(&w, 0, 1, hdr_year > 0 ? (uint64_t)hdr_year : 0);
        if (!r)
            r = gb_model_write_u64(&w, 0, 2, hdr_month);
        if (!r)
            r = gb_model_write_u64(&w, 0, 4, hdr_first_dow);
        for (unsigned k = 0; !r && k < 7; ++k)
            r = gb_model_write_text(&w, 0, 5 + k, weekdays[k]);
        if (!r)
            r = gb_model_write_u64(&w, 0, 12, s->at);
    }
    if (r)
        return r;
    if (p->text_changed) {
        struct gb_buffer old = p->current;
        p->current = p->candidate;
        p->candidate = old;
    }
    p->published = p->prepared;
    p->text_changed = false;
    return 0;
}

static int publish(const uint32_t *indices, uint32_t count, uint64_t observed)
{
    for (uint32_t i = 0; i < count; ++i) {
        struct picture *p = &client.pictures[indices[i]];
        if (!changed(p)) {
            p->prepared = p->published;
            continue;
        }
        if (p->is_grid) {
            int r = publish_grid(p, observed);
            if (r)
                return r;
            continue;
        }
        struct snapshot *s = &p->prepared;
        struct gb_buffer *text = p->text_changed ? &p->candidate : &p->current;
        uint8_t number[11];
        struct gb_bytes library =
            s->error.code ? library_code(s->error.library, number) : (struct gb_bytes){};
        uint32_t text_bytes, length;
        if (ckd_add(&text_bytes, s->present ? text->length : 0, library.length))
            return -GB_EOVERFLOW;
        int r = picture_model_size(text_bytes, &length);
        uint8_t *bytes;
        if (!r)
            r = gb_module_model(p->name, length, &bytes);
        struct gb_model_writer writer;
        struct gb_write_column fields[COLUMNS];
        if (!r)
            r = gb_model_write_begin(&writer, bytes, length, columns, fields, COLUMNS, 1,
                                     text_bytes, observed, client.clock.grants[0].source);
        if (!r)
            r = gb_model_write_u64(&writer, 0, ERROR, (uint64_t)(-(int64_t)s->error.code));
        if (!r)
            r = gb_model_write_u64(&writer, 0, GENERATION, s->generation);
        if (!r)
            r = gb_model_write_bool(&writer, 0, FUTURE, s->future);
        if (!r)
            r = gb_model_write_bool(&writer, 0, STALE, s->stale);
        if (!r && s->present)
            r = gb_model_write_u64(&writer, 0, SAMPLED_AT, s->at);
        if (!r && s->present)
            r = gb_model_write_text(&writer, 0, TEXT, (struct gb_bytes){text->data, text->length});
        if (s->error.code) {
            const uint64_t values[] = {s->error.at,         s->error.domain, s->error.end,
                                       s->error.generation, s->error.phase,  s->error.stage,
                                       s->error.start};
            for (uint32_t field = 0; !r && field < 7; ++field)
                r = gb_model_write_u64(&writer, 0, ERROR_AT + field, values[field]);
            if (!r)
                r = gb_model_write_text(&writer, 0, LIBRARY_ERROR, library);
            if (!r && s->error.origin != UINT32_MAX)
                r = gb_model_write_u64(&writer, 0, METADATA_ORIGIN, s->error.origin);
        }
        if (r)
            return r;
        if (p->text_changed) {
            struct gb_buffer old = p->current;
            p->current = p->candidate;
            p->candidate = old;
        }
        p->published = p->prepared;
        p->text_changed = false;
    }
    return 0;
}
#endif
