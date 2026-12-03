# Exercise the CA policy of a freshly built GnuTLS through certtool, whose
# --verify without --load-ca-certificate uses the system trust.
#   sh install-check.sh <certtool> <mozilla-roots.pem> <OpenSSL's default file>
set -eu
c=$1 roots=$2 deffile=$3
unset NIX_SSL_CERT_FILE SSL_CERT_FILE SSL_CERT_DIR UNPIN_CA_FALLBACK
t=$(mktemp -d)
fail() { echo "gnutls CA policy check: $*" >&2; exit 1; }
verify() { "$c" --verify --infile "$@" >/dev/null 2>&1; }

awk -v d="$t" '/-----BEGIN CERTIFICATE-----/ { n++; f = sprintf("%s/root%03d.pem", d, n) }
  f { print > f } /-----END CERTIFICATE-----/ { close(f); f = "" }' "$roots"
n=$(ls "$t"/root*.pem | wc -l)
[ "$n" -gt 100 ] || fail "only $n roots split out of $roots"

# Every embedded root is a trust anchor: catches a truncated or misparsed table.
# Checked at the root's own notBefore, so a root that expires cannot fail the
# build, nor a rebuild of an old tag.
at() { "$c" -i --infile "$1" 2>/dev/null | sed -n 's/^[[:space:]]*Not Before: //p' | head -1; }
for r in "$t"/root*.pem; do
  UNPIN_CA_FALLBACK=force verify "$r" --attime "$(at "$r")" \
    || fail "embedded roots lack $("$c" -i --infile "$r" 2>/dev/null | sed -n 's/^[[:space:]]*Subject: //p' | head -1)"
done

"$c" --generate-privkey --key-type ecdsa --outfile "$t/key.pem" >/dev/null 2>&1 \
  || fail "cannot create the test key"
printf 'cn = unpin-ca-negative\nca\ncert_signing_key\nexpiration_days = 2\n' > "$t/tmpl"
"$c" --generate-self-signed --load-privkey "$t/key.pem" --template "$t/tmpl" \
  --outfile "$t/self.pem" >/dev/null 2>&1 || fail "cannot create the test certificate"
r1=$t/root001.pem a1=$(at "$r1")

UNPIN_CA_FALLBACK=force verify "$t/self.pem" \
  && fail "a self-signed certificate outside the bundle verified"

mkdir "$t/hashed" "$t/plain"
# SSL_CERT_FILE: its certificate verifies; the embedded roots do not join it.
# SSL_CERT_DIR names a directory without hash names, so the host's
# /etc/ssl/certs (the macOS builder has one) cannot add a root.
SSL_CERT_FILE="$t/self.pem" verify "$t/self.pem" || fail "SSL_CERT_FILE was not honoured"
SSL_CERT_FILE="$t/self.pem" SSL_CERT_DIR="$t/plain" verify "$r1" --attime "$a1" \
  && fail "SSL_CERT_FILE did not exclude the embedded roots"

# SSL_CERT_DIR: hash-named regular files only, ':'-separated.
cp "$t/self.pem" "$t/hashed/0123abcd.0"
cp "$t/self.pem" "$t/plain/self.pem"
SSL_CERT_DIR="$t/hashed" verify "$t/self.pem" || fail "SSL_CERT_DIR hashed file not trusted"
SSL_CERT_DIR="$t/plain:$t/hashed" verify "$t/self.pem" || fail "SSL_CERT_DIR list not split on ':'"
SSL_CERT_DIR="$t/plain" verify "$t/self.pem" \
  && fail "a non-hash file in SSL_CERT_DIR was trusted"
# With SSL_CERT_DIR set the file half is OpenSSL's default file, which the
# macOS builder has (/etc/ssl/cert.pem); only without it must r1 fail.
if [ ! -e "$deffile" ]; then
  SSL_CERT_DIR="$t/hashed" verify "$r1" --attime "$a1" \
    && fail "SSL_CERT_DIR did not exclude the embedded roots"
fi
# force keeps an explicit SSL_CERT_DIR, as OpenSSL's directory lookup does.
UNPIN_CA_FALLBACK=force SSL_CERT_DIR="$t/hashed" verify "$t/self.pem" \
  || fail "UNPIN_CA_FALLBACK=force dropped SSL_CERT_DIR"

# Default policy needs a host with no trust store, which the Linux build sandbox is.
if [ ! -e /etc/ssl ] && [ ! -e /etc/pki ] && [ ! -e /var/lib/ca-certificates ] \
  && [ ! -e /system/etc/security ] && [ ! -e /data/data/com.termux ]; then
  verify "$r1" --attime "$a1" || fail "no host trust store, yet the embedded roots were not used"
  verify "$t/self.pem" && fail "the default policy trusted a self-signed certificate"
  UNPIN_CA_FALLBACK=off verify "$r1" --attime "$a1" \
    && fail "UNPIN_CA_FALLBACK=off still used the embedded roots"
else
  echo "gnutls CA policy check: host trust store visible, default-policy assertions skipped"
fi
rm -rf "$t"
echo "gnutls CA policy check: $n embedded roots OK"
