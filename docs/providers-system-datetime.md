# System (`cpu`, `memory`) and `datetime` providers

Bundled system and calendar providers execute inside WAMR (`ABI 15`) using bounded `snapshot`, `timer`, `clock`, `frame` and `bar.calendar` capabilities (`src/providers/cpu.c`, `src/providers/memory.c`, `src/providers/datetime.c`, `src/civil/`).

## `cpu.wasm` and `memory.wasm` (`src/providers/stats.c`, `sampled.c`)

Both modules consume a `stats` (`snapshot`) grant, a `schedule` (`timer`) grant, and `bar.monotonic_ns`, maintaining at most one read and one absolute monotonic timer in flight and preserving `.save`/`.restore` state (`CPS2`, `MPS2`) across reloads:

- **`cpu.wasm` (`/proc/stat`)**: Parses Linux's 10-counter CPU schema across arbitrary sparse CPU IDs (`row 0` = aggregate, `row N+1` = `cpuN`, zero fixed CPU-count cap). Computes exact wide delta sums (excluding `guest`/`guest_nice`, already included in `user`/`nice`) into `cpu` (`busy`, `busy_with_iowait`, raw/delta counters, `elapsed_ns`, `last_seen_ns`, `last_success_ns`, `stale`, `error`, plus optional `cpu_history` and PSI `pressure`). First observations have no prior interval and publish nullable `busy` so bindings render fallback `"—"` cleanly.
- **`memory.wasm` (`/proc/meminfo`)**: Publishes `summary` (`total`, `available`, `used`, nullable swap bytes, `last_success_ns`, `stale`, `error`) and `memory` (all named facts and units, plus optional `memory_history`, PSI `pressure`, and cgroup-v2 `cgroup`) in one atomic transaction without legacy `MemFree + Cached` approximations.

## `datetime.wasm` and bounded ICU 79.1 `bar.calendar` (`src/civil/`, `src/providers/datetime*.h`)

Rather than linking ICU into every Wasm module or polling wall time on a fixed timer, `datetime.wasm` pairs the pure host import `bar.calendar(in, len, out, cap) -> i64` (`GCF1` `32 B` requests / `GCR1` `80 B` replies) with `grants.time` (`clock`), optional `grants.changes` (`clock`), and `grants.frames` (`frame`):

- **Lazy `libgaybar-civil.so` & hard memory caps**: Workers declaring `imports bar.calendar` lower soft/hard `RLIMIT_AS` (`address_space_bytes`) before WAMR initialization, lazily open sibling `libgaybar-civil.so` (pinned ICU 79.1), and install custom ICU allocation hooks enforcing `icu_heap_bytes` (`16 MiB` default; exiting with status `88` on exhaustion before ICU can dereference null).
- **Exact civil boundary forecasting (`src/civil/`)**: Each named format (a named child of the provider’s `config { formats { … } }` block, `pattern`, optional BCP-47 `locale` and IANA `zone`) renders current UTF-8 text on `BEGIN` and searches forward in bounded `ADVANCE` work units to find the **exact next instant** at which the formatted string changes (e.g., next second, minute, midnight, or DST transition).
- **Ambient `/etc/localtime` & `/etc/locale.conf` tracking**: Formats omitting `zone` or `locale` consume host timezone/locale strings delivered by `grants.time` (`timezone=#true locale=#true`). `inotify` watches and `TFD_TIMER_CANCEL_ON_SET` wake `grants.changes` (`GB_CLOCK_CHANGED`), rebuilding affected ICU contexts immediately without polling or `setlocale()`.
- **Compositor-paced `sampling = "frame"` vs `"interval"`**:
  - `"frame"`: Coalesces per-table `SET`/`DROP` plans (`service_frame_plans.h`) so due formats sample only when an output displaying that table is visible and has compositor frame credit; constant or occluded tables issue zero wakeups.
  - `"interval"`: Orders finite deadlines in a contiguous 4-way min-heap floored by `minimum_interval`.

## Interactive 6-week month calendar (`calendar` & `calendar_header`)

Configuring `calendar=#true` or `calendar first_day=locale header_pattern="LLLL yyyy"` publishes two additional `GBM2` tables and enables the `calendar_offset` action (`args delta=-1` or `args delta=1` or `{ offset = 0 }`, preserved across reloads via `GDT2` `.save`/`.restore`):

- **`calendar_header` (row `0`)**: `title` (formatted month/year header) and localized `weekday_0`..`weekday_6` labels.
- **`calendar` (`42` rows)**: Localized day `label`, ISO date metadata, `in_month`, `is_today`, `regular_in_month` (`in_month && !is_today`), and `out_of_month` (`!in_month && !is_today`). The three mutually-exclusive booleans partition all 42 cells so `view calendar_popup` (`size 280 auto`, `height=max-content`) renders a bold `${accent}` pill on `is_today`, a `:hover`-highlighted cell on `regular_in_month`, and a dimmed `opacity = 0.4` cell on `out_of_month` via view-node `when` predicates.
