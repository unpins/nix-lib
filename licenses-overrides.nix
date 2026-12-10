# SPDX-License-Identifier: MIT
let skip = { skip = true; }; in
{
  # Every file header says GPL v2 or later; the source has no COPYING.
  xavs.license = [ "GPL-2.0-or-later" ];
  # As configured (--enable-gpl --enable-version3).
  ffmpeg.license = [ "GPL-3.0-or-later" ];
  # nixpkgs says APSL-1.0. What glib pulls is BIND's res_*, ns_* and dst_*;
  # Apple's dns*.c (APSL-2.0, not allowed in a GPL program) is not linked.
  libresolv.license = [ "ISC" "BSD-3-Clause" "BSD-2-Clause" ];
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
