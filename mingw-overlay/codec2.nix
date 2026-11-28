# codec2 cross-mingw: the WIN32 install step bundles the runtime DLLs next to
# the binaries (GetDependencies.cmake), which a static build has none of; and
# nixpkgs' postInstall copies the programs by their suffix-less names.
{ lib }:
self: super:
let
  progs = "src/{c2enc,c2dec,c2sim,freedv_rx,freedv_tx,cohpsk_*,fdmdv_*,fsk_*,ldpc_*,ofdm_*}";
in
super.codec2.overrideAttrs (oa: assert lib.hasInfix progs (oa.postInstall or ""); {
  postPatch = (oa.postPatch or "") + ''
    substituteInPlace CMakeLists.txt \
      --replace-fail 'install(SCRIPT ''${CMAKE_BINARY_DIR}/cmake/GetDependencies.cmake)' ""
  '';
  postInstall = builtins.replaceStrings [ progs ] [ "${progs}.exe" ] oa.postInstall;
})
