# SPDX-License-Identifier: MIT
# License texts and source list of a shipped binary, embedded as
# `unpin/licenses/{index,texts}` and `unpin/sources`.
#
# A component is a derivation whose code is in the binary, or a plain
# { pname; version; license; src; patches; only; texts; } row. Code the
# buildInputs walk cannot see (an archive taken by path, a second source, embedded
# data) is declared by whoever adds it, in `passthru.unpinComponents`; a change our
# postPatch makes to the component itself, in `passthru.unpinPatches`.
{ lib }:
let
  isDrv = d: builtins.isAttrs d && d ? outPath && d ? drvPath;

  # By pname.
  #   skip   a tool or test library that dependencies list as an input; a package
  #          that ships it is a root and is never skipped
  #   license  what the source says, where nixpkgs' meta is missing or wrong
  #          (or version -> nixpkgs' list -> list, for a name that two sources share)
  #   texts  extra glob patterns for the license search
  #   upstream  URL of a source that nixpkgs takes from inside another one
  #   acknowledge  sentences its license wants shown, where they are not quoted whole
  #          in the text
  #   patches  version -> fetchurl arguments of what nixpkgs' postPatch applies by path
  #   components  buildPackages -> drv -> components nixpkgs' recipe copies in by path
  #          (a second source, data), as passthru.unpinComponents would list them
  overrides = import ./licenses-overrides.nix;

  # nixpkgs.lib.licenses values, a list of them, or an SPDX string.
  spdxOf = l:
    if builtins.isList l then lib.unique (builtins.concatMap spdxOf l)
    else if builtins.isString l then [ l ]
    else if l ? licenses then spdxOf l.licenses
    else if builtins.isAttrs l then [ (l.spdxId or l.shortName or l.fullName or "unknown") ]
    else [ ];

  # mkEngineRust appends the cargo target.
  pnameOf = d: lib.removeSuffix "-${d.rustTarget or "?"}" (d.pname or (lib.getName d));

  # importCargoLock's result is links to unpacked crates: list each download.
  # It does not say where a git crate came from, so the package declares that one.
  lockCrates = fetchurl: d:
    let
      deps = d.cargoDeps;
      lock = fromTOML (deps.lockFileContents or (builtins.readFile deps.lockFile));
      declared = map pnameOf (d.unpinComponents or [ ]);
      crate = p:
        if lib.hasPrefix "git+" p.source then
          if builtins.elem p.name declared then [ ]
          else throw "${d.name}: git crate ${p.name} is not in passthru.unpinComponents"
        else [ (fetchurl {
          name = "crate-${p.name}-${p.version}.tar.gz";
          url = "https://static.crates.io/crates/${p.name}/${p.version}/download";
          sha256 = p.checksum;
        }) ];
    in lib.concatMap crate (builtins.filter (p: p ? source) lock.package);

  # The version of the rustc that built `d`, whose std is in its code.
  rustcOf = d:
    lib.findFirst (v: v != null) (throw "${d.name}: cargoDeps, but no rustc in nativeBuildInputs")
      (map (i:
        let m = builtins.match "(.*-)?rust(c|c-wrapper|-minimal|-default)-([0-9.]+)" (i.name or "");
        in if m == null then null else lib.last m)
        (builtins.filter builtins.isAttrs (lib.flatten (d.nativeBuildInputs or [ ]))));

  # The rows of what `d` copies of nix-lib's vfs/ into its source, all of it
  # (`cp ${vfsCore}/*.c`) or one file (`${vfsCore + "/miniz.c"}`).
  vfsRowsOf = vfs: d:
    let
      attrs = builtins.filter builtins.isString
        (lib.concatMap lib.toList (builtins.attrValues (d.drvAttrs or { })));
      uses = v: builtins.any (p: builtins.any (lib.hasInfix p) attrs) v.paths;
    in map (v: v.row) (builtins.filter uses vfs);

  walk = rustStd: vfs: extra: roots:
    let
      item = d: {
        # One entry per derivation, whichever output named it.
        key = if isDrv d then builtins.unsafeDiscardStringContext d.drvPath
              else "row:${d.pname}-${d.version}";
        val = d;
      };
      usable = d: d != null && builtins.isAttrs d && (isDrv d || d ? pname);
      # `skip` is about inputs: what is declared is in the binary.
      linked = d: usable d && !((overrides.${pnameOf d} or { }).skip or false);
    in
    map (i: i.val) (builtins.genericClosure {
      startSet = map item (builtins.filter usable roots);
      operator = i: map item (
        (if isDrv i.val
         then builtins.filter linked
           (lib.flatten [ (i.val.buildInputs or [ ]) (i.val.propagatedBuildInputs or [ ]) ])
         else [ ])
        ++ lib.optional ((i.val.cargoDeps or null) != null) (rustStd (rustcOf i.val))
        ++ lib.optionals (isDrv i.val) (vfsRowsOf vfs i.val)
        ++ lib.optionals (isDrv i.val) (builtins.filter usable (extra i.val))
        ++ builtins.filter usable (i.val.unpinComponents or [ ]));
    });

  rowOf = fetchurl: d:
    let cargo = d.cargoDeps or null; in {
      pname = pnameOf d;
      version = toString (d.version or (lib.getVersion d));
      license =
        let
          own = spdxOf (d.meta.license or d.license or [ ]);
          ov = (overrides.${pnameOf d} or { }).license or own;
        in if builtins.isFunction ov then ov d.version own else ov;
      sources = builtins.filter (s: s != null && s != "")
        (lib.toList (d.src or [ ]) ++ lib.toList (d.srcs or [ ]));
      patches = builtins.filter (p: p != null) (lib.toList (d.patches or [ ]))
        ++ (d.unpinPatches or [ ])
        ++ map fetchurl (((overrides.${pnameOf d} or { }).patches or (_: [ ])) d.version);
      # fetchCargoVendor's result is input-addressed; its staging is the download.
      crates =
        if cargo == null then [ ]
        else if cargo ? lockFile || cargo ? lockFileContents then lockCrates fetchurl d
        else [ (cargo.vendorStaging or cargo) ];
      only = d.only or [ ];
      texts = d.texts or [ ];
    };
  hasCode = r: r.sources != [ ] || r.texts != [ ];

  # Where a source came from; "" for a file kept in a tree (nixpkgs, nix-lib).
  # nixpkgs leaves resolvedUrl empty for a source declared with `urls`.
  upstreamOf = fetchurl: s:
    if !(builtins.isAttrs s) then ""
    else if (s.resolvedUrl or "") != "" then s.resolvedUrl
    else if (s.urls or [ ]) != [ ]
    then builtins.head ((fetchurl.resolveUrl or (u: [ u ])) (builtins.head s.urls))
    else if s ? url then s.url + lib.optionalString (s ? rev) "@${s.rev}"
    else "";

  harvest = pkgs: r:
    let
      b = pkgs.buildPackages;
      upstream = upstreamOf b.fetchurl;
      # A source given as a string has no URL to read.
      source = s: let u = upstream s; in if u == "" then ov.upstream or "" else u;
      ov = overrides.${r.pname} or { };
    in
    b.runCommand "license-${lib.strings.sanitizeDerivationName r.pname}-${r.version}"
      {
        nativeBuildInputs = [ b.python3Minimal b.libarchive ];
        preferLocalBuild = false;
        row = builtins.toJSON {
          inherit (r) pname version license only;
          sources = map (s: "${s}") r.sources;
          patches = map (s: "${s}") r.patches;
          crates = map (s: "${s}") r.crates;
          texts = map (s: "${s}") r.texts;
          upstream = map source r.sources ++ map upstream (r.patches ++ r.crates);
          acknowledge = ov.acknowledge or [ ];
          globs = ov.texts or [ ];
        };
        passAsFile = [ "row" ];
        spdx = "${b.spdx-license-list-data.text}/text";
      } ''
      python3 ${./mklicense.py} component "$rowPath" "$spdx" "$out"
    '';

  # The derivations whose links made the shipped programs: a root, or for a root
  # that links nothing (a runCommand wrapper, python's onefile) what it declares.
  linkRoots = roots: lib.concatMap (d:
    if ((d.stdenv or { }).cc or null) != null then [ d ]
    else builtins.filter isDrv (d.unpinComponents or [ ])) (builtins.filter isDrv roots);
in
{
  # rustStd: rustc version -> the standard library's row.
  # roots: the package's own builds; base: rows every binary gets. A root with
  # neither a source nor declared components is a wrapper (runCommand, symlinkJoin)
  # whose walk finds nothing.
  # vfs: [ { paths; row; } ], the row of a build that copies one of `paths`.
  # The rows, and for the link check the store name of every output of a walked
  # derivation -> its component ("" for a derivation with no code of its own).
  analyse = { rustStd, buildPackages, vfs }: roots: base:
    let
      inherit (buildPackages) fetchurl;
      extra = d: ((overrides.${pnameOf d} or { }).components or (_: _: [ ])) buildPackages d;
      empty = builtins.filter
        (d: !(hasCode (rowOf fetchurl d)) && (d.unpinComponents or [ ]) == [ ]) roots;
      walked = walk rustStd vfs extra (roots ++ base);
      licensed = r: if r.license != [ ] then r else
        throw "no license for ${r.pname}: set its meta.license, or add it to licenses-overrides.nix";
      rows = map licensed (builtins.filter hasCode (map (rowOf fetchurl) walked));
      owner = d:
        let
          r = rowOf fetchurl d;
          c = if hasCode r then "${r.pname}-${r.version}" else "";
          outs = x: map (o: baseNameOf (builtins.unsafeDiscardStringContext x.${o}.outPath))
            (x.outputs or [ "out" ]);
        in
        map (n: lib.nameValuePair n c) (if isDrv d then outs d else [ ]);
    in
    if roots == [ ] || empty != [ ]
    then throw "no license components in: ${toString (map (d: d.name) empty)}; declare them in passthru.unpinComponents"
    else {
      # The native and the folded build of one package are two derivations with
      # the same source: one row.
      rows = lib.sort (a: b: a.pname < b.pname) (lib.unique rows);
      owners = {
        names = builtins.listToAttrs (lib.concatMap owner walked);
        # A plain row whose store path is not one derivation (rust-std ships in
        # each rust toolchain build) names it by pattern in `linkedNames`.
        patterns = lib.concatMap (d: map (re: [ re "${d.pname}-${d.version}" ]) (d.linkedNames or [ ]))
          (builtins.filter (d: !(isDrv d)) walked)
        # Test frameworks reach only the test programs a build links next to
        # the shipped ones, never through buildInputs: owned, no component.
        ++ map (p: [ "^[0-9a-z]{32}-${p}-" "" ]) [ "atf" "check" "cmocka" "gtest" ];
      };
    };

  # The tree unpinEmbedWrap stages. `roots` keep their link records in
  # nix-support/unpin-links (flake.nix unpinKeepLinksSh).
  tree = pkgs: name: { rows, owners, roots }:
    let
      b = pkgs.buildPackages;
      parts = lib.concatMapStringsSep " " (r: "${harvest pkgs r}") rows;
    in
    b.runCommand "${name}-licenses"
      {
        nativeBuildInputs = [ b.python3Minimal ];
        passthru.components = map (r: "${r.pname}-${r.version}") rows;
        # What has to be in the cache for `unpin source`.
        passthru.sources = lib.concatMap (r: r.sources ++ r.patches ++ r.crates) rows;
        # Whether every store archive the roots' links took code from belongs to
        # a listed component: link-check.json, which action-build's gate reads.
        passthru.linkCheck = b.runCommand "${name}-link-check"
          {
            nativeBuildInputs = [ b.python3Minimal ];
            owners = builtins.toJSON owners;
            passAsFile = [ "owners" ];
          } ''
          python3 ${./linkcheck.py} "$out" "$ownersPath" ${
            lib.concatMapStringsSep " " (d: "${d.out or d}/nix-support/unpin-links") (linkRoots roots)}
        '';
        # The embedded content as JSON, with the upstream URLs, for the release's
        # license file.
        passthru.notice = b.runCommand "${name}-license-notice"
          { nativeBuildInputs = [ b.python3Minimal ]; } ''
          python3 ${./mklicense.py} notice "$out" ${parts}
        '';
      } ''
      python3 ${./mklicense.py} merge "$out" ${parts}
    '';
}
