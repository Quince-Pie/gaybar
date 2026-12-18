#ifndef GAYBAR_TEST_PUBLICATION_PEER_H
#define GAYBAR_TEST_PUBLICATION_PEER_H
#include "../support.h"
#include "broker/configured.h"
#include "broker/model_pacing.h"
#include <string.h>

static const char *const publication_names[] = {"fast", "constant", "empty"};
static struct publication_peer {
    struct gb_pacing registry;
    struct gb_pacing_output outputs[2];
    struct gb_model_subscription subscriptions[3][2];
    struct gb_pacing_capture captures[3][2];
    struct gb_model *models[3];
    uint64_t changes;
} publication_peer;
static void publication_start(void)
{
    CHECK(!gb_pacing_init(&publication_peer.registry, 10000));
    for (unsigned i = 0; i < 2; ++i)
        CHECK(!gb_pacing_output_init(&publication_peer.outputs[i], &publication_peer.registry));
}
static void publication_check(struct gb_configured_module *module)
{
    struct publication_peer *p = &publication_peer;
    for (unsigned i = 0; i < 3; ++i) {
        struct gb_bytes name = {(const uint8_t *)publication_names[i],
                                (uint32_t)strlen(publication_names[i])};
        struct gb_model *model = nullptr;
        int r = gb_configured_get_model(module, name, &model);
        CHECK(!r || r == -ENOENT);
        if (!model) {
            CHECK(!p->models[i]);
            continue;
        }
        bool changed = model != p->models[i];
        for (unsigned j = 0; j < 2; ++j) {
            struct gb_model *captured = nullptr;
            struct gb_pacing_capture token = {};
            r = gb_configured_capture_model(module, name, &p->outputs[j], &p->subscriptions[i][j],
                                            &captured, &token);
            if (r == -ESHUTDOWN) {
                CHECK(!changed && !captured);
                CHECK(gb_model_subscription_acknowledge(&p->subscriptions[i][j],
                                                        p->captures[i][j]) == -ESHUTDOWN);
                continue;
            }
            CHECK(!r && captured == model &&
                  changed == (token.model.version != p->captures[i][j].model.version));
            if (changed && p->captures[i][j].model.epoch)
                CHECK(gb_model_subscription_acknowledge(&p->subscriptions[i][j],
                                                        p->captures[i][j]) == -ESTALE);
            CHECK(!gb_model_subscription_acknowledge(&p->subscriptions[i][j], token));
            p->captures[i][j] = token;
            gb_model_release(captured);
        }
        CHECK(p->captures[i][0].model.version == p->captures[i][1].model.version &&
              p->captures[i][0].model.source == p->captures[i][1].model.source &&
              p->captures[i][0].consumer != p->captures[i][1].consumer);
        p->changes += changed;
        gb_model_release(p->models[i]);
        p->models[i] = model;
    }
}
static void publication_release(void)
{
    for (unsigned i = 0; i < 3; ++i)
        for (unsigned j = 0; j < 2; ++j)
            CHECK(!gb_model_subscription_release(&publication_peer.subscriptions[i][j]));
    CHECK(!publication_peer.registry.sources && !publication_peer.registry.publications);
}
static void publication_stop(void)
{
    CHECK(publication_peer.changes >= 3);
    for (unsigned i = 0; i < 3; ++i)
        gb_model_release(publication_peer.models[i]);
    for (unsigned i = 0; i < 2; ++i)
        CHECK(!gb_pacing_output_close(&publication_peer.outputs[i]) &&
              !gb_pacing_output_finish(&publication_peer.outputs[i]));
    CHECK(!gb_pacing_finish(&publication_peer.registry));
}
#endif
