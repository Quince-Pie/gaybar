{
  lib,
  rustPlatform,
  fetchurl,
  runCommand,
  llvmPackages,
  ripgrep,
}:
let
  original = fetchurl {
    url = "https://static.crates.io/crates/zbus/zbus-6.2.1.crate";
    sha256 = "0ddb2961d9587ef9f24ad14cde1c3bc4c5edc9f1525932a8cffdd5bd98886eb9";
  };
  checked = runCommand "gaybar-zbus-6.2.1-checked" { } ''
    mkdir -p "$out"
    tar -xzf ${original} --strip-components=1 -C "$out"
    patch --batch --fuzz=0 -d "$out" -p1 < ${../src/module/bus_codec/patches/checked-input.patch}
  '';
in
rustPlatform.buildRustPackage {
  pname = "gaybar-bus-codec";
  version = "0.1.0-zbus-6.2.1";
  src = lib.fileset.toSource {
    root = ../.;
    fileset = lib.fileset.unions [
      ../src/module/bus_codec/Cargo.toml
      ../src/module/bus_codec/Cargo.lock
      ../src/module/bus_codec/lib.rs
      ../src/module/rust_allocator.rs
      ../src/module/bus_body.rs
      ../src/module/bus_watcher.rs
      ../src/module/bus_wire.rs
      ../src/module/bus_menu.rs
      ../src/module/bus_message.rs
      ../src/providers/tray_item.rs
    ];
  };
  cargoRoot = "src/module/bus_codec";
  buildAndTestSubdir = "src/module/bus_codec";
  cargoLock.lockFile = ../src/module/bus_codec/Cargo.lock;
  nativeBuildInputs = [
    llvmPackages.lld
    ripgrep
  ];
  postPatch = ''
    mkdir -p resources
    cp -R ${checked} resources/zbus-6.2.1
    chmod -R u+w resources/zbus-6.2.1
  '';
  buildPhase = ''
    runHook preBuild
    export CARGO_TARGET_DIR="$PWD/target"
    export CARGO_TARGET_WASM32_UNKNOWN_UNKNOWN_LINKER=wasm-ld
    cargo build --manifest-path src/module/bus_codec/Cargo.toml --frozen --offline \
      --target wasm32-unknown-unknown --release --lib -j "$NIX_BUILD_CORES"
    runHook postBuild
  '';
  doCheck = true;
  checkPhase = ''
    runHook preCheck
    cargo test --manifest-path src/module/bus_codec/Cargo.toml --frozen --offline \
      --release --lib -j "$NIX_BUILD_CORES"
    runHook postCheck
  '';
  installPhase = ''
    runHook preInstall
    install -Dm644 target/wasm32-unknown-unknown/release/libgaybar_bus_codec.a "$out/lib/libgaybar_bus_codec.a"
    mkdir -p "$out/lib/pkgconfig" "$out/share/licenses/gaybar-bus-codec/zbus"
    cp resources/zbus-6.2.1/LICENSE* "$out/share/licenses/gaybar-bus-codec/zbus/"
    rg --files --hidden --follow "$cargoDeps" -g 'LICENSE*' -g 'COPYING*' | while IFS= read -r license; do
      relative="''${license#"$cargoDeps/"}"
      install -Dm644 "$license" "$out/share/licenses/gaybar-bus-codec/$relative"
    done
    cat > "$out/lib/pkgconfig/gaybar-bus-codec.pc" <<EOF
    archive=$out/lib/libgaybar_bus_codec.a
    license_dir=$out/share/licenses/gaybar-bus-codec
    Name: gaybar-bus-codec
    Description: Pinned wire-only D-Bus codec for WAMR providers
    Version: 0.1.0
    EOF
    mkdir -p "$out/nix-support"
    cat > "$out/nix-support/setup-hook" <<EOF
    export BUS_CODEC_ARCHIVE=$out/lib/libgaybar_bus_codec.a
    export BUS_CODEC_LICENSES=$out/share/licenses/gaybar-bus-codec
    EOF
    runHook postInstall
  '';
  meta = {
    description = "Typed D-Bus wire codec for Gaybar WAMR providers";
    license = [
      lib.licenses.mit
      lib.licenses.asl20
    ];
    platforms = lib.platforms.linux;
  };
}
