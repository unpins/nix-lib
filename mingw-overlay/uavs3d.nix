# uavs3d cross-mingw: links -lpthread, which is winpthreads here.
{ lib }:
self: super:
super.uavs3d.overrideAttrs (oa: {
  buildInputs = (oa.buildInputs or [ ]) ++ [ self.windows.pthreads ];
})
