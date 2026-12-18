#ifndef GAYBAR_MPD_FRAME_H
#define GAYBAR_MPD_FRAME_H
/* Optional visible-view progress advancement via GB_CAP_FRAME on canonical
 * table 0 ("player"). Produces strictly zero wakeups when paused, stopped,
 * stale, at end-of-track, or when every subscribed output is unmapped/occluded,
 * and reconciles status on CLOCK_BOOTTIME - CLOCK_MONOTONIC suspend gaps. */
static bool mpd_frame_progress_active(uint64_t now)
{
    if (!client.frames.grant.capability || client.blocked || client.stale || !client.status_valid)
        return false;
    const struct gb_mpd_status_data *s = &client.current_status;
    if ((s->present & (GB_MPD_STATE | GB_MPD_ELAPSED)) != (GB_MPD_STATE | GB_MPD_ELAPSED) ||
        s->state != GB_MPD_PLAYING)
        return false;
    if (s->present & GB_MPD_DURATION) {
        if (!s->duration_ns || gb_mpd_elapsed(s, now) >= s->duration_ns)
            return false;
    }
    return true;
}
static void mpd_frame_desired(uint64_t now, bool *want_out, uint64_t *deadline_out,
                              uint64_t *gen_out)
{
    if (!mpd_frame_progress_active(now)) {
        *want_out = false;
        *deadline_out = GB_FRAME_DROP;
        *gen_out = client.frames.have_obs ? client.frames.obs.generation : 0;
        return;
    }
    *want_out = true;
    if (!client.frames.have_obs) {
        *deadline_out = 0;
        *gen_out = 0;
        return;
    }
    *gen_out = client.frames.obs.generation;
    if (!client.progress_interval) {
        *deadline_out = 0;
        return;
    }
    const struct gb_mpd_status_data *s = &client.current_status;
    uint64_t ref_mono =
        now > client.frames.obs.monotonic_after ? now : client.frames.obs.monotonic_after;
    uint64_t cur_el = gb_mpd_elapsed(s, ref_mono);
    uint64_t step = client.progress_interval - (cur_el % client.progress_interval);
    if ((s->present & GB_MPD_DURATION) && cur_el < s->duration_ns && step > s->duration_ns - cur_el)
        step = s->duration_ns - cur_el;
    uint64_t mono_delta = ref_mono - client.frames.obs.monotonic_after;
    uint64_t delay = 0, rt_due = 0;
    if (ckd_add(&delay, mono_delta, step) || ckd_add(&rt_due, client.frames.obs.realtime, delay) ||
        rt_due > INT64_MAX)
        rt_due = INT64_MAX;
    if (!rt_due)
        rt_due = 1;
    *deadline_out = rt_due;
}
static bool mpd_frame_want(uint64_t now)
{
    struct mpd_frames *f = &client.frames;
    if (!f->grant.capability)
        return false;
    if (f->cancel_target) {
        if (f->pending || f->cancel_op)
            return false;
        f->cancel_target = 0;
    }
    bool want = false;
    uint64_t deadline = GB_FRAME_DROP, gen = 0;
    mpd_frame_desired(now, &want, &deadline, &gen);
    if (want != f->armed ||
        (want && (!f->cookie || deadline != f->armed_deadline || gen != f->sent_generation)))
        f->dirty = true;
    else if (!want && !f->armed)
        f->dirty = false;
    if (f->pending)
        return f->dirty;
    return f->dirty || (f->started && f->armed);
}
static int mpd_frame_emit(uint64_t now)
{
    struct mpd_frames *f = &client.frames;
    if (!mpd_frame_want(now))
        return 0;
    bool cancel = f->pending != 0;
    uint32_t need =
        GB_RECORD_HEADER + (cancel ? 16u : GB_FRAME_REQUEST_HEADER + GB_FRAME_TARGET_BYTES) + 20u;
    if (gb_module_output_available() < need)
        return -GB_EAGAIN;
    uint64_t id = next_id();
    if (!id)
        return -GB_EOVERFLOW;
    if (cancel) {
        int r = gb_module_cancel(f->grant.capability, id, f->pending);
        if (!r) {
            f->cancel_op = id;
            f->cancel_target = f->pending;
        }
        return r ? r : 1;
    }
    bool want = false;
    uint64_t deadline = GB_FRAME_DROP, gen = 0;
    mpd_frame_desired(now, &want, &deadline, &gen);
    bool send_target = f->dirty || !f->started;
    struct gb_frame_target target = {
        .table = 0, .tag = 0, .cookie = want ? id : 0, .deadline = want ? deadline : GB_FRAME_DROP};
    int r = gb_module_frame(f->grant.capability, id, f->grant.source, gen,
                            f->replace ? GB_FRAME_REPLACE : GB_FRAME_PATCH,
                            send_target ? &target : nullptr, send_target ? 1u : 0u);
    if (!r) {
        f->pending = id;
        f->sent_generation = gen;
        if (send_target) {
            f->armed = want;
            f->cookie = want ? id : 0;
            f->armed_deadline = want ? deadline : 0;
        }
        f->dirty = false;
        f->replace = false;
        f->started = true;
    }
    return r ? r : 1;
}
static int mpd_frame_event(const struct gb_record_view *rec, uint64_t *now_io)
{
    struct mpd_frames *f = &client.frames;
    struct gb_module_frame_result res;
    int r = gb_module_frame_event(rec, &res);
    if (r)
        return r;
    if (!f->grant.capability || !f->pending || res.operation != f->pending ||
        res.capability != f->grant.capability || (!res.status && res.source != f->grant.source))
        return -GB_EPROTO;
    f->pending = 0;
    f->dirty = true;
    if (res.status == -GB_ECANCELED && res.operation == f->cancel_target)
        return 0;
    if (res.status)
        return res.status;
    if (res.batch.count != 1)
        return -GB_EPROTO;
    struct gb_frame_result_entry entry;
    r = gb_frame_result_entry(&res.batch, 0, &entry);
    if (r || entry.table != 0 || entry.tag != 0)
        return r ? r : -GB_EPROTO;
    if (entry.status && entry.status != -GB_ESTALE)
        return entry.status;
    const struct gb_clock_observation *obs = &res.batch.observation;
    bool suspended = false;
    if (f->have_obs) {
        const struct gb_clock_observation *prev = &f->obs;
        if (obs->boottime >= obs->monotonic_after && prev->boottime >= prev->monotonic_before) {
            uint64_t boot_off_now = obs->boottime - obs->monotonic_after;
            uint64_t boot_off_prev = prev->boottime - prev->monotonic_before;
            if (boot_off_now > boot_off_prev + 1'000'000)
                suspended = true;
        }
    }
    f->obs = *obs;
    f->have_obs = true;
    if (obs->monotonic_after > *now_io)
        *now_io = obs->monotonic_after;
    if (entry.cookie && entry.cookie == f->cookie)
        f->cookie = 0;
    if (suspended && !client.blocked && client.links[COMMAND].phase == LIVE &&
        client.links[COMMAND].setup) {
        invalidate(DIRTY_STATUS);
        return 0;
    }
    if (!entry.status && mpd_frame_progress_active(*now_io))
        client.changed = true;
    return 0;
}
#endif
