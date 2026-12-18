# Pinned Wayland protocols

The Wayland XML files retain their upstream license headers. The checksum manifest covers every XML file here. The build generates Wayland bindings in the build directory.

- `wlr-layer-shell-unstable-v1.xml`: wlroots **0.20.2**, Nix source
  `sha256-VdYymvzYp6/R255AK20j4xTd+JbCZgNiRfgeRJD+UZY=`. This contains layer-shell
  v5, including explicit exclusive edges. The design's v4 baseline remains;
  explicit-edge configurations require the v5 capability, without emulation.
- [gaybar-live-glass-v2](gaybar-live-glass-v2.xml) is the private opt-in protocol shared with the [niri integration](../integrations/niri/README.md).
- The other Wayland interfaces come from wayland-protocols **1.49**, pinned by the Nixpkgs revision in `flake.lock`.
- `status-notifier-watcher.xml` is the D-Bus introspection document embedded by Gaybar's watcher service. [Watcher service](../docs/tray-service.md)

The input-method client uses `zwp_text_input_manager_v3` interface version 2
from that release. Its per-seat objects share the shell's registry and display
dispatch. [Protocol XML](text-input-unstable-v3.xml) · [Integration](../docs/input-method.md)

These copies establish the protocol input revision. Libwayland dispatches
the generated bindings on one display owner. The color-management client binds interface version 3 and applies a ready image description together with the buffer. [Color protocol](color-management-v1.xml) · [Integration](../docs/managed-color.md)

Tray button bindings use xdg-activation v1 and xdg-output interface version 3 from the same pinned wayland-protocols release. [Activation](xdg-activation-v1.xml) · [Logical output layout](xdg-output-unstable-v1.xml) · [Tray button contract](../docs/tray-buttons.md)
