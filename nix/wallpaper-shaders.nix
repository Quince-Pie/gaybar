{
  runCommand,
  python3,
  shader-slang,
  spirv-tools,
}:
runCommand "gaybar-wallpaper-shaders"
  {
    nativeBuildInputs = [
      python3
      shader-slang
      spirv-tools
    ];
    enableParallelBuilding = true;
  }
  ''
    python3 ${../src/wallpaper/shaders}/build.py --shared ${../src/material/shaders} "$out"
  ''
