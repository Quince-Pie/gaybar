#ifndef GAYBAR_BROKER_TRANSACTION_H
#define GAYBAR_BROKER_TRANSACTION_H

/* Private implementation included by provider.c. Every phase can suspend with
 * the source frame borrowed. These are work budgets, not input capacity limits
 * or hard bounds on kernel allocation/map/unmap latency. */
/* Staging remains private until an entire named publication passes validation.
 * A stopped/replaced producer can only leave its owned fd, closed at teardown. */
static int stage_model_part(struct gb_provider *p, struct gb_record_view record, uint32_t *quota)
{
    struct transaction *t = &p->transaction;
    if (record.operation || record.payload.length <= 8 || t->publishes_stream)
        return -EPROTO;
    uint32_t total = gb_get_u32(record.payload.data), offset = gb_get_u32(record.payload.data + 4);
    uint32_t length = record.payload.length - 8;
    if (total < GB_MODEL_HEADER || offset > total || length > total - offset)
        return -EPROTO;
    if (!*quota)
        return 0;
    if (!t->part_copied && !offset) {
        if (total > p->limits.model_bytes - p->model_bytes)
            return -EMSGSIZE;
        int fd =
            memfd_create("gaybar-model-stream", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
        if (fd < 0)
            return -errno;
        if (p->model_stream.total)
            close(p->model_stream.fd);
        p->model_stream = (typeof(p->model_stream)){fd, total, 0};
    }
    if (total != p->model_stream.total || offset + t->part_copied != p->model_stream.written)
        return -EPROTO;
    uint32_t remaining = length - t->part_copied;
    uint32_t n = remaining < *quota ? remaining : *quota;
    if (!n)
        return 0;
    ssize_t written;
    do {
        written = write(p->model_stream.fd, record.payload.data + 8 + t->part_copied, n);
    } while (written < 0 && errno == EINTR);
    if (written <= 0)
        return written < 0 ? -errno : -EIO;
    *quota -= (uint32_t)written;
    t->part_copied += (uint32_t)written;
    p->model_stream.written += (uint32_t)written;
    if (t->part_copied != length)
        return 0;
    t->part_copied = 0;
    if (p->model_stream.written == total &&
        fcntl(p->model_stream.fd, F_ADD_SEALS,
              F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL) < 0)
        return -errno;
    return 1;
}
static struct gb_record_view prepared_record(const uint8_t *bytes, uint32_t offset)
{
    const uint8_t *p = bytes + offset;
    return (struct gb_record_view){
        .kind = (enum gb_record_kind)((uint16_t)p[4] | (uint16_t)p[5] << 8),
        .operation = gb_get_u64(p + 8),
        .payload = {p + GB_RECORD_HEADER, gb_get_u32(p) - GB_RECORD_HEADER},
        .source_offset = offset};
}
static struct gb_record_view current_request(const struct gb_provider *p)
{
    const struct init_effects *init = p->init_effects;
    if (init)
        return prepared_record(init->records, init->offset);
    const struct transaction *t = &p->transaction;
    return prepared_record(t->bytes, p->records[t->count - 1 - t->cursor]);
}
static void finish_request(struct gb_provider *p, struct gb_record_view record)
{
    struct init_effects *init = p->init_effects;
    if (init) {
        init->offset += GB_RECORD_HEADER + record.payload.length;
        if (++init->cursor == init->count)
            drop_init_effects(p);
    } else
        ++p->transaction.cursor;
}
static struct gb_bytes update_name(const struct gb_provider *p, uint32_t index)
{
    const uint8_t *named =
        p->transaction.bytes + p->updates[index].record_offset + GB_RECORD_HEADER;
    return (struct gb_bytes){named + 4, gb_get_u32(named)};
}
static uint32_t *ordered_updates(struct gb_provider *p)
{
    return p->transaction.alternate ? p->sort : p->records;
}
static uint32_t *ordered_lcps(struct gb_provider *p)
{
    return p->sort + (size_t)p->sort_capacity * (p->transaction.alternate ? 2u : 1u);
}
/* On completion position is the exact LCP. Equal blocks are charged once;
 * locating a mismatch within a block is also charged. No unbounded memcmp. */
static bool compare_incremental(struct gb_bytes a, struct gb_bytes b, uint32_t *position,
                                uint32_t *credit, int *order)
{
    uint32_t length = a.length < b.length ? a.length : b.length;
    while (*position < length) {
        uint32_t n = length - *position;
        if (n > 64)
            n = 64;
        if (n > *credit / 2)
            n = *credit / 2;
        if (!n)
            return false;
        const uint8_t *x = a.data + *position, *y = b.data + *position;
        int compared = memcmp(x, y, n);
        *credit -= n;
        if (compared) {
            uint32_t i = 0;
            while (x[i] == y[i])
                ++i;
            *credit -= i + 1;
            *position += i;
            *order = compared;
            return true;
        }
        *position += n;
    }
    *order = (a.length > b.length) - (a.length < b.length);
    return true;
}
static void merge_begin(struct transaction *t)
{
    uint32_t left = t->models - t->base;
    if (left > t->width)
        left = t->width;
    t->left = t->base;
    t->middle = t->base + left;
    uint32_t right = t->models - t->middle;
    if (right > t->width)
        right = t->width;
    t->right = t->middle;
    t->end = t->middle + right;
    t->sort_output = t->base;
    t->comparison = t->lcp_left = t->lcp_right = 0;
}
static bool merge_step(struct gb_provider *p, uint32_t *credit)
{
    struct transaction *t = &p->transaction;
    uint32_t *source = ordered_updates(p), *source_lcp = ordered_lcps(p);
    uint32_t *destination = t->alternate ? p->records : p->sort;
    uint32_t *destination_lcp = p->sort + (size_t)p->sort_capacity * (t->alternate ? 1u : 2u);
    bool left;
    uint32_t lcp;
    if (t->left == t->middle) {
        left = false;
        lcp = t->lcp_right;
    } else if (t->right == t->end || t->lcp_left > t->lcp_right) {
        left = true;
        lcp = t->lcp_left;
    } else if (t->lcp_left < t->lcp_right) {
        left = false;
        lcp = t->lcp_right;
    } else {
        /* Both head LCPs are relative to the last emitted string. When unequal,
         * the larger LCP head is smaller without reading either string. Only
         * equal LCPs require new byte work; retain the resulting exact prefix. */
        if (t->comparison < t->lcp_left)
            t->comparison = t->lcp_left;
        int order;
        if (!compare_incremental(update_name(p, source[t->left]), update_name(p, source[t->right]),
                                 &t->comparison, credit, &order))
            return false;
        left = order <= 0;
        lcp = t->lcp_left;
        if (!order)
            t->duplicate = true;
        if (left)
            t->lcp_right = t->comparison;
        else
            t->lcp_left = t->comparison;
        t->comparison = 0;
    }
    destination_lcp[t->sort_output] = t->sort_output == t->base ? 0 : lcp;
    if (left) {
        destination[t->sort_output++] = source[t->left++];
        t->lcp_left = t->left < t->middle ? source_lcp[t->left] : 0;
    } else {
        destination[t->sort_output++] = source[t->right++];
        t->lcp_right = t->right < t->end ? source_lcp[t->right] : 0;
    }
    if (t->sort_output == t->end) {
        t->base = t->end;
        if (t->base == t->models) {
            t->alternate = !t->alternate;
            t->base = 0;
            if (t->width >= t->models - t->width) {
                t->phase = TX_MATCH;
                t->cursor = t->comparison = 0;
                return true;
            }
            t->width *= 2;
        }
        merge_begin(t);
    }
    return true;
}
static int matched(struct gb_provider *p, uint32_t index, uint32_t insertion, bool existing)
{
    struct transaction *t = &p->transaction;
    struct update *u = &p->updates[index];
    u->old_index = existing ? insertion : none;
    u->new_index = insertion + (t->new_count - p->table_count);
    u->identity = existing ? p->tables[insertion].identity : t->new_count;
    if (!existing) {
        if (t->new_count == UINT32_MAX)
            return -EOVERFLOW;
        ++t->new_count;
    }
    ++t->cursor;
    t->base = t->comparison = 0;
    return 0;
}
static int match_step(struct gb_provider *p, uint32_t *credit)
{
    struct transaction *t = &p->transaction;
    uint32_t *order = ordered_updates(p), index = order[t->cursor];
    struct gb_bytes name = update_name(p, index);
    if (!t->base && !t->comparison) {
        if (!p->table_count)
            return matched(p, index, 0, false);
        if (t->cursor) {
            struct gb_bytes previous = update_name(p, order[t->cursor - 1]);
            if (previous.length == name.length && ordered_lcps(p)[t->cursor] == name.length) {
                struct update *prior = &p->updates[order[t->cursor - 1]];
                uint32_t insertion = prior->old_index != none
                                         ? prior->old_index
                                         : prior->new_index - (t->new_count - p->table_count - 1);
                return matched(p, index, insertion, prior->old_index != none);
            }
        }
    }
    uint32_t at = t->base == 0   ? 0
                  : t->base == 1 ? p->table_count - 1
                                 : t->left + (t->right - t->left) / 2;
    const struct table *old = &p->tables[at];
    int comparison;
    if (!compare_incremental((struct gb_bytes){old->name, old->name_length}, name, &t->comparison,
                             credit, &comparison))
        return 0;
    uint32_t common = t->comparison;
    t->comparison = 0;
    if (!comparison)
        return matched(p, index, at, true);
    if (t->base == 0) {
        if (comparison > 0 || p->table_count == 1)
            return matched(p, index, comparison > 0 ? 0 : 1, false);
        t->left = 0;
        t->lcp_left = common;
        t->base = 1;
    } else if (t->base == 1) {
        if (comparison < 0)
            return matched(p, index, p->table_count, false);
        t->right = p->table_count - 1;
        t->lcp_right = common;
        t->base = 2;
    } else if (comparison < 0) {
        t->left = at;
        t->lcp_left = common;
    } else {
        t->right = at;
        t->lcp_right = common;
    }
    if (t->base == 2) {
        if (t->right - t->left == 1)
            return matched(p, index, t->right, false);
        t->comparison = t->lcp_left < t->lcp_right ? t->lcp_left : t->lcp_right;
    }
    return 0;
}
static void transaction_cancel(struct gb_provider *p, int error)
{
    struct transaction *t = &p->transaction;
    if (t->phase == TX_NONE || t->phase == TX_CLEANUP)
        return;
    gb_checkpoint_release(p->checkpoint_candidate);
    p->checkpoint_candidate = nullptr;
    t->error = error;
    /* Once published, old model references still need retirement. Remaining
     * requests are canceled; publication itself is never rolled back. */
    if (t->committed && t->phase == TX_RETIRE)
        return;
    t->phase = TX_CLEANUP;
    t->cursor = 0;
}
static int process_reply(struct gb_provider *p, const struct gb_worker_notice *notice)
{
    if (notice->status)
        return notice->status;
    if (!p->busy || p->transaction.phase != TX_NONE || notice->sequence != p->sequence ||
        notice->records != 1 || notice->length < 4 || notice->has_resource ||
        gb_get_u32(notice->bytes) != notice->length - 4)
        return -EPROTO;
    const uint8_t *bytes = notice->bytes + 4;
    uint32_t length = notice->length - 4;
    struct gb_provider_header header;
    int result = gb_provider_header_read(bytes, length, &header);
    if (result < 0 || header.epoch != p->epoch || header.sequence != p->sequence ||
        header.call != (p->call | GB_PROVIDER_REPLY))
        return -EPROTO;
    struct transaction *t = &p->transaction;
    *t = (struct transaction){.bytes = bytes,
                              .length = length,
                              .count = header.records,
                              .deadline = p->deadline,
                              .position = GB_PROVIDER_HEADER,
                              .action_head = none,
                              .action_tail = none,
                              .phase = TX_SCAN,
                              .new_count = p->table_count};
    if (p->call == GB_PROVIDER_SAVE) {
        struct gb_record_view record;
        result = gb_provider_records_read(bytes, length, &record, 1, &header);
        if (result < 0 || header.records != 1 || record.operation)
            return -EPROTO;
        if (record.kind == GB_COMMAND_ERROR) {
            if (record.payload.length != 8 || (int32_t)gb_get_u32(record.payload.data) >= 0)
                return -EPROTO;
            p->control_status = (int32_t)gb_get_u32(record.payload.data);
            if (p->control_status == -EINPROGRESS)
                p->control_status = -EPROTO;
            t->phase = TX_CLEANUP;
            return 0;
        }
        if (record.kind != GB_COMMAND_STATE)
            return -EPROTO;
        if (record.payload.length > p->checkpoint_limit) {
            p->control_status = -EMSGSIZE;
            t->phase = TX_CLEANUP;
            return 0;
        }
        size_t size;
        if (ckd_add(&size, sizeof(struct gb_checkpoint), record.payload.length))
            result = -EOVERFLOW;
        else if (!(p->checkpoint_candidate = malloc(size)))
            result = -ENOMEM;
        if (result < 0) {
            p->control_status = result;
            t->phase = TX_CLEANUP;
            return 0;
        }
        p->checkpoint_candidate->references = 1;
        p->checkpoint_candidate->length = record.payload.length;
        t->phase = TX_SAVE;
        t->position = GB_PROVIDER_HEADER + GB_RECORD_HEADER;
        return 0;
    }
    void *array = p->records;
    result = reserve(&array, &p->record_capacity, header.records, sizeof(*p->records));
    if (!result)
        p->records = array;
    return result;
}
/* Returns 1 when all transaction work/leases ended, 0 when suspended, or the
 * rejection only after private models and the preparation-input lease retire. */
static int transaction_progress(struct gb_provider *p)
{
    struct transaction *t = &p->transaction;
    uint32_t bytes = provider_turn_bytes;
    for (uint32_t steps = 0; steps < provider_turn_steps && t->phase != TX_NONE; ++steps) {
        int result = 0;
        switch (t->phase) {
        case TX_SCAN: {
            if (t->scanned == t->count) {
                if (p->call == GB_PROVIDER_STEP && !t->compute_report) {
                    result = -EPROTO;
                    break;
                }
                if (t->quiesced &&
                    (t->requests || t->more || t->continuation || t->compute_ceiling)) {
                    result = -EPROTO;
                    break;
                }
                if (t->position != t->length) {
                    result = -EPROTO;
                    break;
                }
                p->reserved = t->requests; /* Release unused invocation credits. */
                /* One publication point for every checked action completion.
                 * A later model failure cannot undo an external outcome.
                 * Failed scans terminate the provider, so no later ordinary
                 * frame can make their unconfirmed sequence appear accepted. */
                if (t->action_head != none) {
                    p->actions[t->action_head].previous = p->action_tail;
                    if (p->action_tail == none)
                        p->action_head = t->action_head;
                    else
                        p->actions[p->action_tail].next = t->action_head;
                    p->action_tail = t->action_tail;
                    p->action_confirmed_sequence = p->sequence;
                    p->action_completed += t->completed_actions;
                }
                t->phase = TX_ALLOCATE;
                break;
            }
            struct gb_record_view record;
            p->fatal_offset = t->position;
            result = gb_provider_record_read(t->bytes, t->length, t->position, &record);
            if (result < 0)
                break;
            if (p->call == GB_PROVIDER_SHUTDOWN) {
                result = -EPROTO;
                break;
            }
            switch (record.kind) {
            case GB_COMMAND_BLOCK: {
                struct gb_block_request request;
                if (!record.operation || gb_block_request_read(&request, record.payload))
                    result = -EPROTO;
                else if (t->requests == p->reserved)
                    result = -ENOSPC;
                else
                    p->records[t->count - 1 - t->requests++] = t->position;
                break;
            }
            case GB_COMMAND_FRAME: {
                struct gb_frame_request request;
                if (!record.operation || gb_frame_request_read(&request, record.payload))
                    result = -EPROTO;
                else if (t->requests == p->reserved)
                    result = -ENOSPC;
                else
                    p->records[t->count - 1 - t->requests++] = t->position;
                break;
            }
            case GB_COMMAND_IMAGE: {
                struct gb_image_request request;
                if (!record.operation || gb_image_request_read(&request, record.payload))
                    result = -EPROTO;
                else if (t->requests == p->reserved)
                    result = -ENOSPC;
                else
                    p->records[t->count - 1 - t->requests++] = t->position;
                break;
            }
            case GB_COMMAND_MODEL_PART:
                result = stage_model_part(p, record, &bytes);
                if (!result)
                    return 0;
                if (result == 1)
                    result = 0;
                break;
            case GB_COMMAND_MODEL_PUBLISH:
                if (!p->model_stream.total || p->model_stream.written != p->model_stream.total ||
                    record.payload.length < 12 ||
                    gb_get_u32(record.payload.data) != record.payload.length - 12 ||
                    gb_get_u32(record.payload.data + record.payload.length - 8) >
                        p->model_stream.total ||
                    gb_get_u32(record.payload.data + record.payload.length - 4) >
                        p->model_stream.total -
                            gb_get_u32(record.payload.data + record.payload.length - 8)) {
                    result = -EPROTO;
                    break;
                }
                t->publishes_stream = true;
                [[fallthrough]];
            case GB_COMMAND_MODEL:
                if (record.operation || record.payload.length < 4 ||
                    !gb_get_u32(record.payload.data) ||
                    gb_get_u32(record.payload.data) > record.payload.length - 4)
                    result = -EPROTO;
                else
                    p->records[t->models++] = t->position;
                break;
            case GB_COMMAND_SNAPSHOT:
            case GB_COMMAND_ASSET_READ:
            case GB_COMMAND_TIMER:
            case GB_COMMAND_CLOCK:
            case GB_COMMAND_CANCEL:
            case GB_COMMAND_STREAM_OPEN:
            case GB_COMMAND_STREAM_READ:
            case GB_COMMAND_STREAM_WRITE:
            case GB_COMMAND_STREAM_CLOSE:
                if (!record.operation ||
                    (record.kind == GB_COMMAND_STREAM_WRITE
                         ? record.payload.length < 8
                         : record.payload.length != (record.kind == GB_COMMAND_ASSET_READ ? 20u
                                                     : record.kind == GB_COMMAND_CLOCK    ? 32u
                                                     : record.kind == GB_COMMAND_TIMER ||
                                                             record.kind == GB_COMMAND_CANCEL ||
                                                             record.kind == GB_COMMAND_STREAM_OPEN
                                                         ? 16u
                                                         : 8u)))
                    result = -EPROTO;
                else if (t->requests == p->reserved)
                    result = -ENOSPC;
                else {
                    p->records[t->count - 1 - t->requests++] = t->position;
                }
                break;
            case GB_COMMAND_QUIESCED:
                if (!p->quiesce_sent || t->quiesced || record.operation ||
                    record.payload.length != 4 || (int32_t)gb_get_u32(record.payload.data) > 0)
                    result = -EPROTO;
                else {
                    t->quiesced = true;
                    t->quiesce_error = (int32_t)gb_get_u32(record.payload.data);
                }
                break;
            case GB_COMMAND_COMPUTE:
                if (!p->compute ||
                    (p->call != GB_PROVIDER_INIT && p->call != GB_PROVIDER_EVENTS &&
                     p->call != GB_PROVIDER_STEP && p->call != GB_PROVIDER_QUIESCE)) {
                    result = -EPERM;
                    break;
                }
                if (t->compute_report || record.operation || record.payload.length != 16) {
                    result = -EPROTO;
                    break;
                }
                t->compute_report = true;
                t->attempts = gb_get_u32(record.payload.data);
                t->compute_ceiling = gb_get_u32(record.payload.data + 4);
                t->compute_wake = gb_get_u64(record.payload.data + 8);
                if (t->attempts > p->compute->offered || (!t->compute_ceiling && t->compute_wake) ||
                    t->compute_wake == UINT64_MAX)
                    result = -EPROTO;
                break;
            case GB_COMMAND_MORE:
                if (record.operation || record.payload.length)
                    result = -EPROTO;
                else
                    t->more = true;
                break;
            case GB_COMMAND_CONTINUE:
                if (t->continuation || record.operation || record.payload.length != 4 ||
                    gb_get_u32(record.payload.data) > 1)
                    result = -EPROTO;
                else
                    t->continuation = true;
                if (!result)
                    t->continuation_credit |= gb_get_u32(record.payload.data) != 0;
                break;
            case GB_COMMAND_ACTION_RESULT: {
                struct action_slot *slot = action_find(p, record.operation);
                struct gb_action_result completion;
                if (!slot || slot->phase != ACTION_OFFERED ||
                    slot->checked_sequence == p->sequence ||
                    gb_action_result_read(&completion, record.payload))
                    result = -EPROTO;
                else {
                    slot->checked_sequence = p->sequence;
                    slot->result = completion;
                    slot->next = none;
                    slot->previous = t->action_tail;
                    uint32_t index = (uint32_t)record.operation - 1;
                    if (t->action_tail == none)
                        t->action_head = index;
                    else
                        p->actions[t->action_tail].next = index;
                    t->action_tail = index;
                    ++t->completed_actions;
                }
                break;
            }
            case GB_COMMAND_ERROR:
                if (record.payload.length != 8 || (int32_t)gb_get_u32(record.payload.data) >= 0 ||
                    (p->call == GB_PROVIDER_RESTORE && (t->count != 1 || record.operation)))
                    result = -EPROTO;
                else {
                    t->reported = (int32_t)gb_get_u32(record.payload.data);
                    if (p->call == GB_PROVIDER_RESTORE && t->reported == -EINPROGRESS)
                        t->reported = -EPROTO;
                }
                break;
            default:
                result = -EPROTO;
                break;
            }
            t->position += GB_RECORD_HEADER + record.payload.length;
            ++t->scanned;
            break;
        }
        case TX_ALLOCATE: {
            void *array = p->updates;
            result = reserve(&array, &p->update_capacity, t->models, sizeof(*p->updates));
            if (result < 0)
                break;
            p->updates = array;
            array = p->sort;
            result = reserve(&array, &p->sort_capacity, t->models > 1 ? t->models : 0,
                             3 * sizeof(*p->sort));
            if (result < 0)
                break;
            p->sort = array;
            array = p->command_status;
            result = reserve(&array, &p->command_capacity, t->requests, sizeof(*p->command_status));
            if (result < 0)
                break;
            p->command_status = array;
            t->phase = TX_INIT;
            break;
        }
        case TX_INIT:
            if (t->initialized < t->models) {
                uint32_t i = t->initialized++;
                p->updates[i] = (struct update){.record_offset = p->records[i], .old_index = none};
                p->records[i] = i;
            } else {
                t->cursor = 0;
                t->phase = TX_AUTHORITY;
            }
            break;
        case TX_AUTHORITY:
            if (t->cursor < t->requests) {
                struct gb_record_view record =
                    prepared_record(t->bytes, p->records[t->count - 1 - t->cursor]);
                uint64_t handle = gb_get_u64(record.payload.data);
                struct gb_service_grant current;
                int r = authority(p, handle, true, &current);
                if (!r && record.kind != GB_COMMAND_CANCEL &&
                    current.kind != gb_request_capability(record.kind))
                    r = -EPERM;
                /* These disjoint records all belong to the validated reply extent. */
                t->request_bytes += GB_RECORD_HEADER + record.payload.length;
                p->command_status[t->cursor++] = r;
            } else if (t->models > 1) {
                t->phase = TX_SORT;
                t->width = 1;
                merge_begin(t);
            } else {
                t->phase = TX_MATCH;
                t->cursor = 0;
            }
            break;
        case TX_SORT:
            if (!merge_step(p, &bytes))
                return 0;
            break;
        case TX_MATCH:
            if (t->cursor < t->models) {
                if (bytes < 2)
                    return 0;
                result = match_step(p, &bytes);
            } else {
                t->phase = TX_PREPARE;
                t->cursor = 0;
            }
            break;
        case TX_PREPARE:
            if (t->prepared == t->models) {
                if (t->duplicate) {
                    result = -EPROTO;
                    break;
                }
                if (t->models && p->revision == UINT64_MAX) {
                    result = -EOVERFLOW;
                    break;
                }
                void *array = p->next_tables;
                result = reserve(&array, &p->next_capacity, t->models ? t->new_count : 0,
                                 sizeof(*p->next_tables));
                if (result < 0)
                    break;
                p->next_tables = array;
                t->phase = TX_BUILD;
                t->cursor = t->old_cursor = t->output = 0;
            } else {
                struct update *u = &p->updates[t->prepared];
                struct gb_record_view record = prepared_record(t->bytes, u->record_offset);
                struct gb_bytes name = update_name(p, t->prepared);
                p->fatal_offset = u->record_offset;
                size_t name_bytes = u->old_index == none ? name.length : 0;
                size_t available = p->limits.model_bytes - p->model_bytes - t->candidate_bytes -
                                   p->model_stream.total;
                if (name_bytes >= available) {
                    result = -EMSGSIZE;
                    break;
                }
                result = record.kind == GB_COMMAND_MODEL_PUBLISH
                             ? gb_model_service_submit_file(
                                   p->preparer, name, p->model_stream.fd,
                                   gb_get_u32(record.payload.data + 4 + name.length),
                                   gb_get_u32(record.payload.data + 8 + name.length),
                                   available - name_bytes, t->deadline, &t->preparation_sequence)
                             : gb_model_service_submit(p->preparer, record.payload,
                                                       available - name_bytes, t->deadline,
                                                       &t->preparation_sequence);
                if (!result)
                    t->phase = TX_WAIT;
            }
            break;
        case TX_WAIT: {
            struct gb_model_service_result prepared;
            result = gb_model_service_next(p->preparer, &prepared);
            if (!result)
                return 0;
            if (result < 0)
                break;
            uint64_t expected = t->preparation_sequence;
            t->preparation_sequence = 0;
            if (prepared.sequence != expected) {
                gb_model_release(prepared.model);
                result = -EPROTO;
                break;
            }
            result = prepared.status;
            struct update *u = &p->updates[t->prepared];
            if (result < 0) {
                p->fatal_offset = u->record_offset + GB_RECORD_HEADER + prepared.error_offset;
                break;
            }
            u->model = prepared.model;
            struct gb_bytes name = update_name(p, t->prepared);
            t->candidate_bytes += gb_model_allocation(u->model);
            if (u->old_index == none) {
                t->candidate_bytes += name.length;
                u->new_name = malloc(name.length);
                if (!u->new_name) {
                    result = -ENOMEM;
                    break;
                }
            } else
                t->retired_bytes += gb_model_allocation(p->tables[u->old_index].model);
            t->copied = 0;
            t->phase = TX_COPY_NAME;
            break;
        }
        case TX_COPY_NAME: {
            struct update *u = &p->updates[t->prepared];
            if (u->new_name) {
                struct gb_bytes name = update_name(p, t->prepared);
                uint32_t n = name.length - t->copied;
                if (n > bytes)
                    n = bytes;
                if (!n && t->copied != name.length)
                    return 0;
                memcpy(u->new_name + t->copied, name.data + t->copied, n);
                t->copied += n;
                bytes -= n;
                if (t->copied != name.length)
                    return 0;
            }
            if (gb_model_image_count(u->model)) {
                t->image_group = t->image_bound = t->image_end = 0;
                t->phase = TX_BIND_IMAGES;
            } else {
                ++t->prepared;
                t->phase = TX_PREPARE;
            }
            break;
        }
        case TX_BIND_IMAGES: {
            struct update *u = &p->updates[t->prepared];
            struct gb_model *model = u->model;
            uint32_t prefix =
                u->record_offset + GB_RECORD_HEADER + 4 + update_name(p, t->prepared).length;
            if (t->image_bound == gb_model_image_count(model)) {
                ++t->prepared;
                t->phase = TX_PREPARE;
                break;
            }
            if (t->image_bound == t->image_end) {
                struct gb_model_image_scope scope;
                result = gb_model_image_group_at(model, t->image_group, &scope);
                if (result)
                    break;
                if (scope.first != t->image_bound) {
                    result = -EPROTO;
                    break;
                }
                p->fatal_offset = prefix + scope.origin;
                struct gb_service_grant current;
                result = authority(p, scope.capability, true, &current);
                if (result)
                    break;
                if (current.kind != GB_CAP_IMAGE) {
                    result = -EPERM;
                    break;
                }
                t->image_capability = scope.capability;
                t->image_end = scope.first + scope.count;
                t->image_cursor = scope.resources;
                t->image_stride = scope.resource_stride;
                t->image_origin = scope.resource_origin;
                ++t->image_group;
            }
            uint64_t resource = gb_get_u64(t->image_cursor);
            p->fatal_offset = prefix + t->image_origin;
            struct gb_pixel_asset *asset;
            result = gb_services_image_capture(p->services, p->epoch, t->image_capability, resource,
                                               &asset);
            if (result)
                break;
            result = gb_model_bind_image(model, t->image_bound, asset, gb_pixel_asset_release);
            if (result) {
                gb_pixel_asset_release(asset);
                break;
            }
            ++t->image_bound;
            if (t->image_bound < t->image_end) {
                t->image_cursor += t->image_stride;
                t->image_origin += t->image_stride;
            }
            break;
        }
        case TX_BUILD:
            if (!t->models || t->output == t->new_count) {
                t->phase = t->models && p->publication_ops ? TX_PUBLICATION : TX_COMMIT;
                break;
            }
            if (t->cursor < t->models) {
                uint32_t index = ordered_updates(p)[t->cursor];
                struct update *u = &p->updates[index];
                if (t->output == u->new_index) {
                    struct gb_bytes name = update_name(p, index);
                    uint8_t *owned_name = u->new_name;
                    if (u->old_index != none) {
                        if (t->old_cursor != u->old_index)
                            abort();
                        owned_name = p->tables[t->old_cursor++].name;
                    }
                    p->next_tables[t->output++] =
                        (struct table){owned_name, name.length, u->identity, u->model};
                    ++t->cursor;
                    break;
                }
            }
            if (t->old_cursor >= p->table_count)
                abort();
            p->next_tables[t->output++] = p->tables[t->old_cursor++];
            break;
        case TX_PUBLICATION:
            p->in_publication = true;
            if (!t->publication) {
                p->fatal_offset = 0; /* Whole-publication admission, not one model. */
                void *transaction = nullptr;
                result = p->publication_ops->begin(p->publication_owner, p->epoch, p->sequence,
                                                   t->models, &transaction);
                if (!result) {
                    if (!transaction)
                        result = -EPROTO;
                    else
                        t->publication = transaction;
                }
            } else if (t->publication_staged < t->models) {
                uint32_t index = t->publication_staged;
                struct update *u = &p->updates[index];
                p->fatal_offset = u->record_offset;
                result = p->publication_ops->stage(
                    t->publication, index, u->identity, update_name(p, index),
                    u->old_index == none ? nullptr : p->tables[u->old_index].model, u->model);
                if (!result)
                    ++t->publication_staged;
            } else
                t->phase = TX_COMMIT;
            p->in_publication = false;
            if (result > 0)
                result = -EPROTO;
            break;
        case TX_COMMIT: {
            if (t->publishes_stream) {
                close(p->model_stream.fd);
                p->model_stream = (typeof(p->model_stream)){};
            }
            p->fatal_offset = 0;
            uint64_t now;
            result = gb_sys_monotonic(&now);
            if (result < 0)
                break;
            if (now >= t->deadline) {
                result = -ETIMEDOUT;
                break;
            }
            if (t->publication) {
                p->in_publication = true;
                result = p->publication_ops->commit(t->publication);
                p->in_publication = false;
                if (result > 0)
                    result = -EPROTO;
                if (result)
                    break;
            }
            if (t->models) {
                struct table *old = p->tables;
                uint32_t old_capacity = p->table_capacity;
                p->tables = p->next_tables;
                p->table_capacity = p->next_capacity;
                p->next_tables = old;
                p->next_capacity = old_capacity;
                p->table_count = t->new_count;
                p->model_bytes = p->model_bytes - t->retired_bytes + t->candidate_bytes;
                ++p->revision;
                p->published = now;
            }
            if (t->models || t->reported)
                p->reported = t->reported;
            p->more |= t->more;
            if (t->compute_report)
                gb_compute_report(p->compute, t->attempts, t->compute_ceiling, t->compute_wake);
            if (t->quiesced) {
                p->quiesced = true;
                p->quiesce_error = t->quiesce_error;
            }
            p->continuation |= t->continuation;
            p->continuation_credit |= t->continuation_credit;
            if (p->call == GB_PROVIDER_RESTORE)
                p->control_status = t->reported;
            if (p->call == GB_PROVIDER_INIT)
                p->initialized = true;
            if (p->call == GB_PROVIDER_SHUTDOWN)
                p->shutdown_sent = true;
            t->committed = true;
            t->cursor = 0;
            t->phase = TX_RETIRE;
            break;
        }
        case TX_RETIRE:
            if (t->cursor < t->models) {
                uint32_t index = t->cursor++;
                struct update *u = &p->updates[index];
                if (t->publication) {
                    p->in_publication = true;
                    p->publication_ops->retire(t->publication, index, true);
                    p->in_publication = false;
                }
                if (u->old_index != none)
                    gb_model_release(p->next_tables[u->old_index].model);
            } else {
                t->cursor = 0;
                if (!t->error && t->requests && p->staging_restore && p->call == GB_PROVIDER_INIT) {
                    size_t size;
                    if (ckd_add(&size, sizeof(struct init_effects), t->request_bytes)) {
                        result = -EOVERFLOW;
                        break;
                    }
                    struct init_effects *init = malloc(size);
                    if (!init) {
                        result = -ENOMEM;
                        break;
                    }
                    *init =
                        (struct init_effects){.status = p->command_status, .count = t->requests};
                    p->init_effects = init;
                    p->command_status = nullptr;
                    p->command_capacity = 0;
                    t->copied = 0;
                    t->phase = TX_BUFFER_INIT;
                } else
                    t->phase = t->error || (p->call == GB_PROVIDER_RESTORE && t->reported)
                                   ? TX_CLEANUP
                                   : TX_REQUESTS;
            }
            break;
        case TX_BUFFER_INIT: {
            struct init_effects *init = p->init_effects;
            uint32_t offset = p->records[t->count - 1 - t->cursor];
            uint32_t length = gb_get_u32(t->bytes + offset);
            uint32_t remaining = length - t->copied;
            uint32_t n = remaining < bytes ? remaining : bytes;
            if (!n)
                return 0;
            memcpy(init->records + init->offset, t->bytes + offset + t->copied, n);
            init->offset += n;
            t->copied += n;
            bytes -= n;
            if (n == remaining) {
                t->copied = 0;
                if (++t->cursor == init->count) {
                    init->offset = 0;
                    init->reserved = t->requests;
                    p->reserved = 0;
                    t->phase = TX_CLEANUP;
                }
            }
            break;
        }
        case TX_REQUESTS:
            if (p->defer_effects && (p->init_effects || t->cursor < t->requests) && !p->stopping) {
                uint64_t now;
                result = gb_sys_monotonic(&now);
                if (!result && now >= t->deadline)
                    result = -ETIMEDOUT;
                if (result)
                    break;
                /* No request has been issued. Frontend preparation has its
                 * own lifetime; retain the unused active processing budget. */
                t->deadline -= now;
                t->parked = true;
                return 0;
            }
            if (p->init_effects || t->cursor < t->requests) {
                struct gb_record_view record = current_request(p);
                uint64_t handle = gb_get_u64(record.payload.data);
                int status = p->init_effects ? p->init_effects->status[p->init_effects->cursor]
                                             : p->command_status[t->cursor];
                if (!status) {
                    switch (record.kind) {
                    case GB_COMMAND_ASSET_READ:
                        status =
                            gb_services_asset_read(p->services, p->epoch, handle, record.operation,
                                                   gb_get_u64(record.payload.data + 8),
                                                   gb_get_u32(record.payload.data + 16));
                        break;
                    case GB_COMMAND_BLOCK: {
                        struct gb_block_request request;
                        if (gb_block_request_read(&request, record.payload))
                            abort();
                        status = gb_services_block_prepare(p->services, p->epoch, record.operation,
                                                           &request);
                        break;
                    }
                    case GB_COMMAND_SNAPSHOT:
                        status =
                            gb_services_snapshot(p->services, p->epoch, handle, record.operation);
                        break;
                    case GB_COMMAND_TIMER:
                        status = gb_services_timer(p->services, p->epoch, handle, record.operation,
                                                   gb_get_u64(record.payload.data + 8));
                        break;
                    case GB_COMMAND_CLOCK:
                        status = gb_services_clock(p->services, p->epoch, handle, record.operation,
                                                   gb_get_u64(record.payload.data + 8),
                                                   gb_get_u64(record.payload.data + 16),
                                                   gb_get_u64(record.payload.data + 24));
                        break;
                    case GB_COMMAND_FRAME: {
                        const uint8_t *data = record.payload.data;
                        const struct gb_frame_request request = {
                            gb_get_u64(data), gb_get_u64(data + 8), gb_get_u64(data + 16),
                            gb_get_u32(data + 24), (enum gb_frame_update)gb_get_u32(data + 28)};
                        status = gb_services_frame_begin(p->services, p->epoch, record.operation,
                                                         p->pacing, &request);
                        break;
                    }
                    case GB_COMMAND_IMAGE: {
                        struct gb_image_request request;
                        if (gb_image_request_read(&request, record.payload))
                            abort();
                        status = gb_services_image_prepare(p->services, p->epoch, record.operation,
                                                           &request);
                        break;
                    }
                    case GB_COMMAND_CANCEL:
                        status = gb_services_cancel_request(p->services, p->epoch, handle,
                                                            record.operation,
                                                            gb_get_u64(record.payload.data + 8));
                        break;
                    case GB_COMMAND_STREAM_OPEN:
                        status = gb_services_stream_open_peer(p->services, p->epoch, handle,
                                                              gb_get_u64(record.payload.data + 8),
                                                              record.operation);
                        break;
                    case GB_COMMAND_STREAM_READ:
                        status = gb_services_stream_read(p->services, p->epoch, handle,
                                                         record.operation);
                        break;
                    case GB_COMMAND_STREAM_CLOSE:
                        status = gb_services_stream_close(p->services, p->epoch, handle,
                                                          record.operation);
                        break;
                    case GB_COMMAND_STREAM_WRITE:
                        status = gb_services_stream_write_prepare(p->services, p->epoch, handle,
                                                                  record.operation,
                                                                  record.payload.length - 8);
                        break;
                    default:
                        abort();
                    }
                }
                if (p->init_effects)
                    --p->init_effects->reserved;
                else
                    --p->reserved;
                if (status < 0 || record.kind == GB_COMMAND_CANCEL)
                    request_event(p, &record, status);
                if (!status &&
                    ((record.kind == GB_COMMAND_STREAM_WRITE && record.payload.length > 8) ||
                     (record.kind == GB_COMMAND_BLOCK && record.payload.length > GB_BLOCK_HEADER) ||
                     (record.kind == GB_COMMAND_FRAME &&
                      record.payload.length > GB_FRAME_REQUEST_HEADER) ||
                     (record.kind == GB_COMMAND_IMAGE &&
                      record.payload.length > GB_IMAGE_REQUEST_HEADER))) {
                    t->copied = 0;
                    t->phase = TX_WRITE;
                } else
                    finish_request(p, record);
            } else {
                t->phase = TX_CLEANUP;
                t->cursor = 0;
            }
            break;
        case TX_WRITE: {
            struct gb_record_view record = current_request(p);
            bool frame = record.kind == GB_COMMAND_FRAME;
            bool image = record.kind == GB_COMMAND_IMAGE;
            bool block = record.kind == GB_COMMAND_BLOCK;
            uint32_t header = frame   ? GB_FRAME_REQUEST_HEADER
                              : image ? GB_IMAGE_REQUEST_HEADER
                              : block ? GB_BLOCK_HEADER
                                      : 8;
            uint32_t remaining = record.payload.length - header - t->copied;
            uint32_t n = remaining < bytes ? remaining : bytes;
            if (frame && n > GB_FRAME_TARGET_BYTES - t->copied % GB_FRAME_TARGET_BYTES)
                n = GB_FRAME_TARGET_BYTES - t->copied % GB_FRAME_TARGET_BYTES;
            if (!n)
                return 0;
            struct gb_bytes fragment = {record.payload.data + header + t->copied, n};
            int copied = block   ? gb_services_block_part(p->services, p->epoch,
                                                          gb_get_u64(record.payload.data),
                                                          record.operation, fragment)
                         : frame ? gb_services_frame_append(p->services, p->epoch,
                                                            gb_get_u64(record.payload.data),
                                                            record.operation, fragment)
                         : image ? gb_services_image_part(p->services, p->epoch,
                                                          gb_get_u64(record.payload.data),
                                                          record.operation, fragment)
                                 : gb_services_stream_write_part(p->services, p->epoch,
                                                                 gb_get_u64(record.payload.data),
                                                                 record.operation, fragment);
            bytes -= n;
            t->copied += n;
            if (copied == -ECANCELED || copied == -ESHUTDOWN || copied == -ESTALE) {
                /* The already accepted operation owns its terminal result. */
                finish_request(p, record);
                t->phase = TX_REQUESTS;
            } else if (copied)
                result = copied;
            else if (n == remaining) {
                finish_request(p, record);
                t->phase = TX_REQUESTS;
            }
            break;
        }
        case TX_SAVE: {
            uint32_t length = t->length - t->position, n = length - t->copied;
            if (n > bytes)
                n = bytes;
            if (n)
                memcpy(p->checkpoint_candidate->data + t->copied,
                       t->bytes + t->position + t->copied, n);
            t->copied += n;
            bytes -= n;
            if (t->copied != length)
                return 0;
            gb_checkpoint_release(p->checkpoint);
            p->checkpoint = p->checkpoint_candidate;
            p->checkpoint_candidate = nullptr;
            p->checkpoint_sequence = p->sequence;
            p->control_status = 0;
            t->phase = TX_CLEANUP;
            break;
        }
        case TX_CLEANUP:
            if (t->preparation_sequence) {
                struct gb_model_service_result prepared;
                result = gb_model_service_next(p->preparer, &prepared);
                if (!result)
                    return 0;
                if (result < 0)
                    return result;
                gb_model_release(prepared.model);
                t->preparation_sequence = 0;
            }
            if (!t->committed && t->cursor < t->initialized) {
                uint32_t index = t->cursor++;
                struct update *u = &p->updates[index];
                if (t->publication && index < t->publication_staged) {
                    p->in_publication = true;
                    p->publication_ops->retire(t->publication, index, false);
                    p->in_publication = false;
                }
                gb_model_release(u->model);
                free(u->new_name);
            } else {
                int error = t->error;
                if (t->publication) {
                    p->in_publication = true;
                    p->publication_ops->finish(t->publication, t->committed);
                    p->in_publication = false;
                }
                p->reserved = 0;
                *t = (struct transaction){};
                if (!error)
                    p->fatal_offset = 0;
                return error ? error : 1;
            }
            break;
        case TX_NONE:
            break;
        }
        if (result < 0)
            transaction_cancel(p, result);
    }
    return 0;
}
#endif
