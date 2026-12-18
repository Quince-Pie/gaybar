{
  writeShellScriptBin,
  python3,
  weston,
  niri,
  grim,
  foot,
  niri-glass,
  gaybar,
  glass-tools,
  glass-parity,
}:
let
  python = python3.withPackages (p: [
    p.numpy
    p.pillow
  ]);
in
writeShellScriptBin "glass-live-check" ''
  exec ${python}/bin/python3 ${../scripts/check-live-glass.py} \
    --foot ${foot}/bin/foot --weston ${weston}/bin/weston --outer ${niri}/bin/niri --grim ${grim}/bin/grim \
    --niri-tests ${niri-glass.glassTests}/bin/niri-glass-tests \
    --niri ${niri-glass}/bin/niri --bar ${gaybar}/bin/gaybar \
    --sample ${../examples/glass-live-popup.kdl} \
    --window ${glass-tools}/bin/gaybar-glass-window \
    --click ${glass-tools}/bin/gaybar-glass-click \
    --oracle ${glass-parity}/bin/glass-software "$@"
''
