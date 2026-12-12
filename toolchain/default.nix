# unpin-llvm: the standalone LLVM C/C++ suite (clang + clang++ + lld + llvm-*)
# as ONE self-contained static-musl multicall binary, with an on-demand,
# variant-aware musl/libc++ sysroot embedded as an in-binary VFS.
#
# Versioned together with nix-lib (zero new flake inputs): LLVM monorepo source
# is `origPkgs.llvmPackages_21.libllvm.monorepoSrc`, the recipe (unpin_*.cpp/.h,
# *_sources.inc, cxx_config_site*.h) is committed alongside this file, and the
# VFS packer is nix-lib's own `lib.unpinPackTool`.
#
# Build LOCALLY only (static LLVM 21 is a >120 G / multi-hour uncached build).
# Lazy: nothing forces this unless a consumer calls `lib.mkUnpinStdenv`.
{ origPkgs, unpinPackTool }:
        let
          pkgs = origPkgs.pkgsStatic;
          version = "21.1.8";
          major = pkgs.lib.versions.major version; # "21"
          # Platform-independent source, so take it from the non-static set.
          monorepoSrc = origPkgs.llvmPackages_21.libllvm.monorepoSrc;
          hostCfg = pkgs.stdenv.hostPlatform.config; # x86_64-unknown-linux-musl
          isDarwin = pkgs.stdenv.hostPlatform.isDarwin;

          # The embedded musl libc tree (M2 payload):
          #   * zig 0.16's lib/libc = the GENERATED per-arch musl headers
          #     (alltypes.h/syscall.h/version.h in include/<triple>) + the Linux
          #     kernel UAPI headers — the hard-to-regenerate parts.
          #   * nixpkgs' patched musl source = the COMPLETE committed musl tree
          #     (src/arch/crt/include/compat), overlaid UPSTREAM-WINS below so the
          #     on-demand libc is full (malloc/thread/… not just printf-class).
          # buildLibc selects by replicating musl's Makefile.
          zigLibc = "${origPkgs.zig_0_16.src}/lib/libc";
          # PATCHED source, not the raw tarball: nixpkgs closes musl CVEs by
          # backporting patches onto a pinned 1.2.5 (iconv OOB write
          # CVE-2025-26519 ×2, CVE-2026-6042, CVE-2026-40200), so `.src` alone
          # hands the engine a libc whose version string looks current and whose
          # code is not. `postPatch` there only rewrites `configure`, which this
          # payload never runs. `unpin-sqfs.patch` is the squashfs layer: inert
          # until a binary carries an image footer. `unpin-roundeven.patch` adds
          # C23 roundeven{,f,l}: clang lowers __builtin_roundeven to that call
          # where the ISA has no instruction (armv7, riscv64).
          muslSrc = origPkgs.applyPatches {
            name = "musl-${origPkgs.musl.version}-patched-source";
            inherit (origPkgs.musl) src;
            patches = origPkgs.musl.patches ++ [ ./unpin-sqfs.patch ./unpin-roundeven.patch ];
          };
          # musl ships no BSD compat headers. nixpkgs' musl installs Alpine's
          # three from postInstall under `useBSDCompatHeaders ? true`, a step
          # building from source skips — so <sys/queue.h> resolves against
          # nixpkgs' musl and not against the engine, and the consumer ends up
          # carrying its own -I for it. Same Alpine pin nixpkgs uses; re-check
          # when pkgs/by-name/mu/musl moves.
          bsdCdefsH = origPkgs.fetchurl {
            name = "sys-cdefs.h";
            url = "https://git.alpinelinux.org/aports/plain/main/libc-dev/sys-cdefs.h?id=7ca0ed62d4c0d713d9c7dd5b9a077fba78bce578";
            sha256 = "16l3dqnfq0f20rzbkhc38v74nqcsh9n3f343bpczqq8b1rz6vfrh";
          };
          bsdQueueH = origPkgs.fetchurl {
            name = "sys-queue.h";
            url = "http://git.alpinelinux.org/aports/plain/main/libc-dev/sys-queue.h?id=7ca0ed62d4c0d713d9c7dd5b9a077fba78bce578";
            sha256 = "12qm82id7zys92a1qh2l1qf2wqgq6jr4qlbjmqyfffz3s3nhfd61";
          };
          bsdTreeH = origPkgs.fetchurl {
            name = "sys-tree.h";
            url = "http://git.alpinelinux.org/aports/plain/main/libc-dev/sys-tree.h?id=7ca0ed62d4c0d713d9c7dd5b9a077fba78bce578";
            sha256 = "14igk6k00bnpfw660qhswagyhvr0gfqg4q55dxvaaq7ikfkrir71";
          };
          # Same story for mingw: zig's lib/libc/mingw is a PRUNED copy of the
          # mingw-w64 CRT, and what it prunes includes every 80-bit `long double`
          # math routine (sqrtl/floorl/fmodl/frexpl/hypotl/sinl/…). Those are not
          # optional on x86_64: UCRT exports the *l names only where
          # `long double == double` (def-include/func.def.in F_LD64), clang emits
          # real libcalls for them, and libmingw32's own complex/*l.c and
          # math/{cbrtl,lgammal,lroundl,tgammal,…}.c reference them — so the
          # undefined symbol cascades from an ordinary lroundl()/cabsl() call.
          # Fill the gaps from the upstream tarball, which is the SAME 13.0
          # release zig bundles (__MINGW64_VERSION_MAJOR 13, MINOR 0).
          mingwCrtTar = origPkgs.pkgsCross.mingwW64.windows.mingw_w64.src;

          # Build-host-native packer (zstd-in-zip, ZIP method 93). Build-only;
          # never linked in. Driven DIRECTLY (no dict) because our in-binary
          # reader is one-shot ZSTD_decompress.
          packTool = unpinPackTool origPkgs;

          commonMeta = {
            description = "LLVM C/C++ suite (clang, lld, llvm-tools) as a single self-contained binary";
            # Taken from the package whose `monorepoSrc` this builds, so the two
            # can't disagree about what we are shipping.
            inherit (origPkgs.llvmPackages_21.libllvm.meta) license;
            platforms = origPkgs.lib.platforms.linux ++ origPkgs.lib.platforms.darwin;
          };

          # argv[0] faces `unpin` materializes as symlinks at install. Every name
          # here must exist in the driver's multicall table or the symlink installs
          # broken — `embedVfs` asserts that against the table the compile actually
          # generated, because this list is hand-written and the table is not.
          driverFaces = [
            "clang" "clang++" "cc" "c++"
            "ld.lld"
            "llvm-ar" "llvm-ranlib" "llvm-nm" "llvm-objcopy" "llvm-strip"
            "opt" "llvm-link"
          ];

          # Stage the embedded tree and append it as the binary's single EOF ZIP.
          # Deliberately a SEPARATE derivation from the LLVM compile: the packer,
          # the payload sources and this staging recipe would otherwise re-hash
          # hours of clang for a payload edit. `core` is a build input, never a
          # runtime reference (the bytes are copied), so a change here substitutes
          # the compile instead of repeating it — provided `core` is in the binary
          # cache, which is what the split costs.
          #
          # The decoupling is complete: the on-demand cache stamp is computed here
          # and served from the payload (`cache-tag`), so zigLibc, muslSrc,
          # mingwCrtTar and the __config_site headers no longer reach the compile
          # at all.
          #
          # `buildCommand` skips the phase machinery entirely, fixupPhase
          # included — stdenv's strip would rewrite the ELF and take the appended
          # ZIP with it (docs/embedded-metadata.md).
          embedVfs = core: pkgs.stdenv.mkDerivation {
            pname = "unpin-llvm";
            inherit version;
            meta = commonMeta;
            # The split only pays off if the compile is IN the binary cache —
            # otherwise a payload edit substitutes nothing and rebuilds it. Named
            # handle so warming/pushing it doesn't mean grepping inputDrvs.
            passthru.core = core;
            buildCommand = ''
              # `core` is already nuked and stripped; only the payload is added,
              # and `lib/clang` is left behind so the VFS is the only source of
              # the resource dir.
              mkdir -p "$out/bin"
              cp "${core}/bin/llvm" "$out/bin/llvm"
              chmod +w "$out/bin/llvm"

              __stage=$(mktemp -d)

              # M1 — clang builtin + compiler-rt headers (this build's resource dir).
              mkdir -p "$__stage/clang-resource"
              cp -r "${core}/lib/clang/${major}/include" "$__stage/clang-resource/include"

              # M2 — the musl libc tree: the whole zig lib/libc/musl subtree
              # (arch/, src/, include/, crt/) + the per-target & generic-musl
              # header sets. unpin_musl.cpp's libcRoot() = VROOT/libc and
              # addCcArgs() -I's into exactly these dirs.
              mkdir -p "$__stage/libc/include"
              cp -r "${zigLibc}/musl" "$__stage/libc/musl"
              chmod -R u+w "$__stage/libc/musl"
              # Full-libc: overlay the COMPLETE upstream musl 1.2.5 committed tree,
              # UPSTREAM WINS. zig's embedded subset omits malloc/ entirely and
              # *patches* internal headers for its malloc-less world (e.g.
              # src/include/stdlib.h drops the hidden __libc_free/__libc_malloc_impl
              # decls), so the curated tree only linked printf-class programs.
              # Overwriting src/arch/crt/include/compat with pure upstream restores
              # a consistent libc that buildLibc selects from by replicating musl's
              # Makefile (walks the VFS, picks mallocng, arch-shadows generics). The
              # GENERATED headers (libc/include/<triple>, generic-musl —
              # alltypes.h/syscall.h/version.h) live outside musl/ and stay zig's.
              __up=$(mktemp -d)
              cp -r "${muslSrc}"/. "$__up"/
              chmod -R u+w "$__up"
              for __sub in src arch crt include compat; do
                [ -d "$__up/$__sub" ] || continue
                ( cd "$__up/$__sub" && find . -type f \
                    \( -name '*.c' -o -name '*.s' -o -name '*.S' \
                       -o -name '*.h' -o -name '*.in' \) ) | \
                while read -r __rel; do
                  __rel=''${__rel#./}
                  __dst="$__stage/libc/musl/$__sub/$__rel"
                  mkdir -p "$(dirname "$__dst")"; cp "$__up/$__sub/$__rel" "$__dst"
                done
              done
              rm -rf "$__up"
              cp -r "${zigLibc}/include/generic-musl" "$__stage/libc/include/generic-musl"
              # zig's public math.h is upstream's; take the patched one
              # (roundeven declarations).
              chmod u+w "$__stage/libc/include/generic-musl"
              install -m644 "$__stage/libc/musl/include/math.h" "$__stage/libc/include/generic-musl/math.h"
              # The three BSD compat headers nixpkgs' musl installs and a
              # from-source build does not (useBSDCompatHeaders). generic-musl
              # is the tree the driver puts on -isystem, and its sys/ has 67
              # headers and none of these.
              chmod u+w "$__stage/libc/include/generic-musl/sys"
              install -m644 "${bsdQueueH}" "$__stage/libc/include/generic-musl/sys/queue.h"
              install -m644 "${bsdCdefsH}" "$__stage/libc/include/generic-musl/sys/cdefs.h"
              install -m644 "${bsdTreeH}"  "$__stage/libc/include/generic-musl/sys/tree.h"
              # Header arch tokens are zig's std.zig.target names (headerArchName in
              # unpin_musl.cpp): 32-bit x86 is "x86" (not musl's "i386"); arm and
              # powerpc64 match the musl folder name.
              for __t in x86_64 x86 aarch64 arm riscv64 powerpc64; do
                cp -r "${zigLibc}/include/$__t-linux-musl" "$__stage/libc/include/$__t-linux-musl"
              done
              # Linux kernel UAPI headers (<linux/futex.h>, <asm/…>) — needed by
              # libc++'s atomic.cpp (futex) and user code talking to the kernel.
              # zig's arch token differs from muslArch (x86_64→x86, riscv64→riscv);
              # any-linux-any is the arch-independent set. addKernelIncludes() maps.
              for __k in x86-linux-any aarch64-linux-any arm-linux-any riscv-linux-any powerpc-linux-any any-linux-any; do
                cp -r "${zigLibc}/include/$__k" "$__stage/libc/include/$__k"
              done
              # The eight netfilter headers zig prunes, in a tree of their own —
              # each is the uppercase twin of one zig keeps, and a pair cannot
              # share a directory on a case-insensitive builder (macOS stages
              # this in /private/tmp). See uapi-uc/README.md.
              mkdir -p "$__stage/libc/include/any-linux-any-uc"
              cp -r ${./uapi-uc}/linux "$__stage/libc/include/any-linux-any-uc/linux"

              # M3 — the compiler-rt builtins source tree (compiled on demand per
              # target into libclang_rt.builtins.a: soft-float TF/XF, int128,
              # aarch64 outline atomics, …). Sourced from the same monorepo.
              mkdir -p "$__stage/compiler-rt"
              cp -r "${monorepoSrc}/compiler-rt/lib/builtins" "$__stage/compiler-rt/builtins"

              # M4 — the C++ runtime source trees (libc++/libc++abi/libunwind),
              # compiled on demand per target into libc++.a/libc++abi.a/
              # libunwind.a. Sourced from OUR monorepo (version-matched), recipe
              # from zig. cxx/libc is the llvm-libc shim libc++ src pulls in
              # (shared/fp_bits.h, …). __config_site + __assertion_handler are the
              # two CMake-generated headers — we ship a resolved __config_site and
              # a verbatim default __assertion_handler so upstream __config /
              # __assert stay unpatched.
              mkdir -p "$__stage/cxx"
              cp -r "${monorepoSrc}/libcxx"    "$__stage/cxx/libcxx"
              cp -r "${monorepoSrc}/libcxxabi" "$__stage/cxx/libcxxabi"
              cp -r "${monorepoSrc}/libunwind" "$__stage/cxx/libunwind"
              mkdir -p "$__stage/cxx/libc/src"
              cp -r "${monorepoSrc}/libc/shared"        "$__stage/cxx/libc/shared"
              cp -r "${monorepoSrc}/libc/hdr"           "$__stage/cxx/libc/hdr"
              cp -r "${monorepoSrc}/libc/include"       "$__stage/cxx/libc/include"
              cp -r "${monorepoSrc}/libc/src/__support" "$__stage/cxx/libc/src/__support"
              chmod -R u+w "$__stage/cxx"
              cp ${./cxx_config_site.h} "$__stage/cxx/libcxx/include/__config_site"
              cp "${monorepoSrc}/libcxx/vendor/llvm/default_assertion_handler.in" \
                 "$__stage/cxx/libcxx/include/__assertion_handler"
              # Windows libc++ __config_site (musl=0, win32 threads, no tzdb) on its
              # own dir, put ahead of the musl copy for Windows C++ compiles.
              mkdir -p "$__stage/cxx/win"
              cp ${./cxx_config_site_win.h} "$__stage/cxx/win/__config_site"
              # macOS libc++ __config_site (musl=0, no tzdb; pthread threads) on its
              # own dir, ahead of the musl copy for darwin C++ compiles.
              mkdir -p "$__stage/cxx/darwin"
              cp ${./cxx_config_site_darwin.h} "$__stage/cxx/darwin/__config_site"

              # Windows/mingw-w64: runtime tree (→ libmingw32.a + crt2.o on demand;
              # import libs from the embedded .def via dlltool) + any-windows-any
              # user headers. lib32/libarm32 (i386/arm .def) skipped — x86_64 only.
              mkdir -p "$__stage/libc/mingw"
              for __d in crt complex gdtoa intrincs cfguard libsrc math misc stdio \
                         string winpthreads include def-include lib64 lib-common; do
                [ -d "${zigLibc}/mingw/$__d" ] && \
                  cp -r "${zigLibc}/mingw/$__d" "$__stage/libc/mingw/$__d"
              done
              chmod -R u+w "$__stage/libc/mingw"
              # Fill zig's pruned math/ from the matching upstream release. -n so
              # zig's copy wins wherever both exist: this only ADDS the long-double
              # routines (and the .def.h / fp_consts.h they include).
              mkdir -p _mw && tar xf ${mingwCrtTar} -C _mw --strip-components=1
              cp -rn _mw/mingw-w64-crt/math/. "$__stage/libc/mingw/math/"
              # zig drops ssp/ whole, plus a few singles the runtime list needs
              # (sincos/sincosf come in with the math/ fill above).
              cp -r _mw/mingw-w64-crt/ssp "$__stage/libc/mingw/ssp"
              for __f in misc/mempcpy.c misc/wmempcpy.c stdio/strtok_r.c; do
                cp -n "_mw/mingw-w64-crt/$__f" "$__stage/libc/mingw/$__f"
              done
              chmod -R u+w "$__stage/libc/mingw"
              # Every path mingw_sources.inc names must exist here. The list is
              # baked into the core and the tree ships in this payload, so the
              # two drift independently — and a name with no file behind it is
              # a missing symbol at link time in some package, hours away from
              # the edit that caused it.
              __smiss=$(sed -n 's/^ *"\([^"]*\.[cS]\)",.*/\1/p' ${./mingw_sources.inc} \
                          | sort -u | while read -r __s; do
                              [ -e "$__stage/libc/mingw/$__s" ] || echo "$__s"; done)
              if [ -n "$__smiss" ]; then
                echo "embedVfs: mingw_sources.inc names files absent from the tree:" >&2
                printf '  %s\n' $__smiss >&2
                exit 1
              fi

              cp -r "${zigLibc}/include/any-windows-any" \
                 "$__stage/libc/include/any-windows-any"
              # zig prunes the user headers the same way it prunes math/: of
              # mingw-w64-headers' 1828 include/ files it ships 1418, and the 79
              # it drops are the whole WinRT surface — windows.foundation.h,
              # windows.storage.h and friends. glib's gwin32packageparser.c
              # stops dead on the last one. Seven more (d3dnthal.h, ddrawi.h,
              # dmemmgr.h, …) are missing from ddk/include's top level, while
              # its ddk/ subdir is complete. Fill from the same 13.0 release the
              # math fill above uses, -n so zig always wins.
              #
              # HEADERS ONLY. The other 324 files zig drops are the .idl these
              # were generated FROM: 11 MB of source needing widl, which this
              # binary does not ship and nothing on the compile path reads.
              # Measured: the 79 pull in nothing zig doesn't already carry.
              __hdr="$__stage/libc/include/any-windows-any"
              chmod -R u+w "$__hdr"
              for __r in mingw-w64-headers/include mingw-w64-headers/ddk/include; do
                ( cd "_mw/$__r" && find . -name '*.h' -print0 \
                    | xargs -0 cp --parents -n -t "$__hdr" )
              done
              # The fill is only as good as that layout. A zig or mingw-w64 bump
              # that moves either root would silently restore the prune.
              __hmiss=$(cd _mw/mingw-w64-headers/include && find . -name '*.h' \
                          -printf '%P\n' | while read -r __h; do
                            [ -e "$__hdr/$__h" ] || echo "$__h"; done)
              if [ -n "$__hmiss" ]; then
                echo "embedVfs: mingw user headers still pruned after the fill:" >&2
                printf '  %s\n' $__hmiss >&2
                exit 1
              fi
              rm -rf _mw

              # macOS/darwin: the any-darwin-any user headers (libc/POSIX/Darwin C
              # surface, vendored from Apple's open-source SDK) + the libSystem.tbd
              # umbrella stub (the whole libc — linked via -lSystem; it inlines
              # every reexported sub-lib's symbols). No libc.a is built; only
              # compiler-rt builtins per arch on demand. zig's SDKSettings.json is
              # skipped — its minimal content only fails clang's SDK-settings parse.
              cp -r "${zigLibc}/include/any-darwin-any" \
                 "$__stage/libc/include/any-darwin-any"
              mkdir -p "$__stage/libc/darwin"
              cp "${zigLibc}/darwin/libSystem.tbd" "$__stage/libc/darwin/libSystem.tbd"

              # Aliases — newline-separated, no trailing newline (matches
              # withUnpinEmbed's writer).
              mkdir -p "$__stage/unpin"
              printf '%s' '${origPkgs.lib.concatStringsSep "\n" driverFaces}' \
                > "$__stage/unpin/aliases"

              # Announced must equal dispatched. `cc`/`c++` shipped here for months
              # while the driver had no table entry for them, so `cc --version`
              # printed the subcommand list and exited 1 — nothing compared the two
              # lists. The core's table is generated by CMake from the tool/alias
              # registrations, with the `llvm-` prefix stripped, so strip it here
              # too before looking a face up. Static: no execution, so this holds on
              # every build host, cross included.
              __undispatched=""
              for __f in ${origPkgs.lib.escapeShellArgs driverFaces}; do
                grep -qxF "''${__f#llvm-}" "${core}/lib/llvm-driver-tools" \
                  || __undispatched="$__undispatched $__f"
              done
              if [ -n "$__undispatched" ]; then
                echo "embedVfs: unpin/aliases announces faces the driver does not dispatch:$__undispatched" >&2
                echo "embedVfs: dispatch table has:" >&2
                sed 's/^/  /' "${core}/lib/llvm-driver-tools" >&2
                exit 1
              fi

              chmod -R u+w "$__stage"

              # Recipe stamp for the on-demand library cache, read back at runtime
              # from `cache-tag` (variantHash in unpin_musl.cpp). Two halves,
              # each covering what the other cannot: the staged tree is every
              # source the libc/libc++/builtins get built FROM — including the
              # mingw CRT fill and this recipe's own staging decisions — and the
              # core's store path is the compiler that will build them. Hashed
              # here rather than in nix precisely so a staging change with no input
              # change still moves the stamp; the old nix-side list could not see
              # one. tar because the staged trees contain symlinks: --sort=name
              # plus zeroed metadata makes the digest content-only.
              #
              # At the VFS root, NOT under `unpin/`: that namespace belongs to the
              # installer, which eagerly decodes every `unpin/*` entry it finds and
              # has no use for this one. `.unpin/` is not an option either — the
              # in-binary reader skips that prefix by design. STORED, because the
              # reader decodes only stored and zstd (a deflate entry here would be
              # unreadable at runtime — `unpin/aliases` is deflate precisely
              # because only the installer reads it), and because a zstd frame
              # around 16 bytes costs more than it saves.
              __tag=$(
                { tar --sort=name --numeric-owner --owner=0 --group=0 \
                      --mtime='@0' --format=gnu -cf - -C "$__stage" . | sha256sum
                  printf '%s\n' "${core}"
                } | sha256sum | cut -c1-16)
              printf '%s' "$__tag" > "$__stage/cache-tag"

              __vfs_base=$(wc -c < "$out/bin/llvm")
              __vfs_zip=$(mktemp -d)
              ${packTool}/bin/unpin-vfs-pack "$__vfs_zip/payload.zip" "$__stage" \
                --base "$__vfs_base" --deflate unpin/aliases \
                --store cache-tag >/dev/null
              cat "$__vfs_zip/payload.zip" >> "$out/bin/llvm"
              rm -rf "$__stage" "$__vfs_zip"
            '';
          };
          # What the on-demand sysroot puts into every binary the engine links, as
          # rows for licenses.nix. Not hashed into the toolchain.
          runtimeSources = {
            llvm = {
              pname = "llvm-runtimes"; inherit version;
              license = "Apache-2.0 WITH LLVM-exception";
              src = monorepoSrc;
              only = [ "compiler-rt/LICENSE.TXT" "compiler-rt/lib/builtins" "libcxx/LICENSE.TXT"
                       "libcxx/include" "libcxx/src" "libcxxabi" "libunwind" ];
            };
            musl = {
              pname = "musl"; inherit (origPkgs.musl) version src;
              inherit (muslSrc) patches;
              license = "MIT";
            };
            muslHeaders = {
              pname = "zig-libc-headers"; inherit (origPkgs.zig_0_16) version src;
              license = "MIT";
              # The kernel's headers next to these are interfaces only.
              only = [ "LICENSE" "lib/libc/musl" "lib/libc/include/generic-musl" ];
            };
            bsdHeaders = {
              pname = "bsd-compat-headers"; version = "1";
              license = "BSD-3-Clause";
              srcs = [ bsdCdefsH bsdQueueH bsdTreeH ];
            };
            mingw = {
              pname = "mingw-w64"; inherit (origPkgs.pkgsCross.mingwW64.windows.mingw_w64) version;
              license = "ZPL-2.1";
              src = mingwCrtTar;
              only = [ "COPYING" "COPYING.MinGW-w64" "COPYING.MinGW-w64-runtime" "mingw-w64-crt"
                       "mingw-w64-headers" "mingw-w64-libraries/winpthreads" ];
              # The import stubs every windows link takes, built from this crt
              # (flake.nix winImportLibs).
              linkedNames = [ "^[0-9a-z]{32}-unpin-win-implibs-" ];
            };
            mingwZig = {
              pname = "zig-mingw"; inherit (origPkgs.zig_0_16) version src;
              license = "MIT";
              only = [ "LICENSE" "lib/libc/mingw" ];
            };
          };
        in
        (drv: drv // { inherit runtimeSources; })
        (embedVfs
        ((pkgs.stdenv.mkDerivation {
          # The expensive half — hours of static clang. Nothing about the VFS
          # payload may enter this derivation; see `embedVfs` above.
          pname = "unpin-llvm-core";
          inherit version;
          src = monorepoSrc;
          sourceRoot = "${monorepoSrc.name}/llvm";

          # M1: unpins in-binary VFS — clang half. cwd is the `llvm` sourceRoot,
          # so clang is the sibling `../clang`.
          postPatch = ''
            # Only the `llvm` sourceRoot is unpacked writable; the sibling
            # clang/ subtree keeps read-only store perms. Make the driver dir
            # writable so we can drop files in and substituteInPlace them.
            chmod -R u+w ../clang/tools/driver

            cp ${./unpin_clang_vfs.cpp} ../clang/tools/driver/unpin_clang_vfs.cpp
            cp ${./unpin_clang_vfs.h}   ../clang/tools/driver/unpin_clang_vfs.h
            cp ${./unpin_vfs_core.cpp}  ../clang/tools/driver/unpin_vfs_core.cpp
            cp ${./unpin_vfs_core.h}    ../clang/tools/driver/unpin_vfs_core.h
            # M2: on-demand musl sysroot builder + driver front.
            cp ${./unpin_musl.cpp}        ../clang/tools/driver/unpin_musl.cpp
            cp ${./unpin_musl.h}          ../clang/tools/driver/unpin_musl.h
            cp ${./musl_sources.inc}      ../clang/tools/driver/musl_sources.inc
            # M3: compiler-rt builtins recipe (#included by unpin_musl.cpp).
            cp ${./builtins_sources.inc}  ../clang/tools/driver/builtins_sources.inc
            # M4: C++ runtime recipe (libc++/libc++abi/libunwind file lists).
            cp ${./cxx_sources.inc}       ../clang/tools/driver/cxx_sources.inc
            # Windows: mingw-w64 runtime recipe (#included by unpin_musl.cpp).
            cp ${./mingw_sources.inc}     ../clang/tools/driver/mingw_sources.inc

            # Register the TUs into the driver target (folds into `llvm`).
            substituteInPlace ../clang/tools/driver/CMakeLists.txt \
              --replace-fail '  cc1gen_reproducer_main.cpp' \
                '  cc1gen_reproducer_main.cpp
  unpin_clang_vfs.cpp
  unpin_vfs_core.cpp
  unpin_musl.cpp'

            # `cc`/`c++` are driver faces we ship in `unpin/aliases`, so unpin
            # materializes those symlinks at install — but the multicall table is
            # built from CLANG_LINKS_TO_CREATE, and upstream's default omits
            # them: argv[0] "cc" matched no entry, so the binary printed its
            # subcommand list and exited 1. Autotools probes `cc` first.
            substituteInPlace ../clang/tools/driver/CMakeLists.txt \
              --replace-fail 'set(CLANG_LINKS_TO_CREATE clang++ clang-cl clang-cpp)' \
                'set(CLANG_LINKS_TO_CREATE clang++ clang-cl clang-cpp cc c++)'

            # Patch 1 — cc1: diagnostics on the overlay + pre-create the
            # FileManager on it before ExecuteCompilerInvocation (else the action
            # recreates it on RealFS and the embedded headers are invisible).
            substituteInPlace ../clang/tools/driver/cc1_main.cpp \
              --replace-fail '#include "llvm/Support/VirtualFileSystem.h"' \
                '#include "llvm/Support/VirtualFileSystem.h"
#include "unpin_clang_vfs.h"' \
              --replace-fail 'Clang->createDiagnostics(*llvm::vfs::getRealFileSystem());' \
                'Clang->createDiagnostics(*unpin::overlayBaseFS());' \
              --replace-fail '  if (!Clang->hasDiagnostics())
    return 1;' \
                '  if (!Clang->hasDiagnostics())
    return 1;

  // unpins VFS: expose the embedded resource/sysroot tree to clang lookups.
  Clang->createFileManager(createVFSFromCompilerInvocation(
      Clang->getInvocation(), Clang->getDiagnostics(), unpin::overlayBaseFS()));'

            # Patch 2 — driver: construct the Driver on the overlay so input
            # existence + toolchain lookups see VROOT, AND run the M2 musl front
            # at the top of clang_main (right after the StringSaver is set up,
            # before the -cc1 dispatch; the front itself bails on -cc1/native).
            substituteInPlace ../clang/tools/driver/driver.cpp \
              --replace-fail '#include "llvm/Support/VirtualFileSystem.h"' \
                '#include "llvm/Support/VirtualFileSystem.h"
#include "unpin_clang_vfs.h"
#include "unpin_musl.h"' \
              --replace-fail 'auto VFS = llvm::vfs::getRealFileSystem();' \
                'auto VFS = unpin::overlayBaseFS();' \
              --replace-fail '  llvm::StringSaver Saver(A);' \
                '  llvm::StringSaver Saver(A);
  unpin::frontRewriteMusl(Args, Saver);'

            # Patch 3 — cc1as: read assembler inputs (embedded musl crti/crtn .s)
            # through the overlay; keep stdin ("-").
            substituteInPlace ../clang/tools/driver/cc1as_main.cpp \
              --replace-fail '#include "llvm/Support/MemoryBuffer.h"' \
                '#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/VirtualFileSystem.h"
#include "unpin_clang_vfs.h"' \
              --replace-fail 'MemoryBuffer::getFileOrSTDIN(Opts.InputFile, /*IsText=*/true);' \
                '(Opts.InputFile == "-")
          ? MemoryBuffer::getFileOrSTDIN(Opts.InputFile, /*IsText=*/true)
          : unpin::overlayBaseFS()->getBufferForFile(Opts.InputFile);'

            # Patch 4 — fold the REAL upstream `opt` + `llvm-link` into the `llvm`
            # multicall driver (GENERATE_DRIVER). They are the two IR tools the
            # bitcode-LTO module-folding pipeline needs: llvm-link merges a
            # program's .bc objects + internal archives into one module, then
            # `opt -internalize -internalize-public-api-list=<renamed-main>`
            # localizes everything but the entry. The toolchain is user-installable
            # so these MUST be the genuine upstream tools, not bespoke subcommands.
            #
            # The single binary links ALL tools' objects into one process, so every
            # tool's GLOBAL cl::opt registers at static init into a SubCommand's
            # OptionsMap; a duplicate name in the same SubCommand aborts the binary
            # (report_fatal_error). opt and llvm-link share -o/-S/-f/-disable-verify,
            # so they cannot both sit in TopLevel. opt must stay in TopLevel (it
            # needs the IPO-registered -internalize-public-api-list and the pass/
            # codegen knobs that live there); llvm-link gets every option scoped
            # under a dedicated cl::SubCommand instead. The driver invokes each tool
            # as `<tool> <args>` with no subcommand keyword, so llvm_link_main
            # splices the subcommand name in as argv[1] to activate it.

            # opt: drop the standalone LLVMOptDriver lib + host-tool wiring; compile
            # optdriver.cpp/NewPMDriver.cpp straight into obj.opt so optMain is
            # defined in the driver objlib (the lib was only reachable via the
            # standalone exe's target_link_libraries, which GENERATE_DRIVER skips).
            # SUPPORT_PLUGINS/EXPORT_SYMBOLS are add_llvm_executable-only and would
            # be mis-parsed as source files by generate_llvm_objects — drop them.
            substituteInPlace tools/opt/CMakeLists.txt \
              --replace-fail '# We don'"'"'t want to link this into libLLVM
add_llvm_library(LLVMOptDriver
  STATIC
  NewPMDriver.cpp
  optdriver.cpp
  PARTIAL_SOURCES_INTENDED
  DEPENDS
  intrinsics_gen
)

add_llvm_tool(opt
  PARTIAL_SOURCES_INTENDED
  opt.cpp
  DEPENDS
  intrinsics_gen
  SUPPORT_PLUGINS

  EXPORT_SYMBOLS
  )
target_link_libraries(opt PRIVATE LLVMOptDriver)

setup_host_tool(opt OPT opt_exe opt_target)' \
                'add_llvm_tool(opt
  PARTIAL_SOURCES_INTENDED
  opt.cpp
  optdriver.cpp
  NewPMDriver.cpp
  DEPENDS
  intrinsics_gen
  GENERATE_DRIVER
  )'

            # opt.cpp: entry becomes opt_main(argc,argv,ToolContext); the driver
            # template provides main + InitLLVM.
            substituteInPlace tools/opt/opt.cpp \
              --replace-fail '#include "llvm/ADT/ArrayRef.h"
#include <functional>' \
                '#include "llvm/ADT/ArrayRef.h"
#include "llvm/Support/LLVMDriver.h"
#include <functional>' \
              --replace-fail 'int main(int argc, char **argv) { return optMain(argc, argv, {}); }' \
                'int opt_main(int argc, char **argv, const llvm::ToolContext &) {
  return optMain(argc, argv, {});
}'

            # optdriver.cpp: (1) the driver's main already ran InitLLVM; a second
            # here would nest a redundant llvm_shutdown over the driver's. (2)
            # PluginLoader.h instantiates a `-load` cl::opt in an anon namespace
            # per-TU (it is the ONLY header-instantiated cl::opt in the tree, and
            # its own comment says "include by a program ONCE"). lld.cpp already
            # instantiates it in the shared `llvm` binary, so opt's copy collides
            # at static init ("Option 'load' registered more than once"), aborting
            # EVERY invocation. opt only needs it to register that legacy
            # pass-plugin flag, which the internalize pipeline never uses — define
            # DONT_GET_PLUGIN_LOADER_OPTION to drop opt's copy; lld keeps -load.
            substituteInPlace tools/opt/optdriver.cpp \
              --replace-fail '  InitLLVM X(argc, argv);

  // Enable debug stream buffering.' \
                '  // InitLLVM is performed by the llvm multicall driver (opt is folded
  // into `llvm` via GENERATE_DRIVER); doing it again here would nest a
  // second llvm_shutdown over the driver'"'"'s.

  // Enable debug stream buffering.' \
              --replace-fail '#include "llvm/Support/PluginLoader.h"' \
                '#define DONT_GET_PLUGIN_LOADER_OPTION
#include "llvm/Support/PluginLoader.h"'

            # NewPMDriver.cpp (folded into obj.opt): clang's BackendUtil.cpp
            # (clangCodeGen, linked into the driver via cc1) registers an IDENTICAL
            # `-pgo-cold-func-opt` cl::opt (its own comment: "Experiment ... TODO:
            # remove once exposed as a proper driver flag"). Two copies in TopLevel
            # → static-init "registered more than once" abort. Keep clang's as the
            # sole owner and demote opt's duplicate to a plain default-valued
            # variable: opt's pipeline code still reads it, the Hidden experimental
            # knob is one the internalize pipeline never sets, and
            # `clang -mllvm -pgo-cold-func-opt` keeps working.
            substituteInPlace tools/opt/NewPMDriver.cpp \
              --replace-fail 'static cl::opt<PGOOptions::ColdFuncOpt> PGOColdFuncAttr(
    "pgo-cold-func-opt", cl::init(PGOOptions::ColdFuncOpt::Default), cl::Hidden,
    cl::desc(
        "Function attribute to apply to cold functions as determined by PGO"),
    cl::values(clEnumValN(PGOOptions::ColdFuncOpt::Default, "default",
                          "Default (no attribute)"),
               clEnumValN(PGOOptions::ColdFuncOpt::OptSize, "optsize",
                          "Mark cold functions with optsize."),
               clEnumValN(PGOOptions::ColdFuncOpt::MinSize, "minsize",
                          "Mark cold functions with minsize."),
               clEnumValN(PGOOptions::ColdFuncOpt::OptNone, "optnone",
                          "Mark cold functions with optnone.")));' \
                '// -pgo-cold-func-opt is owned by clang BackendUtil.cpp in the folded
// `llvm` binary; this demoted copy avoids a duplicate cl::opt registration.
static PGOOptions::ColdFuncOpt PGOColdFuncAttr = PGOOptions::ColdFuncOpt::Default;'

            # llvm-link: fold into the driver too.
            substituteInPlace tools/llvm-link/CMakeLists.txt \
              --replace-fail 'add_llvm_tool(llvm-link
  llvm-link.cpp

  DEPENDS
  intrinsics_gen
  )

setup_host_tool(llvm-link LLVM_LINK llvm_link_exe llvm_link_target)' \
                'add_llvm_tool(llvm-link
  llvm-link.cpp

  DEPENDS
  intrinsics_gen
  GENERATE_DRIVER
  )'

            # llvm-link.cpp: (1) pull in ToolContext + <vector>; (2) declare the
            # LinkSub subcommand right after LinkCategory (before the options that
            # reference it); (3) scope EVERY option under LinkSub (all but one
            # carry cl::cat(LinkCategory) — append cl::sub there; patch the lone
            # IgnoreNonBitcode separately); (4) entry becomes llvm_link_main, drop
            # InitLLVM, splice the subcommand name as argv[1] before parsing.
            substituteInPlace tools/llvm-link/llvm-link.cpp \
              --replace-fail '#include "llvm/Support/InitLLVM.h"' \
                '#include "llvm/Support/InitLLVM.h"
#include "llvm/Support/LLVMDriver.h"' \
              --replace-fail '#include <memory>
#include <utility>' \
                '#include <memory>
#include <utility>
#include <vector>' \
              --replace-fail 'static cl::OptionCategory LinkCategory("Link Options");' \
                'static cl::OptionCategory LinkCategory("Link Options");

// Folded into the `llvm` multicall driver: scope every llvm-link option under a
// dedicated subcommand so its names (-o/-S/-f/-disable-verify/...) do not collide
// at static init with opt'"'"'s identically-named options in the shared binary.
static constexpr const char *LinkSubName = "__unpin_llvm_link";
static cl::SubCommand LinkSub(LinkSubName, "Link LLVM bitcode/IR modules");' \
              --replace-fail 'cl::cat(LinkCategory)' 'cl::cat(LinkCategory), cl::sub(LinkSub)' \
              --replace-fail 'cl::desc("Do not report an error for non-bitcode files in archives"),
    cl::Hidden);' \
                'cl::desc("Do not report an error for non-bitcode files in archives"),
    cl::Hidden, cl::sub(LinkSub));' \
              --replace-fail 'int main(int argc, char **argv) {
  InitLLVM X(argc, argv);
  ExitOnErr.setBanner(std::string(argv[0]) + ": ");

  cl::HideUnrelatedOptions({&LinkCategory, &getColorCategory()});
  cl::ParseCommandLineOptions(argc, argv, "llvm linker\n");' \
                'int llvm_link_main(int argc, char **argv, const llvm::ToolContext &) {
  // InitLLVM is done by the llvm multicall driver. Our options live under the
  // LinkSub subcommand; the driver hands us `llvm-link <args...>` with no
  // subcommand keyword, so splice LinkSubName in as argv[1] to activate it.
  const char *Argv0 = argc > 0 ? argv[0] : "llvm-link";
  ExitOnErr.setBanner(std::string(Argv0) + ": ");

  std::vector<const char *> LinkArgv;
  LinkArgv.reserve(argc + 1);
  LinkArgv.push_back(Argv0);
  LinkArgv.push_back(LinkSubName);
  for (int I = 1; I < argc; ++I)
    LinkArgv.push_back(argv[I]);

  cl::HideUnrelatedOptions({&LinkCategory, &getColorCategory()});
  cl::ParseCommandLineOptions(static_cast<int>(LinkArgv.size()),
                              LinkArgv.data(), "llvm linker\n");'
          '';

          nativeBuildInputs = [
            origPkgs.buildPackages.cmake
            origPkgs.buildPackages.ninja
            origPkgs.buildPackages.python3
          ];
          # Static deps only. zstd is needed at final link for the M1 VFS reader.
          # No libxml2 (static-link breakage upstream), no ncurses, no libffi.
          buildInputs = [ pkgs.zlib pkgs.zstd ];

          cmakeBuildType = "Release";

          # NOTE: semicolons are CMake list separators — keep each as ONE arg.
          cmakeFlags = [
            "-DLLVM_ENABLE_PROJECTS=clang;lld"
            "-DLLVM_TOOL_LLVM_DRIVER_BUILD=ON"
            # All catalog backends: X86 (x86_64+i686), AArch64, ARM (armv7l),
            # PowerPC (ppc64le), RISCV (riscv64).
            "-DLLVM_TARGETS_TO_BUILD=X86;AArch64;ARM;PowerPC;RISCV"
            "-DLLVM_HOST_TRIPLE=${hostCfg}"
            "-DLLVM_DEFAULT_TARGET_TRIPLE=${hostCfg}"
          ]
          # Static link (mirrors nixpkgs' isStatic branch). Skipped on darwin:
          # no static libSystem, and LLVM_BUILD_STATIC=ON appends `-static` which
          # ld64 rejects → every link probe fails. Darwin still links
          # libc++/zlib/zstd from pkgsStatic .a's (only libSystem dynamic).
          ++ pkgs.lib.optionals (!isDarwin) [
            "-DLLVM_ENABLE_PIC=OFF"
            "-DLLVM_BUILD_STATIC=ON"
          ] ++ [
            "-DCMAKE_SKIP_INSTALL_RPATH=ON"
            "-DLLVM_ENABLE_LIBXML2=OFF"
            "-DLLVM_ENABLE_TERMINFO=OFF"
            "-DLLVM_ENABLE_ZSTD=FORCE_ON"
            "-DLLVM_ENABLE_ZLIB=FORCE_ON"
            "-DLLVM_ENABLE_RTTI=ON"
            "-DLLVM_ENABLE_FFI=OFF"
            # trim everything we don't ship
            "-DLLVM_INCLUDE_TESTS=OFF"
            "-DLLVM_BUILD_TESTS=OFF"
            "-DLLVM_INCLUDE_BENCHMARKS=OFF"
            "-DLLVM_INCLUDE_EXAMPLES=OFF"
            "-DLLVM_ENABLE_BINDINGS=OFF"
            "-DLLVM_INSTALL_UTILS=OFF"
            "-DCLANG_INCLUDE_TESTS=OFF"
            "-DCLANG_INCLUDE_DOCS=OFF"
            "-DLLVM_INCLUDE_DOCS=OFF"
          ];

          hardeningDisable = [ "trivialautovarinit" "shadowstack" ];

          # Build ONLY the multicall driver + clang resource headers. The default
          # `all` target also builds peripheral clang tools needing a shared
          # libclang, which doesn't exist in a PIC=OFF static build → `all` fails
          # at `-llibclang_static`; we ship none of them anyway.
          ninjaFlags = [ "llvm-driver" "clang-resource-headers" ];

          # The driver binary is `bin/llvm` (dispatches on argv[0]). The
          # clang/clang++/ld.lld/llvm-* faces are embedded as `unpin/aliases` ZIP
          # entries, not materialized in $out/bin — unpin recreates them as
          # argv[0] symlinks at install. The resource dir stays on disk here —
          # `embedVfs` reads it out of this output and does not carry it over.
          installPhase = ''
            runHook preInstall
            mkdir -p "$out/bin" "$out/lib"
            cp bin/llvm "$out/bin/llvm"
            cp -r lib/clang "$out/lib/clang"
            # The names this binary actually dispatches, straight from the table
            # CMake generated. Build metadata for `embedVfs`'s announced-must-be-
            # dispatched assert; not carried into the payload. Plain names, so it
            # adds no store reference.
            sed -n 's/^LLVM_DRIVER_TOOL("\([^"]*\)".*/\1/p' \
              tools/llvm-driver/LLVMDriverTools.def | sort -u > "$out/lib/llvm-driver-tools"
            test -s "$out/lib/llvm-driver-tools"
            runHook postInstall
          '';

          # postFixup runs AFTER stdenv strip: nuke the store paths out of the
          # ELF in place (same length). The VFS payload is appended downstream by
          # `embedVfs`, which reads `lib/clang` out of this output.
          postFixup = ''
            chmod +w "$out/bin/llvm"
            ${origPkgs.buildPackages.nukeReferences}/bin/nuke-refs "$out/bin/llvm"

            # Collapse the runtime closure to just this binary. The stripped ELF
            # has ZERO store references (nuke-refs above; the static zlib/zstd are
            # linked in — their bytes live in the binary, not as deps), but stdenv
            # leaves a nix-support/propagated-build-inputs listing the zlib/zstd
            # -dev inputs, which drags their whole closures (musl/pcre2/bash/…) into
            # the runtime closure — ~22 paths for a "self-contained" binary. Same
            # self-contained-vs-metadata gap as the lsof recipe; drop it.
            rm -f "$out/nix-support/propagated-build-inputs"
            rmdir "$out/nix-support" 2>/dev/null || true
          '';

          meta = commonMeta;
        }).overrideAttrs (_: { stripAllList = [ "bin" "out" ]; })))
