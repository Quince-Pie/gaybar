#ifndef GAYBAR_SCENE_TEXT_TARGET_H
#define GAYBAR_SCENE_TEXT_TARGET_H
#include <stdint.h>
struct gb_text_target {
    const void *program;
    uint64_t owner, epoch;
    uint32_t action;
    bool anchored;
    uint8_t purpose;
};
static inline bool gb_text_target_equal(struct gb_text_target a, struct gb_text_target b)
{
    return a.program == b.program && a.owner == b.owner && a.epoch == b.epoch &&
           a.action == b.action;
}
#endif
