# libdvdread cross-mingw: dvdread.pc requires libdvdcss, which this set does
# not propagate (pkgsStatic does), so consumers' pkg-config fails.
{ lib }:
self: super:
super.libdvdread.overrideAttrs (oa: {
  propagatedBuildInputs = (oa.propagatedBuildInputs or [ ]) ++ [ self.libdvdcss ];
})
