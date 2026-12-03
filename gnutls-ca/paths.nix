# The host trust-store paths of openssl-ca/ca_fallback.h, read out of that
# header at eval time so the GnuTLS port (unpin_ca_gnutls.h) cannot drift from
# the OpenSSL policy: a reshaped array breaks evaluation instead of silently
# leaving GnuTLS a shorter list - which would hand a Fedora host the embedded
# roots instead of its own bundle. `sslDir` is the OPENSSLDIR retargetOpenssl
# is given (native-overlay/openssl.nix); certs/ under it is OpenSSL's default
# directory. Its default FILE is per platform: nixpkgs' use-etc-ssl-certs.patch
# (kept on Linux) compiles /etc/ssl/certs/ca-certificates.crt, while darwin's
# variant is one retargetOpenssl drops, leaving upstream's OPENSSLDIR/cert.pem.
# `defaultFile` reads it from the patches the set's openssl carries.
let
  header = builtins.readFile ../openssl-ca/ca_fallback.h;
  strings = name: count:
    let
      parts = builtins.split "\nstatic const char [*]const ${name}[[][]] = [{]\n" header;
      body = builtins.head (builtins.split "\n[}];\n" (builtins.elemAt parts 2));
      found = map builtins.head
        (builtins.filter builtins.isList (builtins.split "\"([^\"]*)\"" body));
    in
    assert builtins.length parts == 3
      || throw "gnutls-ca/paths.nix: ${name} is not declared once in ca_fallback.h";
    assert builtins.length found == count
      || throw "gnutls-ca/paths.nix: ${name} has ${toString (builtins.length found)} entries, expected ${toString count}";
    found;
in
rec {
  sslDir = "/etc/ssl";
  # the patches retargetOpenssl drops (nix-lib flake.nix) do not count
  defaultFile = opensslPatches:
    let
      kept = builtins.filter (p: !(builtins.elem (baseNameOf p)
        [ "nix-ssl-cert-file.patch" "use-etc-ssl-certs-darwin.patch" ])) opensslPatches;
      defs = builtins.concatMap (p:
        let m = builtins.match ".*\n[+]#define X509_CERT_FILE \"([^\"]+)\"\n.*" (builtins.readFile p);
        in if m == null then [ ] else m) kept;
    in
    assert builtins.length defs <= 1
      || throw "gnutls-ca/paths.nix: openssl patches set X509_CERT_FILE twice";
    if defs == [ ] then "${sslDir}/cert.pem" else builtins.head defs;
  files = strings "unpin_ca_files" 8;
  dirs = strings "unpin_ca_dirs" 3;
}
