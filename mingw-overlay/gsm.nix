# gsm cross-mingw: the library only. The toast/untoast CLIs call fchmod and
# fchown, which Windows lacks.
{ lib }:
self: super:
super.gsm.overrideAttrs (oa: {
  buildFlags = [ "./lib/libgsm.a" ];
  installTargets = [ "gsminstall" ];
})
