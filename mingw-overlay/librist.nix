# librist cross-mingw: winpthreads is needed at link time anyway (mbedtls'
# `threading.h` includes `<pthread.h>`), and librist only uses it on Windows
# under `have_mingw_pthreads`. Off, config.h gets `HAVE_PTHREADS 0` and
# librist's pthread/time shims emit typedefs that collide with the real
# winpthreads headers (shim `int *` vs `long long int *`).
{ lib }:
self: super:
super.librist.overrideAttrs (oa: {
  buildInputs = (oa.buildInputs or [ ]) ++ [ self.windows.pthreads ];
  mesonFlags = (oa.mesonFlags or [ ]) ++ [ "-Dhave_mingw_pthreads=true" ];
})
