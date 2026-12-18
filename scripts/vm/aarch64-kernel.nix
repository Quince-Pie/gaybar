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
  pname = "gaybar-qualification-linux-aarch64";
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
    patchShebangs scripts arch/arm64
  '';
  buildPhase = ''
    runHook preBuild
    export KBUILD_BUILD_USER=gaybar KBUILD_BUILD_HOST=aarch64-qualification KBUILD_BUILD_VERSION=1
    export KBUILD_BUILD_TIMESTAMP="1970-01-01 00:00:01 UTC"
    flags=(
      ARCH=arm64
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
      --enable ARM64 \
      --enable SMP \
      --set-val NR_CPUS 64 \
      --enable ARM_AMBA \
      --enable ARM_GIC \
      --enable ARM_GIC_V3 \
      --enable ARM_GIC_V3_ITS \
      --enable ARM_ARCH_TIMER \
      --enable ARM_PSCI_FW \
      --enable EFI \
      --enable EFI_STUB \
      --enable OF \
      --enable OF_EARLY_FLATTREE \
      --enable IRQ_DOMAIN \
      --enable PCI \
      --enable PCIEPORTBUS \
      --enable PCI_MSI \
      --enable PCI_HOST_COMMON \
      --enable PCI_HOST_GENERIC \
      --enable TTY \
      --enable UNIX98_PTYS \
      --enable PRINTK \
      --enable SERIAL_AMBA_PL011 \
      --enable SERIAL_AMBA_PL011_CONSOLE \
      --enable HW_RANDOM \
      --enable HW_RANDOM_VIRTIO \
      --enable BLOCK \
      --enable BLK_DEV \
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
      --enable EXT4_FS \
      --enable TMPFS \
      --enable TMPFS_POSIX_ACL \
      --enable TMPFS_XATTR \
      --enable SHMEM \
      --enable MEMFD_CREATE \
      --enable DEVTMPFS \
      --enable DEVTMPFS_MOUNT \
      --enable PROC_FS \
      --enable PROC_SYSCTL \
      --enable SYSFS \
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
      --enable MULTIUSER \
      --enable SYSVIPC \
      --enable POSIX_MQUEUE \
      --enable BINFMT_ELF \
      --enable BINFMT_SCRIPT \
      --enable FILE_LOCKING \
      --enable ADVISE_SYSCALLS \
      --enable INOTIFY_USER \
      --enable NET \
      --enable PACKET \
      --enable UNIX \
      --enable INET \
      --enable IPV6 \
      --enable NETDEVICES \
      --enable LOOPBACK \
      --enable NETWORK_FILESYSTEMS \
      --enable NET_9P \
      --enable NET_9P_FD \
      --enable NET_9P_VIRTIO \
      --enable 9P_FS \
      --enable 9P_FS_POSIX_ACL \
      --enable 9P_FS_SECURITY \
      --enable HIGH_RES_TIMERS \
      --enable NO_HZ_IDLE \
      --enable POSIX_TIMERS \
      --enable POSIX_CPU_TIMERS_TASK_WORK \
      --enable RTC_CLASS \
      --enable RTC_HCTOSYS \
      --set-str RTC_HCTOSYS_DEVICE rtc0 \
      --enable RTC_DRV_PL031 \
      --enable BPF \
      --enable SECCOMP \
      --enable SECCOMP_FILTER \
      --enable CGROUPS \
      --enable MEMCG \
      --enable CGROUP_SCHED \
      --enable CGROUP_PIDS \
      --enable PSI \
      --enable NAMESPACES \
      --enable UTS_NS \
      --enable IPC_NS \
      --enable USER_NS \
      --enable PID_NS \
      --enable NET_NS \
      --enable CROSS_MEMORY_ATTACH \
      --enable KCMP \
      --enable ARM64_PTR_AUTH \
      --enable ARM64_PTR_AUTH_KERNEL \
      --enable ARM64_BTI \
      --enable ARM64_SVE \
      --enable ASIMD \
      --enable FPSIMD \
      --disable MODULES \
      --disable DEBUG_INFO_BTF \
      --disable LOCALVERSION_AUTO
    make "''${flags[@]}" olddefconfig
    for symbol in 64BIT ARM64 SMP IO_URING PCI PCI_HOST_GENERIC VIRTIO_PCI VIRTIO_BLK \
      HW_RANDOM_VIRTIO SERIAL_AMBA_PL011_CONSOLE RTC_DRV_PL031 SECCOMP SECCOMP_FILTER \
      CGROUPS PSI NET UNIX INET NET_9P_VIRTIO 9P_FS EXT4_FS \
      TMPFS MEMFD_CREATE DEVTMPFS_MOUNT PROC_FS SYSFS EVENTFD SIGNALFD TIMERFD FUTEX \
      MULTIUSER BINFMT_ELF BINFMT_SCRIPT; do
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
    grep -Eq 'Machine: +AArch64' kernel-elf.txt
    test -s arch/arm64/boot/Image
    grep -Eq '^6\.18([.]|$)' include/config/kernel.release
  '';
  installPhase = ''
    install -Dm444 arch/arm64/boot/Image "$out/Image"
    install -m444 .config "$out/kernel.config"
    install -m444 include/config/kernel.release kernel-elf.txt System.map COPYING "$out/"
    (cd "$out" && sha256sum Image kernel.config > SHA256SUMS)
  '';
  dontStrip = true;
  dontPatchELF = true;
}
