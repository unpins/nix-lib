# SPDX-License-Identifier: MIT
let
  skip = { skip = true; };
  libargparse = b: _: [{
    pname = "libargparse";
    version = "0-unstable-ee74d1b";
    license = [ "MIT" ];
    src = b.fetchFromGitHub {
      owner = "kmurray";
      repo = "libargparse";
      rev = "ee74d1b53bd680748af14e737378de57e2a0a954";
      hash = "sha256-8RzKNjnX+Bpr6keck5xQL1NdfqMGNLLOUfB+zz5Iac8=";
    };
  }];
  vimNix = b: _: [ b.vimPlugins.vim-nix ];
  # The default vimrc, archlinux.vim. Arch's packaging repo puts it under 0BSD
  # (REUSE.toml); the old svntogit copy nixpkgs fetches carries no license.
  vimrc = b: d: vimNix b d ++ [{
    pname = "archlinux-vimrc";
    version = "68f6d13";
    license = [ "0BSD" ];
    src = b.fetchurl {
      name = "default-vimrc";
      url = "https://raw.githubusercontent.com/archlinux/svntogit-packages/68f6d131750aa778807119e03eed70286a17b1cb/trunk/archlinux.vim";
      sha256 = "18ifhv5q9prd175q3vxbqf6qyvkk6bc7d2lhqdk0q78i68kv9y0c";
    };
    texts = [
      (b.fetchurl {
        name = "archlinux-vim-LICENSE";
        url = "https://gitlab.archlinux.org/archlinux/packaging/packages/vim/-/raw/0f9a66bcd9fb41d175acff9e2f8793493a8c2978/LICENSE";
        sha256 = "18rlp78az440aa4iqg9jwv795n4wghs7yy4zmh5hykksy56w0mkh";
      })
    ];
  }];
in
{
  # Every file header says GPL v2 or later; the source has no COPYING.
  xavs.license = [ "GPL-2.0-or-later" ];
  # As configured (--enable-gpl --enable-version3).
  ffmpeg.license = [ "GPL-3.0-or-later" ];
  # nixpkgs says APSL-1.0. What glib pulls is BIND's res_*, ns_* and dst_*;
  # Apple's dns*.c (APSL-2.0, not allowed in a GPL program) is not linked.
  libresolv.license = [ "ISC" "BSD-3-Clause" "BSD-2-Clause" ];
  # The README has the exception for documents that embed the fonts.
  ghostscript-fonts-std.texts = [ "README" ];
  # Apple's, 113, has BSD-4-Clause in citrus_mskanji.c. The other is GNU's.
  libiconv.license = version: own: own ++ (if version == "113" then [ "BSD-4-Clause" ] else [ ]);
  # nixpkgs names the Artistic half only.
  perl.license = [ "Artistic-1.0-Perl" "GPL-1.0-or-later" ];
  # nixpkgs says "free". Its COPYING: the cMaps are Adobe's, the rest Glyph & Cog's.
  poppler-data.license = [ "BSD-3-Clause" "GPL-2.0-only OR GPL-3.0-only" ];
  # Derivations of ours, or of nixpkgs, without a meta.license.
  gawk.license = [ "GPL-3.0-or-later" ];
  gvim.license = [ "Vim" ];
  icu4c.license = [ "Unicode-3.0" ];
  perf-linux.license = [ "GPL-2.0-only" ];
  procps-ng.license = [ "GPL-2.0-or-later" "LGPL-2.1-or-later" ];
  unzip.license = [ "Info-ZIP" ];
  vim.license = [ "Vim" ];
  # nixpkgs builds it from a tarball inside CTAN's source package.
  biber.upstream = "https://github.com/plk/biber";
  busybox-w32-for-git.license = [ "GPL-2.0-only" ];
  # The MIT text is in the README and the POD, not in a license file.
  Encode-HanExtra.texts = [ "README" ];

  # The license asks for the sentence with the year filled in.
  freetype.acknowledge = [
    "Portions of this software are copyright (c) 1996-2026 The FreeType Project (https://freetype.org). All rights reserved."
  ];

  # By libpng version, as in nixpkgs' recipe: the patch can be an older one.
  libpng-apng.patches = version: [
    ({
      "1.6.59" = {
        url = "mirror://sourceforge/libpng-apng/libpng-1.6.58-apng.patch.gz";
        hash = "sha256-7ufeoi7VAoaAF5cchsY8TtHmCF3guuv9zD0zIvAPPrA=";
      };
    }.${version} or (throw "licenses-overrides.nix: copy the APNG patch of libpng ${version} from nixpkgs"))
  ];

  # What nixpkgs' recipes copy in by path. A fetcher with the same name and hash
  # is the same store path as the recipe's own.
  libavif.components = libargparse;
  avif-apps.components = libargparse;
  # nix.vim (ftplugin, indent), when ftNixSupport is on.
  vim.components = vimrc;
  gvim.components = vimrc;
  # nix.nanorc: nano's sh.nanorc, extended (its README); no license of its own.
  nano.components = b: _: [{
    pname = "nanonix";
    version = "0-unstable-5c30e1d";
    license = [ "GPL-3.0-or-later" ];
    src = b.fetchFromGitHub {
      owner = "seitz";
      repo = "nanonix";
      rev = "5c30e1de6d664d609ff3828a8877fba3e06ca336";
      hash = "sha256-S9p/g8DZhZ1cZdyFI6eaOxxGAbz+dloFEWdamAHo120=";
    };
  }];
  # perl-cross is the build system of a cross perl. The zlib of preConfigure's
  # config.in, for Compress::Raw::Zlib.
  perl.components = b: d:
    (if d ? perl-cross-src then [{
      pname = "perl-cross";
      inherit (builtins.parseDrvName d.perl-cross-src.name) version;
      license = [ "Artistic-1.0-Perl" "GPL-1.0-or-later" ];
      src = d.perl-cross-src;
    }] else [ ])
    ++ (if builtins.match ".*zlib.*" (d.preConfigure or "") != null then [
      (let z = b.zlib; in {
        inherit (z) pname version src;
        patches = z.patches or [ ];
        license = "Zlib";
        # The link takes the host's static zlib, which reaches perl as a
        # callPackage argument and not as a derivation here: by name.
        linkedNames = [ "^[0-9a-z]{32}-zlib(-[a-z0-9_]+)*-${builtins.replaceStrings [ "." ] [ "\\." ] z.version}$" ];
      })
    ] else [ ]);
  # nixpkgs says BSD-4-Clause; its LICENSE is the Info-ZIP license.
  zip.license = [ "Info-ZIP" ];
  # pci.ids and usb.ids, compiled in.
  pciutils.components = b: _: [ b.hwdata ];
  usbutils.components = b: _: [ b.hwdata ];

  atf = skip;
  bash = skip;
  bash-interactive = skip;
  check = skip;
  cmocka = skip;
  docbook-xml = skip;
  docbook-xsl-nons = skip;
  gnum4 = skip;
  gtest = skip;
}
