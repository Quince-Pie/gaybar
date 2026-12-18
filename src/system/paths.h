#ifndef GAYBAR_SYSTEM_PATHS_H
#define GAYBAR_SYSTEM_PATHS_H

/* Native relative bundle names, beside the actual ELF executable. */
[[nodiscard]] int gb_bundle_path(const char *member, char **path);
/* Resolves an existing read-only bundled regular file (e.g. "workspace/workspace.ext4")
 * inside the executable bundle directory, falling back to ../libexec/gaybar/<member>. */
[[nodiscard]] int gb_bundle_asset_path(const char *member, char **out_path);
/* Private, same-UID $XDG_CACHE_HOME/gaybar/aot or $HOME/.cache/gaybar/aot. */
const char *gb_user_cache_root(bool *append_dot_cache);
[[nodiscard]] int gb_user_aot_cache(void);
/* Private 0700 same-UID runtime directory ($XDG_RUNTIME_DIR/gaybar or /tmp/gaybar-<uid>). */
[[nodiscard]] int gb_user_runtime_dir(char **out_dir);
/* Searches $XDG_CONFIG_HOME/gaybar/config.kdl -> $HOME/.config/gaybar/config.kdl ->
 * $XDG_CONFIG_DIRS/gaybar/config.kdl (/etc/xdg/gaybar/config.kdl).
 * Returns 0 with owned *out_path on match, -ENOENT when absent across all candidates,
 * or negative errno (-EACCES, -EISDIR, -ELOOP) if a candidate exists but is invalid. */
[[nodiscard]] int gb_xdg_config_discover(char **out_path);
/* Returns owned default write path ($XDG_CONFIG_HOME/gaybar/config.kdl or
 * $HOME/.config/gaybar/config.kdl) for 'gaybar init'. */
[[nodiscard]] int gb_xdg_config_write_path(char **out_path);
/* Materializes the built-in zero-config default KDL atomically inside the private
 * 0700 runtime directory and returns its owned path for io_uring openat2 loading. */
[[nodiscard]] int gb_builtin_config_path(char **out_path);

#endif
