# GNU Make >= 4.3.  Nix sets CC, AR, PKG_CONFIG and prefix; everything else here
# is a plain variable you can override on the command line.
#
#   make                        debug build         -> build/gcc-debug/gaybar
#   make PROFILE=release        optimised build     -> build/gcc-release/gaybar
#   make TRACY=1                instrumented build  -> build/gcc-debug-tracy/gaybar
#   make SANITIZE=address,undefined
#   make check                  build and run tests/ in parallel
#   make compile_commands.json  for clangd
#   make install prefix=$HOME/.local

.RECIPEPREFIX := >
.DEFAULT_GOAL := all
.DELETE_ON_ERROR:
.SUFFIXES:
MAKEFLAGS += --no-builtin-rules

PROFILE   ?= debug
TRACY     ?= 0
SANITIZE  ?=
LTO       ?= 0
# The dev shells export this (gcc-mold, clang-mold, ...); elsewhere it is the compiler name.
TOOLCHAIN ?= $(notdir $(CC))

CC              ?= cc
AR              ?= ar
PKG_CONFIG      ?= pkg-config
OBJCOPY         ?= $(shell $(CC) -print-prog-name=objcopy)
PYTHON          ?= python3
WAT2WASM        ?= wat2wasm
WAYLAND_SCANNER ?= wayland-scanner
GPU_PREPARER    ?= $(shell $(PKG_CONFIG) --variable=executable gaybar-gpu)
WALLPAPER_SHADER_DIR ?=
RENDERER        ?= $(shell $(PKG_CONFIG) --variable=executable gaybar-render)
WASM_CC         ?= $(shell $(PKG_CONFIG) --variable=wasm_cc gaybar-guest)
WASM_LD         ?= $(shell $(PKG_CONFIG) --variable=wasm_ld gaybar-guest)
WASI_LIBC       ?= $(shell $(PKG_CONFIG) --variable=wasi_libc gaybar-guest)
WASI_HEADERS    ?= $(shell $(PKG_CONFIG) --variable=wasi_headers gaybar-guest)
WASI_BUILTINS   ?= $(shell $(PKG_CONFIG) --variable=wasi_builtins gaybar-guest)
BUS_CODEC_ARCHIVE  ?= $(shell $(PKG_CONFIG) --variable=archive gaybar-bus-codec)
BUS_CODEC_LICENSES ?= $(shell $(PKG_CONFIG) --variable=license_dir gaybar-bus-codec)
WORKSPACE_PROVIDER ?= $(shell $(PKG_CONFIG) --silence-errors --variable=module gaybar-workspace-provider)
WORKSPACE_LICENSES ?= $(shell $(PKG_CONFIG) --silence-errors --variable=licenses gaybar-workspace-provider)
WORKSPACE_FIRMWARE ?=
WORKSPACE_KERNEL   ?=
WORKSPACE_DISK     ?=
WORKSPACE_FIRMWARE_LICENSES ?=
WORKSPACE_KERNEL_LICENSE    ?=
INSTALL     ?= install
MPD         ?= $(if $(GB_TEST_MPD),$(GB_TEST_MPD),mpd)
DBUS_DAEMON ?= $(if $(GB_TEST_DBUS),$(GB_TEST_DBUS),dbus-daemon)
systemd_available := $(shell $(PKG_CONFIG) --exists libsystemd && echo 1)
prefix      ?= /usr/local
bindir      ?= $(prefix)/bin
libexecdir  ?= $(prefix)/libexec/gaybar
datadir     ?= $(prefix)/share
INSTALL_COMPLETIONS ?= 1

name := gaybar

ifeq ($(filter $(PROFILE),debug release),)
  $(error PROFILE must be debug or release, not '$(PROFILE)')
endif

# Every configuration gets its own tree, so switching does not rebuild the other.
comma    := ,
builddir := build/$(TOOLCHAIN)-$(PROFILE)$(if $(filter 1,$(TRACY)),-tracy)$(if $(SANITIZE),-$(subst $(comma),-,$(SANITIZE)))

# ---- flags -------------------------------------------------------------------
warnings := -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wdouble-promotion \
            -Wvla -Wstrict-prototypes -Wmissing-prototypes -Wundef \
            -Werror=implicit-function-declaration \
            -Werror=incompatible-pointer-types -Werror=return-type
cflags.debug   := -O0 -g3
cflags.release := -O2 -g -DNDEBUG

cppflags := -Isrc -isystem vendor -D_GNU_SOURCE
cflags   := -std=c23 $(warnings) $(cflags.$(PROFILE)) -fno-omit-frame-pointer
ldflags  := -Wl,--as-needed
ldlibs   := -pthread
wamr_cppflags := $(shell $(PKG_CONFIG) --cflags gaybar-wamr)
wamr_ldlibs := $(shell $(PKG_CONFIG) --libs gaybar-wamr)
compiler_cppflags := $(shell $(PKG_CONFIG) --cflags gaybar-wamrc) $(wamr_cppflags)
compiler_ldlibs := $(shell $(PKG_CONFIG) --libs gaybar-wamrc)
cpu_ldlibs := $(shell $(PKG_CONFIG) --libs gaybar-cpu)
blake3_cppflags := $(shell $(PKG_CONFIG) --cflags libblake3)
blake3_ldlibs := $(shell $(PKG_CONFIG) --libs libblake3)
crypto_cppflags := $(shell $(PKG_CONFIG) --cflags libcrypto)
crypto_ldlibs := $(shell $(PKG_CONFIG) --libs libcrypto)
wayland_cppflags := $(shell $(PKG_CONFIG) --cflags 'wayland-client >= 1.26')
drm_cppflags := $(shell $(PKG_CONFIG) --cflags libdrm)
drm_ldlibs := $(shell $(PKG_CONFIG) --libs libdrm)
vulkan_cppflags := $(shell $(PKG_CONFIG) --cflags vulkan)
vulkan_ldlibs := $(shell $(PKG_CONFIG) --libs vulkan)
wallpaper_codec_deps := libjpeg libpng libwebp libwebpdemux libtiff-4 lcms2 zlib
wallpaper_codec_cppflags := $(shell $(PKG_CONFIG) --cflags $(wallpaper_codec_deps))
wallpaper_codec_ldlibs := $(shell $(PKG_CONFIG) --libs $(wallpaper_codec_deps))
gpu_cppflags := $(shell $(PKG_CONFIG) --cflags gaybar-gpu)
wayland_ldlibs := $(shell $(PKG_CONFIG) --libs 'wayland-client >= 1.26')
wayland_server_ldlibs := $(shell $(PKG_CONFIG) --libs 'wayland-server >= 1.26')
media_ldlibs := $(shell $(PKG_CONFIG) --libs gaybar-media)
xkb_cppflags := $(shell $(PKG_CONFIG) --cflags 'xkbcommon >= 1.13.2')
xkb_ldlibs := $(shell $(PKG_CONFIG) --libs 'xkbcommon >= 1.13.2')
text_cppflags := $(shell $(PKG_CONFIG) --cflags gaybar-simdutf)
text_ldlibs := $(shell $(PKG_CONFIG) --libs gaybar-simdutf)
civil_cppflags := $(shell $(PKG_CONFIG) --cflags gaybar-icu-civil)
civil_ldlibs := $(shell $(PKG_CONFIG) --libs gaybar-icu-civil)
idn_cppflags := $(shell $(PKG_CONFIG) --cflags libidn2)
idn_ldlibs := $(shell $(PKG_CONFIG) --libs libidn2)
ifneq ($(systemd_available),)
  systemd_cppflags := $(shell $(PKG_CONFIG) --cflags libsystemd)
  systemd_ldlibs := $(shell $(PKG_CONFIG) --libs libsystemd)
endif
ldlibs += $(text_ldlibs) $(crypto_ldlibs) -lm

# The Tracy headers are always on the include path: TracyC.h expands to nothing
# unless TRACY_ENABLE is defined, which only pkg-config's full --cflags do.
ifeq ($(TRACY),1)
  tracy_ldlibs := $(shell $(PKG_CONFIG) --libs tracy)
  cppflags += -DGAYBAR_TRACY $(shell $(PKG_CONFIG) --cflags tracy)
  ldlibs   += $(tracy_ldlibs)
else
  tracy_ldlibs :=
  cppflags += $(shell $(PKG_CONFIG) --cflags-only-I tracy)
endif

ifneq ($(SANITIZE),)
  cflags  += -fsanitize=$(SANITIZE) -fno-sanitize-recover=all
  ldflags += -fsanitize=$(SANITIZE)
endif
ifeq ($(LTO),1)
  cflags  += -flto
  ldflags += -flto
endif

cppflags += $(CPPFLAGS)
cflags   += $(CFLAGS)
ldflags  += $(LDFLAGS)
ldlibs   += $(LDLIBS)

# ---- graph -------------------------------------------------------------------
srcs := $(filter-out src/compiler/codegen.c src/protocol/mpd.c,$(sort $(wildcard src/*.c src/app/*.c src/cli/*.c src/config/*.c src/reactor/*.c src/source/*.c src/worker/*.c src/artifact/*.c src/compiler/*.c src/system/*.c src/model/*.c src/protocol/*.c src/image/*.c src/broker/*.c src/wayland/*.c src/scene/*.c src/net/*.c src/material/*.c) src/gpu/capture.c src/gpu/feedback.c src/wallpaper/plan.c src/wallpaper/portal_bus.c src/wallpaper/cache.c src/module/buffer.c src/module/model_writer.c src/providers/stats.c src/render/publication.c src/render/arena.c src/render/text.c src/render/damage.c))
objs := $(srcs:src/%.c=$(builddir)/%.o)
objs += $(builddir)/keyboard/seat.o $(builddir)/keyboard/composition.o
backend_srcs := src/compiler/codegen.c src/worker/policy.c src/worker/limits.c
backend_objs := $(backend_srcs:src/%.c=$(builddir)/pic/%.o)
bin  := $(builddir)/$(name)
app_bin := $(builddir)/libexec/$(name)
app_objs := $(addprefix $(builddir)/,main.o app/inspect.o app/preview.o app/input.o app/live.o app/configuration.o app/gpu_check.o app/graphics.o app/wallpaper.o app/run.o)

lib_objs := $(filter-out $(app_objs) $(builddir)/worker_main.o $(builddir)/compiler_main.o $(builddir)/model/preparer_main.o $(builddir)/image/preparer_main.o $(builddir)/config/preparer_main.o $(builddir)/net/resolver_main.o $(builddir)/net/lookup.o \
  $(builddir)/worker/runtime.o $(builddir)/worker/policy.o $(builddir)/worker/child.o $(builddir)/worker/calendar.o \
  $(builddir)/worker/channel.o $(builddir)/worker/channel_resource.o $(builddir)/module/model_writer.o $(builddir)/gpu/feedback.o $(builddir)/providers/% $(builddir)/compiler/% $(builddir)/wayland/%,$(objs))
prod_archive := $(builddir)/libgaybar.a

protocol_dir := $(builddir)/protocol-gen
protocol_names := ext-background-effect-v1 gaybar-live-glass-v2 wlr-layer-shell-unstable-v1 fractional-scale-v1 viewporter xdg-shell presentation-time cursor-shape-v1 tablet-unstable-v2 text-input-unstable-v3 linux-dmabuf-v1 linux-drm-syncobj-v1 color-management-v1 xdg-activation-v1 xdg-output-unstable-v1
protocol_clients := $(addprefix $(protocol_dir)/,$(addsuffix -client.h,$(protocol_names)))
protocol_servers := $(addprefix $(protocol_dir)/,$(addsuffix -server.h,$(protocol_names)))
protocol_sources := $(addprefix $(protocol_dir)/,$(addsuffix .c,$(protocol_names)))
protocol_objs := $(protocol_sources:.c=.o)
.SECONDARY: $(protocol_sources)
wayland_objs := $(filter $(builddir)/wayland/%,$(objs)) $(protocol_objs)

civil_parts := pattern format calendar zone_data zone_names schedule domain client backend
civil_objs := $(addprefix $(builddir)/civil/,$(addsuffix .o,$(civil_parts)))
civil_backend_objs := $(addprefix $(builddir)/pic/civil/,$(addsuffix .o,$(civil_parts)))
civil_icu_objs := $(filter-out %/pattern.o,$(civil_objs) $(civil_backend_objs))
civil_objs += $(builddir)/system/address_space.o $(builddir)/protocol/civil.o
civil_backend_objs += $(builddir)/pic/system/address_space.o $(builddir)/pic/protocol/civil.o
civil_backend_bin := $(builddir)/libexec/libgaybar-civil.so
civil_archive := $(builddir)/libgaybar-civil.a

worker_bin := $(builddir)/gaybar-worker
worker_program := $(builddir)/libexec/gaybar-worker
worker_objs := $(addprefix $(builddir)/,worker_main.o worker/runtime.o worker/policy.o worker/limits.o worker/child.o worker/channel.o worker/wire.o worker/calendar.o reactor/syscalls.o artifact/view.o system/affinity.o system/paths.o system/address_space.o)
compiler_bin := $(builddir)/libexec/gaybar-compiler
backend_bin := $(builddir)/libexec/libgaybar-codegen.so
compiler_objs := $(addprefix $(builddir)/,compiler_main.o source/content.o compiler/compiler.o compiler/cpu.o artifact/artifact.o artifact/view.o artifact/cache.o worker/channel.o worker/limits.o worker/wire.o system/affinity.o system/paths.o)
preparer_bin := $(builddir)/libexec/gaybar-prepare
preparer_objs := $(addprefix $(builddir)/,model/preparer_main.o source/content.o source/seed.o system/publication.o model/model.o worker/channel.o worker/channel_resource.o worker/rights.o worker/wire.o)
pixel_preparer_bin := $(builddir)/libexec/gaybar-pixels
pixel_preparer_objs := $(addprefix $(builddir)/,image/preparer_main.o image/directory.o image/pixels.o protocol/pixels.o system/address_space.o worker/channel.o worker/wire.o)
configuration_bin := $(builddir)/libexec/gaybar-configure
configuration_objs := $(addprefix $(builddir)/,config/preparer_main.o config/prepared.o config/schema.o config/glob.o config/kdl.o config/kdl_reader.o config/export.o protocol/configuration.o protocol/configuration_select.o worker/channel.o worker/channel_resource.o worker/rights.o worker/wire.o)
resolver_bin := $(builddir)/libexec/gaybar-resolve
resolver_objs := $(addprefix $(builddir)/,net/resolver_main.o net/lookup.o net/address.o worker/channel.o worker/wire.o)
keyboard_bin := $(builddir)/libexec/gaybar-keyboard
keyboard_private_objs := $(addprefix $(builddir)/keyboard/,worker.o map.o)
keyboard_objs := $(keyboard_private_objs) $(addprefix $(builddir)/,protocol/key.o module/buffer.o worker/channel.o worker/channel_resource.o worker/rights.o worker/wire.o system/address_space.o)

material_srcs := $(sort $(wildcard src/material/*.c))
material_objs := $(material_srcs:src/%.c=$(builddir)/%.o)
wallpaper_gpu_bin := $(builddir)/libexec/gaybar-wallpaper
wallpaper_gpu_objs := $(addprefix $(builddir)/,wallpaper/worker_main.o wallpaper/renderer.o wallpaper/transition.o gpu/feedback.o gpu/records.o worker/channel.o worker/channel_resource.o worker/rights.o worker/wire.o) $(material_objs)
wallpaper_decode_bin := $(builddir)/libexec/gaybar-wallpaper-decode
wallpaper_decode_objs := $(addprefix $(builddir)/,wallpaper/decode_main.o wallpaper/plan_resolve.o wallpaper/plan.o wallpaper/image.o wallpaper/cache.o source/content.o worker/channel.o worker/channel_resource.o worker/rights.o worker/wire.o)
wallpaper_engine_objs := $(addprefix $(builddir)/wallpaper/,worker_main.o renderer.o transition.o decode_main.o plan_resolve.o image.o) $(material_objs)
ifneq ($(strip $(WALLPAPER_SHADER_DIR)),)
wallpaper_spirv_dir := $(WALLPAPER_SHADER_DIR)
wallpaper_spirv_prereqs := $(wildcard $(WALLPAPER_SHADER_DIR)/*.spv)
else
wallpaper_spirv_dir := $(builddir)/wallpaper-shaders
wallpaper_spirv_prereqs := $(wallpaper_spirv_dir)/.built
endif

compiler_identity := $(builddir)/compiler_identity.c
compiler_id_obj := $(builddir)/compiler_identity.o
compiler_link_config := $(builddir)/compiler-link.config
compiler_members := $(patsubst $(builddir)/%,%,$(compiler_objs) $(backend_objs))
compiler_front_flags := $(if $(SANITIZE),-rdynamic,-Wl,--gc-sections -Wl,--exclude-libs,ALL) $(ldflags)
compiler_front_libs := $(ldlibs) $(blake3_ldlibs) $(cpu_ldlibs) $(crypto_ldlibs)
compiler_back_flags := $(ldflags) -shared -Wl,--exclude-libs,ALL -Wl,-soname,libgaybar-codegen.so
compiler_back_libs := $(ldlibs) $(compiler_ldlibs)
compiler_ir := $(filter -flto%,$(cflags) $(NIX_CFLAGS_COMPILE))

# ---- test graph --------------------------------------------------------------
test_srcs := $(filter-out tests/layout_bench.c $(if $(systemd_available),,tests/tray_menu_test.c),$(sort $(wildcard tests/*.c)))
test_bins := $(test_srcs:tests/%.c=$(builddir)/tests/%)
test_only_objs := $(addprefix $(builddir)/,gpu/feedback.o module/model_writer.o module/rust_memory.o module/bus_calls.o module/bus_outbox.o module/bus_owners.o module/bus_transport.o providers/stats.o providers/tray_service.o providers/tray_roster.o providers/tray_state.o providers/tray_host.o providers/tray_items.o providers/tray_watch.o worker/channel.o worker/channel_resource.o)
suite_extra_objs := $(addprefix $(builddir)/,providers/datetime_clock.o providers/datetime_frame.o providers/mpd_data.o providers/mpd_control.o protocol/mpd.o module/sdk.o net/lookup.o worker/runtime.o worker/policy.o worker/calendar.o compiler/cpu.o)
test_archive := $(builddir)/libgaybar-test.a

peer_bin := $(builddir)/tests/worker-peer
resource_peer := $(builddir)/tests/resource-peer
render_peer := $(builddir)/tests/render-peer
bad_backend := $(builddir)/tests/bad-codegen.so
resolver_peer := $(builddir)/tests/resolver-peer
dial_peer := $(builddir)/tests/dial-peer
test_peers := $(peer_bin) $(resource_peer) $(render_peer) $(bad_backend) $(resolver_peer) $(dial_peer)

wasm_dir := $(builddir)/tests/wasm
wasm_wat_srcs := $(sort $(wildcard tests/wasm/*.wat))
wasm_fixtures := $(patsubst tests/wasm/%.wat,$(wasm_dir)/%.wasm,$(wasm_wat_srcs))
wasm_probe_srcs := $(sort $(wildcard tests/wasm/*.c))
wasm_probes := $(patsubst tests/wasm/%.c,$(wasm_dir)/%.wasm,$(wasm_probe_srcs))

all_objs := $(sort $(objs) $(backend_objs) $(protocol_objs) $(civil_objs) $(civil_backend_objs) $(keyboard_private_objs) $(wallpaper_gpu_objs) $(wallpaper_decode_objs) $(test_only_objs) $(suite_extra_objs))

# ---- configuration stamps ----------------------------------------------------
sh_quote = '$(subst ','"'"',$(1))'
compiler_path := $(shell command -v $(CC))
compile_config := $(builddir)/compile.config
civil_config := $(builddir)/civil.config
keyboard_config := $(builddir)/keyboard.config
link_config := $(builddir)/link.config
fixture_config := $(builddir)/fixture.config
protocol_config := $(builddir)/protocol.config
guest_config := $(builddir)/guest.config

guest_sources := src/module/sdk.c src/module/calendar.c src/module/buffer.c src/module/model_writer.c src/protocol/civil.c src/protocol/provider.c src/protocol/action.c src/protocol/block.c src/protocol/image.c src/protocol/configuration.c src/protocol/configuration_select.c src/providers/sampled.c src/providers/stats.c
guest_headers := $(wildcard src/module/*.h src/protocol/*.h src/providers/*.h) src/worker/wire.h
guest_flags := --target=wasm32-wasip1 -mexec-model=reactor -std=c23 -O2 -g0 -Wall -Wextra -Werror -nostdlib \
  --sysroot=$(WASI_LIBC) -isystem $(WASI_HEADERS)/include/wasm32-wasip1 -Isrc -fuse-ld=$(WASM_LD) \
  -Wl,--no-entry -Wl,--export=__heap_base -Wl,--export=__data_end \
  -Wl,--initial-memory=262144 -Wl,--max-memory=4294967296
tray_guest_sources := src/providers/tray_watch.c src/providers/tray_service.c src/providers/tray_roster.c src/providers/tray_state.c src/providers/tray_host.c src/providers/tray_items.c src/protocol/pixels.c src/module/bus_transport.c src/module/bus_calls.c src/module/bus_outbox.c src/module/bus_owners.c src/module/rust_memory.c

module_dir := $(builddir)/libexec/modules
provider_names := cpu memory mpd datetime tray linux-rv64
provider_bins := $(addprefix $(module_dir)/,$(addsuffix .wasm,$(provider_names)))

workspace_dir := $(builddir)/libexec/workspace
workspace_asset_configs := $(addprefix $(builddir)/workspace-,firmware.config kernel.config disk.config)
$(builddir)/workspace-provider.config: private workspace_source := $(WORKSPACE_PROVIDER)
$(builddir)/workspace-firmware.config: private workspace_source := $(WORKSPACE_FIRMWARE)
$(builddir)/workspace-kernel.config: private workspace_source := $(WORKSPACE_KERNEL)
$(builddir)/workspace-disk.config: private workspace_source := $(WORKSPACE_DISK)
$(builddir)/workspace-firmware.config: private workspace_copy := $(workspace_dir)/fw_jump.bin
$(builddir)/workspace-kernel.config: private workspace_copy := $(workspace_dir)/Image
$(builddir)/workspace-disk.config: private workspace_copy := $(workspace_dir)/workspace.ext4
$(builddir)/workspace-provider.config $(workspace_asset_configs): FORCE | $(builddir)
> @set -eu; tmp="$@.tmp.$$$$"; trap 'rm -f "$$tmp"' EXIT; \
>   if test -z $(call sh_quote,$(workspace_source)) && test -n $(call sh_quote,$(workspace_copy)); then \
>     rm -f -- $(call sh_quote,$(workspace_copy)); : > "$$tmp"; \
>   else realpath -e -- $(call sh_quote,$(workspace_source)) > "$$tmp"; fi; \
>   if ! cmp -s "$$tmp" "$@"; then mv -f "$$tmp" "$@"; fi
$(module_dir)/linux-rv64.wasm: $(WORKSPACE_PROVIDER) $(builddir)/workspace-provider.config | $(module_dir)
> @set -eu; tmp="$@.tmp.$$$$"; trap 'rm -f "$$tmp"' EXIT; \
>   $(INSTALL) -m444 $(call sh_quote,$(WORKSPACE_PROVIDER)) "$$tmp"; mv -f "$$tmp" "$@"

workspace_asset_bins := \
  $(if $(strip $(WORKSPACE_FIRMWARE)),$(workspace_dir)/fw_jump.bin) \
  $(if $(strip $(WORKSPACE_KERNEL)),$(workspace_dir)/Image) \
  $(if $(strip $(WORKSPACE_DISK)),$(workspace_dir)/workspace.ext4)
ifneq ($(strip $(WORKSPACE_FIRMWARE)),)
$(workspace_dir)/fw_jump.bin: $(WORKSPACE_FIRMWARE) $(builddir)/workspace-firmware.config | $(workspace_dir)
> @set -eu; tmp="$@.tmp.$$$$"; trap 'rm -f "$$tmp"' EXIT; \
>   $(INSTALL) -m444 $(call sh_quote,$(WORKSPACE_FIRMWARE)) "$$tmp"; mv -f "$$tmp" "$@"
endif
ifneq ($(strip $(WORKSPACE_KERNEL)),)
$(workspace_dir)/Image: $(WORKSPACE_KERNEL) $(builddir)/workspace-kernel.config | $(workspace_dir)
> @set -eu; tmp="$@.tmp.$$$$"; trap 'rm -f "$$tmp"' EXIT; \
>   $(INSTALL) -m444 $(call sh_quote,$(WORKSPACE_KERNEL)) "$$tmp"; mv -f "$$tmp" "$@"
endif
ifneq ($(strip $(WORKSPACE_DISK)),)
$(workspace_dir)/workspace.ext4: $(WORKSPACE_DISK) $(builddir)/workspace-disk.config | $(workspace_dir)
> @set -eu; tmp="$@.tmp.$$$$"; trap 'rm -f "$$tmp"' EXIT; \
>   cp --reflink=auto --sparse=always -- $(call sh_quote,$(WORKSPACE_DISK)) "$$tmp"; chmod 444 "$$tmp"; mv -f "$$tmp" "$@"
endif

uapi_header := vendor/linux-6.18/io_uring.h
object_depfiles := $(all_objs:.o=.d) $(compiler_id_obj:.o=.d)
program_depfiles := $(addsuffix .d,$(test_bins)) $(addsuffix .d,$(test_peers)) $(builddir)/aot-warm.d

.PHONY: all check-build check install clean compile_commands.json FORCE
all: $(bin) $(worker_bin) $(compiler_bin) $(backend_bin) $(civil_backend_bin) $(preparer_bin) $(pixel_preparer_bin) $(configuration_bin) $(resolver_bin) $(keyboard_bin) $(wallpaper_gpu_bin) $(wallpaper_decode_bin) $(provider_bins) $(builddir)/libexec/gaybar-render $(builddir)/libexec/gaybar-gpu-prepare
FORCE:

$(builddir)/libexec/gaybar-gpu-prepare: FORCE | $(builddir)/libexec
> $(if $(strip $(GPU_PREPARER)),,$(error Missing native GPU allocation service; enter the development shell or set GPU_PREPARER))
> @if test "$$(readlink "$@" 2>/dev/null || true)" != "$(GPU_PREPARER)"; then ln -sfn $(GPU_PREPARER) $@; fi

$(builddir)/libexec/gaybar-render: FORCE | $(builddir)/libexec
> $(if $(strip $(RENDERER)),,$(error Missing native render service; enter the development shell or set RENDERER))
> @if test "$$(readlink "$@" 2>/dev/null || true)" != "$(RENDERER)"; then ln -sfn $(RENDERER) $@; fi

$(compile_config): FORCE | $(builddir)
> @set -eu; temporary="$@.tmp.$$$$"; trap 'rm -f "$$temporary"' EXIT; \
>   printf '%s\n' $(call sh_quote,$(TOOLCHAIN) $(compiler_path)) \
>     $(call sh_quote,$(cppflags) $(cflags)) $(call sh_quote,$(NIX_CFLAGS_COMPILE)) \
>     $(call sh_quote,$(wamr_cppflags)) \
>     $(call sh_quote,$(wayland_cppflags)) \
>     $(call sh_quote,$(drm_cppflags)) \
>     $(call sh_quote,$(text_cppflags)) \
>     $(call sh_quote,$(idn_cppflags)) \
>     $(call sh_quote,$(blake3_cppflags)) $(call sh_quote,$(compiler_cppflags) $(crypto_cppflags) backend=-fPIC) \
>     > "$$temporary"; \
>   if ! cmp -s "$$temporary" "$@"; then mv -f "$$temporary" "$@"; fi

$(civil_config): FORCE | $(builddir)
> @set -eu; temporary="$@.tmp.$$$$"; trap 'rm -f "$$temporary"' EXIT; \
>   printf '%s\n' $(call sh_quote,$(civil_cppflags)) $(call sh_quote,$(civil_ldlibs)) > "$$temporary"; \
>   if ! cmp -s "$$temporary" "$@"; then mv -f "$$temporary" "$@"; fi

$(keyboard_config): FORCE | $(builddir)
> @set -eu; temporary="$@.tmp.$$$$"; trap 'rm -f "$$temporary"' EXIT; \
>   printf '%s\n' $(call sh_quote,$(xkb_cppflags)) $(call sh_quote,$(xkb_ldlibs)) > "$$temporary"; \
>   if ! cmp -s "$$temporary" "$@"; then mv -f "$$temporary" "$@"; fi

$(link_config): FORCE | $(builddir)
> @set -eu; temporary="$@.tmp.$$$$"; trap 'rm -f "$$temporary"' EXIT; \
>   printf '%s\n' $(call sh_quote,$(TOOLCHAIN) $(compiler_path)) \
>     $(call sh_quote,$(ldflags) $(ldlibs)) $(call sh_quote,$(NIX_LDFLAGS)) \
>     $(call sh_quote,$(wamr_ldlibs)) \
>     $(call sh_quote,$(wayland_ldlibs) $(wayland_server_ldlibs)) \
>     $(call sh_quote,$(media_ldlibs)) \
>     $(call sh_quote,$(idn_ldlibs)) \
>     $(call sh_quote,$(compiler_ldlibs) $(crypto_ldlibs) $(blake3_ldlibs) $(cpu_ldlibs)) \
>     $(call sh_quote,$(lib_objs)) > "$$temporary"; \
>   if ! cmp -s "$$temporary" "$@"; then mv -f "$$temporary" "$@"; fi

$(all_objs): $(compile_config) Makefile $(uapi_header)
$(civil_icu_objs) $(civil_backend_bin) $(civil_archive): $(civil_config)
$(keyboard_private_objs) $(keyboard_bin): $(keyboard_config)
$(app_bin) $(worker_program) $(preparer_bin) $(pixel_preparer_bin) $(configuration_bin) $(resolver_bin) $(keyboard_bin) $(wallpaper_gpu_bin) $(wallpaper_decode_bin) $(test_peers): $(link_config) Makefile
$(compiler_bin) $(backend_bin): $(compiler_link_config) Makefile
$(test_bins): $(compile_config) $(link_config) Makefile $(uapi_header)

# ---- archives & production binaries ------------------------------------------
$(prod_archive): $(lib_objs) | $(builddir)
> rm -f $@ && $(AR) rcsD $@ $(lib_objs)

$(civil_archive): $(civil_objs) | $(builddir)
> rm -f $@ && $(AR) rcsD $@ $(civil_objs)

$(test_archive): $(lib_objs) $(test_only_objs) | $(builddir)
> rm -f $@ && $(AR) rcsD $@ $(lib_objs) $(test_only_objs)

$(bin): $(app_bin) | $(builddir)
> ln -sfn libexec/$(name) $@

$(app_bin): $(app_objs) $(wayland_objs) $(prod_archive) | $(builddir)/libexec
> $(CC) $(ldflags) -o $@ $(app_objs) $(filter $(builddir)/wayland/%,$(objs)) $(prod_archive) $(protocol_objs) $(ldlibs) $(blake3_ldlibs) $(wayland_ldlibs)

$(worker_bin): $(worker_program) | $(builddir)
> ln -sfn libexec/gaybar-worker $@

$(worker_program): $(worker_objs) | $(builddir)/libexec
> $(CC) $(ldflags) -o $@ $(worker_objs) $(ldlibs) $(wamr_ldlibs)

$(compiler_bin): $(compiler_objs) $(compiler_id_obj) $(backend_bin) | $(builddir)/libexec
> $(CC) $(compiler_front_flags) -o $@ $(compiler_objs) $(compiler_id_obj) $(compiler_front_libs)

$(preparer_bin): $(preparer_objs) | $(builddir)/libexec
> $(CC) $(ldflags) -o $@ $(preparer_objs) $(ldlibs) $(blake3_ldlibs)

$(pixel_preparer_bin): $(pixel_preparer_objs) | $(builddir)/libexec
> $(CC) $(ldflags) -o $@ $(pixel_preparer_objs) $(media_ldlibs) $(ldlibs)

$(configuration_bin): $(configuration_objs) | $(builddir)/libexec
> $(CC) $(ldflags) -o $@ $(configuration_objs) $(ldlibs)

$(resolver_bin): $(resolver_objs) | $(builddir)/libexec
> $(CC) $(ldflags) -o $@ $(resolver_objs) $(ldlibs) $(idn_ldlibs)

$(keyboard_bin): $(keyboard_objs) | $(builddir)/libexec
> $(CC) $(ldflags) -o $@ $(keyboard_objs) $(xkb_ldlibs) $(tracy_ldlibs)

$(wallpaper_gpu_bin): $(wallpaper_gpu_objs) | $(builddir)/libexec
> $(CC) $(ldflags) -o $@ $(wallpaper_gpu_objs) $(vulkan_ldlibs) $(drm_ldlibs) $(tracy_ldlibs) -lm

$(wallpaper_decode_bin): $(wallpaper_decode_objs) | $(builddir)/libexec
> $(CC) $(ldflags) -o $@ $(wallpaper_decode_objs) $(media_ldlibs) $(blake3_ldlibs) $(wallpaper_codec_ldlibs) $(tracy_ldlibs) -lm

$(backend_bin): $(backend_objs) $(compiler_id_obj) | $(builddir)/libexec
> $(CC) $(compiler_back_flags) -o $@ $(backend_objs) $(compiler_id_obj) $(compiler_back_libs)

$(civil_backend_bin): $(civil_backend_objs) | $(builddir)/libexec
> $(CC) $(ldflags) -shared $(if $(SANITIZE),,-Wl,-z,defs) -Wl,-soname,libgaybar-civil.so -o $@ $(civil_backend_objs) $(text_ldlibs) $(civil_ldlibs) $(tracy_ldlibs)

# ---- per-object flags & dependencies -----------------------------------------
$(builddir)/app/graphics.o $(builddir)/gpu/records.o $(builddir)/wayland/shell.o: private cppflags += $(drm_cppflags)
$(builddir)/app/wallpaper.o: private cppflags += $(wayland_cppflags) $(drm_cppflags) $(vulkan_cppflags) -Isrc/material
$(builddir)/wallpaper/plan.o: private cppflags += -Isrc/material
$(wallpaper_engine_objs): private cflags := -std=c23 -Wall -Wextra -Werror=implicit-function-declaration -Werror=incompatible-pointer-types -Werror=return-type $(cflags.$(PROFILE)) -ffp-contract=off -fno-omit-frame-pointer $(if $(SANITIZE),-fsanitize=$(SANITIZE) -fno-sanitize-recover=all) $(if $(filter 1,$(LTO)),-flto) $(CFLAGS)
$(builddir)/wallpaper/worker_main.o $(builddir)/wallpaper/transition.o: private cppflags += -Isrc/wallpaper -Isrc/material $(vulkan_cppflags)
$(builddir)/wallpaper/renderer.o: private cppflags += -Isrc/wallpaper -Isrc/material --embed-dir=$(wallpaper_spirv_dir) --embed-dir=src/wallpaper/shaders $(vulkan_cppflags) $(drm_cppflags)
$(builddir)/wallpaper/decode_main.o $(builddir)/wallpaper/plan_resolve.o: private cppflags += -Isrc/material
$(builddir)/wallpaper/image.o: private cppflags += $(wallpaper_codec_cppflags)
$(material_objs): private cppflags += -Isrc/material
$(builddir)/wallpaper-shaders.config: private embedded_input := $(wallpaper_spirv_dir) $(vulkan_cppflags) $(wallpaper_codec_cppflags)
$(builddir)/wallpaper-shaders.config: FORCE | $(builddir)
> @set -eu; tmp="$@.tmp.$$$$"; trap 'rm -f "$$tmp"' EXIT; \
>   printf '%s\n' $(call sh_quote,$(embedded_input)) > "$$tmp"; \
>   if ! cmp -s "$$tmp" "$@"; then mv -f "$$tmp" "$@"; fi
ifeq ($(strip $(WALLPAPER_SHADER_DIR)),)
$(wallpaper_spirv_dir)/.built: src/wallpaper/shaders/build.py $(wildcard src/wallpaper/shaders/*.slang src/material/shaders/*.slang src/material/shaders/*.inc) | $(builddir)
> @mkdir -p $(wallpaper_spirv_dir)
> $(PYTHON) src/wallpaper/shaders/build.py $(wallpaper_spirv_dir)
> @touch $@
endif
$(builddir)/wallpaper/renderer.o: $(wallpaper_spirv_prereqs) $(builddir)/wallpaper-shaders.config src/wallpaper/shaders/native_tint_ramp.rgba16f src/wallpaper/shaders/native_tint_gradient.bin
$(builddir)/wallpaper/image.o $(wallpaper_gpu_bin) $(wallpaper_decode_bin): $(builddir)/wallpaper-shaders.config
$(builddir)/wayland/shell.o: src/wayland/srgb.icc
$(builddir)/keyboard/map.o: private cppflags += $(xkb_cppflags)
$(builddir)/net/lookup.o: private cppflags += $(idn_cppflags)
$(builddir)/worker/runtime.o $(builddir)/worker/policy.o $(builddir)/worker/child.o: private cppflags += $(wamr_cppflags)
$(builddir)/compiler/compiler.o: private cppflags += $(compiler_cppflags) -I$(builddir)
$(backend_objs): private cppflags += $(compiler_cppflags) -I$(builddir)
$(builddir)/source/content.o: private cppflags += $(blake3_cppflags)
# Compare the effective inputs on each invocation. Changing the installed
# bundle or map rebuilds just the objects which embed those constants.
$(builddir)/installed-bundle.config: private embedded_input := $(NIX_IMMUTABLE_BUNDLE)
$(builddir)/seed-map.config: private embedded_input := $(if $(strip $(NIX_IMMUTABLE_BUNDLE)),$(WORKSPACE_EXTENTS))
$(builddir)/installed-bundle.config $(builddir)/seed-map.config: FORCE | $(builddir)
> @set -eu; tmp="$@.tmp.$$$$"; trap 'rm -f "$$tmp"' EXIT; \
>   printf '%s\n' $(call sh_quote,$(embedded_input)) > "$$tmp"; \
>   if ! cmp -s "$$tmp" "$@"; then mv -f "$$tmp" "$@"; fi
$(builddir)/app/configuration.o $(builddir)/system/publication.o: $(builddir)/installed-bundle.config
$(builddir)/system/publication.o: $(builddir)/seed-map.config
ifneq ($(strip $(NIX_IMMUTABLE_BUNDLE)),)
$(builddir)/app/configuration.o: private cppflags += -DGAYBAR_NIX_BUNDLE_PATH='"$(NIX_IMMUTABLE_BUNDLE)"'
ifneq ($(strip $(WORKSPACE_EXTENTS)),)
$(builddir)/system/publication.o: private cppflags += -DGB_PACKAGED_SEED='"$(NIX_IMMUTABLE_BUNDLE)/workspace/workspace.ext4"' -DGB_SEED_EXTENTS='"$(WORKSPACE_EXTENTS)"'
$(builddir)/system/publication.o: $(WORKSPACE_EXTENTS)
endif
endif
$(builddir)/artifact/artifact.o: private cppflags += $(crypto_cppflags)
$(wayland_objs) $(builddir)/app/output.o: private cppflags += $(wayland_cppflags) -I$(protocol_dir) -Isrc/material
$(builddir)/app/preview.o $(builddir)/app/gpu_check.o $(builddir)/app/graphics.o: private cppflags += $(wayland_cppflags)
$(builddir)/model/model.o $(builddir)/model/binding.o $(builddir)/protocol/configuration.o $(builddir)/config/glob.o $(builddir)/scene/paint.o: private cppflags += $(text_cppflags)
$(builddir)/civil/pattern.o $(builddir)/pic/civil/pattern.o: private cppflags += $(text_cppflags)
$(civil_icu_objs): private cppflags += $(text_cppflags) $(civil_cppflags)
$(builddir)/config/templates.o: $(wildcard src/config/templates/*.kdl)
$(builddir)/config/schema.o $(builddir)/broker/service.o: vendor/freebsd/tree.h
$(builddir)/providers/tray_roster.o $(builddir)/providers/tray_host.o $(builddir)/module/bus_owners.o: vendor/xxhash/xxhash.h
$(filter $(builddir)/wayland/%,$(objs)) $(builddir)/app/output.o: $(protocol_clients)
# Both binaries privately link the same ID. Hash their ordered inputs before
# adding the ID, so generating it has no dependency on its own value.
# The package's final install prefix can move without changing its adapter.
compiler_wrapper_ldflags = $(if $(out),$(subst $(out)/,@output@/,$(NIX_LDFLAGS)),$(NIX_LDFLAGS))
compiler_identity_link_args = $(call sh_quote,$(compiler_path)) $(call sh_quote,$(compiler_front_flags)) \
  $(call sh_quote,$(compiler_front_libs)) $(call sh_quote,$(compiler_back_flags)) \
  $(call sh_quote,$(compiler_back_libs)) $(call sh_quote,$(compiler_wrapper_ldflags))
ifneq ($(compiler_ir),)
# The Nix wrapper appends a package-wide seed after the command line. Give
# each LTO input its own stable seed, including when the output prefix moves.
$(compiler_objs) $(backend_objs): private export NIX_CFLAGS_COMPILE := $(filter-out -frandom-seed=%,$(NIX_CFLAGS_COMPILE))
# GCC also streams the build directory for relative source locations in IR.
compiler_debug_root := /usr/src/debug/gaybar
$(compiler_objs) $(backend_objs): private cflags += -frandom-seed=$(patsubst $(builddir)/%,%,$@) \
  $(call sh_quote,-fdebug-prefix-map=$(CURDIR)=$(compiler_debug_root)) \
  -fdebug-prefix-map=src/=$(compiler_debug_root)/src/ -fdebug-prefix-map=vendor/=$(compiler_debug_root)/vendor/
endif
$(compiler_link_config): FORCE | $(builddir)
> @set -eu; temporary="$@.tmp.$$$$"; trap 'rm -f "$$temporary"' EXIT; \
>   printf '%s\n' $(compiler_identity_link_args) $(call sh_quote,$(NIX_LDFLAGS)) > "$$temporary"; \
>   if ! cmp -s "$$temporary" "$@"; then mv -f "$$temporary" "$@"; fi
$(compiler_identity): $(compiler_objs) $(backend_objs) $(compiler_link_config) Makefile | $(builddir)
> @set -eu; temporary="$@.tmp.$$$$"; one="$$temporary.o"; trap 'rm -f "$$temporary" "$$one"' EXIT; \
>   { printf '%s\n' $(compiler_identity_link_args); \
>     for member in $(compiler_members); do \
>       printf '%s\n' "$$member"; input=$(call sh_quote,$(builddir))/"$$member"; \
>       $(if $(compiler_ir),sha256sum < "$$input",$(OBJCOPY) --strip-debug "$$input" "$$one"; sha256sum < "$$one"); \
>     done; } > "$$temporary"; \
>   digest=$$(sha256sum < "$$temporary"); \
>   printf '#include "compiler/codegen.h"\nconst char gb_compiler_adapter_id[] = "sha256:%s";\n' "$${digest%% *}" > "$$temporary"; \
>   mv -f "$$temporary" "$@"
$(compiler_id_obj): $(compiler_identity) $(compile_config) Makefile | $(builddir)
> $(CC) $(cppflags) $(cflags) -fPIC -MMD -MP -MF $(@:.o=.d) -c -o $@ $<

$(builddir)/%.o: src/%.c | $(builddir)
> @mkdir -p $(@D)
> $(CC) $(cppflags) $(cflags) -MMD -MP -MF $(@:.o=.d) -c -o $@ $<

$(builddir)/pic/%.o: src/%.c | $(builddir)
> @mkdir -p $(@D)
> $(CC) $(cppflags) $(cflags) -fPIC -MMD -MP -MF $(@:.o=.d) -c -o $@ $<

$(protocol_config): FORCE | $(builddir)
> @set -eu; temporary="$@.tmp.$$$$"; trap 'rm -f "$$temporary"' EXIT; \
>   printf '%s\n' $(call sh_quote,$(WAYLAND_SCANNER) $(shell command -v $(WAYLAND_SCANNER))) > "$$temporary"; \
>   if ! cmp -s "$$temporary" "$@"; then mv -f "$$temporary" "$@"; fi

$(protocol_dir)/%-client.h: protocol/%.xml $(protocol_config) Makefile | $(protocol_dir)
> $(WAYLAND_SCANNER) client-header $< $@
$(protocol_dir)/%-server.h: protocol/%.xml $(protocol_config) Makefile | $(protocol_dir)
> $(WAYLAND_SCANNER) server-header $< $@
$(protocol_dir)/%.c: protocol/%.xml $(protocol_config) Makefile | $(protocol_dir)
> $(WAYLAND_SCANNER) private-code $< $@
$(protocol_dir)/%.o: $(protocol_dir)/%.c | $(protocol_dir)
> $(CC) $(cppflags) $(cflags) -MMD -MP -MF $(@:.o=.d) -c -o $@ $<

# ---- WebAssembly providers & test fixtures -----------------------------------
$(fixture_config): FORCE | $(builddir)
> @set -eu; temporary="$@.tmp.$$$$"; trap 'rm -f "$$temporary"' EXIT; \
>   printf '%s\n' $(call sh_quote,$(WAT2WASM) $(shell command -v $(WAT2WASM))) > "$$temporary"; \
>   if ! cmp -s "$$temporary" "$@"; then mv -f "$$temporary" "$@"; fi

$(wasm_dir)/%.wasm: tests/wasm/%.wat $(fixture_config) Makefile | $(wasm_dir)
> $(WAT2WASM) $< -o $@

$(guest_config): FORCE | $(builddir)
> $(if $(and $(strip $(WASM_CC)),$(strip $(WASM_LD)),$(strip $(WASI_LIBC)),$(strip $(WASI_HEADERS)),$(strip $(WASI_BUILTINS))),,$(error Incomplete Wasm toolchain: enter the development shell or set WASM_CC, WASM_LD, WASI_LIBC, WASI_HEADERS and WASI_BUILTINS))
> @set -eu; temporary="$@.tmp.$$$$"; trap 'rm -f "$$temporary"' EXIT; \
>   printf '%s\n' $(call sh_quote,$(WASM_CC) $(guest_flags) $(WASI_BUILTINS)) > "$$temporary"; \
>   if ! cmp -s "$$temporary" "$@"; then mv -f "$$temporary" "$@"; fi

$(module_dir)/%.wasm: src/providers/%.c $(guest_sources) $(guest_headers) $(guest_config) Makefile | $(module_dir)
> $(WASM_CC) $(guest_flags) $(guest_sources) $< -L$(WASI_LIBC)/lib/wasm32-wasip1 -lc $(WASI_BUILTINS) -o $@

$(module_dir)/mpd.wasm: src/providers/mpd.c src/providers/mpd_data.c src/providers/mpd_control.c src/protocol/mpd.c $(guest_sources) $(guest_headers) $(guest_config) Makefile | $(module_dir)
> $(WASM_CC) $(guest_flags) $(guest_sources) src/providers/mpd_data.c src/providers/mpd_control.c src/protocol/mpd.c $< -L$(WASI_LIBC)/lib/wasm32-wasip1 -lc $(WASI_BUILTINS) -o $@

$(module_dir)/datetime.wasm: src/providers/datetime.c src/providers/datetime_clock.c src/providers/datetime_frame.c $(guest_sources) $(guest_headers) $(guest_config) Makefile | $(module_dir)
> $(WASM_CC) $(guest_flags) $(guest_sources) src/providers/datetime_clock.c src/providers/datetime_frame.c $< -L$(WASI_LIBC)/lib/wasm32-wasip1 -lc $(WASI_BUILTINS) -o $@

$(module_dir)/tray.wasm: src/providers/tray.c $(tray_guest_sources) protocol/status-notifier-watcher.xml vendor/xxhash/xxhash.h $(BUS_CODEC_ARCHIVE) $(guest_sources) $(guest_headers) $(guest_config) Makefile | $(module_dir)
> $(WASM_CC) $(guest_flags) -isystem vendor $(guest_sources) $(tray_guest_sources) $< $(BUS_CODEC_ARCHIVE) -L$(WASI_LIBC)/lib/wasm32-wasip1 -lc $(WASI_BUILTINS) -o $@

$(wasm_dir)/image_probe.wasm: tests/wasm/image_probe.c src/protocol/pixels.c $(guest_sources) $(guest_headers) $(guest_config) Makefile | $(wasm_dir)
> $(WASM_CC) $(guest_flags) $(guest_sources) src/protocol/pixels.c $< -L$(WASI_LIBC)/lib/wasm32-wasip1 -lc $(WASI_BUILTINS) -o $@

$(wasm_dir)/%.wasm: tests/wasm/%.c $(guest_sources) $(guest_headers) $(guest_config) Makefile | $(wasm_dir)
> $(WASM_CC) $(guest_flags) $(guest_sources) $< -L$(WASI_LIBC)/lib/wasm32-wasip1 -lc $(WASI_BUILTINS) -o $@

# ---- test peers & consolidated suites ----------------------------------------
$(peer_bin): tests/helpers/worker_peer.c $(builddir)/worker/wire.o $(compile_config) | $(builddir)/tests
> $(CC) $(cppflags) -Itests $(cflags) -MMD -MP -MF $@.d $(ldflags) -o $@ $< $(builddir)/worker/wire.o $(ldlibs)

$(resource_peer): tests/helpers/resource_peer.c $(builddir)/worker/channel.o $(builddir)/worker/wire.o $(compile_config) | $(builddir)/tests
> $(CC) $(cppflags) -Itests $(cflags) -MMD -MP -MF $@.d $(ldflags) -o $@ $< $(builddir)/worker/channel.o $(builddir)/worker/wire.o $(ldlibs)

$(bad_backend): tests/helpers/bad_codegen.c $(compile_config) | $(builddir)/tests
> $(CC) $(cppflags) $(cflags) -fPIC -MMD -MP -MF $@.d $(ldflags) -shared -o $@ $< $(ldlibs)

$(render_peer): tests/helpers/render_peer.c $(builddir)/worker/channel.o $(builddir)/worker/channel_resource.o $(builddir)/worker/rights.o $(builddir)/worker/wire.o $(compile_config) | $(builddir)/tests
> $(CC) $(cppflags) -Itests $(cflags) -MMD -MP -MF $@.d $(ldflags) -o $@ $< $(builddir)/worker/channel.o $(builddir)/worker/channel_resource.o $(builddir)/worker/rights.o $(builddir)/worker/wire.o $(ldlibs)

$(resolver_peer): tests/helpers/resolver_peer.c $(builddir)/worker/channel.o $(builddir)/worker/wire.o $(compile_config) | $(builddir)/tests
> $(CC) $(cppflags) $(cflags) -MMD -MP -MF $@.d $(ldflags) -o $@ $< $(builddir)/worker/channel.o $(builddir)/worker/wire.o $(ldlibs)

$(dial_peer): tests/helpers/dial_peer.c $(builddir)/worker/channel.o $(builddir)/worker/wire.o $(compile_config) | $(builddir)/tests
> $(CC) $(cppflags) $(cflags) -MMD -MP -MF $@.d $(ldflags) -o $@ $< $(builddir)/worker/channel.o $(builddir)/worker/wire.o $(ldlibs)

# Default test link rule: links only referenced objects from libgaybar-test.a.
$(builddir)/tests/%: tests/%.c $(test_archive) | $(builddir)/tests
> $(CC) $(cppflags) $(cflags) -MMD -MP -MF $@.d $(ldflags) -o $@ $< $(test_extra_objs) $(test_archive) $(test_extra_archives) $(ldlibs) $(tracy_ldlibs) $(blake3_ldlibs) $(test_extra_ldlibs)

# Domain-specific compiler/linker flags & prerequisites for consolidated suites:
$(builddir)/tests/scene_fault_test: private ldflags += -Wl,--wrap=malloc -Wl,--wrap=calloc -Wl,--wrap=realloc -Wl,--wrap=free -Wl,--wrap=free_sized -Wl,--wrap=memfd_create -Wl,--wrap=ftruncate -Wl,--wrap=mmap -Wl,--wrap=munmap -Wl,--wrap=fcntl -Wl,--wrap=fstat -Wl,--wrap=pread -Wl,--wrap=pwritev -Wl,--wrap=fallocate -Wl,--wrap=close -Wl,--wrap=newlocale -Wl,--wrap=freelocale

$(builddir)/tests/render_ipc_test: private cppflags += $(wayland_cppflags) -I$(protocol_dir)
$(builddir)/tests/render_ipc_test: private test_extra_objs := $(wayland_objs)
$(builddir)/tests/render_ipc_test: private test_extra_ldlibs := $(wayland_ldlibs) $(wayland_server_ldlibs)
$(builddir)/tests/render_ipc_test: $(protocol_servers) $(protocol_clients) $(wayland_objs)

$(builddir)/tests/gpu_suite_test: private cppflags += $(wayland_cppflags) $(drm_cppflags) $(gpu_cppflags) -I$(protocol_dir)
$(builddir)/tests/gpu_suite_test: private ldflags += -Wl,--wrap=gb_dmabuf_view_feedback -Wl,--wrap=gb_dmabuf_import_writable
$(builddir)/tests/gpu_suite_test: private test_extra_objs := $(wayland_objs)
$(builddir)/tests/gpu_suite_test: private test_extra_ldlibs := $(wayland_ldlibs)
$(builddir)/tests/gpu_suite_test: $(protocol_clients) $(wayland_objs)

$(builddir)/tests/image_suite_test: private cppflags += $(text_cppflags)

$(builddir)/tests/civil_suite_test $(builddir)/tests/civil_fault_test: private cppflags += $(text_cppflags) $(civil_cppflags)
$(builddir)/tests/civil_suite_test $(builddir)/tests/civil_fault_test: private test_extra_objs := $(civil_objs)
$(builddir)/tests/civil_suite_test $(builddir)/tests/civil_fault_test: private test_extra_ldlibs := $(text_ldlibs) $(civil_ldlibs)
$(builddir)/tests/civil_suite_test $(builddir)/tests/civil_fault_test: $(civil_objs) $(civil_config)
$(builddir)/tests/civil_fault_test: private ldflags += -Wl,--wrap=malloc -Wl,--wrap=calloc -Wl,--wrap=realloc -Wl,--wrap=free -Wl,--wrap=free_sized -Wl,--wrap=gb_civil_formatter_create -Wl,--wrap=gb_civil_formatter_destroy -Wl,--wrap=gb_civil_formatter_calendar -Wl,--wrap=gb_civil_formatter_compare -Wl,--wrap=gb_civil_calendar_begin -Wl,--wrap=gb_civil_calendar_advance -Wl,--wrap=gb_civil_calendar_destroy -Wl,--wrap=gb_civil_zone_data_create -Wl,--wrap=gb_civil_zone_names_create -Wl,--wrap=gb_civil_zone_names_begin -Wl,--wrap=gb_civil_zone_names_advance -Wl,--wrap=gb_civil_zone_names_destroy

$(builddir)/tests/datetime_unit_test: private test_extra_objs := $(builddir)/providers/datetime_clock.o $(builddir)/providers/datetime_frame.o
$(builddir)/tests/datetime_unit_test: $(builddir)/providers/datetime_clock.o $(builddir)/providers/datetime_frame.o

$(builddir)/tests/tray_unit_test: private ldflags += -Wl,--wrap=malloc -Wl,--wrap=calloc -Wl,--wrap=realloc -Wl,--wrap=free

$(builddir)/tests/tray_menu_test: private cppflags += $(wayland_cppflags) $(systemd_cppflags) -I$(protocol_dir)
$(builddir)/tests/tray_menu_test: private test_extra_objs := $(wayland_objs)
$(builddir)/tests/tray_menu_test: private test_extra_ldlibs := $(wayland_ldlibs) $(wayland_server_ldlibs) $(systemd_ldlibs)
$(builddir)/tests/tray_menu_test: $(protocol_servers) $(protocol_clients) $(wayland_objs)

$(builddir)/tests/mpd_unit_test: private ldflags += -Wl,--wrap=malloc -Wl,--wrap=calloc -Wl,--wrap=realloc -Wl,--wrap=free
$(builddir)/tests/mpd_unit_test: private test_extra_objs := $(builddir)/providers/mpd_control.o $(builddir)/providers/mpd_data.o $(builddir)/protocol/mpd.o $(builddir)/module/sdk.o
$(builddir)/tests/mpd_unit_test: $(builddir)/providers/mpd_control.o $(builddir)/providers/mpd_data.o $(builddir)/protocol/mpd.o $(builddir)/module/sdk.o

$(builddir)/tests/wayland_input_suite_test: private cppflags += $(wayland_cppflags) $(xkb_cppflags) $(drm_cppflags) -I$(protocol_dir)
$(builddir)/tests/wayland_input_suite_test: private ldflags += -Wl,--wrap=pidfd_spawn -Wl,--wrap=malloc -Wl,--wrap=calloc -Wl,--wrap=realloc -Wl,--wrap=strdup -Wl,--wrap=free -Wl,--wrap=free_sized -Wl,--wrap=gb_reactor_source_duplicate -Wl,--wrap=gb_reactor_watch -Wl,--wrap=gb_reactor_cancel -Wl,--wrap=wl_proxy_marshal_flags -Wl,--wrap=gb_dashboard_observe_actions -Wl,--wrap=gb_dashboard_action_submit -Wl,--wrap=gb_dashboard_action_next -Wl,--wrap=gb_scopes_action_release
$(builddir)/tests/wayland_input_suite_test: private test_extra_objs := $(builddir)/app/input.o $(builddir)/keyboard/map.o $(wayland_objs)
$(builddir)/tests/wayland_input_suite_test: private test_extra_ldlibs := $(wayland_ldlibs) $(wayland_server_ldlibs) $(xkb_ldlibs)
$(builddir)/tests/wayland_input_suite_test: $(protocol_servers) $(protocol_clients) $(keyboard_config) $(builddir)/app/input.o $(builddir)/keyboard/map.o $(wayland_objs)

$(builddir)/tests/wayland_run_suite_test: private cppflags += $(wayland_cppflags) $(xkb_cppflags) -I$(protocol_dir)
$(builddir)/tests/wayland_run_suite_test: private test_extra_objs := $(wayland_objs)
$(builddir)/tests/wayland_run_suite_test: private test_extra_ldlibs := $(wayland_ldlibs) $(wayland_server_ldlibs) $(xkb_ldlibs)
$(builddir)/tests/wayland_run_suite_test: $(protocol_servers) $(protocol_clients) $(keyboard_config) $(wayland_objs)

$(builddir)/tests/reactor_suite_test: private ldflags += -Wl,--wrap=gb_sys_ring_setup -Wl,--wrap=gb_sys_ring_register -Wl,--wrap=gb_sys_ring_enter -Wl,--wrap=gb_sys_monotonic -Wl,--wrap=calloc -Wl,--wrap=mmap -Wl,--wrap=mremap -Wl,--wrap=close

$(builddir)/tests/worker_compiler_suite_test: private cppflags += $(wamr_cppflags) $(compiler_cppflags) $(crypto_cppflags) -I$(builddir)
$(builddir)/tests/worker_compiler_suite_test: private ldflags += $(if $(SANITIZE),,-Wl,--gc-sections -Wl,--exclude-libs,ALL) -Wl,--wrap=malloc -Wl,--wrap=calloc -Wl,--wrap=realloc -Wl,--wrap=fcntl -Wl,--wrap=pidfd_spawn -Wl,--wrap=renameat -Wl,--wrap=unlinkat -Wl,--wrap=fsync -Wl,--wrap=pwrite -Wl,--wrap=sendmsg -Wl,--wrap=recvmsg -Wl,--wrap=gb_reactor_source_adopt -Wl,--wrap=gb_reactor_watch -Wl,--wrap=gb_reactor_at -Wl,--wrap=gb_reactor_io -Wl,--wrap=gb_reactor_message -Wl,--wrap=gb_reactor_reschedule -Wl,--wrap=gb_reactor_cancel -Wl,--wrap=sched_getaffinity -Wl,--wrap=sched_setaffinity -Wl,--wrap=sched_getcpu -Wl,--wrap=gb_host_cpu_probe -Wl,--wrap=gb_host_cpu_free
$(builddir)/tests/worker_compiler_suite_test: private test_extra_objs := $(addprefix $(builddir)/,worker/runtime.o worker/policy.o worker/calendar.o worker/channel.o worker/channel_resource.o compiler/cpu.o)
$(builddir)/tests/worker_compiler_suite_test: private test_extra_ldlibs := $(wamr_ldlibs) $(cpu_ldlibs) $(crypto_ldlibs)
$(builddir)/tests/worker_compiler_suite_test: $(addprefix $(builddir)/,worker/runtime.o worker/policy.o worker/calendar.o worker/channel.o worker/channel_resource.o compiler/cpu.o)

$(builddir)/tests/service_suite_test: private cppflags += $(idn_cppflags)
$(builddir)/tests/service_suite_test: private ldflags += -Wl,--wrap=malloc -Wl,--wrap=calloc -Wl,--wrap=realloc -Wl,--wrap=free -Wl,--wrap=clock_gettime -Wl,--wrap=getaddrinfo -Wl,--wrap=freeaddrinfo -Wl,--wrap=gb_sys_monotonic -Wl,--wrap=gb_reactor_socket -Wl,--wrap=gb_reactor_at -Wl,--wrap=gb_reactor_source_adopt -Wl,--wrap=gb_reactor_source_duplicate -Wl,--wrap=gb_reactor_watch -Wl,--wrap=gb_reactor_connect -Wl,--wrap=gb_reactor_io -Wl,--wrap=gb_reactor_cancel -Wl,--wrap=gb_reactor_retire -Wl,--wrap=gb_reactor_source_release -Wl,--wrap=gb_stream_start -Wl,--wrap=gb_stream_prepare_receive -Wl,--wrap=gb_stream_progress -Wl,--wrap=gb_stream_next -Wl,--wrap=gb_stream_status -Wl,--wrap=gb_clock_queue_observe -Wl,--wrap=gb_buffer_reserve -Wl,--wrap=gb_worker_start_resolver -Wl,--wrap=gb_worker_progress -Wl,--wrap=gb_worker_next -Wl,--wrap=gb_worker_abort -Wl,--wrap=gb_worker_shutdown -Wl,--wrap=gb_worker_destroy -Wl,--wrap=gb_worker_take_output
$(builddir)/tests/service_suite_test: private test_extra_objs := $(builddir)/net/lookup.o
$(builddir)/tests/service_suite_test: private test_extra_ldlibs := $(idn_ldlibs)
$(builddir)/tests/service_suite_test: $(builddir)/net/lookup.o

$(builddir)/tests/provider_broker_suite_test: private ldflags += -Wl,--wrap=malloc -Wl,--wrap=calloc

$(builddir)/tests/configured_scopes_suite_test: private ldflags += -Wl,--wrap=malloc -Wl,--wrap=calloc -Wl,--wrap=fcntl -Wl,--wrap=gb_sys_monotonic -Wl,--wrap=gb_reactor_cancel -Wl,--wrap=gb_reactor_retire -Wl,--wrap=gb_configured_start -Wl,--wrap=gb_configured_progress -Wl,--wrap=gb_configured_status -Wl,--wrap=gb_configured_wait_deadline -Wl,--wrap=gb_configured_stop -Wl,--wrap=gb_configured_graceful_stop -Wl,--wrap=gb_configured_destroy -Wl,--wrap=gb_configured_diagnostic -Wl,--wrap=gb_configured_get_model -Wl,--wrap=gb_configured_deliver

$(builddir)/tests/config_schema_suite_test: private cppflags += $(text_cppflags)
$(builddir)/tests/config_schema_suite_test: private ldflags += -Wl,--wrap=malloc -Wl,--wrap=calloc -Wl,--wrap=realloc -Wl,--wrap=free_sized -Wl,--wrap=memfd_create -Wl,--wrap=writev -Wl,--wrap=fcntl -Wl,--wrap=fstat -Wl,--wrap=mmap -Wl,--wrap=munmap -Wl,--wrap=gb_worker_start_configuration -Wl,--wrap=gb_worker_invoke_borrowed -Wl,--wrap=gb_worker_invoke_resource -Wl,--wrap=gb_worker_progress -Wl,--wrap=gb_worker_next -Wl,--wrap=gb_worker_abort -Wl,--wrap=gb_worker_take_resource -Wl,--wrap=gb_worker_destroy -Wl,--wrap=gb_declarations_map_trusted

$(builddir)/tests/model_binding_suite_test: private cppflags += $(text_cppflags)
$(builddir)/tests/model_binding_suite_test: private ldflags += -Wl,--wrap=malloc -Wl,--wrap=calloc -Wl,--wrap=realloc -Wl,--wrap=free -Wl,--wrap=newlocale -Wl,--wrap=gb_model_find_row -Wl,--wrap=gb_worker_start_preparer -Wl,--wrap=gb_worker_invoke_borrowed -Wl,--wrap=gb_worker_progress -Wl,--wrap=gb_worker_next -Wl,--wrap=gb_worker_abort -Wl,--wrap=gb_worker_take_resource -Wl,--wrap=gb_worker_destroy -Wl,--wrap=gb_model_map_trusted

$(builddir)/tests/protocol_system_suite_test: private ldflags += -Wl,--wrap=timerfd_create -Wl,--wrap=timerfd_settime -Wl,--wrap=open -Wl,--wrap=read -Wl,--wrap=write -Wl,--wrap=close -Wl,--wrap=clock_gettime -Wl,--wrap=sysconf -Wl,--wrap=getrlimit -Wl,--wrap=setrlimit

$(builddir)/tests/cli_suite_test: private test_extra_objs := $(builddir)/app/inspect.o
$(builddir)/tests/cli_suite_test: $(builddir)/app/inspect.o

$(builddir)/tests/wallpaper_suite_test: private cppflags += -Isrc/material $(vulkan_cppflags)
$(builddir)/tests/wallpaper_suite_test: private test_extra_objs := $(builddir)/wallpaper/transition.o $(builddir)/wallpaper/plan_resolve.o $(builddir)/wallpaper/image.o
$(builddir)/tests/wallpaper_suite_test: private test_extra_ldlibs := $(media_ldlibs) $(wallpaper_codec_ldlibs)
$(builddir)/tests/wallpaper_suite_test: $(builddir)/wallpaper/transition.o $(builddir)/wallpaper/plan_resolve.o $(builddir)/wallpaper/image.o

layout_bench_bin := $(builddir)/tests/layout_bench
.PHONY: layout_bench config_bench
config_bench: $(builddir)/tests/config_bench
$(builddir)/tests/config_bench: tests/helpers/config_bench.c $(prod_archive) $(compile_config) | $(builddir)/tests
> $(CC) $(cppflags) $(cflags) -MMD -MP -MF $@.d $(ldflags) -o $@ $< $(prod_archive) $(ldlibs) $(tracy_ldlibs)
program_depfiles += $(builddir)/tests/config_bench.d $(layout_bench_bin).d
layout_bench: $(layout_bench_bin)
$(layout_bench_bin): tests/layout_bench.c $(builddir)/scene/layout.o $(compile_config) | $(builddir)/tests
> $(CC) $(cppflags) $(cflags) -MMD -MP -MF $@.d $(ldflags) -o $@ $< $(builddir)/scene/layout.o -lm

# ---- parallel AOT pre-warm & parallel test runner ----------------------------
test_cache_dir := $(builddir)/test-cache
aot_stamp_dir := $(test_cache_dir)/stamps
test_fonts_conf := $(builddir)/test-fonts.conf
aot_warm_src := $(builddir)/aot-warm.c
aot_warm_bin := $(builddir)/aot-warm

define aot_warm_program
#include "protocol/configuration.h"
#include "reactor/reactor.h"
#include "system/address_space.h"
#include "system/paths.h"
#include "worker/policy.h"
#include "worker/supervisor.h"
#include "worker/wire.h"
#include <errno.h>
#include <fcntl.h>
#include <stdckdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

static uint64_t now_ns(void)
{
    struct timespec ts;
    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

int main(int argc, char **argv)
{
    if (argc < 3 || argc > 4)
        return 2;
    bool optional = (argc == 4 && strcmp(argv[3], "--optional") == 0);
    uint64_t timeout = UINT64_C(180000000000), deadline;
    const char *duration = getenv("GB_TEST_AOT_TIMEOUT");
    if (duration) {
        size_t length = strlen(duration);
        if (length > UINT32_MAX)
            return 2;
        struct gb_bytes value = {(const uint8_t *)duration, (uint32_t)length};
        if (gb_parse_duration_ns(value, false, &timeout) || !timeout)
            return 2;
    }
    if (ckd_add(&deadline, now_ns(), timeout))
        return 2;
    int cache_fd = gb_user_aot_cache();
    if (cache_fd < 0) {
        fprintf(stderr, "aot-warm: cache error %d\n", cache_fd);
        return 1;
    }
    int src_fd = open(argv[2], O_RDONLY | O_CLOEXEC);
    int out_fd = memfd_create("gaybar-aot-warm", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
    if (src_fd < 0 || out_fd < 0)
        return 1;
    struct gb_reactor *reactor = nullptr;
    struct gb_ring_config cfg = gb_ring_default_config();
    struct gb_ring_diagnostic diag = {};
    if (gb_reactor_create(&reactor, &cfg, &diag) < 0) {
        fprintf(stderr, "aot-warm: reactor create failed (%d)\n", diag.error);
        return 1;
    }
    uint64_t vm = 0;
    (void)gb_address_space_current(&vm);
    struct gb_wasm_limits limits = {
        .stack_bytes = 1048576u,
        .max_memory_pages = GB_WASM_MAX_PAGES,
        .max_input_bytes = 4u * 1024u * 1024u,
        .max_output_bytes = 4u * 1024u * 1024u,
        .capabilities = GB_WASM_CAP_ALL,
        .address_bytes = vm + (UINT64_C(8) << 30),
        .icu_bytes = UINT64_C(64) << 20,
        .calendar_work = 65536u,
    };
    struct gb_worker *worker = nullptr;
    int r = gb_worker_start_compiler(&worker, reactor, 1, argv[1], src_fd, out_fd, cache_fd, &limits, deadline, false);
    (void)close(src_fd);
    (void)close(out_fd);
    (void)close(cache_fd);
    if (r < 0 && !worker) {
        (void)gb_reactor_destroy(&reactor);
        return optional ? 0 : 1;
    }
    int compile_status = -1, cache_status = 0;
    bool closed = false, shutting_down = false;
    struct gb_io_event events[16];
    while (!closed) {
        (void)gb_worker_progress(worker);
        struct gb_worker_notice notice;
        while (gb_worker_next(worker, &notice) > 0) {
            if (notice.kind == GB_WORKER_NOTICE_READY) {
                compile_status = notice.status;
                if (!compile_status) {
                    if (notice.records != 1 || notice.length != 52 || gb_get_u32(notice.bytes) != 48)
                        cache_status = -EPROTO;
                    else
                        cache_status = (int32_t)gb_get_u32(notice.bytes + 40);
                }
                if (!shutting_down) {
                    (void)gb_worker_shutdown(worker, deadline);
                    shutting_down = true;
                }
            } else if (notice.kind == GB_WORKER_NOTICE_FAILED) {
                compile_status = notice.status ? notice.status : -1;
                if (!shutting_down) {
                    (void)gb_worker_abort(worker, -ECANCELED);
                    shutting_down = true;
                }
            } else if (notice.kind == GB_WORKER_NOTICE_CLOSED) {
                closed = true;
            }
        }
        if (closed)
            break;
        size_t count = 0;
        (void)gb_reactor_poll(reactor, events, 16, now_ns() + UINT64_C(100000000), &count);
        for (size_t i = 0; i < count; ++i)
            (void)gb_worker_accept(worker, &events[i]);
    }
    (void)gb_worker_destroy(&worker);
    (void)gb_reactor_stop(reactor);
    (void)gb_reactor_cancel_kernel(reactor, now_ns() + UINT64_C(1000000000));
    (void)gb_reactor_destroy(&reactor);
    if (cache_status) {
        fprintf(stderr, "aot-warm: cache publication for %s failed (%d)\n", argv[2], cache_status);
        return 1;
    }
    if (compile_status != 0 && !optional) {
        fprintf(stderr, "aot-warm: failed to compile %s (%d)\n", argv[2], compile_status);
        return 1;
    }
    return 0;
}
endef

$(aot_warm_src): Makefile | $(builddir)
> $(file >$@,$(aot_warm_program))

$(aot_warm_bin): $(aot_warm_src) $(prod_archive) $(compile_config) $(link_config) | $(builddir)
> $(CC) $(cppflags) $(cflags) -MMD -MP -MF $@.d $(ldflags) -o $@ $< $(prod_archive) $(ldlibs) $(tracy_ldlibs)

$(test_fonts_conf): FORCE | $(builddir)
> @set -eu; tmp="$@.tmp.$$$$"; trap 'rm -f "$$tmp"' EXIT; \
>   if test -n "$(strip $(GB_TEST_FONT_DIR))"; then \
>     printf '<fontconfig><dir>%s</dir><cachedir prefix="xdg">fontconfig</cachedir></fontconfig>\n' "$(GB_TEST_FONT_DIR)" > "$$tmp"; \
>   else \
>     printf '<fontconfig><dir>/usr/share/fonts</dir><cachedir prefix="xdg">fontconfig</cachedir></fontconfig>\n' > "$$tmp"; \
>   fi; \
>   if ! cmp -s "$$tmp" "$@"; then mv -f "$$tmp" "$@"; fi

$(aot_stamp_dir): | $(builddir)
> mkdir -p -m 700 $(test_cache_dir) $(test_cache_dir)/gaybar $(test_cache_dir)/gaybar/aot
> chmod 700 $(test_cache_dir) $(test_cache_dir)/gaybar $(test_cache_dir)/gaybar/aot
> mkdir -p $@

aot_mod_stamps := $(addprefix $(aot_stamp_dir)/mod-,$(addsuffix .stamp,$(provider_names)))
aot_probe_stamps := $(patsubst tests/wasm/%.c,$(aot_stamp_dir)/probe-%.stamp,$(wasm_probe_srcs))
aot_wat_stamps := $(patsubst tests/wasm/%.wat,$(aot_stamp_dir)/wat-%.stamp,$(wasm_wat_srcs))
host_arch := $(shell uname -m)
target_arch := $(firstword $(subst -, ,$(shell $(CC) -dumpmachine 2>/dev/null)))
PREWARM_AOT ?= $(if $(filter $(host_arch),$(target_arch)),1,0)
aot_stamps := $(if $(filter 1,$(PREWARM_AOT)),$(aot_mod_stamps) $(aot_probe_stamps) $(aot_wat_stamps))

$(aot_stamp_dir)/mod-%.stamp: $(module_dir)/%.wasm $(aot_warm_bin) $(compiler_bin) $(backend_bin) | $(aot_stamp_dir)
> XDG_CACHE_HOME="$(abspath $(test_cache_dir))" $(aot_warm_bin) $(compiler_bin) $<
> @touch $@

$(aot_stamp_dir)/probe-%.stamp: $(wasm_dir)/%.wasm $(aot_warm_bin) $(compiler_bin) $(backend_bin) | $(aot_stamp_dir)
> XDG_CACHE_HOME="$(abspath $(test_cache_dir))" $(aot_warm_bin) $(compiler_bin) $<
> @touch $@

$(aot_stamp_dir)/wat-%.stamp: $(wasm_dir)/%.wasm $(aot_warm_bin) $(compiler_bin) $(backend_bin) | $(aot_stamp_dir)
> XDG_CACHE_HOME="$(abspath $(test_cache_dir))" $(aot_warm_bin) $(compiler_bin) $< --optional
> @touch $@

check_runtime_deps := all $(workspace_asset_configs) $(workspace_asset_bins) $(test_peers) $(wasm_fixtures) $(wasm_probes) $(aot_stamps) $(test_fonts_conf)
check-build: $(check_runtime_deps) $(test_bins) $(aot_warm_bin)

test_stamps := $(addsuffix .passed,$(test_bins))
$(builddir)/tests/%.passed: $(builddir)/tests/% $(check_runtime_deps)
> @set -eu; \
>   export GB_TEST_BUILD_DIR="$(abspath $(builddir))" \
>          XDG_CACHE_HOME="$(abspath $(test_cache_dir))" \
>          FONTCONFIG_FILE="$(abspath $(test_fonts_conf))" \
>          GB_TEST_FONT_DIR="$(GB_TEST_FONT_DIR)" \
>          GB_TEST_MPD="$(MPD)" \
>          GB_TEST_DBUS="$(DBUS_DAEMON)"; \
>   echo "RUN $<"; \
>   "$<" > "$@.log" 2>&1 || { echo "FAIL $<:" >&2; cat "$@.log" >&2; rm -f "$@.log"; exit 1; }; \
>   mv -f "$@.log" "$@"

check: $(test_stamps)

# ---- on-demand compile_commands.json (zero subshells) ------------------------
ccdb_srcs := $(sort $(filter-out src/main.c,$(srcs)) src/keyboard/seat.c src/keyboard/composition.c src/keyboard/worker.c src/keyboard/map.c src/compiler/codegen.c src/protocol/mpd.c $(addprefix src/civil/,$(addsuffix .c,$(civil_parts))) $(test_srcs))
json_escape = $(subst ",\",$(subst \,\\,$(1)))
compile_commands.json:
> $(file >$@,[)$(foreach s,$(ccdb_srcs),$(file >>$@,  {"directory": "$(call json_escape,$(CURDIR))", "file": "$(call json_escape,$(s))", "command": "$(call json_escape,$(CC) $(cppflags) $(wayland_cppflags) $(drm_cppflags) $(xkb_cppflags) $(text_cppflags) $(civil_cppflags) $(wamr_cppflags) $(compiler_cppflags) $(crypto_cppflags) $(idn_cppflags) $(systemd_cppflags) -I$(protocol_dir) -I$(builddir) -Itests $(cflags) -c $(s))"},))$(file >>$@,  {"directory": "$(call json_escape,$(CURDIR))", "file": "src/main.c", "command": "$(call json_escape,$(CC) $(cppflags) $(cflags) -c src/main.c)"})$(file >>$@,])
> @:

# ---- install & clean ---------------------------------------------------------
install: all
> $(INSTALL) -Dm644 vendor/freebsd/LICENSE $(DESTDIR)$(prefix)/share/doc/gaybar/freebsd-tree.LICENSE
> $(INSTALL) -Dm755 $(app_bin) $(DESTDIR)$(libexecdir)/$(name)
> $(INSTALL) -Dm755 $(worker_program) $(DESTDIR)$(libexecdir)/gaybar-worker
> $(INSTALL) -Dm755 $(compiler_bin) $(DESTDIR)$(libexecdir)/gaybar-compiler
> $(INSTALL) -Dm755 $(preparer_bin) $(DESTDIR)$(libexecdir)/gaybar-prepare
> $(INSTALL) -Dm755 $(pixel_preparer_bin) $(DESTDIR)$(libexecdir)/gaybar-pixels
> $(INSTALL) -Dm755 $(configuration_bin) $(DESTDIR)$(libexecdir)/gaybar-configure
> $(INSTALL) -Dm755 $(resolver_bin) $(DESTDIR)$(libexecdir)/gaybar-resolve
> $(INSTALL) -Dm755 $(keyboard_bin) $(DESTDIR)$(libexecdir)/gaybar-keyboard
> $(INSTALL) -Dm755 $(wallpaper_gpu_bin) $(DESTDIR)$(libexecdir)/gaybar-wallpaper
> $(INSTALL) -Dm755 $(wallpaper_decode_bin) $(DESTDIR)$(libexecdir)/gaybar-wallpaper-decode
> $(INSTALL) -Dm755 $(backend_bin) $(DESTDIR)$(libexecdir)/libgaybar-codegen.so
> $(INSTALL) -Dm755 $(civil_backend_bin) $(DESTDIR)$(libexecdir)/libgaybar-civil.so
> $(INSTALL) -Dm755 $(GPU_PREPARER) $(DESTDIR)$(libexecdir)/gaybar-gpu-prepare
> $(INSTALL) -Dm755 $(RENDERER) $(DESTDIR)$(libexecdir)/gaybar-render
> $(INSTALL) -d $(DESTDIR)$(bindir)
> ln -sfn $(libexecdir)/$(name) $(DESTDIR)$(bindir)/$(name)
> ln -sfn $(libexecdir)/gaybar-worker $(DESTDIR)$(bindir)/gaybar-worker
> ln -sfn $(libexecdir)/gaybar-compiler $(DESTDIR)$(bindir)/gaybar-compiler
> $(INSTALL) -Dm644 $(module_dir)/cpu.wasm $(DESTDIR)$(libexecdir)/modules/cpu.wasm
> $(INSTALL) -Dm644 $(module_dir)/memory.wasm $(DESTDIR)$(libexecdir)/modules/memory.wasm
> $(INSTALL) -Dm644 $(module_dir)/mpd.wasm $(DESTDIR)$(libexecdir)/modules/mpd.wasm
> $(INSTALL) -Dm644 $(module_dir)/datetime.wasm $(DESTDIR)$(libexecdir)/modules/datetime.wasm
> $(INSTALL) -Dm644 $(module_dir)/tray.wasm $(DESTDIR)$(libexecdir)/modules/tray.wasm
> $(INSTALL) -Dm644 $(module_dir)/linux-rv64.wasm $(DESTDIR)$(libexecdir)/modules/linux-rv64.wasm
ifneq ($(strip $(WORKSPACE_FIRMWARE)),)
> $(INSTALL) -Dm444 $(call sh_quote,$(WORKSPACE_FIRMWARE)) $(DESTDIR)$(libexecdir)/workspace/fw_jump.bin
endif
ifneq ($(strip $(WORKSPACE_KERNEL)),)
> $(INSTALL) -Dm444 $(call sh_quote,$(WORKSPACE_KERNEL)) $(DESTDIR)$(libexecdir)/workspace/Image
endif
ifneq ($(strip $(WORKSPACE_DISK)),)
> $(INSTALL) -d $(DESTDIR)$(libexecdir)/workspace
> cp --sparse=always -- $(call sh_quote,$(WORKSPACE_DISK)) $(DESTDIR)$(libexecdir)/workspace/workspace.ext4
> chmod 444 $(DESTDIR)$(libexecdir)/workspace/workspace.ext4
endif
> mkdir -p $(DESTDIR)$(prefix)/share/licenses/gaybar/workspace
> cp -R $(WORKSPACE_LICENSES)/. $(DESTDIR)$(prefix)/share/licenses/gaybar/workspace/
ifneq ($(strip $(WORKSPACE_FIRMWARE_LICENSES)),)
> $(INSTALL) -Dm644 $(call sh_quote,$(WORKSPACE_FIRMWARE_LICENSES))/COPYING.BSD $(DESTDIR)$(prefix)/share/licenses/gaybar/workspace/opensbi/COPYING.BSD
> $(INSTALL) -Dm644 $(call sh_quote,$(WORKSPACE_FIRMWARE_LICENSES))/ThirdPartyNotices.md $(DESTDIR)$(prefix)/share/licenses/gaybar/workspace/opensbi/ThirdPartyNotices.md
endif
ifneq ($(strip $(WORKSPACE_KERNEL_LICENSE)),)
> $(INSTALL) -Dm644 $(call sh_quote,$(WORKSPACE_KERNEL_LICENSE)) $(DESTDIR)$(prefix)/share/licenses/gaybar/workspace/linux/COPYING
endif
> mkdir -p $(DESTDIR)$(prefix)/share/licenses/gaybar/bus-codec
> cp -R $(BUS_CODEC_LICENSES)/. $(DESTDIR)$(prefix)/share/licenses/gaybar/bus-codec/
> $(INSTALL) -Dm644 vendor/xxhash/LICENSE $(DESTDIR)$(prefix)/share/licenses/gaybar/xxhash/LICENSE
ifeq ($(INSTALL_COMPLETIONS),1)
> $(INSTALL) -d $(DESTDIR)$(datadir)/bash-completion/completions \
>   $(DESTDIR)$(datadir)/zsh/site-functions \
>   $(DESTDIR)$(datadir)/fish/vendor_completions.d
> $(app_bin) completions bash > $(DESTDIR)$(datadir)/bash-completion/completions/gaybar
> $(app_bin) completions zsh > $(DESTDIR)$(datadir)/zsh/site-functions/_gaybar
> $(app_bin) completions fish > $(DESTDIR)$(datadir)/fish/vendor_completions.d/gaybar.fish
> chmod 644 $(DESTDIR)$(datadir)/bash-completion/completions/gaybar \
>   $(DESTDIR)$(datadir)/zsh/site-functions/_gaybar \
>   $(DESTDIR)$(datadir)/fish/vendor_completions.d/gaybar.fish
endif

clean:
> rm -rf $(builddir) compile_commands.json

$(builddir) $(builddir)/tests $(builddir)/libexec $(workspace_dir) $(module_dir) $(wasm_dir) $(protocol_dir):
> mkdir -p $@

# A missing dependency list must be regenerated with its owner. An existing
# list can be newer than the object when Clang finishes writing its two outputs.
present_depfiles := $(wildcard $(object_depfiles) $(program_depfiles))
missing_dep_owners := $(patsubst %.d,%.o,$(filter-out $(present_depfiles),$(object_depfiles))) \
                      $(patsubst %.d,%,$(filter-out $(present_depfiles),$(program_depfiles)))
ifneq ($(strip $(missing_dep_owners)),)
$(missing_dep_owners): FORCE
endif
include $(present_depfiles)
