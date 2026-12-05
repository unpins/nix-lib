# libunpinfdl.a: a static musl binary dlopen()s the host's own drivers
# (Vulkan ICDs, VA-API) by loading the host ld.so in process through an
# embedded glibc or musl helper. Linux x86_64 and aarch64 only.
#
# `stdenv` builds the native side, and must be the one that links the binary.
# The helpers are real dynamic ELFs for the host's libc, built by the engine's
# clang/lld directly (a hand-written _start, no crt, no gcc object); the glibc
# one is lowered to the 2.17 floor by polyfill-glibc.
{ stdenv, nixpkgs, mt }:
let
  h = stdenv.hostPlatform;
  arch = if h.isx86_64 then "x86_64" else if h.isAarch64 then "aarch64"
    else throw "foreign-dl: x86_64 and aarch64 only";
  ifsArch = if h.isx86_64 then "x86_64" else "AArch64";
  ldGlibc = if h.isx86_64 then "/lib64/ld-linux-x86-64.so.2" else "/lib/ld-linux-aarch64.so.1";
  ldMusl = "/lib/ld-musl-${arch}.so.1";
  build = nixpkgs.legacyPackages.${stdenv.buildPlatform.system};
  # The host arch's native glibc, for headers and the link-time libc.so.6
  # only; a cross one would be built by a cross gcc.
  target = nixpkgs.legacyPackages.${h.system};
  polyfill = build.stdenv.mkDerivation {
    pname = "polyfill-glibc";
    version = "dd59051";
    src = build.fetchFromGitHub {
      owner = "corsix"; repo = "polyfill-glibc";
      rev = "dd59051faaa10ee63c1b96f1b47bf9fcd3770ee2";
      hash = "sha256-Qkzy33dIGnv9BOmRwql+LpYaEukZZIADSux09Fz3h7E=";
    };
    nativeBuildInputs = [ build.ninja ];
    buildPhase = "ninja polyfill-glibc";
    installPhase = "mkdir -p $out/bin; cp polyfill-glibc $out/bin/";
  };
  # The helper's set*id family interposes the host libraries' calls.
  xexp = builtins.concatStringsSep " " (map (s: "--export-dynamic-symbol=${s}")
    [ "setuid" "setgid" "setreuid" "setregid" "setresuid" "setresgid" "setgroups" "initgroups" ]);
in
stdenv.mkDerivation {
  pname = "unpin-foreign-dl";
  version = "1";
  src = builtins.path { path = ./.; name = "foreign-dl-src";
    filter = p: _: baseNameOf p != "default.nix"; };
  nativeBuildInputs = [ build.xxd polyfill ];
  dontConfigure = true;
  buildPhase = ''
    runHook preBuild
    export XDG_CACHE_HOME=$TMPDIR
    rd=$(${mt} clang -target ${arch}-linux-musl -print-resource-dir)
    cg="${mt} clang -target ${arch}-linux-gnu -O2 -fPIC -DUNPIN_GLIBC -resource-dir $rd -isystem ${target.glibc.dev}/include -isystem ${target.linuxHeaders}/include"
    cm="${mt} clang -target ${arch}-linux-musl -O2 -fPIC"

    $cg -c helper.c -o hg.o
    $cg -c start.c -o sg.o
    ${mt} ld.lld -pie -z now --hash-style=sysv ${xexp} --dynamic-linker ${ldGlibc} \
      -o helper-glibc sg.o hg.o ${target.glibc}/lib/libc.so.6
    polyfill-glibc --target-glibc=2.17 helper-glibc
    if polyfill-glibc --print-imports helper-glibc | grep -E 'GLIBC_2\.(1[89]|[2-9][0-9])'; then
      echo "polyfill left >=2.18 imports"; exit 1
    fi

    # musl: linked against an IFS stub of what it imports (the host's loader
    # serves libc.so itself)
    $cm -c helper.c -o hm.o
    $cm -c start.c -o sm.o
    {
      printf -- '--- !ifs-v1\nIfsVersion: 3.0\nSoName: libc.so\n'
      printf 'Target: { ObjectFormat: ELF, Arch: ${ifsArch}, Endianness: little, BitWidth: 64 }\nSymbols:\n'
      for s in $(${mt} nm -u hm.o sm.o | awk '$1 == "U" && $2 != "main" { print $2 }' | sort -u); do
        echo "  - { Name: $s, Type: Func }"
      done
      echo '...'
    } > libc.ifs
    ${mt} ifs --input-format=IFS --output-elf=libc.so libc.ifs
    ${mt} ld.lld -pie -z now --hash-style=sysv ${xexp} --dynamic-linker ${ldMusl} \
      -o helper-musl sm.o hm.o libc.so

    xxd -i -n fdl_helper_glibc helper-glibc > helper_glibc.c
    xxd -i -n fdl_helper_musl helper-musl > helper_musl.c
    sed -i 's/^unsigned/const unsigned/' helper_glibc.c helper_musl.c

    # Native objects, not bitcode: this code switches between the two libcs'
    # TCBs, so no stack protector and nothing inlined into it at LTO. The
    # engine's cc forces -flto, so its bitcode is lowered here.
    for f in fdl.c fdl_tramp.S helper_glibc.c helper_musl.c; do
      o=''${f%.*}.o
      $CC -c -O2 -I. -fno-stack-protector "$f" -o "$o"
      if [ "$(head -c 2 "$o")" = BC ]; then
        mv "$o" "$o.bc"
        ${mt} clang -target ${h.config} -fno-lto -O2 -x ir -c "$o.bc" -o "$o"
      fi
      [ "$(od -An -c -N4 "$o" | tr -d ' ')" = 177ELF ] || { echo "$o: not a native object"; exit 1; }
    done
    $AR rcs libunpinfdl.a fdl.o fdl_tramp.o helper_glibc.o helper_musl.o
    runHook postBuild
  '';
  installPhase = ''
    mkdir -p $out/lib
    cp libunpinfdl.a $out/lib/
  '';
  # What the final link adds (see withForeignDlopen).
  passthru.wraps = [ "dlopen" "dlsym" "dlclose" "dlerror" "sigaction" "__sigaction"
    "__libc_sigaction" "longjmp" "_longjmp" "pthread_kill" "__synccall" "__setxid" "setgroups" ];
}
