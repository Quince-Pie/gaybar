# Wayland layer surfaces, auto-sized popups, actions, keyboard and IME

`src/wayland/`, `src/keyboard/`, and `src/app/` (`input.c`, `dashboard.c`, `popup_view.h`, `preview.c`, `run.c`) manage layer-shell surfaces, transient `xdg_popup` trees, seat-isolated pointer/touch/tablet/keyboard/IME input, and typed provider actions.

## Layer surfaces, hotplug migration and autohide (`src/wayland/shell.c`, `src/app/output.h`)

- **Layer lifecycle (`zwlr_layer_shell_v1` v4+)**: Each `(bar, output)` pair creates a layer surface, commits empty state, awaits `configure` (bounded by `configure_timeout`), acknowledges the serial, and attaches buffers matching the active geometry generation. `exclusive_zone = "auto"` reserves `height` on top/bottom edges and `width` on left/right edges; `ui_scale = "auto"` (or explicit `0.25..16.0`) normalizes physical millimeter bar/icon/font sizing on unscaled HiDPI monitors via `wp_viewporter` while avoiding double-scaling on already-scaled outputs.
- **Atomic single-commit `sp120` `input_region` & `opaque_region` (`src/wayland/shell.c`, `src/scene/paint.c`)**: `gb_paint_prepare` extracts clipped outward `input_rects_sp120` and inward `corner_radius`-inset `opaque_rects_sp120` in one pass, and render/GPU frame replies unconditionally deliver them via `GB_RENDER_REGIONS` (`GB_RENDER_REGIONS_INPUT_OVERFLOW` falls back to full-surface input so interactive bars never collapse to click-through). The host stages both via `gb_surface_stage_frame_regions`; `shell.c` projects `sp120` rects once under `ui_scale` (outward floor/ceil for `input_region` when `input_region = "interactive"`, inward ceil/floor for `opaque_region`) and emits `wl_surface.set_input_region` / `wl_surface.set_opaque_region` atomically inside the frame's single `wl_surface.commit`, eliding redundant wire updates when unchanged.
- **Hotplug & `migration`**: Unplugging an output retires its surface leases without disturbing global providers; `migration = "fallback"` (or a selector/alias) relocates affected bars across surviving outputs while reshaping only scale/font-dependent state.
- **Autohide (`autohide enabled=#true reveal_delay="80ms" hide_delay="500ms"`)**: Any open child `xdg_popup` or active seat/IME grab holds the bar revealed until the popup tree retires and `hide_delay` elapses.

## Named popups, `size = "auto"`, `ready_when` and live `xdg_popup.reposition` (`src/wayland/popup_private.h`)

Actionable nodes open or toggle `view POPUP` templates via `primary-press`, `secondary-press`, `middle-press` (`press:<button>`), conditional `when` guards / candidate arrays, and companion lifecycle hooks:

```kdl
actions {
    secondary-press popup=tray_menu_popup row=current size=auto grab=#true {
        when field=has_menu { source provider=tray table=tray_items row=current }
        ready_when field=ready { source provider=tray table=menu row=0 }
        open_while field=open { source provider=tray table=menu row=0 }
        on_open provider=tray action=menu-open {
            source provider=tray table=tray_items row=current
            args { registration @row_id=#true }
        }
        on_close provider=tray action=menu-close {
            source provider=tray table=tray_items row=current
            args { registration @row_id=#true }
        }
    }
}
```

- **Intrinsic content sizing (`size = "auto"` / `[w, "auto"]` / `["auto", h]`)**: Omitting `size` keeps `[480, 320]`; `"auto"` sets `GB_POPUP_AUTO_WIDTH | GB_POPUP_AUTO_HEIGHT` (`480 px` ceiling bounded by root `min_width`/`max_width`/`min_height`/`max_height` with `width = "max-content", height = "max-content"`). Before mapping `xdg_popup` (and whenever scene revisions change), Gaybar issues a `40 B` `GB_RENDER_SCENE_MEASURE` (`GSM1`, `0x314d5347`) layout-only query to the render/GPU worker, opening Frame 1 at the exact `[ceil(w), ceil(h)]` logical content box with zero pixel-buffer waste (e.g., `152x109` on a 4-item iconless Discord menu vs `251x298` on an 11-item Steam menu).
- A popup with `ready_when` waits for its provider before creating the XDG role. The configured `configure_timeout` covers readiness and the first configure. A failed `on_open` or loss of the launcher retires the pending popup.
- `anchor=pointer` retains the activation point in the parent surface. With `gravity=auto`, a top-bar popup places the middle of its top edge at the click. Bottom and side bars open outward along their respective edges. The compositor applies the configured slide, flip and resize constraints. The MPD template uses this anchor for its wide music pill.
- **Exact `sp120` popup anchors & live `xdg_popup.reposition` (`gb_surface_popup_anchor`, `gb_surface_popup_resize`)**: Anchor bounds stay in `sp120` (`struct gb_sp120_rect`) from layout/input snapshots through `gb_surface_popup_anchor`, which projects outward in one step under `ui_scale` (`floor`/`ceil` clamped to the parent destination surface) before populating `xdg_positioner`. When model updates move an anchor box or grow/shrink an auto-sized popup (such as expanding Steam's `"Recent Games"` submenu in-place from `251x298` -> `251x380`), Gaybar updates `xdg_positioner` and emits `xdg_popup.reposition` (`v3+`), awaiting `repositioned(token)` + `configure` so the compositor slides/flips the popup cleanly inside monitor workareas.
- **Seat-scoped grab authority**: `grab=#true` records `popup->seat` at creation, lazily enabling `wl_keyboard` and `zwp_text_input_v3` on the popup without mutating a `keyboard = "none"` parent bar, and rejects pointer, button-serial, key, IME and `xdg_activation_v1` events from any other seat.
- **Lazy monotonic-spike anchor index (`src/scene/popup_anchors.h`)**: Cached O(1) ordinal fast path -> two-miss linear scan (`60 ns` at 256 rows) -> streaming `high[1024]` monotonic-spike partition + introsort + binary search (`3,516 ns` vs `19,938 ns` linear scan at 128 popups / 2,048 churning rows, `0 B` extra struct overhead).

## Typed actions, pointer/touch/wheel routing and `xdg_activation_v1` (`src/app/input.c`)

- **Triggers & routing**: `click`, `secondary-click`, `middle-click`, `primary-press`, `secondary-press`, `middle-press`, `click:N`/`press:N`/`release:N`, `wheel`/`axis`, `enter`/`leave`/`motion`, `key`/`key:N`, `text-commit`, and `resize` (`columns`, `rows`). Inherited dispatch uses a persistent binary radix map keyed by `(trigger, code)` rather than O(depth) walks; unclaimed `wheel`/`axis`/`wl_touch` pans scroll the innermost `layout = "scroll"` container. When a `*-press` trigger opens/toggles a popup, the matching release `*-click` on that gesture is suppressed; if a headless compositor omits `xdg_wm_base`, popup candidates skip cleanly so fallback provider actions run.
- **Argument directives**: `@cell` (model value, rejecting null/stale cells), `@row_id` (`u64` row ID), `@event` (`x`, `y`, `surface_x`, `surface_y`, `screen_x`, `screen_y`, `normalized_x`, `normalized_y`, `button`, `axis`, `value`, `serial`, `seat`, `activation_token`, `keycode`, `keysym`, `modifiers`, `text`, `columns`, `rows`), and `@literal`, plus `close_popup` (`true` or `"closes_menu"`) inside popups.

## Supervised XKB keyboard mapper and `zwp_text_input_v3` IME (`src/keyboard/`)

- **Keyboard (`gaybar-keyboard`, the `keyboard` block under `runtime`)**: Output rules declare `keyboard = "none" | "on-demand" | "exclusive"`. Focused seats lazily spawn a `pidfd`-supervised `libxkbcommon` + locale Compose mapper (`RLIMIT_AS` bounded) translating keymaps, modifiers, Compose sequences and rational key-repeat timers into ordered pages routed to Ghostty's Wasm encoder (`linux-rv64.wasm`) or custom `key` actions.
- **Input methods (`zwp_text_input_manager_v3` v2, `src/render/composition_ink.h`)**: Editable `text` nodes (`ime_cursor = "end"` or `ime_cursor column=cursor_byte virtual_space=#true`) and `GWP1` terminal widgets (`console_spans` direct `(cursor_row, cursor_col)` caret geometry) render inline preedit clauses and commit UTF-8 strings per seat without cross-seat interference.
