# Evaluate the locked packages from this checkout. Nix imports the source
# fileset of each requested derivation independently of local build products.
let
  root = ../.;
  lock = builtins.fromJSON (builtins.readFile (root + "/flake.lock"));
  fetch = node: builtins.fetchTree node.locked;
  nixpkgsSource = fetch lock.nodes.nixpkgs;
  nixpkgs = builtins.getFlake (builtins.unsafeDiscardStringContext nixpkgsSource.outPath);
  tracySource = fetch lock.nodes.tracy-flake;
  tracy = (import (tracySource.outPath + "/flake.nix")).outputs {
    inherit nixpkgs;
    self = tracy;
  };
in
(import (root + "/flake.nix")).outputs {
  inherit nixpkgs;
  tracy-flake = tracy;
}
