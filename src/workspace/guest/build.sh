#!/usr/bin/env bash
set -euo pipefail
adapter=$(dirname "$0")
src=${1:?Patched, pinned RVVM source directory}
out=${2:?Output directory}
project=${3:?Gaybar source root}
vt=${4:?Wasm VT archive root}
: "${WASM_CC:?Use the Gaybar guest toolchain}"
mkdir -p "$out/objects"
flags=(--target=wasm32-wasip1 -std=gnu17 -O2 -ffunction-sections -fdata-sections
       --sysroot="$WASI_LIBC" -isystem "$WASI_HEADERS/include/wasm32-wasip1"
       -I"$src/src" -I"$src/src/util" -I"$src/include" -I"$adapter" -DGAYBAR_COOPERATIVE
       -DGAYBAR_WORKSPACE_PROVIDER -I"$project/src"
       -I"${GB_GHOSTTY_KEYMAP:?generated Ghostty Linux keymap directory}"
       -DUSE_RV64 -DUSE_FPU -DUSE_SOFT_FPU_FENV -DUSE_FDT -DUSE_THREAD_EMU
       -DUSE_STDIO -DUSE_NO_STACKTRACE -DUSE_NO_DLIB -DUSE_NO_RANDSTRUCT
       -DRVVM_VERSION='"v0.7-abb3ace"' -Wno-ignored-pragmas)
units=(cpu/{riscv64_interpreter,riscv_cpu,riscv_csr,riscv_hart,riscv_mmu,riscv_priv,riscv_fpu}
       core/{rvvm,rvvm_fdt,rvvm_blk,rvvm_region,rvvm_pci,rvvm_irq,rvvm_snapshot,gdbstub,rvvm_isolation}
       devices/irq/{riscv-plic,riscv-aclint} devices/{ns16550a,syscon,rtc/rtc-goldfish,blk/nvme}
       util/{atomics,blk_io,elf_load,fpu_lib,hashmap,locking,rcu_lib,ringbuf,rvtimer,threading,utils,vector,vma_ops,stacktrace})
objects=()
for unit in "${units[@]}"; do
    obj="$out/objects/${unit//\//_}.o"
    "$WASM_CC" "${flags[@]}" -c "$src/src/$unit.c" -o "$obj"
    objects+=("$obj")
done
"$WASM_CC" "${flags[@]}" -c "$adapter/machine.c" -o "$out/objects/machine.o"
objects+=("$out/objects/machine.o")
for unit in workspace/{provider,terminal} module/{sdk,buffer,model_writer} \
            protocol/{action,block,provider,configuration,configuration_select}; do
    obj="$out/objects/${unit//\//_}.o"
    "$WASM_CC" "${flags[@]}" -std=c23 -Wall -Wextra -Werror -I"$vt/include" -c "$project/src/$unit.c" -o "$obj"
    objects+=("$obj")
done
objects+=("$vt/lib/libghostty-vt.a")
allowed=(bar.emit bar.entropy bar.monotonic_ns)
"$WASM_CC" "${flags[@]}" -nostdlib -fuse-ld="$WASM_LD" -Wl,--no-entry -Wl,--gc-sections \
    -mexec-model=reactor -Wl,--export=__wasm_call_ctors -Wl,--export=__heap_base -Wl,--export=__data_end \
    -Wl,-z,stack-size=1048576 -Wl,--max-memory=4294967296 -Wl,--strip-debug "${objects[@]}" \
    -L"$WASI_LIBC/lib/wasm32-wasip1" -lc -lm "$WASI_BUILTINS" -o "$out/linux-rv64.wasm"
wasm-objdump -x "$out/linux-rv64.wasm" > "$out/module.txt"
sed -n 's/.* <- //p' "$out/module.txt" | LC_ALL=C sort > "$out/imports.txt"
diff -u <(printf '%s\n' "${allowed[@]}") "$out/imports.txt"
if grep -q 'command_export' "$out/module.txt"; then
    echo 'unexpected per-call reactor constructor wrappers' >&2
    exit 1
fi
