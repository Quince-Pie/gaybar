# Keep the locked upstream package and its tests. This patch corrects ownership
# in libwayland itself; the application does not delay destruction or suppress
# LeakSanitizer to hide queued-argument leaks.
{ wayland }:
wayland.overrideAttrs (old: {
  patches = (old.patches or [ ]) ++ [ ./wayland-queued-arguments.patch ];
  doCheck = true;
})
