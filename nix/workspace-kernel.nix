{
  stdenv,
  linuxPackages_6_18,
  llvmPackages,
  bc,
  bison,
  flex,
  perl,
  python3,
  openssl,
  elfutils,
  pkg-config,
}:
stdenv.mkDerivation {
  pname = "gaybar-workspace-linux-rv64";
  inherit (linuxPackages_6_18.kernel) version src;
  strictDeps = true;
  nativeBuildInputs = [
    llvmPackages.clang-unwrapped
    llvmPackages.llvm
    llvmPackages.lld
    bc
    bison
    flex
    perl
    python3
    pkg-config
    openssl
  ];
  buildInputs = [
    elfutils
    openssl
  ];
  dontConfigure = true;
  enableParallelBuilding = true;
  postPatch = ''
    patchShebangs scripts arch/riscv
  '';
  buildPhase = ''
    runHook preBuild
    export KBUILD_BUILD_USER=gaybar KBUILD_BUILD_HOST=workspace KBUILD_BUILD_VERSION=1
    export KBUILD_BUILD_TIMESTAMP="1970-01-01 00:00:01 UTC"
    flags=(
      ARCH=riscv
      LLVM=1
      CC=${llvmPackages.clang-unwrapped}/bin/clang
      LD=${llvmPackages.lld}/bin/ld.lld
      AR=${llvmPackages.llvm}/bin/llvm-ar
      NM=${llvmPackages.llvm}/bin/llvm-nm
      OBJCOPY=${llvmPackages.llvm}/bin/llvm-objcopy
      OBJDUMP=${llvmPackages.llvm}/bin/llvm-objdump
      READELF=${llvmPackages.llvm}/bin/llvm-readelf
      STRIP=${llvmPackages.llvm}/bin/llvm-strip
      HOSTCC="$CC"
      HOSTCXX="$CXX"
    )
    make "''${flags[@]}" tinyconfig
    scripts/config \
      --disable CC_OPTIMIZE_FOR_SIZE \
      --enable CC_OPTIMIZE_FOR_PERFORMANCE \
      --disable SLUB_TINY \
      --enable 64BIT \
      --enable MMU \
      --enable ARCH_RV64I \
      --enable FPU \
      --enable RISCV_ISA_C \
      --enable RISCV_ISA_ZBA \
      --enable RISCV_ISA_ZBB \
      --enable RISCV_ISA_ZBC \
      --enable RISCV_ISA_ZBKB \
      --enable RISCV_ISA_ZICBOM \
      --enable RISCV_ISA_ZICBOZ \
      --enable RISCV_ISA_ZICBOP \
      --enable RISCV_ISA_FALLBACK \
      --enable RISCV_MISALIGNED \
      --enable RISCV_SCALAR_MISALIGNED \
      --enable RISCV_PROBE_UNALIGNED_ACCESS \
      --enable SMP \
      --set-val NR_CPUS 8 \
      --enable RISCV_SBI \
      --enable RISCV_INTC \
      --enable SIFIVE_PLIC \
      --enable RISCV_TIMER \
      --enable OF \
      --enable OF_EARLY_FLATTREE \
      --enable IRQ_DOMAIN \
      --enable REGMAP \
      --enable REGMAP_MMIO \
      --enable MFD_SYSCON \
      --enable POWER_RESET \
      --enable POWER_RESET_SYSCON \
      --enable POWER_RESET_SYSCON_POWEROFF \
      --enable SYSCON_REBOOT_MODE \
      --enable RTC_CLASS \
      --enable RTC_HCTOSYS \
      --set-str RTC_HCTOSYS_DEVICE rtc0 \
      --enable RTC_DRV_GOLDFISH \
      --enable PCI \
      --enable PCIEPORTBUS \
      --enable PCI_MSI \
      --enable PCI_HOST_COMMON \
      --enable PCI_HOST_GENERIC \
      --enable PCI_ECAM \
      --enable BLOCK \
      --enable BLK_DEV \
      --enable NVME_CORE \
      --enable BLK_DEV_NVME \
      --enable BLK_DEV_INITRD \
      --enable RD_GZIP \
      --enable BLK_DEV_LOOP \
      --enable VIRTIO \
      --enable VIRTIO_MENU \
      --enable VIRTIO_PCI_LIB \
      --enable VIRTIO_PCI \
      --enable VIRTIO_MMIO \
      --enable VIRTIO_BLK \
      --enable VIRTIO_CONSOLE \
      --enable HW_RANDOM \
      --enable HW_RANDOM_VIRTIO \
      --enable TTY \
      --enable UNIX98_PTYS \
      --enable PRINTK \
      --enable SERIAL_EARLYCON \
      --enable SERIAL_EARLYCON_RISCV_SBI \
      --enable SERIAL_8250 \
      --enable SERIAL_8250_DEPRECATED_OPTIONS \
      --enable SERIAL_8250_16550A_VARIANTS \
      --enable SERIAL_8250_CONSOLE \
      --enable SERIAL_OF_PLATFORM \
      --enable EXT4_FS \
      --enable EXT4_USE_FOR_EXT2 \
      --enable EXT4_FS_POSIX_ACL \
      --enable EXT4_FS_SECURITY \
      --enable TMPFS \
      --enable TMPFS_POSIX_ACL \
      --enable TMPFS_XATTR \
      --enable SHMEM \
      --enable MEMFD_CREATE \
      --enable DEVTMPFS \
      --enable DEVTMPFS_MOUNT \
      --enable PROC_FS \
      --enable PROC_SYSCTL \
      --enable PROC_PAGE_MONITOR \
      --enable PROC_CHILDREN \
      --enable SYSFS \
      --enable MULTIUSER \
      --enable BINFMT_ELF \
      --enable BINFMT_SCRIPT \
      --enable FILE_LOCKING \
      --enable ANON_INODES \
      --enable EVENTFD \
      --enable SIGNALFD \
      --enable TIMERFD \
      --enable EPOLL \
      --enable AIO \
      --enable IO_URING \
      --enable FUTEX \
      --enable MEMBARRIER \
      --enable RSEQ \
      --enable SYSVIPC \
      --enable POSIX_MQUEUE \
      --enable ADVISE_SYSCALLS \
      --enable INOTIFY_USER \
      --enable HIGH_RES_TIMERS \
      --enable NO_HZ_IDLE \
      --enable POSIX_TIMERS \
      --enable POSIX_CPU_TIMERS_TASK_WORK \
      --enable NET \
      --enable PACKET \
      --enable UNIX \
      --enable INET \
      --enable IPV6 \
      --enable NETDEVICES \
      --enable LOOPBACK \
      --enable BPF \
      --enable SECCOMP \
      --enable SECCOMP_FILTER \
      --enable NAMESPACES \
      --enable UTS_NS \
      --enable IPC_NS \
      --enable USER_NS \
      --enable PID_NS \
      --enable NET_NS \
      --disable MODULES \
      --disable DEBUG_INFO_BTF \
      --disable LOCALVERSION_AUTO
    make "''${flags[@]}" olddefconfig
    for symbol in 64BIT MMU FPU RISCV_ISA_C RISCV_SBI SIFIVE_PLIC RISCV_TIMER \
      PCI PCI_HOST_GENERIC BLK_DEV_NVME SERIAL_8250_CONSOLE SERIAL_OF_PLATFORM \
      MFD_SYSCON POWER_RESET_SYSCON POWER_RESET_SYSCON_POWEROFF RTC_DRV_GOLDFISH \
      VIRTIO_BLK VIRTIO_MMIO VIRTIO_CONSOLE EXT4_FS DEVTMPFS_MOUNT TMPFS \
      PROC_FS PROC_SYSCTL SYSFS UNIX98_PTYS MULTIUSER FILE_LOCKING FUTEX \
      EPOLL IO_URING BINFMT_ELF BINFMT_SCRIPT; do
      grep -qx "CONFIG_$symbol=y" .config || {
        echo "Missing builtin CONFIG_$symbol" >&2
        grep "CONFIG_.*$symbol" .config >&2 || true
        exit 1
      }
    done
    make -j"$NIX_BUILD_CORES" "''${flags[@]}" Image
    runHook postBuild
  '';
  doCheck = true;
  checkPhase = ''
    ${llvmPackages.llvm}/bin/llvm-readelf -h vmlinux > kernel-elf.txt
    grep -Eq 'Class: +ELF64' kernel-elf.txt
    grep -Eq 'Machine: +RISC-V' kernel-elf.txt
    test -s arch/riscv/boot/Image
    grep -Eq '^6\.18([.]|$)' include/config/kernel.release
  '';
  installPhase = ''
    install -Dm444 arch/riscv/boot/Image "$out/Image"
    install -m444 .config "$out/kernel.config"
    install -m444 include/config/kernel.release kernel-elf.txt COPYING "$out/"
    (cd "$out" && sha256sum Image kernel.config > SHA256SUMS)
  '';
  dontStrip = true;
  dontPatchELF = true;
}
