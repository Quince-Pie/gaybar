# MPD playback, controls, Unix socket discovery and cover art (`mpd.wasm`)

`libexec/gaybar/modules/mpd.wasm` (`src/providers/mpd.c`, `mpd_data.c`, `mpd_control.c`, `mpd_model.h`, `src/protocol/mpd.c`) implements the bar’s MPD client inside WAMR (`ABI 15`) over brokered `stream`, `timer`, optional `snapshot` (`password`), optional `frame` (`frames`), and optional `image-decode` (`artwork`) grants, preserving state across reloads via `MPDS` `.save`/`.restore`.

## Endpoint discovery and Unix socket ergonomics

`mpd kind=stream { config connections=3 }` (`connections = 3` when `artwork` is granted, else `2`) supports three configuration styles without requiring TCP when running a local per-user MPD daemon:

Inside the provider's `grants` block, choose one endpoint.

```kdl
// Discover the endpoint from the environment and standard socket locations.
mpd kind=stream { config connections=3 }

// Explicit alternatives
/- mpd kind=stream { config socket="~/.config/mpd/socket" connections=3 }
/- mpd kind=stream { config host=localhost port=6600 connections=3 }
```

## Multi-connection architecture and coherent publication

The notification connection enters `idle` for playback, queue, mixer, database, partition and output events. Commands and optional artwork use independently authenticated connections pinned to the same endpoint. During quiet periods they enter `idle message` without subscribing to a message channel. MPD suspends its inactivity timeout during idle. To resume, Gaybar sends bare `noidle` and the next command in the same write and consumes the outstanding idle response before that command's response. The original command connection token continues to fence every action. [MPD idle handling](https://github.com/MusicPlayerDaemon/MPD/blob/478eb0a25/src/client/Idle.cxx) · [MPD command dispatch](https://github.com/MusicPlayerDaemon/MPD/blob/478eb0a25/src/client/Process.cxx)

Full snapshots bracket `currentsong` with `status` and validate partition, queue version and length, song ID and position. A repeat of the same ordered tags, original URI and repaired text reuses the song and tags models. A coherent replacement or actual loss of identity still reaches the consumer.

The compact bar binds `song` and `transport`. The popup subscribes to the detailed `player` table for its elapsed and duration readouts. While playing with a visible consumer of `player`, the frame grant advances elapsed time from the monotonic status anchor at `progress_interval` (one second by default). A paused or stopped player schedules no progress ticks. The stock template also sets `queue_window=0 outputs=#false` because it displays neither inventory.

## Published `GBM2` tables

| Table | Published columns |
|---|---|
| `transport` (row `0`) | Stable session and command token, `playing`, nullable `volume`, `has_volume`, `can_set_volume`, `can_toggle`, `can_previous`, `can_next` and `has_controls`. Availability comes from the authorized connection, supported MPD commands, queue and mixer. Elapsed-time ticks leave this table untouched. |
| `player` (row `0`) | `health`, `state` (`play`/`pause`/`stop`), `playing` (`bool`, true when fresh & playing even on live streams without `elapsed`), `stale`, `metadata_valid`, `session`, `data_session`, `connection`, `data_connection`, nullable `volume` (`0..100`), `duration_ns`, `elapsed_ns`, `progress_permille`, `elapsed_text`, `duration_text`, `progress_running`, `repeat`, `random`, `single`, `consume` (`0/1/2`), error fields and counters |
| `song` (row `0`) | Nullable `id`, `uri`, `title` (first ID3/tag `Title`, automatically falling back to the UTF-8 filename basename of `uri` when untagged so playing files never show `"Idle"`, and absent when stopped), `artist`, `album`, invalid-UTF-8 maximal-subpart replacement count, plus `artwork` (`image`) and `artwork_state` |
| `tags` | All current-song `(key, value)` pairs in original wire order, including repeated and custom tags |
| `queue` | Optional bounded `playlistinfo` window around the active track (`config.queue_window > 0`), with the same untagged URI basename `title` fallback |
| `outputs` | Optional audio-output inventory (`output_id`, `name`, `plugin`, `enabled`) when `config outputs=#true` |

## Controls (`mpd_control.c`) and cover art (`artwork`)

- **Session-fenced actions**: `toggle`, `play`, `pause`, `resume`, `stop`, `next`, `previous`, `volume`, `volume_delta`, `volume_scroll`, `seek`, `seek_delta`, `repeat`, `random`, `single`, `consume`, `play_id`, `delete_id`, `enable_output`, `disable_output`, `toggle_output`, and `reconnect`. Every action validates captured `session` and `connection` (plus `data_session`/`song_connection` on song-ID targets) before wire submission and classifies uncertain mid-flight disconnects explicitly rather than replaying non-idempotent commands.
- **Scroll-wheel & touchpad volume (`volume_scroll`)**: Accepts Wayland `actions."wheel:0"` (`i64` `axis_value120`, default `unit = 120`) and `actions."axis:0"` (`f64` pixel deltas, default `unit = 24.0`) with configurable `step` (`1..100`, default `5`) and `invert` (`false` by default, so scroll-up `-120` raises MPD volume by `+step`). Accumulates fractional high-resolution wheel and smooth touchpad deltas without drift, clears opposite-sign residue immediately on direction reversal, lowers whole steps into coalesced/clamped MPD `setvol` commands, and deduplicates `axis` against `wheel` within the same Wayland pointer frame when both triggers are bound.
## Artwork transfers and cache identity

Artwork is keyed by the logical MPD session, raw song URI, reported `Last-Modified` and database generation. A surviving notification connection preserves completed covers across a command-socket repair. A notification gap or a real database modification invalidates that generation. Starting or finishing an unchanged database scan leaves it valid. MPD emits the update-job and database-modified events separately. [Database update lifecycle](https://github.com/MusicPlayerDaemon/MPD/blob/478eb0a25/src/db/update/Service.cxx)

For the default embedded-first policy, `readpicture` gets the embedded image and an empty success or no-file response permits `albumart` fallback. MPD runs its tag scanner for each `readpicture` offset. Its external-art path can reuse an open directory cover stream on the same connection. The bar preserves these different source semantics, including virtual song paths. [MPD file commands](https://github.com/MusicPlayerDaemon/MPD/blob/478eb0a25/src/command/FileCommands.cxx)

The requested `binarylimit` is bounded by `artwork_bytes` (16 MiB by default) and `artwork_chunk` (the default MPD output-buffer size less its 4 KiB reserve). A server that rejects a window as too large gets a smaller request down to the protocol minimum. With MPD's normal size-first reply the provider stages at most one stream-read or image-grant chunk, whichever is smaller, before applying backpressure. A reordered size field can follow the binary data within the configured limits. The native decoder receives a provisional upload. Only receipt of the full declared size and final MPD success permits finishing it. Transient transport loss restarts the transfer at offset zero. Both views share the decoded image family. [MPD binary window](https://github.com/MusicPlayerDaemon/MPD/blob/478eb0a25/src/command/ClientCommands.cxx)

`artwork_cache_entries` bounds the LRU (eight by default). Optional `music_directory` enables the local directory lookup under the configured artwork policy. The popup reserves 56 logical pixels for the cover, fits long metadata in the remaining width, and shows the supported playback and volume actions.
