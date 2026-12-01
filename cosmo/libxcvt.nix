# cosmocc has no `-shared`; same patch as native-overlay/libxcvt.nix.
{ lib }:
final: prev:
prev.libxcvt.overrideAttrs (o: {
  patches = (o.patches or [ ]) ++ [ ../native-overlay/libxcvt-static-library.patch ];
})
