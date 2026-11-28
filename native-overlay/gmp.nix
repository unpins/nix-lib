# x86_64 macOS: gmp's mpn assembly emits a rel8 BRANCH relocation that Mach-O
# ld64.lld rejects ("has width 1 bytes, but must be 4"; ELF lld takes it).
# -mrelax-all would widen it but pushes its jrcxz/loop targets out of byte
# range, so the generic C mpn instead; --disable-fat too, which configure
# refuses without assembly. Static only: in buildPackages gmp is a stdenv
# requisite, and overriding it there forks the darwin bootstrap.
{ lib }:
pkgs:
let h = pkgs.stdenv.hostPlatform; in
if !(h.isDarwin && h.isx86_64 && h.isStatic) then pkgs.gmp else
pkgs.gmp.overrideAttrs (o: {
  configureFlags = (o.configureFlags or [ ]) ++ [ "--disable-fat" "--disable-assembly" ];
})
