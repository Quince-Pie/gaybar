#include "glass_ref/owned.h"
#include "glass_ref/plan.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(test)                                                                                \
    do {                                                                                           \
        if (!(test)) {                                                                             \
            fprintf(stderr, "%d: %s\n", __LINE__, #test);                                          \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

static void check_file(const char *name, bool group)
{
    FILE *file = fopen(name, "rb");
    CHECK(file && !fseek(file, 0, SEEK_END));
    long length = ftell(file);
    CHECK(length > 0 && !fseek(file, 0, SEEK_SET));
    size_t size = (size_t)length;
    uint8_t *bytes = malloc(size + 1);
    CHECK(bytes && fread(bytes, 1, size, file) == size && !fclose(file));
    struct gb_glass_plan plan;
    CHECK(!gb_glass_plan_open(&plan, bytes, size));
    CHECK(plan.width == 640 && plan.height == 420 && plan.capture_count && plan.final_count &&
          plan.pyramid.levels);
    CHECK((plan.sdf_count != 0) == group && (plan.key_count != 0) == group);
    struct gb_glass_plan rejected = {};
    uint8_t version = bytes[4];
    bytes[4] = 2;
    CHECK(gb_glass_plan_open(&rejected, bytes, size) == -EPROTONOSUPPORT && !rejected.records);
    bytes[4] = version;
    for (size_t i = 0; i < size; ++i)
        CHECK(gb_glass_plan_open(&rejected, bytes, i) < 0 && !rejected.records);
    CHECK(gb_glass_plan_open(&rejected, bytes, size + 1) < 0 && !rejected.records);
    struct gb_glass_record draw;
    gb_glass_plan_record(&plan, 0, &draw);
    CHECK(draw.count && draw.indices[1] == draw.count * sizeof(uint16_t));
    size_t index_at = (size_t)(plan.arena - bytes) + draw.indices[0];
    uint16_t saved, bad = (uint16_t)(draw.vertices[1] / 48);
    memcpy(&saved, bytes + index_at, sizeof(saved));
    memcpy(bytes + index_at, &bad, sizeof(bad));
    CHECK(gb_glass_plan_open(&rejected, bytes, size) == -EPROTO && !rejected.records);
    memcpy(bytes + index_at, &saved, sizeof(saved));
    size_t shader_at = (size_t)(plan.records - bytes);
    uint32_t short_space = 8;
    size_t transform_size = shader_at + offsetof(struct gb_glass_record, uniforms[3][1]);
    memcpy(bytes + transform_size, &short_space, sizeof(short_space));
    CHECK(gb_glass_plan_open(&rejected, bytes, size) == -EPROTO && !rejected.records);
    memcpy(bytes + transform_size, &draw.uniforms[3][1], sizeof(short_space));
    uint32_t shader = GB_GLASS_SHADER_COUNT;
    memcpy(bytes + shader_at, &shader, sizeof(shader));
    CHECK(gb_glass_plan_open(&rejected, bytes, size) == -EPROTO && !rejected.records);
    memcpy(bytes + shader_at, &draw.shader, sizeof(draw.shader));
    if (group) {
        uint32_t invalid = 0;
        memcpy(bytes + 88 + 4 * sizeof(uint32_t), &invalid, sizeof(invalid));
        CHECK(gb_glass_plan_open(&rejected, bytes, size) == -EPROTO && !rejected.records);
    }
    free(bytes);
}
static void check_empty(const char *name)
{
    FILE *file = fopen(name, "rb");
    uint8_t encoded[88];
    CHECK(file && fread(encoded, 1, sizeof(encoded), file) == sizeof(encoded) &&
          fgetc(file) == EOF && !fclose(file));
    struct gb_glass_plan p;
    CHECK(!gb_glass_plan_open(&p, encoded, sizeof(encoded)) && p.width == 8 && p.height == 4 &&
          !p.capture_count && !p.final_count && !p.arena_size);
    uint8_t input[8 * 4 * 4], output[sizeof(input)];
    for (size_t i = 0; i < sizeof(input); ++i)
        input[i] = (uint8_t)(i * 7);
    struct gb_glass_device *device = nullptr;
    CHECK(!gb_glass_owned_render(&device, encoded, sizeof(encoded), input, output, sizeof(input),
                                 0) &&
          !device && !memcmp(input, output, sizeof(input)));
    encoded[16] = 1;
    CHECK(gb_glass_plan_open(&p, encoded, sizeof(encoded)) == -EPROTO);
}
static void check_foreground(const char *name, bool group)
{
    FILE *f = fopen(name, "rb");
    CHECK(f && !fseek(f, 0, SEEK_END));
    long count = ftell(f);
    CHECK(count > 0 && !fseek(f, 0, SEEK_SET));
    uint8_t *bytes = malloc((size_t)count);
    CHECK(bytes && fread(bytes, 1, (size_t)count, f) == (size_t)count && !fclose(f));
    struct gb_glass_plan p;
    CHECK(!gb_glass_plan_open(&p, bytes, (size_t)count) && p.final_count && !p.capture_count &&
          !p.pyramid.levels && !p.sdf_count && (p.key_count != 0) == group);
    bool face = false, highlight = false;
    for (uint32_t i = p.key_count; i < p.key_count + p.final_count; ++i) {
        struct gb_glass_record r;
        gb_glass_plan_record(&p, i, &r);
        face |= r.shader == GB_GLASS_FACE || r.shader == GB_GLASS_FACE_AA;
        highlight |= r.shader == GB_GLASS_KEY_CORNER || r.shader == GB_GLASS_KEY_EDGE ||
                     r.shader == GB_GLASS_KEY_FROM_MAP;
    }
    CHECK(face && highlight);
    free(bytes);
}
int main(int argc, char **argv)
{
    CHECK(argc == 6);
    check_file(argv[1], false);
    check_file(argv[2], true);
    check_empty(argv[3]);
    check_foreground(argv[4], false);
    check_foreground(argv[5], true);
    puts("Analytic and merged plans passed geometry admission, truncation and invalid-record "
         "checks.");
    return 0;
}
