{
  stdenv,
  callPackage,
  llvmPackages,
  opensbi,
  python3,
  dtc,
  workspaceKernel ? callPackage ./workspace-kernel.nix { },
}:
stdenv.mkDerivation {
  pname = "gaybar-workspace-opensbi-rv64";
  inherit (opensbi) version src;
  nativeBuildInputs = [
    llvmPackages.clang-unwrapped
    llvmPackages.llvm
    llvmPackages.lld
    python3
    dtc
  ];
  strictDeps = true;
  dontConfigure = true;
  postPatch = ''
    patchShebangs scripts
  '';
  buildPhase = ''
    runHook preBuild
    # OpenSBI expands the incoming tree when writing reserved memory and other
    # properties. RVVM places the original tree at the top of RAM. Move it to
    # the first aligned boundary past the entire loaded kernel, including BSS.
    kernel=${workspaceKernel}/Image
    read -r load extent < <(od -An --endian=little -tu8 -j8 -N16 "$kernel")
    test "$load" -eq 2097152
    test "$extent" -ge "$(stat -c%s "$kernel")"
    fdt=$(( (load + extent + 2097151) / 2097152 * 2097152 ))
    printf '%s\n' "$fdt" > fdt-offset.txt
    make -j"$NIX_BUILD_CORES" PLATFORM=generic PLATFORM_RISCV_XLEN=64 \
      LLVM=1 CC=${llvmPackages.clang-unwrapped}/bin/clang HOSTCC="$CC" \
      CROSS_COMPILE= FW_JUMP=y FW_JUMP_OFFSET=0x200000 FW_JUMP_FDT_OFFSET="$fdt" \
      FW_DYNAMIC= FW_PAYLOAD=
    runHook postBuild
  '';
  doCheck = true;
  checkPhase = ''
    elf=build/platform/generic/firmware/fw_jump.elf
    llvm-readelf -h "$elf" > firmware-elf.txt
    grep -Eq 'Class: +ELF64' firmware-elf.txt
    grep -Eq 'Machine: +RISC-V' firmware-elf.txt
    test -s build/platform/generic/firmware/fw_jump.bin
    test "$(stat -c%s build/platform/generic/firmware/fw_jump.bin)" -lt 2097152
  '';
  installPhase = ''
    install -Dm444 build/platform/generic/firmware/fw_jump.bin "$out/fw_jump.bin"
    install -m444 firmware-elf.txt fdt-offset.txt COPYING.BSD ThirdPartyNotices.md "$out/"
    (cd "$out" && sha256sum fw_jump.bin > SHA256SUMS)
  '';
  dontStrip = true;
  dontPatchELF = true;
}
