# libxcvt's lib/meson.build hardcodes shared_library(), which the engine's
# static-only crt cannot link (`undefined symbol: main` from crt1.o). library()
# follows -Ddefault_library. Called by hand (xvnc, xvfb Linux): pkgsStatic
# darwin links the shared one fine, so this is not autoWired.
{ lib }:
pkgs:
pkgs.libxcvt.overrideAttrs (o: {
  patches = (o.patches or [ ]) ++ [ ./libxcvt-static-library.patch ];
  mesonFlags = (o.mesonFlags or [ ]) ++ [ "-Ddefault_library=static" ];
})
