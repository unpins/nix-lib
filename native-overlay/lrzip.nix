# darwin, two upstream bugs nixpkgs never meets (its lrzip does not build there):
# - x86_64: configure hardcodes `nasm -f elf64` for every x86_64 host, so the
#   CRC object is ELF and the Mach-O link rejects it ("7zCrcOpt_asm.o has
#   unhandled file type"). The C CRC, which nixpkgs already uses off x86.
# - `control_lock` is initialized only on the compress path, so every
#   decompression locks a zeroed mutex: valid in musl, EINVAL in libSystem
#   ("Failed to pthread_mutex_lock"). The patch inits it with the control.
{ lib }:
{
  autoWire = "static";
  apply = pkgs:
    let host = pkgs.stdenv.hostPlatform; in
    if host.isDarwin then
      pkgs.lrzip.overrideAttrs (oa: {
        patches = (oa.patches or [ ]) ++ [ ./lrzip-init-control-lock.patch ];
        configureFlags = (oa.configureFlags or [ ])
          ++ lib.optionals host.isx86 [ "--disable-asm" ];
      })
    else
      pkgs.lrzip;
}
