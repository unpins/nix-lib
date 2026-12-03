# x86_64 macOS: gmp's mpn assembly emits a rel8 BRANCH relocation that Mach-O
# ld64.lld rejects ("has width 1 bytes, but must be 4"; ELF lld takes it).
# -mrelax-all would widen it but pushes its jrcxz/loop targets out of byte
# range, so the generic C mpn instead; --disable-fat too, which configure
# refuses without assembly. Static only: in buildPackages gmp is a stdenv
# requisite, and overriding it there forks the darwin bootstrap.
# autoWire "static": gmp also arrives transitively (gnutls -> nettle), where no
# consumer applies it by hand. Idempotent, since those that do (php, fastfetch,
# stress-ng, xvnc) now see an already fixed gmp.
{ lib }:
{
  autoWire = "static";
  apply = pkgs:
    let h = pkgs.stdenv.hostPlatform; in
    if !(h.isDarwin && h.isx86_64 && h.isStatic)
      || lib.elem "--disable-assembly" (pkgs.gmp.configureFlags or [ ])
    then pkgs.gmp
    else pkgs.gmp.overrideAttrs (o: {
      configureFlags = (o.configureFlags or [ ]) ++ [ "--disable-fat" "--disable-assembly" ];
    });
}
