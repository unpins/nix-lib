# cosmo links static-only but consumers run pkg-config without --static, so
# libbrotlidec/enc's Requires.private (libbrotlicommon) never reaches a link:
# undefined _kBrotli*. With no shared library the private deps are public ones
# (as mingw-overlay/brotli.nix).
{ lib }:
final: prev:
prev.brotli.overrideAttrs (o: {
  postFixup = (o.postFixup or "") + ''
    sed -i 's/^Requires.private:/Requires:/' "''${dev:-$out}"/lib/pkgconfig/libbrotli{dec,enc}.pc
  '';
})
