# pixman's tests don't compile under cosmocc: its stdio.h declares access(),
# which test/pixel-test.c defines as a helper of its own. Only libpixman-1.a
# is linked.
{ lib }:
final: prev:
prev.pixman.overrideAttrs (o: {
  mesonFlags = (o.mesonFlags or [ ]) ++ [ "-Dtests=disabled" ];
})
