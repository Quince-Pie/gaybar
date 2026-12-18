/* Count only a complete small object as a witness. Larger files keep the
 * native descriptor-backed loader and its format-specific access pattern. */
static bool check_image_header(struct checked_headers *h, int fd, const struct stat *st,
                               bool may_alias)
{
    enum { COMPLETE_HEADER = 32 * 1024 };
    bool retain = h->multiple || may_alias || st->st_nlink > 1;
    if ((!retain && !h->count) || st->st_size <= 0 || st->st_size > COMPLETE_HEADER)
        return image_header_valid(fd);
    unsigned char bytes[COMPLETE_HEADER];
    size_t length = (size_t)st->st_size;
    if (!header_bytes(fd, bytes, length, 0))
        return false;
    struct gb_content_id key;
    gb_content_memory(bytes, length, &key);
    if (find_header(h, &key)->size)
        return true;
    g_autoptr(VipsSource) source = vips_source_new_from_memory(bytes, length);
    if (!valid_header(source))
        return false;
    if (retain)
        remember_header(h, key);
    return true;
}
