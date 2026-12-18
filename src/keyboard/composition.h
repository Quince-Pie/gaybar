#ifndef GAYBAR_KEYBOARD_COMPOSITION_H
#define GAYBAR_KEYBOARD_COMPOSITION_H
#include "protocol/preedit.h"
struct gb_composition_pool;
struct gb_composition;
struct gb_preedit;
int gb_composition_pool_create(struct gb_composition_pool **out, size_t limit);
void gb_composition_pool_release(struct gb_composition_pool *pool);
size_t gb_composition_used(const struct gb_composition_pool *pool);
void gb_composition_set_limit(struct gb_composition_pool *pool, size_t limit);
bool gb_composition_in_pool(const struct gb_composition *c, const struct gb_composition_pool *pool);
size_t gb_composition_peak(const struct gb_composition_pool *pool);
uint64_t gb_composition_space_revision(const struct gb_composition_pool *pool);
int gb_composition_create(struct gb_composition **out, struct gb_composition_pool *pool);
int gb_composition_create_extra(struct gb_composition **out, struct gb_composition_pool *pool,
                                size_t bytes, void **extra);
void gb_composition_destroy(struct gb_composition **composition);
void gb_composition_reset(struct gb_composition *composition);
/* Last preedit/commit value wins within a done group. A new preedit replaces
 * hints for an earlier preedit in that group. Hints may precede the first string. */
void gb_composition_preedit(struct gb_composition *composition, struct gb_bytes text, int32_t begin,
                            int32_t end);
void gb_composition_commit(struct gb_composition *composition, struct gb_bytes text);
void gb_composition_hint(struct gb_composition *composition, uint32_t start, uint32_t end,
                         uint32_t hint);
void gb_composition_delete(struct gb_composition *composition, uint32_t before, uint32_t after);
struct gb_composition_edit {
    struct gb_preedit *preedit; /* Owned, nullable. */
    struct gb_bytes commit;     /* Apply synchronously or copy before the next pending mutation. */
    int commit_error, preedit_error;
};
/* Consumes pending metadata. A local preedit error cannot suppress an
 * independent valid commit. A terminal never advertises editable surrounding
 * text, so a transaction requiring deletion cannot partially insert text. */
struct gb_composition_edit gb_composition_done(struct gb_composition *composition);
void gb_preedit_acquire(struct gb_preedit *image);
void gb_preedit_release(struct gb_preedit *image);
struct gb_bytes gb_preedit_bytes(const struct gb_preedit *image);
/* Object-local commit serials are never reused. Recreate the resource on
 * exhaustion. A lagging done in the same activation applies content but
 * suspends state feedback until a matching done. */
struct gb_ime_serial {
    uint32_t commits, activation;
    bool feedback;
};
enum gb_ime_request { GB_IME_ENABLE, GB_IME_UPDATE, GB_IME_DISABLE };
int gb_ime_sent(struct gb_ime_serial *s, enum gb_ime_request request);
bool gb_ime_done(struct gb_ime_serial *s, uint32_t serial);
void gb_ime_left(struct gb_ime_serial *s);
#endif
