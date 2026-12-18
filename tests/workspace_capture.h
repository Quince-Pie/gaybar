/* Capture the shipped layout without adding reference labels or changing its
 * declarations. The separate two-output test supplies the exact pixel oracle. */
static struct {
    uint8_t *rgb;
    size_t bytes;
    unsigned groups, lines;
    int x[8], width, height;
    uint64_t last;
} template_view;
static struct {
    uint64_t hash, last;
} template_other;
static void template_capture(struct server_surface *view, struct wl_shm_buffer *b, bool terminal)
{
    int w = wl_shm_buffer_get_width(b), h = wl_shm_buffer_get_height(b),
        stride = wl_shm_buffer_get_stride(b);
    CHECK(w == 802 && h == 550);
    if (!terminal && !strcmp(view->output->name, "B")) {
        const uint8_t *data = wl_shm_buffer_get_data(b);
        uint64_t hash = UINT64_C(14695981039346656037);
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < 4 * w; ++x)
                hash = (hash ^ data[(size_t)y * (size_t)stride + (unsigned)x]) *
                       UINT64_C(1099511628211);
        template_other.hash = hash;
        template_other.last = test_now();
        return;
    }
    size_t bytes = (size_t)w * (size_t)h * 3;
    if (!template_view.rgb) {
        template_view.rgb = malloc(bytes);
        CHECK(template_view.rgb);
        template_view.bytes = bytes;
        template_view.width = w;
        template_view.height = h;
    }
    const uint8_t *pixels = wl_shm_buffer_get_data(b);
    bool columns[802] = {}, ink_before = false;
    unsigned lines = 0;
    for (int y = 0; y < h; ++y) {
        bool row = false;
        for (int x = 0; x < w; ++x) {
            uint32_t c;
            memcpy(&c, pixels + (size_t)y * (size_t)stride + (size_t)x * 4, 4);
            uint8_t *dest = template_view.rgb + 3 * ((size_t)y * (size_t)w + (size_t)x);
            dest[0] = (uint8_t)(c >> 16);
            dest[1] = (uint8_t)(c >> 8);
            dest[2] = (uint8_t)c;
            if (x < 3 || x > w - 4 || c == expected_background)
                continue;
            if (y >= 4 && y < 25)
                columns[x] = true;
            else if (y >= 30 && y < h - 4)
                row = true;
        }
        if (row && !ink_before)
            ++lines;
        ink_before = row;
    }
    template_view.lines = lines;
    unsigned groups = 0;
    int end = -50, start = -1;
    for (int x = 0; x < w; ++x)
        if (columns[x]) {
            if (x - end > 15) {
                if (groups && groups <= 8)
                    template_view.x[groups - 1] = (start + end) * 256 * 120 / (2 * 150);
                start = x;
                ++groups;
            }
            end = x;
        }
    if (groups && groups <= 8)
        template_view.x[groups - 1] = (start + end) * 256 * 120 / (2 * 150);
    template_view.groups = groups;
    template_view.last = test_now();
}
static void template_pixels(struct server_surface *view, struct wl_shm_buffer *b)
{
    template_capture(view, b, false);
}
static void template_click(struct input_seat *seat, struct server_surface *v, unsigned group)
{
    CHECK(group < template_view.groups && group < 8);
    static bool focused;
    if (!focused) {
        wl_pointer_send_enter(seat->pointer, 29, v->resource, template_view.x[group], 12 * 256);
        focused = true;
    }
    wl_pointer_send_motion(seat->pointer, 30, template_view.x[group], 12 * 256);
    wl_pointer_send_frame(seat->pointer);
    workspace_click(seat, 272);
}
static void save_template(const char *path)
{
    FILE *f = fopen(path, "wxe");
    CHECK(f && template_view.rgb &&
          fprintf(f, "P6\n%d %d\n255\n", template_view.width, template_view.height) > 0 &&
          fwrite(template_view.rgb, 1, template_view.bytes, f) == template_view.bytes &&
          !fclose(f));
}
