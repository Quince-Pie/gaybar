#ifndef GAYBAR_MPD_ACTIONS_H
#define GAYBAR_MPD_ACTIONS_H
enum { ACTION_BATCH = 64, ACTION_WIRE_BYTES = ACTION_BATCH * 80 + 64 };
static uint32_t action_index(uint32_t start, uint32_t distance)
{
    /* No overflowing addition, including near a configured u32 capacity. */
    uint32_t tail = client.action_limit - start;
    return distance >= tail ? distance - tail : start + distance;
}
static void complete_intent(struct intent *intent, enum gb_action_outcome outcome, int status,
                            uint64_t detail)
{
    intent->result = (struct gb_action_result){outcome, status, detail};
    intent->state = INTENT_DONE;
}
static bool control_current(const struct gb_mpd_control *control)
{
    const struct link *command = &client.links[COMMAND];
    return !client.blocked && command->phase == LIVE && command->setup &&
           control->session == client.session && control->connection == command->connection.control;
}
static int action_reply(uint64_t operation, enum gb_action_outcome outcome, int error,
                        uint64_t detail)
{
    const struct gb_action_result result = {outcome, error, detail};
    return gb_module_action_result(operation, &result);
}
static int accept_action(const struct gb_record_view *record_, uint64_t now)
{
    struct gb_action action;
    struct gb_mpd_control control;
    int r = gb_module_action_event(record_, &action);
    if (!r)
        r = gb_mpd_control_parse(&action, &control);
    if (r)
        return action_reply(record_->operation, GB_ACTION_NOT_SENT, r, 0);
    if (control.kind == GB_MPD_RECONNECT) {
        const struct link *command = &client.links[COMMAND];
        uint64_t connection =
            command->phase == LIVE && command->setup ? command->connection.control : 0;
        if (control.session != client.session || control.connection != connection)
            return action_reply(record_->operation, GB_ACTION_NOT_SENT, -GB_ESTALE, 0);
        client.blocked = false;
        for (unsigned i = 0; i < LINKS; ++i) {
            stop_link(i, -GB_ECANCELED, now);
            client.links[i].backoff = 0;
            client.links[i].retry_at = now;
        }
        client.health = CONNECTING;
        client.error = 0;
        client.ack_error = 0;
        client.volume_scroll_rem = 0.0;
        invalidate(DIRTY_FULL);
        return action_reply(record_->operation, GB_ACTION_SUCCEEDED, 0, 0);
    }
    if (!control_current(&control))
        return action_reply(record_->operation, GB_ACTION_NOT_SENT, -GB_ESTALE, 0);
    if (!client.action_limit)
        return action_reply(record_->operation, GB_ACTION_NOT_SENT, -GB_ENOTSUP, 0);
    if (control.kind == GB_MPD_TOGGLE) {
        if (!client.status_valid || !(client.current_status.present & GB_MPD_STATE))
            return action_reply(record_->operation, GB_ACTION_NOT_SENT, -GB_ESTALE, 0);
        enum gb_mpd_control_kind req_cmd =
            client.current_status.state == GB_MPD_STOPPED ? GB_MPD_TOGGLE : GB_MPD_PAUSE;
        if (!(client.links[COMMAND].commands & (1u << (req_cmd + 4))))
            return action_reply(record_->operation, GB_ACTION_NOT_SENT, -GB_ENOTSUP, 0);
    } else if (control.kind == GB_MPD_VOLUME_DELTA || control.kind == GB_MPD_VOLUME_SCROLL) {
        if (!client.status_valid)
            return action_reply(record_->operation, GB_ACTION_NOT_SENT, -GB_ESTALE, 0);
        if (!(client.current_status.present & GB_MPD_VOLUME) ||
            !(client.links[COMMAND].commands & (1u << (GB_MPD_SET_VOLUME + 4))))
            return action_reply(record_->operation, GB_ACTION_NOT_SENT, -GB_ENOTSUP, 0);
        if (control.kind == GB_MPD_VOLUME_SCROLL) {
            if (control.scroll_delta == 0.0)
                return action_reply(record_->operation, GB_ACTION_SUCCEEDED, 0, 0);
            if ((client.volume_scroll_rem > 0.0 && control.scroll_delta < 0.0) ||
                (client.volume_scroll_rem < 0.0 && control.scroll_delta > 0.0))
                client.volume_scroll_rem = 0.0;
            double acc = client.volume_scroll_rem + control.scroll_delta;
            double mag = fabs(acc) + 1e-9;
            int64_t whole = mag >= 100.0 ? 100 : (int64_t)mag;
            if (acc < 0.0)
                whole = -whole;
            double rem = acc - (double)whole;
            client.volume_scroll_rem =
                (whole == 100 || whole == -100 || fabs(rem) <= 1e-9) ? 0.0 : rem;
            if (!whole)
                return action_reply(record_->operation, GB_ACTION_SUCCEEDED, 0, 0);
            control.kind = GB_MPD_VOLUME_DELTA;
            control.delta = whole;
        }
    } else if (control.kind == GB_MPD_SEEK_DELTA) {
        if (!client.status_valid ||
            (client.current_status.present & (GB_MPD_SONG_ID | GB_MPD_ELAPSED)) !=
                (GB_MPD_SONG_ID | GB_MPD_ELAPSED) ||
            client.current_status.song_id != control.song_id)
            return action_reply(record_->operation, GB_ACTION_NOT_SENT, -GB_ESTALE, 0);
        if (!(client.links[COMMAND].commands & (1u << (GB_MPD_SEEK_ID + 4))))
            return action_reply(record_->operation, GB_ACTION_NOT_SENT, -GB_ENOTSUP, 0);
    } else if (!(client.links[COMMAND].commands & (1u << (control.kind + 4))))
        return action_reply(record_->operation, GB_ACTION_NOT_SENT, -GB_ENOTSUP, 0);
    if (client.action_count) {
        struct intent *tail =
            &client.actions[action_index(client.action_head, client.action_count - 1)];
        if (tail->state == INTENT_QUEUED && gb_mpd_control_coalesces(&tail->control, &control)) {
            r = action_reply(tail->operation, GB_ACTION_SUPERSEDED, -GB_ECANCELED, 0);
            if (!r) {
                tail->operation = record_->operation;
                gb_mpd_control_merge(&tail->control, &control);
            }
            return r;
        }
    }
    if (client.action_count == client.action_limit)
        return action_reply(record_->operation, GB_ACTION_NOT_SENT, -GB_ENOSPC, 0);
    uint32_t index = action_index(client.action_head, client.action_count++);
    client.actions[index] = (struct intent){
        .operation = record_->operation, .control = control, .state = INTENT_QUEUED};
    return 0;
}
static int flush_actions(void)
{
    for (unsigned n = 0; n < ACTION_BATCH && client.action_count; ++n) {
        struct intent *intent = &client.actions[client.action_head];
        if (intent->state == INTENT_QUEUED && !control_current(&intent->control))
            complete_intent(intent, GB_ACTION_NOT_SENT, -GB_ESTALE, 0);
        if (intent->state != INTENT_DONE || gb_module_output_available() < 52)
            break;
        int r = gb_module_action_result(intent->operation, &intent->result);
        if (r)
            return r;
        client.action_head = action_index(client.action_head, 1);
        --client.action_count;
    }
    return 0;
}
static int prepare_actions(struct link *link, uint64_t now)
{
    link->batch_start = client.action_head;
    link->batch_count = link->batch_done = 0;
    enum gb_mpd_playback run_state = client.current_status.state;
    bool have_state = client.status_valid && (client.current_status.present & GB_MPD_STATE);
    int64_t run_vol = client.current_status.volume;
    bool have_vol = client.status_valid && (client.current_status.present & GB_MPD_VOLUME);
    uint64_t run_elapsed = client.status_valid ? gb_mpd_elapsed(&client.current_status, now) : 0;
    bool have_elapsed = client.status_valid &&
                        (client.current_status.present & (GB_MPD_SONG_ID | GB_MPD_ELAPSED)) ==
                            (GB_MPD_SONG_ID | GB_MPD_ELAPSED);
    uint64_t run_song = client.current_status.song_id;
    int r = 0;
    while (!r && link->batch_count < ACTION_BATCH && link->batch_count < client.action_count) {
        struct intent *intent = &client.actions[action_index(link->batch_start, link->batch_count)];
        if (intent->state != INTENT_QUEUED || !control_current(&intent->control))
            break;
        struct gb_mpd_control resolved = intent->control;
        if (resolved.kind == GB_MPD_TOGGLE) {
            if (!have_state) {
                if (!link->batch_count) {
                    complete_intent(intent, GB_ACTION_NOT_SENT, -GB_ESTALE, 0);
                    return 0;
                }
                break;
            }
            enum gb_mpd_control_kind target_kind = run_state == GB_MPD_PLAYING  ? GB_MPD_PAUSE
                                                   : run_state == GB_MPD_PAUSED ? GB_MPD_RESUME
                                                                                : GB_MPD_TOGGLE;
            if (!(link->commands & (1u << (target_kind + 4)))) {
                if (!link->batch_count) {
                    complete_intent(intent, GB_ACTION_NOT_SENT, -GB_ENOTSUP, 0);
                    return 0;
                }
                break;
            }
            resolved.kind = target_kind;
            run_state = run_state == GB_MPD_PLAYING ? GB_MPD_PAUSED : GB_MPD_PLAYING;
        } else if (resolved.kind == GB_MPD_VOLUME_DELTA) {
            if (!have_vol) {
                if (!link->batch_count) {
                    complete_intent(intent, GB_ACTION_NOT_SENT, -GB_ENOTSUP, 0);
                    return 0;
                }
                break;
            }
            int64_t nv = run_vol + resolved.delta;
            if (nv < 0)
                nv = 0;
            if (nv > 100)
                nv = 100;
            resolved.kind = GB_MPD_SET_VOLUME;
            resolved.value = (uint64_t)nv;
            run_vol = nv;
        } else if (resolved.kind == GB_MPD_SEEK_DELTA) {
            if (!have_elapsed || resolved.song_id != run_song) {
                if (!link->batch_count) {
                    complete_intent(intent, GB_ACTION_NOT_SENT, -GB_ESTALE, 0);
                    return 0;
                }
                break;
            }
            uint64_t target = run_elapsed;
            if (resolved.delta >= 0) {
                if (ckd_add(&target, run_elapsed, (uint64_t)resolved.delta))
                    target = UINT64_MAX;
            } else {
                uint64_t sub = (uint64_t)(-(resolved.delta + 1)) + 1u;
                target = sub >= run_elapsed ? 0 : run_elapsed - sub;
            }
            if ((client.current_status.present & GB_MPD_DURATION) &&
                target > client.current_status.duration_ns)
                target = client.current_status.duration_ns;
            resolved.kind = GB_MPD_SEEK_ID;
            resolved.value = target;
            run_elapsed = target;
        } else {
            if (resolved.kind == GB_MPD_PAUSE)
                run_state = GB_MPD_PAUSED;
            else if (resolved.kind == GB_MPD_RESUME || resolved.kind == GB_MPD_PLAY_ID) {
                run_state = GB_MPD_PLAYING;
                if (resolved.kind == GB_MPD_PLAY_ID && resolved.song_id != run_song)
                    have_elapsed = false;
            } else if (resolved.kind == GB_MPD_STOP) {
                run_state = GB_MPD_STOPPED;
                have_elapsed = false;
            } else if (resolved.kind == GB_MPD_NEXT || resolved.kind == GB_MPD_PREVIOUS)
                have_elapsed = false;
            else if (resolved.kind == GB_MPD_SET_VOLUME) {
                run_vol = (int64_t)resolved.value;
                have_vol = true;
            } else if (resolved.kind == GB_MPD_SEEK_ID && resolved.song_id == run_song)
                run_elapsed = resolved.value;
        }
        if (link->batch_count == 1) {
            /* One intent uses a plain command. A second inserts the list
             * prefix, moving at most one small command instead of rescanning
             * the complete queue to decide its envelope in advance. */
            static const char prefix[] = "command_list_ok_begin\n";
            uint32_t length;
            if (ckd_add(&length, link->output.length, sizeof(prefix) - 1))
                return -GB_EOVERFLOW;
            r = gb_buffer_reserve(&link->output, length);
            if (r)
                return r;
            uint32_t at = link->resume == DIRECT ? 0 : sizeof(noidle) - 1;
            memmove(link->output.data + at + sizeof(prefix) - 1, link->output.data + at,
                    link->output.length - at);
            memcpy(link->output.data + at, prefix, sizeof(prefix) - 1);
            link->output.length = length;
        }
        r = gb_mpd_control_encode(&link->output, &resolved);
        if (!r) {
            intent->control = resolved;
            intent->state = INTENT_BATCH;
            ++link->batch_count;
        }
    }
    if (!r && !link->batch_count)
        return client.action_count && client.actions[client.action_head].state == INTENT_DONE
                   ? 0
                   : -GB_EPROTO;
    return r || link->batch_count == 1
               ? r
               : gb_mpd_command(&link->output, GB_BYTES_LITERAL("command_list_end"), nullptr, 0);
}
static int action_record(struct link *link, const struct gb_mpd_record *record_)
{
    bool single = record_->kind == GB_MPD_OK && link->batch_count == 1 && !link->batch_done;
    if (record_->kind == GB_MPD_OK && !single)
        return link->batch_done == link->batch_count ? 0 : -GB_EPROTO;
    if ((!single && record_->kind != GB_MPD_LIST_OK && record_->kind != GB_MPD_ACK) ||
        record_->command != link->batch_done || link->batch_done >= link->batch_count)
        return -GB_EPROTO;
    struct intent *intent = &client.actions[action_index(link->batch_start, link->batch_done)];
    if (intent->state != INTENT_BATCH)
        return -GB_EPROTO;
    if (record_->kind == GB_MPD_ACK) {
        struct gb_bytes command = gb_mpd_control_command(intent->control.kind);
        if (!record_->error || record_->key.length != command.length ||
            memcmp(record_->key.data, command.data, command.length))
            return -GB_EPROTO;
        client.ack_error = record_->error;
        complete_intent(intent, GB_ACTION_FAILED, -GB_EIO, record_->error);
        ++link->batch_done;
        while (link->batch_done < link->batch_count) {
            intent = &client.actions[action_index(link->batch_start, link->batch_done++)];
            if (intent->state != INTENT_BATCH)
                return -GB_EPROTO;
            complete_intent(intent, GB_ACTION_NOT_EXECUTED, -GB_ECANCELED, record_->error);
        }
        invalidate(DIRTY_FULL);
    } else {
        uint8_t domain = gb_mpd_control_has_output(intent->control.kind)
                             ? (DIRTY_STATUS | DIRTY_OUTPUTS)
                         : intent->control.kind >= GB_MPD_SET_VOLUME ? DIRTY_STATUS
                                                                     : DIRTY_FULL;
        if (intent->control.kind == GB_MPD_SET_VOLUME && client.status_valid &&
            intent->control.value <= 100) {
            client.current_status.volume = (uint8_t)intent->control.value;
            client.current_status.present |= GB_MPD_VOLUME;
        }
        complete_intent(intent, GB_ACTION_SUCCEEDED, 0, 0);
        ++link->batch_done;
        invalidate(domain);
    }
    return 0;
}
static void fail_actions(struct link *link)
{
    /* No receive/send result remains outstanding. A command or complete list
     * needs its terminating LF to execute. Earlier list_OK facts remain final. */
    uint32_t prefix = link->resume == DIRECT ? 0 : sizeof(noidle) - 1;
    enum gb_action_outcome outcome = link->written <= prefix               ? GB_ACTION_NOT_SENT
                                     : link->written < link->output.length ? GB_ACTION_NOT_EXECUTED
                                                                           : GB_ACTION_UNKNOWN;
    while (link->batch_done < link->batch_count) {
        struct intent *intent =
            &client.actions[action_index(link->batch_start, link->batch_done++)];
        if (intent->state != INTENT_BATCH)
            abort();
        complete_intent(intent, outcome, link->failure ? link->failure : -GB_ECONNRESET, 0);
    }
}
static int start_actions(uint64_t now)
{
    if (!client.action_count || client.actions[client.action_head].state != INTENT_QUEUED ||
        !control_current(&client.actions[client.action_head].control))
        return 0;
    if (client.refresh_after_actions && client.links[NOTIFY].idle_written &&
        (client.dirty & (DIRTY_STATUS | DIRTY_FULL)))
        return 0;
    int r = begin_query(&client.links[COMMAND], ACTIONS, now);
    return r ? r : 1;
}
static bool actions_runnable(void)
{
    if (!client.action_count)
        return false;
    const struct intent *intent = &client.actions[client.action_head];
    if (intent->state == INTENT_DONE)
        return true;
    if (intent->state != INTENT_QUEUED)
        return false;
    if (!control_current(&intent->control))
        return true;
    return available(&client.links[COMMAND]) && !client.candidate_ready &&
           !(client.refresh_after_actions && client.links[NOTIFY].idle_written &&
             (client.dirty & (DIRTY_STATUS | DIRTY_FULL)));
}
#endif
