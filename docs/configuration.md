# Configuration, CLI, prepared declarations (`GDC1` v37) and live reload

Gaybar reads KDL v2. The native configuration helper compiles the document into a sealed, pointer-free declaration image shared by startup, validation and transactional reload. A running frame reads the prepared declarations. The syntax follows the supplied Marchan draft and the KDL v2 grammar. [KDL v2 specification](https://kdl.dev/spec/).

## CLI UX and XDG discovery (`src/cli/`, `src/main.c`)

Running `gaybar` with zero arguments discovers `$XDG_CONFIG_HOME/gaybar/config.kdl` -> `~/.config/gaybar/config.kdl` -> `$XDG_CONFIG_DIRS/gaybar/config.kdl`, falling back to a self-contained `<builtin:default>` bar (`renderer = "auto"`, `color_policy = "auto"`).

| Command | Behavior |
|---|---|
| `gaybar [OPTIONS]` / `gaybar run [FILE]` | Launch configured bars (`-c/--config`, `-o/--output`, `-b/--bar`, `-r/--renderer`, `--software-sdr`, `--graphite-vulkan`, `-d/--duration`, runtime memory flags with `CLI > KDL > default` precedence) |
| `gaybar init [-t default\|minimal\|mpd\|workspace] [PATH]` | Write a starter configuration at the optional path (`--print`, `--force`, `--reset-disk`). `gaybar init` + `gaybar reload` promotes a live `<builtin:default>` session in place |
| `gaybar check [FILE]` (alias `check-config`) | Compile `GDC1` v37, print winning rule provenance (`line:col` + byte spans, `--winners`/`--no-winners`), render `rustc`-style `^~~~` carets on errors, and preflight helpers, grants, AOT compilation, boxes and styles (`--gpu-buffers`, `--present-test-frame`) |
| `gaybar reload [--wait\|--async] [--json]` | Trigger and await transactional reload over `$XDG_RUNTIME_DIR/gaybar/control.sock` (`GBI1`), reporting `retained / started / retired` counts or pinpoint source errors |
| `gaybar inspect [status\|outputs\|providers\|frames\|ring\|semantics\|all]` | Query live bar state (`0600` `SO_PEERCRED`-verified `GBI1` socket) as aligned tables or `--json`; `inspect cpu\|memory [SAMPLES]` runs standalone WAMR sampling |
| `gaybar completions bash\|zsh\|fish` | Emit shell completions (installed automatically under `$out/share/`) |
| `gaybar preview` | Diagnostic input-passthrough Software F16 layer surface (`--text` or `--live` CPU/memory) |

## Writing a bar

```kdl
/- kdl-version 2
schema 1
runtime renderer=auto
theme font_size=14 foreground="#eef2f9" { font_family "Noto Sans" "Noto Color Emoji" }

provider cpu module="bundle:modules/cpu.wasm" {
    imports bar.monotonic_ns
    config interval="1s"
    grants {
        stats kind=snapshot { config path="/proc/stat" max_bytes="1MiB" }
        schedule kind=timer { config minimum_period="100ms" }
    }
}

view main layout=row {
    style align=center { padding 0 12 }
    text {
        source provider=cpu table=cpu row=0
        parts {
            - text="CPU "
            - column=busy format=percent precision=0 fallback="—"
        }
    }
}
output view=main height=32
```

A named `provider`, `view` or `alias` takes its name as the first argument. Each `output` adds a rule in source order. Its `glass` field selects a material and the bar backdrop (`auto`, `wallpaper` or `compositor`). Popups default to `popup_backdrop=auto`, which selects live refraction on a supporting compositor and standard blur otherwise. Choose `popup_backdrop=compositor` to force the portable mode. [`popup_backdrop=live`](../integrations/niri/README.md) requires the opt-in niri extension. `tint_amount` accepts finite numbers from 0 through 1 and defaults to 0.5. Use `interactive=view` to keep the full-width glass background and limit hover and press feedback to marked views. Use `interactive=#true` to make each glass shape respond. Custom rules default to passive glass. Explicit `input_region=none` keeps a surface click-through. [Material options and examples](liquid-glass.md). Inside a container view, child layout names and `text`, `image`, `use`, `provider` and `repeat` preserve their declaration order. A literal can be written as `text "Ready"`.

For module data and options, a property or a single-argument node supplies a scalar field. Multiple arguments supply an ordered array. Use `(array)name` or `(array)name value` for an empty or singleton array. Blocks of `-` nodes build arrays of structured items. Other blocks and properties build named objects. `(object)` explicitly selects object keys, including a literal `-`. Repeated KDL properties take their rightmost value. Conflicting field declarations report the later source span.

KDL strings include bare identifiers, quoted and raw strings, and dedented multiline strings. Integers retain their exact signed or unsigned 64-bit value. The configuration compiler rejects larger integers at their origin. Booleans and null use `#true`, `#false` and `#null`. The `date`, `time`, and `date-time` annotations prepare calendar-checked module values. A rejected reload leaves the active generation in service.

A configuration may contain only a wallpaper, only bar views, or both. Use `gaybar wallpaper next` to advance the configured playlists. [Wallpaper configuration](wallpaper.md).

## Compilation

The reader uses an explicit block stack. Completed sibling records are reduced into sorted field groups or ordered arrays, then written to a `GBC1` image. Each wire record occupies 24 bytes plus its key and text payload. Only the isolated preparer parses source. Provider configuration projections and their Wasm readers share the same value representation.

- **`GDC1` v37 compiler (`src/config/schema.c`, `src/config/prepared.c`)**: Emits preorder view nodes and reduction/dependency schedules directly without constructing an intermediate pointer tree. It publishes direct sections and normalized record batches with vectored writes. The mapped record sizes are listed below.
  - Provider records: `24 B`; view records: `20 B`; inline view nodes: `40 B` (including `when_plan` + `when_flags` for conditional node visibility); output rules: `184 B`; alias records: `24 B`; action groups: `12 B`; action declarations: `44 B`; argument instructions: `12 B`; binding cells: `24 B`; formatting ops: `20 B`; stream grant side-records: `72 B`.
- **View layouts & box stability keys**: Container nodes accept `layout = "row" | "column" | "grid" | "overlay" | "scroll" | "triband" | "fits" | "popup"`. `layout = "triband"` enforces at most `3` band children (`start`, `center`, `end`) at schema compile, presentation, and layout-begin time (`-EINVAL`); `layout = "fits"` selects the first visible child whose preferred width fits (falling back to the last visible child). Box styles accept `firewall = "none" | "fixed" | "tabular" | "hysteresis"`, `hysteresis = <px>` (nonnegative px), `follower = <bool>`, and `follower_tau = <ms>` (positive `ms`/`s` duration); all four are rejected with `-ENOTSUP` inside `style.hover` and `style.active`.
- **Root sections**: `schema`, `runtime` (`kernel_series = "6.18"`, `module_abi = 15`, `renderer = "auto" | "skia-graphite-vulkan" | "skia-software-sdr"`, `module_failure_domain`, `share_worker_group`, `restart`, `keyboard`, and global byte/instance budgets), `theme` (`font_*`, `background`, `foreground`, `accent`, `tokens { ... }`), `alias`, `provider NAME`, `view NAME`, and `output`.

## Output selector NFA, `alias` and hotplug `migration`

`output` rules scope by `bar` (`"main"` default) and match Wayland `wl_output` / `zxdg_output_v1` `name`, `description`, `make`, `model`, or logical `alias`:

- **Selector engine**: Case-sensitive UTF-8 globs (`*`, `?`, `[a-z]`, `[!...]`, `\` escapes) compiled into sorted character-class ranges and evaluated via non-backtracking sparse NFA frontiers (`O(scalars * states)`).
- **Precedence**: All-literal selectors outrank pattern selectors, which outrank universal defaults; later rules win ties independently per geometry, visibility, `scale` (`"compositor"` or exact rational/`binary64`), `ui_scale` (`"auto"` physical-PPI density normalization relative to compositor logical DPI in `0.25x` steps, or explicit `0.25..16.0` factor), `color_policy` (`"auto"`, `"sdr-managed"`, `"hdr-managed"`, `"compositor-default"`), `exclusive_zone` (`"auto"`, `"height"`, `"width"`, integer), `input_region` (`"auto"`, `"full"`, `"none"`, `"interactive"`), `render_node`/`sample_node`, `configure_timeout` (`"10s"` default), `migration` (`"none"`, `"fallback"`, or target selector/alias), and each `autohide` field.

## Compiled text bindings (`src/model/binding_program.h`)

A `text` node can supply a literal, a `format="CPU {busy:.1%}"` property, or a `parts` block as shown above. A part supplies literal text, a formatted column or a stale marker. The compiler supports value, percent and IEC formatting, precision, and escaped braces.

- Pure literal text folds directly into the `40 B` view node with zero runtime binding allocation.
- Dynamic bindings intern `(provider, table)` sources and `(source, row_mode, u64_row_id, column)` cells via RB-trees. `row = "current"` propagates `GB_NODE_REQUIRES_ROW` through `use` references and rejects ungrounded root uses at `gaybar check` time.

## Transactional live reload (`gaybar reload` / `SIGHUP`)

1. **Async load & compile**: The reactor opens the config via `OPENAT2` and compiles `GDC1` v37 in `gaybar-configure` while active bars continue servicing frames and input; a newer `SIGHUP` / `gaybar reload` supersedes any pending proposal cleanly.
2. **Identity-preserving provider diff (`src/broker/files.c`, `src/broker/scopes.c`)**: Unchanged provider declarations retain their epoch, connections and models when their module and asset receipts still match. Mutable paths compare their encoded bytes. The compiler identifies its actual input before code generation, and an asset grant reads a private capture for its entire lifetime. Replacing a mutable file with identical bytes retains the provider. The exact installed Nix bundle uses its immutable package object identity, and fs-verity files use their kernel measurement. Live snapshot grants compare device and inode; block grants additionally compare capacity. Their changing data remains live. A file that changes between scanning and candidate activation rejects the candidate and leaves the incumbent available. Replaced providers receive `.save` -> `.restore` state handoff (`CPS2`, `MPS2`, `MPDS`, `GDT2`, `TRYS`, `GWSP`), and writable `block` volumes sequence lock handover across retiring and successor epochs without dropping `flock` ownership.
3. **Unmapped first-frame preparation (`src/app/reload_private.h`)**: Candidate layer surfaces await `configure` (bounded by per-rule `configure_timeout`) and render their first buffer before the generation switches; any error or timeout rolls back atomically with zero blank frames on the incumbent bar.
