# libmodplug cross-mingw: modplug.h declares the API dllimport unless
# MODPLUG_STATIC; libmodplug.pc lacks it.
{ lib }:
self: super:
super.libmodplug.overrideAttrs (oa: {
  postFixup = (oa.postFixup or "")
    + lib.withPcCflags "-DMODPLUG_STATIC" "$dev/lib/pkgconfig/libmodplug.pc";
})
