# rav1e (Rust, cargo-c) as a static library for ffmpeg. In the engine sets
# nixpkgs' cross rustc can't live (Linux), or compiles its std against the
# gcc-built mingw-w64 CRT (Windows), so build with rust-overlay's prebuilt one
# (`unpinRustBin`, see flake.nix), linked like librsvg's fix #8: engine c++ as
# the linker, the engine's crt/libc instead of rust's self-contained ones, not
# PIE on ELF. Only the staticlib: no cdylib to link. The archive drops rust's
# `compiler_builtins` for the same reason as librsvg's.
#
# Rust's std is global in the staticlib, and librsvg carries its own copy.
# ELF folds the archive into one object that exports only the rav1e_* API;
# so does Mach-O (Apple ld64's `-r -exported_symbol`).
# COFF has no `ld -r` (lld), so there every symbol the archive's objects
# define, but the rav1e_* API, is renamed inside the archive.
#
# Darwin builds with nixpkgs' rustc, outside the engine.
{ lib }:
pkgs:
let
  host = pkgs.stdenv.hostPlatform;
  engineRust = pkgs ? unpinRustBin;
  rb = pkgs.unpinRustBin;
  triple = host.rust.rustcTarget;
  upper = t: lib.toUpper (builtins.replaceStrings [ "-" ] [ "_" ] t);
  cc = pkgs.stdenv.cc;
  bcc = pkgs.buildPackages.stdenv.cc;
  # COFF stays PIC: the static model addresses tables with 32-bit absolutes
  # (ADDR32), truncated in an image based above 4 GB.
  flags = "-Clink-self-contained=no"
    + lib.optionalString (!(host.isWindows or false)) " -Crelocation-model=static";
  # buildRustPackage comes from the build platform's rustPlatform, so its
  # $AR/$LD/$NM/$OBJCOPY/$STRIP are the build machine's; the archive is the
  # target's.
  tool = t: "${cc}/bin/${cc.targetPrefix}${t}";
in
if !engineRust then
  (if host.isDarwin or false then pkgs.rav1e.overrideAttrs (oa: {
    # rustc links the build script with `-liconv`, and only the top-level
    # package gets an iconv (withDarwinIconv). The build platform's, on the
    # build cc's flags only (as withDarwinIconv does), so nothing propagates
    # into the consumer's one-iconv link.
    # A cross (x86_64 <-> aarch64) also links the `rav1e` program for the
    # target with `-liconv`: the host's (its static archive is in `dev`), on
    # the target cc's flags.
    preBuild = (oa.preBuild or "") + ''
      export NIX_LDFLAGS_${bcc.suffixSalt}="''${NIX_LDFLAGS_${bcc.suffixSalt}:-} -L${lib.getLib pkgs.buildPackages.libiconv}/lib"
    '' + lib.optionalString (pkgs.stdenv.buildPlatform.system != host.system) ''
      export NIX_LDFLAGS_${cc.suffixSalt}="''${NIX_LDFLAGS_${cc.suffixSalt}:-} -L${lib.getDev pkgs.libiconv}/lib"
    '';
    postBuild = builtins.replaceStrings [ "cargo cbuild " ] [ "cargo cbuild --library-type staticlib " ] oa.postBuild;
    postInstall = builtins.replaceStrings [ "cargo cinstall " ] [ "cargo cinstall --library-type staticlib " ] oa.postInstall + ''
      # The API: what rav1e.h declares and the archive exports. The header
      # also declares the asm kernels, which are hidden (`private external`)
      # and ld64 refuses to export. Apple's ld64: the stdenv's ld64.lld has
      # no `-r`.
      grep -ohE '\brav1e_[A-Za-z0-9_]+ *\(' "$out/include/rav1e/rav1e.h" \
        | sed -E 's/ *\($//; s/^/_/' | sort -u > rav1e-decl
      ${tool "nm"} -m --defined-only "$out/lib/librav1e.a" 2>/dev/null \
        | awk '/ external / && !/private external/ {print $NF}' | sort -u > rav1e-defs
      comm -12 rav1e-decl rav1e-defs > rav1e-api
      grep -qx _rav1e_context_new rav1e-api
      # From the members, not the archive: given the archive, `ld -r` leaves
      # out the Rust objects. `x` keeps only the last of same-named members.
      mkdir rav1e-members
      ( cd rav1e-members && ${tool "ar"} x "$out/lib/librav1e.a" )
      [ "$(${tool "ar"} t "$out/lib/librav1e.a" | wc -l)" = "$(ls rav1e-members | wc -l)" ]
      ${pkgs.buildPackages.ld64}/bin/ld -r -arch ${host.darwinArch} rav1e-members/* \
        -exported_symbols_list rav1e-api -o rav1e.o
      rm "$out/lib/librav1e.a"
      ${tool "ar"} rcs "$out/lib/librav1e.a" rav1e.o
      ${tool "nm"} -g "$out/lib/librav1e.a" > rav1e-syms
      grep -q ' T _rav1e_context_new$' rav1e-syms
      if grep -q ' T _rust_eh_personality$' rav1e-syms; then exit 1; fi
    '';
  }) else pkgs.rav1e)
else
(pkgs.rav1e.override {
  rustPlatform = pkgs.buildPackages.makeRustPlatform { rustc = rb; cargo = rb; };
}).overrideAttrs (oa: {
  doCheck = false; # doctests link for the target with the build cc
  # The build strip rewrites COFF short-import members (std's raw-dylib
  # imports) as garbage: lld "unknown file type".
  preFixup = (oa.preFixup or "") + ''
    export STRIP=${tool "strip"} RANLIB=${tool "ranlib"}
  '';
  preBuild = (oa.preBuild or "") + ''
    printf '%s\n' '#!${pkgs.buildPackages.runtimeShell}' \
      'unset NIX_LDFLAGS NIX_CFLAGS_COMPILE NIX_CFLAGS_LINK' \
      'exec ${bcc}/bin/${bcc.targetPrefix}cc "$@"' > "$TMPDIR/build-cc"
    chmod +x "$TMPDIR/build-cc"
    export CARGO_TARGET_${upper pkgs.stdenv.buildPlatform.rust.rustcTarget}_LINKER="$TMPDIR/build-cc"
    export CARGO_TARGET_${upper triple}_LINKER=${cc}/bin/${cc.targetPrefix}c++
    export CARGO_TARGET_${upper triple}_RUSTFLAGS="${flags}"
    export CC_${builtins.replaceStrings [ "-" ] [ "_" ] triple}=${cc}/bin/${cc.targetPrefix}cc
    export RUSTDOCFLAGS="${flags}"
  '';
  postBuild = builtins.replaceStrings [ "cargo cbuild " ] [ "cargo cbuild --library-type staticlib " ] oa.postBuild;
  postInstall = builtins.replaceStrings [ "cargo cinstall " ] [ "cargo cinstall --library-type staticlib " ] oa.postInstall + ''
    ${tool "ar"} t "$out/lib/librav1e.a" | grep '^compiler_builtins-' \
      | xargs -r ${tool "ar"} d "$out/lib/librav1e.a"
  ''
  # rustc names the riscv64-musl unwinder `gcc_s` (crt-static is off by
  # default there), which a static link has no archive for; the unwinder
  # every other musl target names is the engine's libunwind.
  + lib.optionalString host.isRiscV64 ''
    sed -i 's/-lgcc_s\b/-lunwind/g' "$out/lib/pkgconfig/rav1e.pc"
    if grep -q gcc_s "$out/lib/pkgconfig/rav1e.pc"; then exit 1; fi
  '' + lib.optionalString host.isElf ''
    (
      for v in ''${!NIX_LDFLAGS@}; do unset "$v"; done
      ${tool "ld"} -r --whole-archive "$out/lib/librav1e.a" -o rav1e.o
    )
    ${tool "objcopy"} --wildcard --keep-global-symbol='rav1e_*' rav1e.o
    rm "$out/lib/librav1e.a"
    ${tool "ar"} rcs "$out/lib/librav1e.a" rav1e.o
  '' + lib.optionalString (host.isWindows or false) ''
    a="$out/lib/librav1e.a"
    mkdir rav1e-members
    (
      cd rav1e-members
      ${tool "ar"} x "$a"
      # Short-import members (std's raw-dylib imports) aren't objects objcopy
      # rewrites, and the DLL names their symbols.
      objs=()
      for m in $(${tool "ar"} t "$a" | sort -u); do
        [ "$(od -An -N4 -tx1 "$m" | tr -d ' ')" = 0000ffff ] || objs+=("$m")
      done
      ${tool "nm"} --defined-only --extern-only "''${objs[@]}" 2>/dev/null \
        | awk 'NF > 1 {print $NF}' | grep -v '^rav1e_' | sort -u > ../rust-syms
      test -s ../rust-syms
      sed 's/.*/& unpin_rav1e&/' ../rust-syms > ../rust-syms.map
      changed=()
      for m in "''${objs[@]}"; do
        # To a file: `grep -q` exiting early would SIGPIPE nm under pipefail.
        ${tool "nm"} "$m" 2>/dev/null | awk '{print $NF}' > ../member-syms || true
        grep -qxFf ../rust-syms ../member-syms || continue
        # `x` keeps only the last of same-named members.
        [ "$(${tool "ar"} t "$a" | grep -cxF "$m")" = 1 ]
        ${tool "objcopy"} --redefine-syms=../rust-syms.map "$m"
        changed+=("$m")
      done
      [ ''${#changed[@]} -gt 0 ]
      ${tool "ar"} r "$a" "''${changed[@]}"
    )
    ${tool "nm"} "$a" 2>/dev/null | awk '{print $NF}' > archive-syms || true
    grep -qx rav1e_context_new archive-syms
    # Not `! grep`: set -e ignores a negated command.
    if grep -qxFf rust-syms archive-syms; then exit 1; fi
  '';
})
