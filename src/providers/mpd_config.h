#ifndef GAYBAR_MPD_CONFIG_H
#define GAYBAR_MPD_CONFIG_H
static int configure(const struct gb_module_call *call)
{
    int r = gb_module_grant(call, GB_BYTES_LITERAL("mpd"), GB_CAP_ENDPOINT, &client.endpoint);
    if (!r)
        r = gb_module_grant(call, GB_BYTES_LITERAL("schedule"), GB_CAP_TIMER, &client.timer);
    if (r)
        return r;
    if (client.endpoint.limit < 2)
        return -GB_ENOSPC;
    r = gb_module_grant(call, GB_BYTES_LITERAL("artwork"), GB_CAP_IMAGE, &client.art.grant);
    if (r == -GB_EPERM)
        client.art.grant = (struct gb_module_grant){};
    else if (r)
        return r;
    else if (!client.art.grant.source || !client.art.grant.limit)
        return -GB_EINVAL;
    r = gb_module_grant(call, GB_BYTES_LITERAL("password"), GB_CAP_SNAPSHOT, &client.password);
    if (r == -GB_EPERM)
        client.password = (struct gb_module_grant){};
    else if (r)
        return r;
    if (client.password.capability &&
        (!client.password.source || !client.password.limit || client.password.limit > UINT32_MAX))
        return -GB_EINVAL;
    client.secret.limit = (uint32_t)client.password.limit;
    client.secret_loaded = !client.password.capability;
    r = gb_module_grant(call, GB_BYTES_LITERAL("frames"), GB_CAP_FRAME, &client.frames.grant);
    if (r == -GB_EPERM)
        client.frames.grant = (struct gb_module_grant){};
    else if (r)
        return r;
    else if (!client.frames.grant.capability || !client.frames.grant.source ||
             client.frames.grant.limit < GB_FRAME_RESULT_HEADER + GB_FRAME_RESULT_BYTES)
        return -GB_EINVAL;
    client.frames.replace = true;
    const struct gb_config *config = gb_module_configuration();
    struct gb_config_value root;
    if (!config || gb_config_get(config, 0, &root) || root.kind != GB_CONFIG_TABLE)
        return -GB_EINVAL;
    for (uint32_t i = 0; i < root.children.count; ++i) {
        uint32_t id = root.children.first + i;
        struct gb_config_value v;
        if (gb_config_get(config, id, &v))
            return -GB_EPROTO;
        if (equal(v.key, "partition")) {
            if (v.kind != GB_CONFIG_STRING || !v.text.length ||
                memchr(v.text.data, 0, v.text.length) || memchr(v.text.data, '\n', v.text.length))
                return -GB_EINVAL;
            client.partition = v.text;
        } else if (equal(v.key, "artwork_source")) {
            if (v.kind != GB_CONFIG_STRING || !client.art.grant.capability)
                return -GB_EINVAL;
            if (equal(v.text, "embedded-first"))
                client.art.policy = EMBEDDED_FIRST;
            else if (equal(v.text, "external-first"))
                client.art.policy = EXTERNAL_FIRST;
            else if (equal(v.text, "embedded"))
                client.art.policy = EMBEDDED_ONLY;
            else if (equal(v.text, "external"))
                client.art.policy = EXTERNAL_ONLY;
            else if (equal(v.text, "local-first"))
                client.art.policy = LOCAL_FIRST;
            else if (equal(v.text, "local"))
                client.art.policy = LOCAL_ONLY;
            else
                return -GB_EINVAL;
        } else if (equal(v.key, "music_directory")) {
            if (v.kind != GB_CONFIG_STRING || !client.art.grant.capability || !v.text.length ||
                v.text.length > 480 || v.text.data[0] != '/' ||
                memchr(v.text.data, 0, v.text.length))
                return -GB_EINVAL;
            for (uint32_t p = 0; p + 2 < v.text.length; ++p)
                if (v.text.data[p] == '/' && v.text.data[p + 1] == '.' &&
                    v.text.data[p + 2] == '.' &&
                    (p + 3 == v.text.length || v.text.data[p + 3] == '/'))
                    return -GB_EINVAL;
            client.art.music_dir = v.text;
        } else if (equal(v.key, "artwork_bytes") || equal(v.key, "artwork_chunk") ||
                   equal(v.key, "artwork_cache_entries")) {
            if (!client.art.grant.capability)
                return -GB_EINVAL;
            uint64_t n;
            if (equal(v.key, "artwork_cache_entries")) {
                if (gb_config_u64(config, id, &n) || !n || n > UINT32_MAX)
                    return -GB_ERANGE;
                client.art.limit = (uint32_t)n;
            } else {
                if (gb_config_size_bytes(config, id, &n) || !n)
                    return -GB_ERANGE;
                if (equal(v.key, "artwork_bytes"))
                    client.art.max_bytes = n;
                else {
                    if (n < 64 || n > UINT32_MAX)
                        return -GB_ERANGE;
                    client.art.chunk.limit = (uint32_t)n;
                }
            }
        } else if (equal(v.key, "response_bytes")) {
            uint64_t n;
            if (gb_config_size_bytes(config, id, &n) || !n || n > UINT32_MAX)
                return -GB_ERANGE;
            client.response_bytes = (uint32_t)n;
        } else if (equal(v.key, "pending_actions")) {
            uint64_t n;
            if (gb_config_u64(config, id, &n) || n > UINT32_MAX ||
                n > SIZE_MAX / sizeof(struct intent))
                return -GB_ERANGE;
            client.action_limit = (uint32_t)n;
        } else if (equal(v.key, "password_trim_newline")) {
            if (v.kind != GB_CONFIG_BOOL)
                return -GB_EINVAL;
            client.trim_password = v.bits != 0;
        } else if (equal(v.key, "outputs")) {
            if (v.kind != GB_CONFIG_BOOL)
                return -GB_EINVAL;
            client.want_outputs = v.bits != 0;
        } else if (equal(v.key, "queue_window")) {
            uint64_t n;
            if (gb_config_u64(config, id, &n) || n > 4096)
                return -GB_ERANGE;
            client.queue_window = (uint32_t)n;
        } else {
            uint64_t *value = equal(v.key, "command_timeout")     ? &client.timeout
                              : equal(v.key, "retry_min")         ? &client.retry_min
                              : equal(v.key, "retry_max")         ? &client.retry_max
                              : equal(v.key, "snapshot_retry")    ? &client.snapshot_retry
                              : equal(v.key, "drift_interval")    ? &client.drift_interval
                              : equal(v.key, "progress_interval") ? &client.progress_interval
                                                                  : nullptr;
            if (!value || gb_config_duration_ns(config, id, value))
                return -GB_EINVAL;
            if (value == &client.progress_interval && *value > INT64_MAX)
                return -GB_ERANGE;
            if (value != &client.drift_interval && value != &client.progress_interval && !*value)
                return -GB_EINVAL;
        }
    }
    if ((client.art.policy == LOCAL_FIRST || client.art.policy == LOCAL_ONLY) &&
        !client.art.music_dir.length)
        return -GB_EINVAL;
    if (client.art.grant.capability && client.art.policy != LOCAL_ONLY && client.endpoint.limit < 3)
        return -GB_ENOSPC;
    if (client.retry_min > client.retry_max)
        return -GB_ERANGE;
    return 0;
}
#endif
