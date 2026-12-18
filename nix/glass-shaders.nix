{
  runCommand,
  python3,
  shader-slang,
  spirv-tools,
}:
runCommand "gaybar-glass-spirv"
  {
    nativeBuildInputs = [
      python3
      shader-slang
      spirv-tools
    ];
  }
  ''
    python3 ${../src/material/shaders}/build.py "$out/lib/gaybar/glass"
  ''
