/* Driver for scripts/check-kdl-corpus.py. Names and strings are length-delimited
 * UTF-8 and may include NUL, so write them as hexadecimal on one event line. */
#include "config/kdl_reader.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>

static void hex(struct gb_bytes s)
{
    for (uint32_t i = 0; i < s.length; ++i)
        printf("%02x", s.data[i]);
}

static int emit(void *context, enum gb_kdl_event event, const struct gb_kdl_entry *e)
{
    (void)context;
    if (event == GB_KDL_CHILDREN || event == GB_KDL_EOF)
        return 0;
    printf("%d:", (int)event);
    hex(e->name);
    putchar(':');
    hex(e->annotation);
    printf(":%u:", (unsigned)e->value.kind);
    if (e->big_integer || e->value.kind == GB_CONFIG_STRING)
        hex(e->value.text);
    else
        printf("%016" PRIx64, e->value.bits);
    putchar('\n');
    return 0;
}

int main(int argc, char **argv)
{
    if (argc != 2)
        return 2;
    FILE *f = fopen(argv[1], "rb");
    if (!f || fseek(f, 0, SEEK_END))
        return 2;
    long size = ftell(f);
    if (size < 0 || (unsigned long)size > UINT32_MAX || fseek(f, 0, SEEK_SET))
        return 2;
    uint8_t *source = malloc((size_t)size + 1);
    if (!source || fread(source, 1, (size_t)size, f) != (size_t)size || fclose(f))
        return 2;
    struct gb_kdl_memory memory = {.limit = SIZE_MAX};
    struct gb_schema_error error;
    int r = gb_kdl_read((struct gb_bytes){source, (uint32_t)size}, &memory, emit, nullptr, &error);
    free(source);
    if (r < 0)
        fprintf(stderr, "%u..%u %s\n", error.start, error.end, error.message);
    return r < 0;
}
