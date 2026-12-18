# RV64GC Linux 6.18.60 WAMR workspace (`linux-rv64.wasm`)

`libexec/gaybar/modules/linux-rv64.wasm` (`src/workspace/`, `src/workspace/guest/`, `nix/workspace-provider.nix`) runs a complete privileged RV64GC machine — OpenSBI firmware, a custom-built `tinyconfig` Linux **6.18.60** (`riscv64`) kernel, supervisor MMU, dual 16550 UARTs, RTC/CLINT/PLIC, and asynchronous NVMe storage — **entirely inside a WASI-disabled WAMR worker** (`ABI 15`), paired with Ghostty 1.4.0's VT/key encoder compiled to WebAssembly.

## Zero-setup bundled launch

Every Gaybar package installs immutable RV64 OpenSBI `fw_jump.bin`, Linux 6.18.60 `Image`, and a sparse 64 MiB ext4 rootfs template `workspace.ext4` under `$out/libexec/gaybar/workspace/`:

```sh
# Create ~/.config/gaybar/config.kdl with a 32px status bar + grabbed RV64 Linux terminal popup:
gaybar init -t workspace
gaybar

# Or run the bundled popup or full-panel configurations directly:
gaybar run examples/workspace-popup.kdl
gaybar run examples/workspace.kdl
```

On first boot, `grants.disk` (`kind = "block"`, `path = "guest/workspace.ext4"`, `seed = "bundle:workspace/workspace.ext4"`, `writable=#true`) atomically provisions a private `0600` sparse writable ext4 volume under `$XDG_CONFIG_HOME/gaybar/guest/workspace.ext4` (preserving user data across restarts, `gaybar reload`, and `gaybar init --force`; pass `--reset-disk` to re-seed).

## Cooperative RVVM adaptation and `STEP` / `QUIESCE` scheduling (`src/workspace/guest/`)

Native KVM, QEMU subprocesses, and native RVJIT code emitters are excluded by contract: WAMR AOT compiles the Wasm RVVM interpreter, while guest RISC-V instructions execute inside linear memory (`imports bar.monotonic_ns bar.entropy` plus `bar.emit`):

- **Bounded `STEP` slices (`cooperative.patch`, `machine.c`)**: `riscv_run_interpreter` consumes an explicit instruction quantum and returns at clean instruction boundaries (`cpu_share = 0.5`, `slice_target = "2ms"`). The broker adapts per-call budgets toward `slice_target`, interleaving UART input and NVMe completions between slices. Guest `WFI` exports the next virtual timer deadline (`COMPUTE` record `273`) and sleeps with zero host CPU spin while idle.
- **Async NVMe & power-loss durability (`nvme_async.h`, `disk.h`)**: Firmware and kernel stream from `asset` grants (`bundle:workspace/fw_jump.bin`, `bundle:workspace/Image`) with RISC-V `Image` header validation. NVMe PRP writes gather into host-staged `BLOCK` requests (`READ`, `WRITE`, `FLUSH`, `DISCARD`, `FUA` -> `RWF_DSYNC`) and post virtual completions only after durable host CQEs complete. Exclusive `flock` ownership survives worker crashes until in-flight kernel I/O finishes, and power-cut tests verify clean ext4 recovery across abrupt host VM termination.
- **Orderly management UART & `QUIESCE`**: A second 16550 UART (`serial1`) talks to `/sbin/workspace-management` inside the guest so `shutdown` / `QUIESCE` triggers BusyBox `init` (`sync` + `umount` + final volume `fsync`) even while the interactive shell is busy.

## Ghostty 1.4.0 VT, `console_spans` `GWP1` rendering and hot-reload state (`src/workspace/terminal.c`)

- **`GWP1` 24-bit SGR terminal (`type = "provider"`, `table = "console_spans"`)**: Guest `/etc/profile` exports `TERM=xterm-256color` and `COLORTERM=truecolor`. `linux-rv64.wasm` projects Ghostty's screen and scrollback into `console_spans` (`row`, `start_col`, `end_col`, `byte_offset`, `text`, `fg`, `bg`, `bold`, `italic`, `underline`, `dim`, `inverse`, `selected`, `has_bg`), which `presentation.c` lowers into a cell-snapped `GWP1` subtree with direct `(cursor_row, cursor_col)` `zwp_text_input_v3` IME caret geometry (plus `console` row-text and `summary` `phase`/`boot`/errno tables).

  Cursor motion reuses the styled model. Presentation updates the caret and grid extent from the previous immutable draw commands. Multiple widgets with the same table and projection settings share one subtree. Different cell metrics produce independent caret geometry. A screen that exceeds one reply is frozen and transferred in bounded parts. The final reply publishes its text and style tables in one revision. New guest output remains dirty while that transfer completes.

- **Interactive actions**: `start`, `pause`, `resume`, `shutdown`, `input` (UTF-8 / IME `text-commit`), `key` (Ghostty physical/kitty/application-cursor key encoding), `scroll`, `resize` (`columns`, `rows` -> `serial1` `TIOCSWINSZ` + `SIGWINCH`), and `select` / `copy_selection` (`clipboard` table -> Wayland `wl_data_source`).
- **Layout and style reloads** retain the current worker, running machine and open disk volume.
- **Provider replacement** saves the complete Ghostty terminal snapshot, clipboard bytes and clipboard revision in a version 2 `GWSP` record. The workspace streams the snapshot once into its bounded reply. If the state exceeds the outgoing or incoming quota, the broker rejects the replacement and keeps the incumbent running with its history intact. A compatible candidate must finish `RESTORE` before publication. Initialization requests for time, storage and other services wait for activation and the disk handoff.
- **Guest lifetime** is separate from terminal lifetime. Replacing an active provider boots a fresh CPU and RAM image on the persistent disk. A halted guest retains its terminal without booting unless the new configuration enables `auto_start`. The workspace accepts version 2 of its checkpoint format. An explicitly incompatible provider state follows the broker's cold-initialization policy. [Ghostty terminal snapshots](https://lib.ghostty.org/vt/guide-snapshots.html)
