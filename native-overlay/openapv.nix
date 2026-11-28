# OpenAPV as a static library only. Its CMake builds the shared library and
# the apps by default, whatever BUILD_SHARED_LIBS says. The NEON kernels are
# aarch64 intrinsics, but its `^(arm|aarch)` match also takes armv7l (whose
# baseline here has no NEON): build the portable C there. Its oapv.pc glues
# the absolute install dirs onto the prefix; the archive lands in lib/oapv/,
# moved up to lib/, where the .pc and the multicall link look.
{ lib }:
pkgs:
pkgs.openapv.overrideAttrs (oa: {
  cmakeFlags = (oa.cmakeFlags or [ ]) ++ [
    "-DOAPV_BUILD_SHARED_LIB=OFF"
    "-DOAPV_BUILD_APPS=OFF"
  ] ++ lib.optional pkgs.stdenv.hostPlatform.isAarch32 "-DCMAKE_SYSTEM_PROCESSOR=generic";
  postInstall = (oa.postInstall or "") + ''
    mv "$out/lib/oapv/liboapv.a" "$out/lib/" && rmdir "$out/lib/oapv"
    sed -i -e 's|^exec_prefix=.*|exec_prefix=''${prefix}|' \
      -e 's|^libdir=.*|libdir=''${prefix}/lib|' \
      -e 's|^includedir=.*|includedir=''${prefix}/include|' \
      -e 's|^Libs.private: .*|Libs.private: -lm|' \
      "$out/lib/pkgconfig/oapv.pc"
  '';
})
