# pkgsStatic.libxt under the engine: hand `XORG_PROG_RAWCPP` the build-host cpp.
#
# The probe writes `Does cpp redefine unix ?` and feeds it to the raw
# preprocessor to learn whether `-undef` stops the cpp predefining `unix`. Two
# things go wrong under the engine: the cc-wrapper's `cpp` reads its input from
# stdin and answers "no input files", and clang keeps `unix` defined even under
# `-undef`. Either way configure aborts with `<cpp> defines unix with or
# without -undef. I don't know what to do.`
#
# RAWCPP only preprocesses X11's host-independent locale/compose text at build
# time, so the build machine's cpp (gcc's honors `-undef`) produces the same
# data, and libXt links in as the same static `.a`. Point at
# `buildPackages.stdenv.cc`, the cached native gcc wrapper — NOT `buildPackages.gcc`,
# whose `.gcc` attr builds a musl-target gcc from source.
#
# libxt runs the same probe and breaks the same way. Today gvim is the only
# engine closure that pulls it (its GTK2/X11 GUI); it lives here so the next one
# does not rediscover the failure. See native-overlay/libx11.nix.
#
# On darwin too (`autoWire = "static"`): the engine's darwin cpp fails the same
# way on stdin, while the build clang reads it and doesn't predefine `unix`.
{ lib }:
{
  autoWire = "static";
  apply = pkgs: pkgs.libxt.overrideAttrs (_: {
    RAWCPP = "${pkgs.buildPackages.stdenv.cc}/bin/cpp";
  });
}
