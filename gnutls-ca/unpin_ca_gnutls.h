/* SPDX-License-Identifier: MIT */
/*
 * unpins: the CA policy of nix-lib/openssl-ca/ca_fallback.h, for GnuTLS.
 *
 * Included by lib/system/certs.c in place of every upstream add_system_trust,
 * so gnutls_x509_trust_list_add_system_trust() - what curl's ca-native store
 * calls - trusts what the catalog's OpenSSL trusts. OpenSSL's default paths
 * are two lookups, both consulted (X509_STORE_set_default_paths), and so are
 * these halves; the result is their union:
 *
 *   file half (by_file.c)
 *     SSL_CERT_FILE set        that file.
 *     Windows (cosmo)          SSL_CERT_DIR set: nothing; else the embedded
 *                              roots unless UNPIN_CA_FALLBACK=off.
 *     SSL_CERT_DIR set, or off OpenSSL's compiled default file
 *                              (UNPIN_CA_DEFAULT_FILE: per platform).
 *     UNPIN_CA_FALLBACK=force  the embedded roots.
 *     default                  the first host bundle that EXISTS decides (it
 *                              failing to load is an error, never a reason to
 *                              widen); else every host hashed directory that
 *                              holds a certificate; only a host with neither
 *                              gets the embedded roots.
 *   directory half (by_dir.c)
 *     SSL_CERT_DIR set         its directories (':'-separated).
 *     Windows, or force        none.
 *     otherwise                UNPIN_CA_DEFAULT_DIR (/etc/ssl/certs).
 *
 * A directory contributes only its hash-named regular files (<8 hex>.<n>), as
 * OpenSSL's hashed lookup reads only those; GnuTLS' own add_trust_dir would
 * trust every file there. The lists of host paths are generated from
 * ca_fallback.h (gnutls-ca/paths.nix), and the roots from the same DER table.
 */
#include <dirent.h>
#include <string.h>
#ifdef __COSMOPOLITAN__
#include <sys/utsname.h>
#endif
#include "unpin_ca_paths.h" /* generated: UNPIN_CA_DEFAULT_FILE/_DIR, unpin_ca_files[], unpin_ca_dirs[] */
#include "unpin_ca_der.h" /* generated: unpin_ca_der[], UNPIN_CA_COUNT, unpin_ca_version[] */

#define UNPIN_CA_AUTO 0
#define UNPIN_CA_OFF 1
#define UNPIN_CA_FORCE 2
#define UNPIN_CA_NELEM(a) (sizeof(a) / sizeof((a)[0]))

static int unpin_ca_mode(void)
{
	const char *m = secure_getenv("UNPIN_CA_FALLBACK");

	if (m != NULL && strcmp(m, "off") == 0)
		return UNPIN_CA_OFF;
	if (m != NULL && strcmp(m, "force") == 0)
		return UNPIN_CA_FORCE;
	return UNPIN_CA_AUTO;
}

static int unpin_ca_windows(void)
{
#ifdef __COSMOPOLITAN__
	struct utsname u;

	return uname(&u) == 0 && strcmp(u.sysname, "Windows") == 0;
#else
	return 0;
#endif
}

/* A dangling symlink counts as absent; anything else that stat() refuses
 * (EACCES, ELOOP, ...) counts as present, so the load fails closed. The one
 * exception is another Android app's private data (/data/data/<app>): it is
 * EACCES by design from adb shell or any other app, so it means absent. */
static int unpin_ca_exists(const char *path)
{
	struct stat st;

	if (stat(path, &st) == 0)
		return 1;
	if (errno == EACCES && strncmp(path, "/data/data/", 11) == 0)
		return 0;
	return errno != ENOENT && errno != ENOTDIR;
}

static int unpin_ca_is_hash_name(const char *n)
{
	int i;

	for (i = 0; i < 8; i++)
		if (!((n[i] >= '0' && n[i] <= '9') ||
		      (n[i] >= 'a' && n[i] <= 'f')))
			return 0;
	if (n[8] != '.' || n[9] == '\0')
		return 0;
	for (i = 9; n[i] != '\0'; i++)
		if (n[i] < '0' || n[i] > '9')
			return 0;
	return 1;
}

/* Adds the hash-named regular files of dir (a dirlen-byte prefix of a
 * ':'-list, or a whole string); returns how many certificates were added,
 * or -1 with nothing added when it holds none. Unreadable entries are
 * skipped, as OpenSSL's lookup skips them. With list NULL it only answers
 * whether dir holds one. */
static int unpin_ca_add_hashed(gnutls_x509_trust_list_t list, const char *dir,
			       size_t dirlen, unsigned int tl_flags,
			       unsigned int tl_vflags)
{
	char path[4096];
	DIR *d;
	struct dirent *e;
	struct stat st;
	int found = 0, n = 0, r;

	if (dirlen == 0 || dirlen >= sizeof(path) - 2)
		return -1;
	memcpy(path, dir, dirlen);
	path[dirlen] = '\0';
	if ((d = opendir(path)) == NULL)
		return -1;
	while ((e = readdir(d)) != NULL) {
		if (!unpin_ca_is_hash_name(e->d_name) ||
		    dirlen + 1 + strlen(e->d_name) >= sizeof(path))
			continue;
		path[dirlen] = '/';
		strcpy(path + dirlen + 1, e->d_name);
		if (stat(path, &st) != 0 || !S_ISREG(st.st_mode))
			continue;
		found = 1;
		if (list == NULL)
			break;
		r = gnutls_x509_trust_list_add_trust_file(
			list, path, NULL, GNUTLS_X509_FMT_PEM, tl_flags,
			tl_vflags);
		if (r > 0)
			n += r;
	}
	closedir(d);
	return found ? n : -1;
}

static int unpin_ca_add_dirs(gnutls_x509_trust_list_t list, const char *spec,
			     unsigned int tl_flags, unsigned int tl_vflags)
{
	int n = 0, r;

	for (;;) {
		const char *sep = strchr(spec, ':');
		size_t len = sep != NULL ? (size_t)(sep - spec) : strlen(spec);

		r = unpin_ca_add_hashed(list, spec, len, tl_flags, tl_vflags);
		if (r > 0)
			n += r;
		if (sep == NULL)
			return n;
		spec = sep + 1;
	}
}

/* A bundle: its certificates, or a negative code when it holds none. */
static int unpin_ca_add_file(gnutls_x509_trust_list_t list, const char *file,
			     unsigned int tl_flags, unsigned int tl_vflags)
{
	int r = gnutls_x509_trust_list_add_trust_file(
		list, file, NULL, GNUTLS_X509_FMT_PEM, tl_flags, tl_vflags);

	if (r < 0)
		return r;
	return r > 0 ? r : GNUTLS_E_NO_CERTIFICATE_FOUND;
}

static int unpin_ca_add_embedded(gnutls_x509_trust_list_t list,
				 unsigned int tl_flags, unsigned int tl_vflags)
{
	const unsigned char *p = unpin_ca_der;
	const unsigned char *end = unpin_ca_der + sizeof(unpin_ca_der);
	int count = 0;

	while (end - p >= 2 && p[0] == 0x30) {
		size_t len = p[1], hdr = 2, i;
		gnutls_datum_t der;

		if (len & 0x80) {
			hdr += len & 0x7f;
			if ((len & 0x7f) > 4 || (size_t)(end - p) < hdr)
				break;
			for (len = 0, i = 2; i < hdr; i++)
				len = len << 8 | p[i];
		}
		if (len > (size_t)(end - p) - hdr)
			break;
		der.data = (unsigned char *)p;
		der.size = hdr + len;
		if (gnutls_x509_trust_list_add_trust_mem(list, &der, NULL,
							 GNUTLS_X509_FMT_DER,
							 tl_flags,
							 tl_vflags) != 1)
			break;
		count++;
		p += hdr + len;
	}
	if (count != UNPIN_CA_COUNT || p != end) {
		_gnutls_debug_log("%s: loaded %d\n", unpin_ca_version, count);
		return gnutls_assert_val(GNUTLS_E_FILE_ERROR);
	}
	return count;
}

static int unpin_ca_load_host(gnutls_x509_trust_list_t list,
			      unsigned int tl_flags, unsigned int tl_vflags)
{
	size_t i;
	int found = 0, n = 0, r;

	for (i = 0; i <= UNPIN_CA_NELEM(unpin_ca_files); i++) {
		const char *f = i == 0 ? UNPIN_CA_DEFAULT_FILE :
					 unpin_ca_files[i - 1];

		if (unpin_ca_exists(f))
			return unpin_ca_add_file(list, f, tl_flags, tl_vflags);
	}
	/* No bundle: the host's hashed directories. Presence decides, not what
	 * loaded - a directory of unreadable files must not widen trust to the
	 * embedded roots. */
	for (i = 0; i <= UNPIN_CA_NELEM(unpin_ca_dirs); i++) {
		const char *dir = i == 0 ? UNPIN_CA_DEFAULT_DIR :
					   unpin_ca_dirs[i - 1];

		if (unpin_ca_add_hashed(NULL, dir, strlen(dir), 0, 0) < 0)
			continue;
		found = 1;
		r = unpin_ca_add_hashed(list, dir, strlen(dir), tl_flags,
					tl_vflags);
		if (r > 0)
			n += r;
	}
	if (found)
		return n;
	return unpin_ca_add_embedded(list, tl_flags, tl_vflags);
}

static int add_system_trust(gnutls_x509_trust_list_t list,
			    unsigned int tl_flags, unsigned int tl_vflags)
{
	const char *file = secure_getenv("SSL_CERT_FILE");
	const char *dir = secure_getenv("SSL_CERT_DIR");
	int mode = unpin_ca_mode(), win = unpin_ca_windows();
	int f = 0, d = 0;

	if (dir != NULL)
		d = unpin_ca_add_dirs(list, dir, tl_flags, tl_vflags);
	else if (!win && mode != UNPIN_CA_FORCE)
		d = unpin_ca_add_dirs(list, UNPIN_CA_DEFAULT_DIR, tl_flags,
				      tl_vflags);

	if (file != NULL)
		f = unpin_ca_add_file(list, file, tl_flags, tl_vflags);
	else if (win)
		f = dir != NULL || mode == UNPIN_CA_OFF ?
			    0 :
			    unpin_ca_add_embedded(list, tl_flags, tl_vflags);
	else if (dir != NULL || mode == UNPIN_CA_OFF)
		f = unpin_ca_add_file(list, UNPIN_CA_DEFAULT_FILE,
				      tl_flags, tl_vflags);
	else if (mode == UNPIN_CA_FORCE)
		f = unpin_ca_add_embedded(list, tl_flags, tl_vflags);
	else
		f = unpin_ca_load_host(list, tl_flags, tl_vflags);

	/* OpenSSL ignores a failed half when the other one loaded. */
	if (f < 0)
		return d > 0 ? d : f;
	return f + d;
}
