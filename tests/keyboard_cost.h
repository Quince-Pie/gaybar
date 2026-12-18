/* Optional qualification mode of the real service test. Batch totals are
 * measured after the last result, including native transport and receipt.
 * Report outside measured intervals. Each invocation uses a fresh process. */
#include <pthread.h>
#include <sys/resource.h>
struct compile_work {
    struct gb_keymap *map;
    const struct keyboard_layout *layout;
};
static void *compile_layout(void *owner)
{
    struct compile_work *w = owner;
    CHECK(!gb_keymap_create(&w->map, "en_US.UTF-8", 65536 - 4 - GB_KEY_REPLY - GB_KEY_RESULT) &&
          !gb_keymap_install(w->map, w->layout->fd, w->layout->extent));
    return nullptr;
}
static uint64_t owner_cpu(void)
{
    struct timespec t;
    CHECK(!clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t));
    return (uint64_t)t.tv_sec * 1000000000 + (uint64_t)t.tv_nsec;
}
static int number_order(const void *p, const void *q)
{
    uint64_t a = *(const uint64_t *)p, b = *(const uint64_t *)q;
    return (a > b) - (a < b);
}
static void measured_input(bool local, struct gb_keymap *map, struct session *s,
                           struct gb_key_device *d, struct origin *origin, unsigned code,
                           unsigned state)
{
    if (!local) {
        key(d, origin, code, state);
        return;
    }
    struct gb_key_input in = {.focus = 1, .code = code, .state = state};
    struct gb_key_result out;
    CHECK(!gb_keymap_translate(map, &in, &out));
    struct gb_key_event e = {.snapshot = snapshot(origin),
                             .seat = 1,
                             .surface = 101,
                             .code = code,
                             .state = state,
                             .received_ns = test_now()};
    CHECK(record(s, &e, &out) == 1);
}
static int keyboard_cost(const char *program, const char *mode)
{
    bool threaded = !strcmp(mode, "threadmap");
    bool local = !strcmp(mode, "inline") || threaded;
    CHECK(local || !strcmp(mode, "worker1") || !strcmp(mode, "worker64"));
    /* The compositor has already serialized the layout in every arm. The
     * application has already created its reactor and keyboard subsystem. */
    CHECK(!setenv("LC_ALL", "en_US.UTF-8", 1));
    struct keyboard_layout layout = keyboard_layout_create("us", "intl");
    struct session s = {};
    open_session(&s, program, !strcmp(mode, "worker1") ? 1 : 64, 65536, 4u << 20);
    struct origin o = {.binding = 1};
    s.current = &o;
    struct gb_keymap *map = nullptr;
    struct gb_key_device *d = nullptr;
    uint64_t start = test_now(), cpu = owner_cpu();
    if (local) {
        struct compile_work w = {.layout = &layout};
        if (threaded) {
            pthread_t tid;
            CHECK(!pthread_create(&tid, nullptr, compile_layout, &w) &&
                  !pthread_join(tid, nullptr));
        } else
            compile_layout(&w);
        map = w.map;
    } else
        d = device(&s, 1, &layout);
    measured_input(local, map, &s, d, &o, KEY_ENTER, GB_KEY_PRESS);
    if (!local)
        drive(&s, 1, false);
    uint64_t cold_cpu = owner_cpu() - cpu, cold = test_now() - start;
    enum { SAMPLES = 257 };
    uint64_t percentiles[2][3], owner[2];
    const unsigned widths[] = {1, 32},
                   codes[] = {KEY_A, KEY_S, KEY_D, KEY_APOSTROPHE, KEY_E, KEY_RIGHT};
    for (size_t w = 0; w < 2; ++w) {
        uint64_t elapsed[SAMPLES], cpu_total = 0;
        for (unsigned i = 0; i < SAMPLES; ++i) {
            unsigned count = widths[w];
            uint64_t goal = s.events + count;
            start = test_now();
            cpu = owner_cpu();
            for (unsigned j = 0; j < count; ++j) {
                unsigned n = i * count + j;
                measured_input(local, map, &s, d, &o, codes[(n / 2) % 6],
                               n % 2 ? GB_KEY_RELEASE : GB_KEY_PRESS);
            }
            if (!local)
                drive(&s, goal, false);
            cpu_total += owner_cpu() - cpu;
            elapsed[i] = test_now() - start;
        }
        qsort(elapsed, SAMPLES, sizeof(*elapsed), number_order);
        percentiles[w][0] = elapsed[128];
        percentiles[w][1] = elapsed[244];
        percentiles[w][2] = elapsed[254];
        owner[w] = cpu_total / SAMPLES;
    }
    start = test_now();
    gb_keymap_destroy(&map);
    gb_key_device_remove(&d);
    close_session(&s);
    uint64_t close_ns = test_now() - start;
    struct rusage self, child;
    CHECK(!getrusage(RUSAGE_SELF, &self) && !getrusage(RUSAGE_CHILDREN, &child) && !o.refs);
    printf("%s\t%llu\t%llu", mode, (unsigned long long)cold, (unsigned long long)cold_cpu);
    for (unsigned w = 0; w < 2; ++w) {
        for (unsigned p = 0; p < 3; ++p)
            printf("\t%llu", (unsigned long long)percentiles[w][p]);
        printf("\t%llu", (unsigned long long)owner[w]);
    }
    printf("\t%llu\t%ld\t%ld\t%016llx\n", (unsigned long long)close_ns, self.ru_maxrss,
           child.ru_maxrss, (unsigned long long)s.digest);
    keyboard_layout_close(&layout);
    return 0;
}
