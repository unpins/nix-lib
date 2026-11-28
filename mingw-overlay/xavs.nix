# xavs cross-mingw: its hand-written configure has no --disable-shared, and the
# --enable-shared nixpkgs passes links a DLL with ELF flags (-soname).
{ lib }:
self: super:
super.xavs.overrideAttrs (oa: {
  configureFlags = builtins.filter (f: f != "--enable-shared") (oa.configureFlags or [ ]);
})
