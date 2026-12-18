/* Comparison control: identical byte validation with direct-mapped replacement. */
enum { HEADER_SLOTS = 16, HEADER_PREFIX = 4096 };
static const uint64_t header_direct = UINT64_C(1) << 63;
struct checked_headers {
    struct gb_content_id slots[HEADER_SLOTS];
    size_t count;
    bool multiple;
};
static struct gb_content_id *direct_slot(struct checked_headers *h, const struct gb_content_id *key)
{
    size_t hash;
    memcpy(&hash, key->bytes, sizeof(hash));
    return h->slots + hash % HEADER_SLOTS;
}
static const struct gb_content_id *find_header(struct checked_headers *h, const struct gb_content_id *key)
{
    static const struct gb_content_id vacant = {};
    const struct gb_content_id *slot = direct_slot(h, key);
    return (slot->size & ~header_direct) == (key->size & ~header_direct) &&
           !memcmp(slot->bytes,key->bytes,sizeof(key->bytes)) ? slot : &vacant;
}
static void remember_header(struct checked_headers *h, struct gb_content_id key)
{
    *direct_slot(h,&key) = key;
    h->count = 1;
}
