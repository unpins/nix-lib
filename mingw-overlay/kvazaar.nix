# kvazaar cross-mingw: kvazaar.h declares the API dllimport unless
# KVZ_STATIC_LIB is defined, and kvazaar.pc does not carry it, so every
# static consumer fails to link.
{ lib }:
self: super:
super.kvazaar.overrideAttrs (oa: {
  postFixup = (oa.postFixup or "")
    + lib.withPcCflags "-DKVZ_STATIC_LIB" "$dev/lib/pkgconfig/kvazaar.pc";
})
