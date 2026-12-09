# GnuTLS trusts what the catalog's OpenSSL trusts: gnutls-ca/unpin_ca_gnutls.h
# replaces every upstream branch of the system trust store (what curl's
# ca-native store calls) with the policy of openssl-ca/ca_fallback.h - host
# bundle, else host hashed dirs, else the embedded Mozilla roots, each half as
# OpenSSL's two default lookups - with the path lists read out of that header
# (gnutls-ca/paths.nix) and the roots from its DER table. Without it a static
# GnuTLS has no system trust at all on Linux: it is a cross (gnu -> musl), so
# configure never autodetects a bundle, and nixpkgs passes one only with
# p11-kit, which static drops. On darwin it replaces the Keychain branch, which
# trusts every root that has ANY trust setting, "Never Trust" included.
#
# Also, so that libgnutls.a links nothing the catalog's licenses cannot carry
# and bakes no store path:
#  - unbound out (libdane): it builds on OpenSSL, which GPL-2.0-only programs
#    (git) may not link; `--disable-libdane` alone leaves it in the closure.
#  - the system priority file at the distro path (/etc/gnutls/config, as
#    OPENSSLDIR is /etc/ssl), so host crypto-policies apply (NLS, and with it
#    the store locale dir, is off set-wide).
#  - nixpkgs' NIX_SSL_CERT_FILE patch dropped: a standalone binary must not
#    trust a file because nix happens to be installed (same as retargetOpenssl).
#
# autoWire "static": the engine pkgsStatic chain only. The cosmo and mingw sets
# are separate roots this never reaches; the header still handles cosmo's
# runtime Windows, and mingw keeps upstream's branch (`!defined(_WIN32)`).
{ lib }:
let
  paths = import ../gnutls-ca/paths.nix;
  # OpenSSL's compiled default file differs per platform (gnutls-ca/paths.nix).
  pathsHeader = pkgs: builtins.toFile "unpin_ca_paths.h" ''
    #define UNPIN_CA_DEFAULT_FILE "${paths.defaultFile pkgs.openssl.patches}"
    #define UNPIN_CA_DEFAULT_DIR "${paths.sslDir}/certs"
    static const char *const unpin_ca_files[] = {
    ${lib.concatMapStrings (f: "    \"${f}\",\n") paths.files}};
    static const char *const unpin_ca_dirs[] = {
    ${lib.concatMapStrings (d: "    \"${d}\",\n") paths.dirs}};
  '';
  dropDeps = builtins.filter
    (x: !(builtins.elem (x.pname or "") [ "unbound" "gettext" ]));
in
{
  autoWire = "static";
  apply = pkgs: pkgs.gnutls.overrideAttrs (o: {
    passthru = (o.passthru or { }) // {
      unpinComponents = (o.passthru.unpinComponents or [ ])
        ++ [ (import ../openssl-ca/license-row.nix) ];
      unpinPatches = [
        ../gnutls-ca/certs.patch ../gnutls-ca/unpin_ca_gnutls.h (pathsHeader pkgs)
        ../openssl-ca/der-header.pl
      ];
    };
    patches = builtins.filter (p: baseNameOf p != "nix-ssl-cert-file.patch")
      (o.patches or [ ]);
    postPatch = (o.postPatch or "") + ''
      patch -p1 --fuzz=0 --no-backup-if-mismatch < ${../gnutls-ca/certs.patch}
      sed -i '1i #define UNPIN_CA_POLICY 1' lib/system/certs.c
      cp ${../gnutls-ca/unpin_ca_gnutls.h} lib/system/unpin_ca_gnutls.h
      cp ${pathsHeader pkgs} lib/system/unpin_ca_paths.h
      perl ${../openssl-ca/der-header.pl} < ${../openssl-ca/mozilla-roots.pem} \
        > lib/system/unpin_ca_der.h
    '';
    configureFlags = (o.configureFlags or [ ]) ++ [
      "--with-default-trust-store-file=no"
      "--disable-libdane"
      "--with-system-priority-file=/etc/gnutls/config"
    ];
    # Both lists: the static adapter propagates buildInputs.
    buildInputs = dropDeps (o.buildInputs or [ ]);
    propagatedBuildInputs = dropDeps (o.propagatedBuildInputs or [ ]);
    postInstall = (o.postInstall or "") + ''
      grep -aqs "unpins embedded CA roots: Mozilla NSS" "''${bin:-$out}"/bin/certtool \
        || { echo "native-overlay/gnutls: embedded CA roots missing from certtool" >&2; exit 1; }
    '';
    doInstallCheck = true;
    installCheckPhase = ''
      runHook preInstallCheck
      sh ${../gnutls-ca/install-check.sh} "''${bin:-$out}/bin/certtool" \
        ${../openssl-ca/mozilla-roots.pem} ${paths.defaultFile pkgs.openssl.patches}
      runHook postInstallCheck
    '';
  });
}
