/* SPDX-License-Identifier: MIT */
/* unpin-vfs core -- see vfs.h.
 *
 * Derived from the proven perl/biber/tcc `vfs_miniz.c` (open/stat/lstat/access
 * across Linux memfd / macOS mkstemp / Windows materialise-temp), generalised
 * into the reusable core and extended with shared-zstd-dict auto-load. The
 * directory-iteration superset (opendir/readdir/closedir, fopen) that vim needs
 * lands in vfs_dir.c once it is integration-tested in a real vim build.
 *
 * A matched open() inflates one entry and hands back a real, seekable fd; the
 * mechanism differs only in how each OS makes that fd:
 *   - Linux  : memfd_create. perl-style open/stat/... routed via `ld --wrap`.
 *   - macOS  : mkstemp + immediate unlink (no memfd). libc symbols renamed with
 *              objcopy --redefine-sym; this TU keeps the real libc.
 *   - Windows: materialise to a temp file once (cached by index) and delegate
 *              to the program's own real win32_* (wrapped via mingw `ld --wrap`).
 *
 * Build-time perls/pythons (Configure probes, install steps) export
 * UNPIN_VFS_OFF=1, turning every wrapper into a pure passthrough.
 */
#define _GNU_SOURCE
#include "vfs.h"
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include "miniz.h"
#ifdef MINIZ_USE_ZSTD
#include "unpin_zstd.h"
#endif

#ifdef UNPIN_VFS_SELF
/* Self-EOF mode: the ZIP is the single metadata/runtime container the nix
 * build appends to the executable (one ZIP per binary, ABSOLUTE file-adjusted
 * offsets — the sfx convention, docs/embedded-metadata.md). miniz finds the
 * EOCD by scanning back from EOF, and absolute offsets mean the whole file IS
 * the archive: no base adjustment, no blob symbols, no relink to change data.
 *
 * The file handle stays open for the process lifetime; extraction seeks+reads
 * it on demand (these consumers' VFS paths are single-threaded, like the rest
 * of this reader). Reading our own image is fine everywhere: Linux via
 * /proc/self/exe (works even unlinked), macOS via _NSGetExecutablePath, and
 * Windows loaders open images with FILE_SHARE_READ, so a read-only CRT open
 * succeeds while running. */
#if defined(_WIN32)
#include <windows.h>
static FILE *self_open(mz_uint64 *size) {
    /* Wide-char API + _wfopen so a unicode install path survives (miniz's
     * mz_zip_reader_init_file would route through the ANSI fopen). */
    static wchar_t p[4096];
    DWORD n = GetModuleFileNameW(NULL, p, (DWORD)(sizeof p / sizeof p[0]));
    if (n == 0 || n >= sizeof p / sizeof p[0]) return NULL;
    FILE *f = _wfopen(p, L"rb");
    if (!f) return NULL;
    if (_fseeki64(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long long sz = _ftelli64(f);
    /* Rewind: mz_zip_reader_init_cfile treats the CURRENT file position as
     * the archive start (m_file_archive_start_ofs), and ours is offset 0. */
    if (sz <= 0 || _fseeki64(f, 0, SEEK_SET) != 0) { fclose(f); return NULL; }
    *size = (mz_uint64)sz;
    return f;
}
#else
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif
static FILE *self_open(mz_uint64 *size) {
#if defined(__APPLE__)
    char p[4096];
    uint32_t n = sizeof p;
    if (_NSGetExecutablePath(p, &n) != 0) return NULL;
    FILE *f = fopen(p, "rb");
#elif defined(__COSMOPOLITAN__)
    /* Cosmo's /proc/self/exe is synthesised and does NOT include data appended
     * past the recorded image size (our EOF container is invisible through it).
     * GetProgramExecutableName() yields the real on-disk path of the running
     * APE, and fopen() of that reads the whole file — overlay included. */
    extern char *GetProgramExecutableName(void);
    const char *cp = GetProgramExecutableName();
    FILE *f = cp ? fopen(cp, "rb") : NULL;
#else
    FILE *f = fopen("/proc/self/exe", "rb");
#endif
    if (!f) return NULL;
    if (fseeko(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    off_t sz = ftello(f);
    /* Rewind: mz_zip_reader_init_cfile treats the CURRENT file position as
     * the archive start (m_file_archive_start_ofs), and ours is offset 0. */
    if (sz <= 0 || fseeko(f, 0, SEEK_SET) != 0) { fclose(f); return NULL; }
    *size = (mz_uint64)sz;
    return f;
}
#endif

/* The `unpin/` and `.unpin/` namespaces of the shared container belong to
 * unpin's metadata reader (aliases, man); hide them from VFS lookups and
 * listings so the mount only ever shows the runtime tree. (The shared zstd
 * dict ".unpin/zdict" is still loaded at init — by exact name, not through
 * the lookup path.) */
static int vfs_hidden(const char *key) {
    if (key[0] == '.') key++;
    /* Case-insensitive: miniz's locate_file is case-insensitive by default
     * (flags 0), so "UNPIN/aliases" would otherwise reach the metadata. */
    for (const char *m = "unpin"; *m; m++, key++)
        if ((*key | 0x20) != *m) return 0;
    return *key == '/' || *key == '\0';
}
#else /* blob mode */
/* Blob symbols produced by blob.S (`.incbin`). Linux uses the objcopy-style
 * _binary_<name>_{start,end}; macOS/Windows assemblers emit the bare
 * <name>_{start,end}. <name> defaults to "incblob"; override with
 * -DUNPIN_VFS_BLOB_SYM=<bare identifier> (must match the labels in blob.S). */
#ifndef UNPIN_VFS_BLOB_SYM
#define UNPIN_VFS_BLOB_SYM incblob
#endif
#define UVFS_CAT_(a, b) a##b
#define UVFS_CAT(a, b)  UVFS_CAT_(a, b)
#if defined(__APPLE__) || defined(_WIN32)
extern const unsigned char UVFS_CAT(UNPIN_VFS_BLOB_SYM, _start)[];
extern const unsigned char UVFS_CAT(UNPIN_VFS_BLOB_SYM, _end)[];
#  define BLOB_BEG UVFS_CAT(UNPIN_VFS_BLOB_SYM, _start)
#  define BLOB_END UVFS_CAT(UNPIN_VFS_BLOB_SYM, _end)
#else
extern const unsigned char UVFS_CAT(_binary_, UVFS_CAT(UNPIN_VFS_BLOB_SYM, _start))[];
extern const unsigned char UVFS_CAT(_binary_, UVFS_CAT(UNPIN_VFS_BLOB_SYM, _end))[];
#  define BLOB_BEG UVFS_CAT(_binary_, UVFS_CAT(UNPIN_VFS_BLOB_SYM, _start))
#  define BLOB_END UVFS_CAT(_binary_, UVFS_CAT(UNPIN_VFS_BLOB_SYM, _end))
#endif

/* A private blob never carries the unpin metadata namespaces. */
#define vfs_hidden(key) 0
#endif /* UNPIN_VFS_SELF */

#define VFS_ROOT     UNPIN_VFS_ROOT
#define VFS_ROOT_LEN (sizeof(VFS_ROOT) - 1)
#define ZDICT_ENTRY  ".unpin/zdict"

/* ---- shared miniz core ------------------------------------------------- */

static mz_zip_archive g_zip;
static int g_state;            /* 0=uninit, 1=ready, 2=failed */
static int g_disabled = -1;

static int vfs_off(void) {
    if (g_disabled < 0) g_disabled = (getenv("UNPIN_VFS_OFF") != NULL);
    return g_disabled;
}

int unpin_vfs_init(void) {
    if (g_state) return g_state == 1;
    memset(&g_zip, 0, sizeof g_zip);
#ifdef UNPIN_VFS_SELF
    mz_uint64 self_size = 0;
    FILE *self = self_open(&self_size);
    g_state = (self && mz_zip_reader_init_cfile(&g_zip, self, self_size, 0)) ? 1 : 2;
    if (g_state != 1 && self) fclose(self);
    /* On success `self` is owned by g_zip for the process lifetime. */
#else
    size_t size = (size_t)(BLOB_END - BLOB_BEG);
    g_state = mz_zip_reader_init_mem(&g_zip, BLOB_BEG, size, 0) ? 1 : 2;
#endif
#ifdef MINIZ_USE_ZSTD
    if (g_state == 1) {
        /* Auto-load the shared dictionary: it is STORED, so it reads without
         * itself. Held for the process lifetime (single blob per process). */
        int di = mz_zip_reader_locate_file(&g_zip, ZDICT_ENTRY, NULL, 0);
        if (di >= 0) {
            size_t dlen = 0;
            void *d = mz_zip_reader_extract_to_heap(&g_zip, (mz_uint)di, &dlen, 0);
            if (d) unpin_zstd_set_dict(d, dlen);
        }
    }
#endif
    return g_state == 1;
}

/* zip lookup by /zip-stripped, forward-slash key. Returns file index or -1. */
static int vfs_find(const char *key) {
    if (vfs_hidden(key)) return -1;
    if (!unpin_vfs_init()) return -1;
    return mz_zip_reader_locate_file(&g_zip, key, NULL, 0);
}

static uint64_t entry_size(int idx) {
    mz_zip_archive_file_stat st;
    if (!mz_zip_reader_file_stat(&g_zip, (mz_uint)idx, &st)) return 0;
    return (uint64_t)st.m_uncomp_size;
}

/* Lexically resolve "." and ".." in a '/'-separated relative key, in place.
 * tcc emits relative #includes literally ("#include \"../math.h\"" from
 * .../tcc/tcc_libm.h opens ".../tcc/../math.h"), but the ZIP keys are clean
 * (".../math.h"), so the VFS must canonicalise. Inert for already-clean keys
 * (file/perl/python carry no "." / ".." segments), so applied to every virtual
 * key unconditionally. */
#define VFS_PATHMAX 4096
static void path_canon(char *s) {
    const char *segs[256];
    size_t lens[256];
    int sp = 0;
    const char *p = s;
    while (*p) {
        if (*p == '/') { p++; continue; }
        const char *seg = p;
        while (*p && *p != '/') p++;
        size_t len = (size_t)(p - seg);
        if (len == 1 && seg[0] == '.') continue;
        if (len == 2 && seg[0] == '.' && seg[1] == '.') { if (sp > 0) sp--; continue; }
        if (sp < 256) { segs[sp] = seg; lens[sp] = len; sp++; }
    }
    char buf[VFS_PATHMAX];
    size_t o = 0;
    for (int i = 0; i < sp && o + lens[i] + 1 < sizeof(buf); i++) {
        if (i) buf[o++] = '/';
        memcpy(buf + o, segs[i], lens[i]);
        o += lens[i];
    }
    buf[o] = '\0';
    memcpy(s, buf, o + 1);
}

int unpin_vfs_is_virtual(const char *path) {
    if (!path) return 0;
#if defined(_WIN32) && defined(UNPIN_VFS_WIN_MARKER)
    /* vim/gvim canonicalise "/<marker>/x" into "C:\<marker>\x" (current drive
     * prepended, separators flipped), so the strict prefix test below would
     * miss it. The marker is chosen unique, so match it anywhere in the path. */
    return strstr(path, UNPIN_VFS_WIN_MARKER) != NULL;
#else
    /* Match VFS_ROOT minus its trailing slash, then require a separator or
     * end-of-string: "<root>/x" and the bare mount point "<root>" both count,
     * but "<root>foo" does not. (VFS_ROOT ends in '/' by contract.) */
    if (strncmp(path, VFS_ROOT, VFS_ROOT_LEN - 1) != 0) return 0;
    char c = path[VFS_ROOT_LEN - 1];
    return c == '/' || c == '\0';
#endif
}

/* Extract the child segment that central-directory entry `i` contributes to
 * the directory `prefix` (prefix_len 0 = the mount root), or 0 when it
 * contributes none. Shared by the POSIX readdir cursor and the win32 Find*
 * shim so both see the same children and dedup them the same way. */
static int vfs_child_seg(mz_uint i, const char *prefix, size_t prefix_len,
                         char *out, size_t outsz, int *is_dir) {
    char name[VFS_PATHMAX];
    mz_uint fl = mz_zip_reader_get_filename(&g_zip, i, name, sizeof name);
    if (fl <= prefix_len + 1) return 0;  /* fl counts the NUL: skips name <= prefix */
    if (vfs_hidden(name)) return 0;      /* keep the unpin namespaces unlisted */

    /* Children of the mount root have no leading separator to strip; deeper
     * dirs match "<prefix>/" then the child. */
    const char *seg;
    if (prefix_len == 0) {
        seg = name;
    } else {
        if (memcmp(name, prefix, prefix_len) != 0) return 0;
        if (name[prefix_len] != '/') return 0;
        seg = name + prefix_len + 1;
    }
    const char *seg_end = strchr(seg, '/');
    size_t seg_len = seg_end ? (size_t)(seg_end - seg) : strlen(seg);
    if (seg_len == 0 || seg_len >= outsz) return 0;
    memcpy(out, seg, seg_len);
    out[seg_len] = '\0';
    if (is_dir) *is_dir = seg_end != NULL;
    return 1;
}

/* ======================================================================= */
#if defined(_WIN32)
/* ----- Windows: materialise to a temp file, then hand back a real fd ----
 * Two integration modes share the materialise core below:
 *   - default (perl): `ld --wrap=win32_*` redirects the program's win32_open/
 *     stat/... into the __wrap_win32_* shims, which delegate to the program's
 *     own __real_win32_*. Matching is strict-prefix (win_key).
 *   - UNPIN_VFS_WIN_MARKER (vim/gvim): the consumer has no win32_* layer to
 *     wrap and canonicalises virtual paths to "C:\<marker>\..."; it patches its
 *     own mch_open/mch_fopen to call the explicit unpin_vfs_* below for virtual
 *     paths. Matching is marker-strstr; reads go straight onto the CRT. */
#include <io.h>
#include <windows.h>
#include <stdio.h>

static char **tmpcache;         /* materialised temp path per entry, or NULL */
static int cleanup_registered;
static void vfs_cleanup(void);

static const char *materialize(int idx) {
    if (!tmpcache) {
        tmpcache = calloc(mz_zip_reader_get_num_files(&g_zip), sizeof(char *));
        if (!tmpcache) return NULL;
    }
    if (tmpcache[idx]) return tmpcache[idx];

    char dir[MAX_PATH], path[MAX_PATH];
    DWORD dl = GetTempPathA(sizeof(dir), dir);
    if (dl == 0 || dl > sizeof(dir)) return NULL;
    if (GetTempFileNameA(dir, "uvf", 0, path) == 0) return NULL;

    size_t outlen = 0;
    void *buf = NULL;
    if (entry_size(idx) > 0) {
        buf = mz_zip_reader_extract_to_heap(&g_zip, (mz_uint)idx, &outlen, 0);
        if (!buf) { DeleteFileA(path); return NULL; }
    }
    int fd = _open(path, _O_WRONLY | _O_BINARY | _O_TRUNC, _S_IREAD | _S_IWRITE);
    if (fd < 0) { mz_free(buf); DeleteFileA(path); return NULL; }
    size_t off = 0;
    while (off < outlen) {
        int w = _write(fd, (const char *)buf + off, (unsigned)(outlen - off));
        if (w <= 0) { _close(fd); mz_free(buf); DeleteFileA(path); return NULL; }
        off += (size_t)w;
    }
    _close(fd);
    mz_free(buf);

    if (!cleanup_registered) { atexit(vfs_cleanup); cleanup_registered = 1; }
    tmpcache[idx] = _strdup(path);
    return tmpcache[idx];
}

static void vfs_cleanup(void) {
    if (!tmpcache) return;
    mz_uint n = mz_zip_reader_get_num_files(&g_zip);
    for (mz_uint i = 0; i < n; i++)
        if (tmpcache[i]) DeleteFileA(tmpcache[i]);
}

#ifdef UNPIN_VFS_WIN_MARKER
/* ---- vim/gvim mode: marker match + explicit API straight onto the CRT --- */
/* No win32_* layer to --wrap; the consumer patches its own mch_open/mch_fopen
 * to call unpin_vfs_open/unpin_vfs_fopen for virtual paths (gated on
 * unpin_vfs_is_virtual). Extract the ZIP key from a (possibly drive-prefixed,
 * backslash-separated) marker path and serve from a materialised temp file. */
static int marker_key(const char *p, char *out, size_t n) {
    if (vfs_off() || !p) return 0;
    const char *m = strstr(p, UNPIN_VFS_WIN_MARKER);
    if (!m) return 0;
    const char *rest = m + (sizeof(UNPIN_VFS_WIN_MARKER) - 1);
    while (*rest == '/' || *rest == '\\') rest++;  /* skip the separator(s) */
    size_t i = 0;
    for (; rest[i] && i + 1 < n; i++)
        out[i] = (rest[i] == '\\') ? '/' : rest[i];  /* ZIP keys use '/' */
    if (rest[i]) return 0;                            /* key too long */
    out[i] = '\0';
    path_canon(out);
    return 1;
}

/* Materialise a virtual path to a (cached) temp file and return that real
 * path, or NULL if `path` isn't a hit. Lets a consumer route a virtual path
 * back through its own native open/stat/...; used by vim's vim_stat patch so
 * the program's own code fills its platform stat struct. */
const char *unpin_vfs_winpath(const char *path) {
    char key[MAX_PATH];
    if (!marker_key(path, key, sizeof key)) return NULL;
    int i = vfs_find(key);
    if (i < 0) return NULL;
    return materialize(i);
}

/* 1 when a virtual path names a directory: the mount root, an explicit
 * "<key>/" entry, or a key that some entry sits under. The POSIX side answers
 * this from find_entry + is_implicit_dir; marker mode has neither, and without
 * it every directory under the mount was invisible to the consumer's own
 * stat/attribute calls -- files listed, directories did not. */
int unpin_vfs_win_isdir(const char *path) {
    char key[VFS_PATHMAX];
    if (!marker_key(path, key, sizeof key)) return 0;
    if (vfs_hidden(key) || !unpin_vfs_init()) return 0;
    size_t kl = strlen(key);
    if (kl == 0) return 1;                       /* the mount root itself */

    char slashed[VFS_PATHMAX];
    int n = snprintf(slashed, sizeof slashed, "%s/", key);
    if (n > 0 && (size_t)n < sizeof slashed
        && mz_zip_reader_locate_file(&g_zip, slashed, NULL, 0) >= 0)
        return 1;

    mz_uint cnt = mz_zip_reader_get_num_files(&g_zip);
    char name[VFS_PATHMAX];
    for (mz_uint i = 0; i < cnt; i++) {
        mz_uint fl = mz_zip_reader_get_filename(&g_zip, i, name, sizeof name);
        if (fl <= kl) continue;
        if (memcmp(name, key, kl) == 0 && name[kl] == '/') return 1;
    }
    return 0;
}

/* Drop-in for GetFileAttributesW. vim asks it whether a path is a directory
 * (win32_getattrs -> mch_isdir), and the kernel says "no such file" for every
 * virtual one, so `:packadd` and any other directory test failed under the
 * mount. Virtual paths are answered here; everything else is forwarded. */
DWORD unpin_vfs_get_file_attributes_w(const wchar_t *wname) {
    char u8[VFS_PATHMAX];
    if (!wname
        || WideCharToMultiByte(CP_UTF8, 0, wname, -1, u8, sizeof u8, NULL, NULL) == 0
        || !unpin_vfs_is_virtual(u8))
        return GetFileAttributesW(wname);
    if (unpin_vfs_win_isdir(u8)) return FILE_ATTRIBUTE_DIRECTORY;
    char key[VFS_PATHMAX];
    if (marker_key(u8, key, sizeof key) && vfs_find(key) >= 0)
        return FILE_ATTRIBUTE_READONLY;   /* the mount is read-only */
    return INVALID_FILE_ATTRIBUTES;
}

/* ---- win32 wildcard enumeration ----------------------------------------
 * vim expands a wildcard by asking the kernel: FindFirstFileW("<dir>\\*.*"),
 * which only ever answers for a directory that exists on disk. So every glob
 * under the mount came back empty while the very same files opened fine by
 * exact name -- `:packadd matchit` loaded nothing (all 16 bundled optional
 * packages unreachable), `:colorscheme <Tab>` offered nothing. Serve the three
 * calls from the ZIP for a virtual directory; every other pattern goes to the
 * real API untouched, so a consumer can redirect the names unconditionally.
 * The handle we hand back is looked up by identity in a small registry and
 * NEVER dereferenced blindly: a real Find handle is a kernel value, not a
 * pointer we may read. */
#define UVFS_FIND_MAX 64
struct unpin_find {
    char         **names;
    unsigned char *isdir;
    int            n, cap, i;
};
static struct unpin_find *g_finds[UVFS_FIND_MAX];

static int find_slot(HANDLE h) {
    for (int k = 0; k < UVFS_FIND_MAX; k++)
        if (g_finds[k] && (HANDLE)g_finds[k] == h) return k;
    return -1;
}

static void find_free(struct unpin_find *f) {
    for (int k = 0; k < f->n; k++) free(f->names[k]);
    free(f->names); free(f->isdir); free(f);
}

static int find_push(struct unpin_find *f, const char *name, int isdir) {
    for (int k = 0; k < f->n; k++)
        if (strcmp(f->names[k], name) == 0) return 1;   /* already listed */
    if (f->n == f->cap) {
        int cap = f->cap ? f->cap * 2 : 32;
        char **nn = realloc(f->names, (size_t)cap * sizeof *nn);
        if (!nn) return 0;
        f->names = nn;
        unsigned char *nd = realloc(f->isdir, (size_t)cap);
        if (!nd) return 0;
        f->isdir = nd; f->cap = cap;
    }
    f->names[f->n] = _strdup(name);
    if (!f->names[f->n]) return 0;
    f->isdir[f->n] = (unsigned char)isdir;
    f->n++;
    return 1;
}

static void find_fill(WIN32_FIND_DATAW *d, const char *name, int isdir) {
    memset(d, 0, sizeof *d);
    d->dwFileAttributes = isdir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
    MultiByteToWideChar(CP_UTF8, 0, name, -1, d->cFileName,
                        (int)(sizeof d->cFileName / sizeof d->cFileName[0]));
    d->cAlternateFileName[0] = L'\0';    /* no 8.3 alias to match against */
}

HANDLE unpin_vfs_find_first_w(const wchar_t *pat, WIN32_FIND_DATAW *data) {
    char u8[VFS_PATHMAX];
    if (!pat || !data
        || WideCharToMultiByte(CP_UTF8, 0, pat, -1, u8, sizeof u8, NULL, NULL) == 0
        || !unpin_vfs_is_virtual(u8))
        return FindFirstFileW(pat, data);

    /* Drop the trailing wildcard component ("*.*" from dos_expandpath); what
     * is left is the directory to list. A pattern with no separator at all
     * cannot name a directory under the mount. */
    char *sep = strrchr(u8, '\\');
    char *fwd = strrchr(u8, '/');
    if (fwd && (!sep || fwd > sep)) sep = fwd;
    if (!sep) return FindFirstFileW(pat, data);
    *sep = '\0';

    char key[VFS_PATHMAX];
    if (!marker_key(u8, key, sizeof key) || !unpin_vfs_init())
        return FindFirstFileW(pat, data);

    struct unpin_find *f = calloc(1, sizeof *f);
    if (!f) return FindFirstFileW(pat, data);
    size_t klen = strlen(key);
    mz_uint n = mz_zip_reader_get_num_files(&g_zip);
    char seg[256];
    for (mz_uint i = 0; i < n; i++) {
        int isdir = 0;
        if (!vfs_child_seg(i, key, klen, seg, sizeof seg, &isdir)) continue;
        if (!find_push(f, seg, isdir)) { find_free(f); return FindFirstFileW(pat, data); }
    }
    if (f->n == 0) {
        find_free(f);
        SetLastError(ERROR_FILE_NOT_FOUND);
        return INVALID_HANDLE_VALUE;
    }
    int slot = -1;
    for (int k = 0; k < UVFS_FIND_MAX; k++) if (!g_finds[k]) { slot = k; break; }
    if (slot < 0) { find_free(f); return FindFirstFileW(pat, data); }
    g_finds[slot] = f;
    find_fill(data, f->names[0], f->isdir[0]);
    f->i = 1;
    return (HANDLE)f;
}

BOOL unpin_vfs_find_next_w(HANDLE h, WIN32_FIND_DATAW *data) {
    int k = find_slot(h);
    if (k < 0) return FindNextFileW(h, data);
    struct unpin_find *f = g_finds[k];
    if (f->i >= f->n) { SetLastError(ERROR_NO_MORE_FILES); return FALSE; }
    find_fill(data, f->names[f->i], f->isdir[f->i]);
    f->i++;
    return TRUE;
}

BOOL unpin_vfs_find_close(HANDLE h) {
    int k = find_slot(h);
    if (k < 0) return FindClose(h);
    find_free(g_finds[k]);
    g_finds[k] = NULL;
    return TRUE;
}

int unpin_vfs_open(const char *path, int flags, ...) {
    char key[MAX_PATH];
    if (marker_key(path, key, sizeof key)) {
        int i = vfs_find(key);
        if (i < 0) { errno = ENOENT; return -1; }
        const char *m = materialize(i);
        if (!m) { errno = EIO; return -1; }
        return _open(m, _O_RDONLY | _O_BINARY, 0);
    }
    if (flags & _O_CREAT) {
        va_list ap; va_start(ap, flags); int mode = va_arg(ap, int); va_end(ap);
        return _open(path, flags, mode);
    }
    return _open(path, flags);
}

FILE *unpin_vfs_fopen(const char *path, const char *mode) {
    char key[MAX_PATH];
    if (marker_key(path, key, sizeof key)) {
        if (mode && mode[0] != 'r') { errno = EROFS; return NULL; }  /* read-only blob */
        int i = vfs_find(key);
        if (i < 0) { errno = ENOENT; return NULL; }
        const char *m = materialize(i);
        if (!m) { errno = EIO; return NULL; }
        return fopen(m, "rb");
    }
    return fopen(path, mode);
}

int unpin_vfs_stat(const char *path, struct stat *st) {
    char key[MAX_PATH];
    if (marker_key(path, key, sizeof key)) {
        int i = vfs_find(key);
        if (i < 0) { errno = ENOENT; return -1; }
        const char *m = materialize(i);
        if (!m) { errno = EIO; return -1; }
        return stat(m, st);
    }
    return stat(path, st);
}
int unpin_vfs_lstat(const char *path, struct stat *st) { return unpin_vfs_stat(path, st); }
int unpin_vfs_access(const char *path, int mode) {
    char key[MAX_PATH];
    if (marker_key(path, key, sizeof key))
        return vfs_find(key) >= 0 ? 0 : (errno = ENOENT, -1);
    return _access(path, mode);
}

#else /* non-marker windows: strict /zip prefix (win_key) + materialise */

/* Normalise into a /zip-rooted forward-slash key (path munging can emit
 * backslashes) and canonicalise. Returns 1 and writes the lookup key into out.
 * Shared by the plain-open (tcc) and win32_* (perl) bindings below. */
static int win_key(const char *p, char *out, size_t n) {
    if (vfs_off() || !p) return 0;
    char norm[MAX_PATH];
    size_t i = 0;
    for (; p[i] && i + 1 < sizeof(norm); i++)
        norm[i] = (p[i] == '\\') ? '/' : p[i];
    norm[i] = '\0';
    /* Match the root, tolerating the bare mount point (see unpin_vfs_is_virtual). */
    if (strncmp(norm, VFS_ROOT, VFS_ROOT_LEN - 1) != 0) return 0;
    char c = norm[VFS_ROOT_LEN - 1];
    const char *key;
    if (c == '/')       key = norm + VFS_ROOT_LEN;       /* "<root>/rest" -> "rest" */
    else if (c == '\0') key = norm + VFS_ROOT_LEN - 1;   /* bare "<root>"  -> ""     */
    else                return 0;
    size_t kl = strlen(key);
    if (kl + 1 > n) return 0;
    memcpy(out, key, kl + 1);
    path_canon(out);
    return 1;
}

#ifdef UNPIN_VFS_WIN_WRAPOPEN
/* ---- tcc mode: `ld --wrap=open` on plain msvcrt open() ------------------ */
/* tcc reads every source/header/archive/.def through open(path,O_RDONLY|
 * O_BINARY) and makes NO stat/lstat/access calls, so a single __wrap_open is
 * the whole VFS here. Output files (.exe/.def) go through fopen()/CreateFile and
 * never carry the /zip prefix, so they fall through untouched. */
extern int __real_open(const char *path, int oflag, ...);

int __wrap_open(const char *path, int oflag, ...) {
    char key[MAX_PATH];
    if (win_key(path, key, sizeof(key))) {
        int i = vfs_find(key);
        if (i < 0) { errno = ENOENT; return -1; }
        const char *m = materialize(i);
        if (!m) { errno = EIO; return -1; }
        return __real_open(m, _O_RDONLY | _O_BINARY, 0);
    }
    if (oflag & _O_CREAT) {
        va_list ap; va_start(ap, oflag);
        int mode = va_arg(ap, int);
        va_end(ap);
        return __real_open(path, oflag, mode);
    }
    return __real_open(path, oflag);
}

/* Explicit API maps onto __wrap_open / the CRT; tcc makes no stat on Windows. */
int unpin_vfs_open(const char *path, int flags, ...) {
    if (flags & _O_CREAT) {
        va_list ap; va_start(ap, flags); int m = va_arg(ap, int); va_end(ap);
        return __wrap_open(path, flags, m);
    }
    return __wrap_open(path, flags);
}
int unpin_vfs_stat(const char *path, struct stat *st) {
    char key[MAX_PATH];
    if (win_key(path, key, sizeof key)) {
        int i = vfs_find(key);
        if (i < 0) { errno = ENOENT; return -1; }
        const char *m = materialize(i);
        if (!m) { errno = EIO; return -1; }
        return stat(m, st);
    }
    return stat(path, st);
}
int unpin_vfs_lstat(const char *path, struct stat *st) { return unpin_vfs_stat(path, st); }
int unpin_vfs_access(const char *path, int mode) {
    char key[MAX_PATH];
    if (win_key(path, key, sizeof key))
        return vfs_find(key) >= 0 ? 0 : (errno = ENOENT, -1);
    return _access(path, mode);
}

#else /* default (perl): --wrap=win32_* delegating to the program's real win32_* */

extern int __real_win32_open(const char *path, int oflag, ...);
extern int __real_win32_stat(const char *name, void *stbuf);
extern int __real_win32_lstat(const char *name, void *stbuf);
extern int __real_win32_access(const char *path, int mode);

#ifdef UNPIN_VFS_DIRS
/* Directories (perl tests -d on @INC entries, opendir()s module dirs). A /zip
 * dir is served by a real one, so perl's own win32_stat/opendir/readdir do the
 * work: stat answers from the temp dir, opendir from a mirror holding an empty
 * entry per child. */
extern void *__real_win32_opendir(const char *filename);

static int win_is_dir(const char *key) {
    if (vfs_hidden(key) || !unpin_vfs_init()) return 0;
    size_t kl = strlen(key);
    if (kl == 0) return 1;  /* the mount root */
    mz_uint n = mz_zip_reader_get_num_files(&g_zip);
    char name[VFS_PATHMAX];
    for (mz_uint i = 0; i < n; i++) {
        mz_uint fl = mz_zip_reader_get_filename(&g_zip, i, name, sizeof name);
        if (fl > kl + 1 && memcmp(name, key, kl) == 0 && name[kl] == '/') return 1;
    }
    return 0;
}

/* GetTempPathA without its trailing separator: a real directory to stat. */
static const char *win_tmp_dir(void) {
    static char dir[MAX_PATH];
    if (!dir[0]) {
        DWORD dl = GetTempPathA(sizeof dir, dir);
        if (dl == 0 || dl >= sizeof dir) { dir[0] = '\0'; return NULL; }
        while (dl > 3 && (dir[dl - 1] == '\\' || dir[dl - 1] == '/')) dir[--dl] = '\0';
    }
    return dir;
}

struct win_mirror { char *key, *path; struct win_mirror *next; };
static struct win_mirror *mirrors;

static void mirror_cleanup(void) {
    for (struct win_mirror *m = mirrors; m; m = m->next) {
        char pat[MAX_PATH], child[MAX_PATH];
        WIN32_FIND_DATAA fd;
        snprintf(pat, sizeof pat, "%s\\*", m->path);
        HANDLE h = FindFirstFileA(pat, &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..")) continue;
                snprintf(child, sizeof child, "%s\\%s", m->path, fd.cFileName);
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) RemoveDirectoryA(child);
                else DeleteFileA(child);
            } while (FindNextFileA(h, &fd));
            FindClose(h);
        }
        RemoveDirectoryA(m->path);
    }
}

/* One mirror per dir per process: an empty file or dir for each child. */
static const char *win_mirror(const char *key) {
    for (struct win_mirror *m = mirrors; m; m = m->next)
        if (!strcmp(m->key, key)) return m->path;
    const char *tmp = win_tmp_dir();
    char path[MAX_PATH], child[MAX_PATH], seg[MAX_PATH];
    if (!tmp || GetTempFileNameA(tmp, "uvd", 0, path) == 0) return NULL;
    DeleteFileA(path);
    if (!CreateDirectoryA(path, NULL)) return NULL;
    struct win_mirror *m = calloc(1, sizeof *m);
    if (!m || !(m->key = _strdup(key)) || !(m->path = _strdup(path))) {
        if (m) { free(m->key); free(m); }
        RemoveDirectoryA(path);
        return NULL;
    }
    if (!mirrors) atexit(mirror_cleanup);
    m->next = mirrors; mirrors = m;
    mz_uint n = mz_zip_reader_get_num_files(&g_zip);
    for (mz_uint i = 0; i < n; i++) {
        int is_dir = 0;
        if (!vfs_child_seg(i, key, strlen(key), seg, sizeof seg, &is_dir)) continue;
        if (snprintf(child, sizeof child, "%s\\%s", path, seg) >= (int)sizeof child) continue;
        if (is_dir) { CreateDirectoryA(child, NULL); continue; }
        HANDLE h = CreateFileA(child, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    }
    return m->path;
}

void *__wrap_win32_opendir(const char *filename) {
    char key[MAX_PATH];
    if (win_key(filename, key, sizeof key)) {
        if (!win_is_dir(key)) { errno = ENOENT; return NULL; }
        const char *m = win_mirror(key);
        if (!m) { errno = EIO; return NULL; }
        return __real_win32_opendir(m);
    }
    return __real_win32_opendir(filename);
}
#  define WIN_DIR_STAT(real, key, st) \
     do { if (win_is_dir(key)) { const char *t_ = win_tmp_dir(); \
            if (t_) return real(t_, st); } } while (0)
#else
#  define WIN_DIR_STAT(real, key, st) do { } while (0)
#endif

int __wrap_win32_open(const char *path, int oflag, ...) {
    char key[MAX_PATH];
    if (win_key(path, key, sizeof(key))) {
        int i = vfs_find(key);
        if (i < 0) { errno = ENOENT; return -1; }
        const char *m = materialize(i);
        if (!m) { errno = EIO; return -1; }
        return __real_win32_open(m, _O_RDONLY | _O_BINARY, 0);
    }
    if (oflag & _O_CREAT) {
        va_list ap; va_start(ap, oflag);
        int mode = va_arg(ap, int);
        va_end(ap);
        return __real_win32_open(path, oflag, mode);
    }
    return __real_win32_open(path, oflag);
}

int __wrap_win32_stat(const char *name, void *st) {
    char key[MAX_PATH];
    if (win_key(name, key, sizeof(key))) {
        int i = vfs_find(key);
        if (i < 0) { WIN_DIR_STAT(__real_win32_stat, key, st); errno = ENOENT; return -1; }
        const char *m = materialize(i);
        if (!m) { errno = EIO; return -1; }
        return __real_win32_stat(m, st);
    }
    return __real_win32_stat(name, st);
}

int __wrap_win32_lstat(const char *name, void *st) {
    char key[MAX_PATH];
    if (win_key(name, key, sizeof(key))) {
        int i = vfs_find(key);
        if (i < 0) { WIN_DIR_STAT(__real_win32_lstat, key, st); errno = ENOENT; return -1; }
        const char *m = materialize(i);
        if (!m) { errno = EIO; return -1; }
        return __real_win32_lstat(m, st);
    }
    return __real_win32_lstat(name, st);
}

int __wrap_win32_access(const char *path, int mode) {
    char key[MAX_PATH];
    if (win_key(path, key, sizeof(key))) {
        if (vfs_find(key) >= 0) return 0;
#ifdef UNPIN_VFS_DIRS
        if (win_is_dir(key)) return 0;
#endif
        errno = ENOENT; return -1;
    }
    return __real_win32_access(path, mode);
}

/* Explicit API maps onto the win32 wrappers' behaviour. */
int unpin_vfs_open(const char *path, int flags, ...) {
    if (flags & _O_CREAT) {
        va_list ap; va_start(ap, flags); int m = va_arg(ap, int); va_end(ap);
        return __wrap_win32_open(path, flags, m);
    }
    return __wrap_win32_open(path, flags);
}
int unpin_vfs_stat(const char *path, struct stat *st)  { return __wrap_win32_stat(path, st); }
int unpin_vfs_lstat(const char *path, struct stat *st) { return __wrap_win32_lstat(path, st); }
int unpin_vfs_access(const char *path, int mode)       { return __wrap_win32_access(path, mode); }
#endif /* UNPIN_VFS_WIN_WRAPOPEN */
#endif /* UNPIN_VFS_WIN_MARKER */

/* ======================================================================= */
#else /* POSIX: Linux (memfd) and macOS (mkstemp) */
#include <unistd.h>
#include <sys/syscall.h>
#ifdef UNPIN_VFS_DIRS
#include <stdio.h>
#include <dirent.h>
#include <limits.h>
#ifndef PATH_MAX
#define PATH_MAX 4096
#endif
#endif

/* POSIX key: path with the leading VFS_ROOT stripped (no backslashes), then
 * canonicalised. Copies into a static buffer (single-threaded per lookup; the
 * key is consumed immediately by vfs_find) so path_canon can rewrite in place. */
static const char *posix_key(const char *p) {
    static char keybuf[VFS_PATHMAX];
    if (vfs_off() || !p) return NULL;
    /* Match the root, tolerating the bare mount point (see unpin_vfs_is_virtual). */
    if (strncmp(p, VFS_ROOT, VFS_ROOT_LEN - 1) != 0) return NULL;
    char c = p[VFS_ROOT_LEN - 1];
    const char *k;
    if (c == '/')       k = p + VFS_ROOT_LEN;      /* "<root>/rest" -> "rest" */
    else if (c == '\0') k = p + VFS_ROOT_LEN - 1;  /* bare "<root>"  -> ""     */
    else return NULL;
    size_t kl = strlen(k);
    if (kl + 1 > sizeof keybuf) return NULL;
    memcpy(keybuf, k, kl + 1);
    path_canon(keybuf);
    return keybuf;
}

static int write_all(int fd, const unsigned char *data, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, data + off, len - off);
        if (w < 0) return -1;
        off += (size_t)w;
    }
    lseek(fd, 0, SEEK_SET);
    return 0;
}

/* anon_fd: a fresh anonymous SEEKABLE fd — the PLATFORM axis, independent of the
 * VFS binding below. Linux has a real anonymous kernel fd (memfd). macOS has no
 * memfd, and cosmo has no SYS_memfd_create to call at all, but both emulate
 * POSIX delete-while-open — so there, a mkstemp'd file unlinked immediately.
 * (Cosmo takes the rest of the Linux path as-is: `ld --wrap` works, and
 * /proc/self/exe is polyfilled, though self_open still needs its own branch.) */
#if defined(__APPLE__) || defined(__COSMOPOLITAN__)
#include <stdio.h>
static int anon_fd(const unsigned char *data, size_t len) {
    const char *t = getenv("TMPDIR");
    if (!t || !*t) t = "/tmp/";
    char tmpl[1024];
    /* TMPDIR may or may not end in '/'; insert a separator only when missing. */
    snprintf(tmpl, sizeof tmpl, "%s%sunpinvfsXXXXXX",
             t, t[strlen(t) - 1] == '/' ? "" : "/");
    int fd = mkstemp(tmpl);
    if (fd < 0) return -1;
    unlink(tmpl);
    if (write_all(fd, data, len) < 0) { close(fd); return -1; }
    return fd;
}
#else
static int anon_fd(const unsigned char *data, size_t len) {
    int fd = (int)syscall(SYS_memfd_create, "unpinvfs", 0u);
    if (fd < 0) return -1;
    if (write_all(fd, data, len) < 0) { close(fd); return -1; }
    return fd;
}
#endif

/* VFS binding — how a consumer's open/stat/lstat/access reach the VFS. Distinct
 * from the platform axis above: a Linux engine build (memfd) still takes the
 * rename binding.
 *   rename (unpinvfs_*): the consumer's libc open/stat/... symbols are renamed
 *     to unpinvfs_* — objcopy on Mach-O imports (ld64 has no --wrap), or the
 *     bitcode engine rewriting the IR symbols (-DUNPIN_VFS_NOWRAP, tcc). This TU
 *     is NEVER renamed, so it NAMES its interceptors unpinvfs_* and calls the
 *     genuine libc directly. No linker-global --wrap → never reroutes another
 *     applet's open: the only binding safe to fold into the unpinbox mega.
 *   --wrap (__wrap_*): a standalone GNU-ld link passes -Wl,--wrap=open,… so
 *     __wrap_* intercept and __real_* are the genuine libc. NOT mega-safe.
 *   dlsym (-DUNPIN_VFS_DLSYM): this TU DEFINES the libc entry points
 *     themselves, so a definition in a linked object shadows the libSystem
 *     import for every in-binary reference — no rename pass on the consumer at
 *     all. The genuine entry points come back through dlsym(RTLD_NEXT, …). For a
 *     consumer with no IR-rewrite pass to drive the rename binding (zsh). Like
 *     --wrap it is linker-global, so NOT mega-safe. */
#if defined(UNPIN_VFS_DLSYM)
#include <dlfcn.h>
#include <unistd.h>
#include <sys/stat.h>
/* x86_64 macOS carries the $INODE64 ABI suffix on the inode-bearing calls; the
 * SDK headers asm-rename OUR definitions to the matching symbol automatically,
 * so only the dlsym lookups have to spell the suffix. Both halves of the test
 * matter: no other platform has the suffix, and asking for it there makes every
 * lookup miss. */
#if defined(__APPLE__) && defined(__x86_64__)
#  define UVFS_INO64 "$INODE64"
#else
#  define UVFS_INO64 ""
#endif
static int real_open(const char *p, int flags, ...) {
    typedef int (*fn_t)(const char *, int, ...);
    static fn_t fn; if (!fn) fn = (fn_t)dlsym(RTLD_NEXT, "open");
    va_list ap; va_start(ap, flags); int mode = va_arg(ap, int); va_end(ap);
    return fn(p, flags, mode);
}
static int real_stat(const char *p, struct stat *st) {
    typedef int (*fn_t)(const char *, struct stat *);
    static fn_t fn; if (!fn) fn = (fn_t)dlsym(RTLD_NEXT, "stat" UVFS_INO64);
    return fn(p, st);
}
static int real_lstat(const char *p, struct stat *st) {
    typedef int (*fn_t)(const char *, struct stat *);
    static fn_t fn; if (!fn) fn = (fn_t)dlsym(RTLD_NEXT, "lstat" UVFS_INO64);
    return fn(p, st);
}
static int real_access(const char *p, int mode) {
    typedef int (*fn_t)(const char *, int);
    static fn_t fn; if (!fn) fn = (fn_t)dlsym(RTLD_NEXT, "access");
    return fn(p, mode);
}
#  define OPEN_FN    open
#  define STAT_FN    stat
#  define LSTAT_FN   lstat
#  define ACCESS_FN  access
#  define REAL_OPEN(p, ...)   real_open((p), __VA_ARGS__)
#  define REAL_STAT(p, s)     real_stat((p), (s))
#  define REAL_LSTAT(p, s)    real_lstat((p), (s))
#  define REAL_ACCESS(p, m)   real_access((p), (m))
#  ifdef UNPIN_VFS_DIRS
static DIR *real_opendir(const char *p) {
    typedef DIR *(*fn_t)(const char *);
    static fn_t fn; if (!fn) fn = (fn_t)dlsym(RTLD_NEXT, "opendir" UVFS_INO64);
    return fn(p);
}
static struct dirent *real_readdir(DIR *d) {
    typedef struct dirent *(*fn_t)(DIR *);
    static fn_t fn; if (!fn) fn = (fn_t)dlsym(RTLD_NEXT, "readdir" UVFS_INO64);
    return fn(d);
}
static int real_closedir(DIR *d) {
    typedef int (*fn_t)(DIR *);
    static fn_t fn; if (!fn) fn = (fn_t)dlsym(RTLD_NEXT, "closedir");
    return fn(d);
}
static FILE *real_fopen(const char *p, const char *m) {
    typedef FILE *(*fn_t)(const char *, const char *);
    static fn_t fn; if (!fn) fn = (fn_t)dlsym(RTLD_NEXT, "fopen");
    return fn(p, m);
}
#    define OPENDIR_FN  opendir
#    define READDIR_FN  readdir
#    define CLOSEDIR_FN closedir
#    define FOPEN_FN    fopen
#    define REAL_OPENDIR(p)   real_opendir((p))
#    define REAL_READDIR(d)   real_readdir((d))
#    define REAL_CLOSEDIR(d)  real_closedir((d))
#    define REAL_FOPEN(p, m)  real_fopen((p), (m))
#  endif
#elif defined(__APPLE__) || defined(UNPIN_VFS_NOWRAP)
#  define OPEN_FN    unpinvfs_open
#  define STAT_FN    unpinvfs_stat
#  define LSTAT_FN   unpinvfs_lstat
#  define ACCESS_FN  unpinvfs_access
#  define REAL_OPEN(p, ...)   open((p), __VA_ARGS__)
#  define REAL_STAT(p, s)     stat((p), (s))
#  define REAL_LSTAT(p, s)    lstat((p), (s))
#  define REAL_ACCESS(p, m)   access((p), (m))
#  ifdef UNPIN_VFS_DIRS
#    define OPENDIR_FN  unpinvfs_opendir
#    define READDIR_FN  unpinvfs_readdir
#    define CLOSEDIR_FN unpinvfs_closedir
#    define FOPEN_FN    unpinvfs_fopen
#    define REAL_OPENDIR(p)   opendir((p))
#    define REAL_READDIR(d)   readdir((d))
#    define REAL_CLOSEDIR(d)  closedir((d))
#    define REAL_FOPEN(p, m)  fopen((p), (m))
#  endif
#else
extern int __real_open(const char *path, int flags, ...);
extern int __real_stat(const char *path, struct stat *st);
extern int __real_lstat(const char *path, struct stat *st);
extern int __real_access(const char *path, int mode);
#  define OPEN_FN    __wrap_open
#  define STAT_FN    __wrap_stat
#  define LSTAT_FN   __wrap_lstat
#  define ACCESS_FN  __wrap_access
#  define REAL_OPEN(p, ...)   __real_open((p), __VA_ARGS__)
#  define REAL_STAT(p, s)     __real_stat((p), (s))
#  define REAL_LSTAT(p, s)    __real_lstat((p), (s))
#  define REAL_ACCESS(p, m)   __real_access((p), (m))
#  ifdef UNPIN_VFS_DIRS
extern DIR *__real_opendir(const char *path);
extern struct dirent *__real_readdir(DIR *dirp);
extern int __real_closedir(DIR *dirp);
extern FILE *__real_fopen(const char *path, const char *mode);
#    define OPENDIR_FN  __wrap_opendir
#    define READDIR_FN  __wrap_readdir
#    define CLOSEDIR_FN __wrap_closedir
#    define FOPEN_FN    __wrap_fopen
#    define REAL_OPENDIR(p)   __real_opendir((p))
#    define REAL_READDIR(d)   __real_readdir((d))
#    define REAL_CLOSEDIR(d)  __real_closedir((d))
#    define REAL_FOPEN(p, m)  __real_fopen((p), (m))
#  endif
#endif

/* inflate entry idx into a fresh anonymous fd */
static int fd_for(int idx) {
    if (entry_size(idx) == 0) return anon_fd((const unsigned char *)"", 0);
    size_t outlen = 0;
    void *buf = mz_zip_reader_extract_to_heap(&g_zip, (mz_uint)idx, &outlen, 0);
    if (!buf) { errno = EIO; return -1; }
    int fd = anon_fd((const unsigned char *)buf, outlen);
    mz_free(buf);
    return fd;
}

static int fill_stat(struct stat *st, uint64_t len) {
    memset(st, 0, sizeof(*st));
    st->st_mode = S_IFREG | 0444;
    st->st_size = (off_t)len;
    st->st_nlink = 1;
    return 0;
}

#ifdef UNPIN_VFS_DIRS
/* Locate by exact name, then with a trailing slash (directory records). */
static int find_entry(const char *key) {
    int i = mz_zip_reader_locate_file(&g_zip, key, NULL, 0);
    if (i >= 0) return i;
    char slashed[PATH_MAX];
    int n = snprintf(slashed, sizeof slashed, "%s/", key);
    if (n < 0 || (size_t)n >= sizeof slashed) return -1;
    return mz_zip_reader_locate_file(&g_zip, slashed, NULL, 0);
}
/* Is `key` the implicit parent of some entry (a dir with no own record)? */
static int is_implicit_dir(const char *key) {
    size_t kl = strlen(key);
    if (kl == 0) return 1;  /* the mount root */
    mz_uint n = mz_zip_reader_get_num_files(&g_zip);
    char name[PATH_MAX];
    for (mz_uint i = 0; i < n; i++) {
        mz_uint fl = mz_zip_reader_get_filename(&g_zip, i, name, sizeof name);
        if (fl <= kl) continue;
        if (memcmp(name, key, kl) == 0 && name[kl] == '/') return 1;
    }
    return 0;
}
static int fill_dir_stat(struct stat *st) {
    memset(st, 0, sizeof *st);
    st->st_mode = S_IFDIR | 0555;
    st->st_nlink = 2;
    return 0;
}
#endif /* UNPIN_VFS_DIRS */

/* Virtual-path handlers shared by the wrap shims and the explicit API. */
static int vfs_open_virtual(const char *key) {
    int i = vfs_find(key);
    if (i >= 0) return fd_for(i);
    errno = ENOENT; return -1;
}
static int vfs_stat_virtual(const char *key, struct stat *st) {
#ifdef UNPIN_VFS_DIRS
    if (vfs_hidden(key)) { errno = ENOENT; return -1; }
    if (!unpin_vfs_init()) { errno = EIO; return -1; }  /* find_entry needs g_zip */
    int i = find_entry(key);
    if (i >= 0) {
        if (mz_zip_reader_is_file_a_directory(&g_zip, (mz_uint)i)) return fill_dir_stat(st);
        return fill_stat(st, entry_size(i));
    }
    if (is_implicit_dir(key)) return fill_dir_stat(st);
    errno = ENOENT; return -1;
#else
    int i = vfs_find(key);
    if (i >= 0) return fill_stat(st, entry_size(i));
    errno = ENOENT; return -1;
#endif
}

int OPEN_FN(const char *path, int flags, ...) {
    const char *key = posix_key(path);
    if (key) return vfs_open_virtual(key);
    if ((flags & O_CREAT)
#ifdef O_TMPFILE
        || (flags & O_TMPFILE) == O_TMPFILE
#endif
       ) {
        va_list ap; va_start(ap, flags);
        int mode = va_arg(ap, int);
        va_end(ap);
        return REAL_OPEN(path, flags, mode);
    }
    return REAL_OPEN(path, flags);
}

int STAT_FN(const char *path, struct stat *st) {
    const char *key = posix_key(path);
    if (key) return vfs_stat_virtual(key, st);
    return REAL_STAT(path, st);
}

int LSTAT_FN(const char *path, struct stat *st) {
    const char *key = posix_key(path);
    if (key) return vfs_stat_virtual(key, st);
    return REAL_LSTAT(path, st);
}

/* Existence must be answered the same way as stat(): vfs_find() alone knows
 * only exact ZIP names, so every virtual directory would exist for stat() and
 * not for access(). Code that asks both about one path (nmap's nbase) reads
 * the disagreement as "unreadable". Note the VFS is read-only, so a W_OK probe
 * still gets 0 here -- pre-existing, unchanged by this. */
int ACCESS_FN(const char *path, int mode) {
    const char *key = posix_key(path);
    if (key) { struct stat st; return vfs_stat_virtual(key, &st) == 0 ? 0 : -1; }
    return REAL_ACCESS(path, mode);
}

#ifdef UNPIN_VFS_DIRS
/* ---- directory iteration + fopen (the vim superset) ------------------- */

/* A synthetic DIR* for virtual directories. The leading magic word lets
 * readdir/closedir tell our DIR* from a real one (a real glibc/musl DIR
 * starts with a small fd, never this value), so a single set of wrappers
 * handles both virtual and real directories. */
struct vfs_dir {
    uint64_t magic;
#define VFS_DIR_MAGIC 0x5546535644495220ULL  /* "UFSVDIR " */
    char     prefix[PATH_MAX];   /* ZIP key, no trailing slash */
    size_t   prefix_len;
    mz_uint  cursor;             /* central-directory walk position */
    char     last_emitted[256];  /* fast path: collapses a contiguous run */
    char    *seen;               /* every name emitted, NUL-separated */
    size_t   seen_len, seen_cap;
    struct dirent ent;
};

/* readdir must never repeat a name, and the one-slot check above is not enough
 * on its own: the packer sorts entries by their path WITHOUT the trailing
 * slash, so a sibling file sorts between a directory and its children whenever
 * the character after the shared stem is below '/'. vim's own runtime is that
 * shape -- "ftplugin/", "ftplugin.vim", "ftplugin/8th.vim" -- and the segment
 * "ftplugin" then came back twice. Keep every name emitted for this DIR*;
 * that is bounded by the child count and independent of any ordering. */
static int seen_has(const struct vfs_dir *d, const char *seg, size_t len) {
    for (size_t o = 0; o < d->seen_len; o += strlen(d->seen + o) + 1)
        if (strncmp(d->seen + o, seg, len) == 0 && d->seen[o + len] == '\0')
            return 1;
    return 0;
}

static void seen_add(struct vfs_dir *d, const char *seg, size_t len) {
    if (d->seen_len + len + 1 > d->seen_cap) {
        size_t cap = d->seen_cap ? d->seen_cap * 2 : 1024;
        while (cap < d->seen_len + len + 1) cap *= 2;
        char *p = realloc(d->seen, cap);
        if (!p) return;            /* out of memory: the one-slot check stands */
        d->seen = p; d->seen_cap = cap;
    }
    memcpy(d->seen + d->seen_len, seg, len);
    d->seen[d->seen_len + len] = '\0';
    d->seen_len += len + 1;
}

DIR *OPENDIR_FN(const char *path) {
    const char *key = posix_key(path);
    if (!key) return REAL_OPENDIR(path);
    if (!unpin_vfs_init()) { errno = EIO; return NULL; }

    /* Strip trailing slash(es): callers (e.g. vim's unix_expandpath) open
     * "dir/", but child entries are "dir/<name>", matched against prefix "dir"
     * with a separating '/'. A "dir/" prefix would make that separator test
     * fire on the child's first char and skip every entry. */
    char keybuf[PATH_MAX];
    size_t kl = strlen(key);
    while (kl > 0 && key[kl - 1] == '/') kl--;
    if (kl >= sizeof keybuf) { errno = ENAMETOOLONG; return NULL; }
    memcpy(keybuf, key, kl);
    keybuf[kl] = '\0';
    if (vfs_hidden(keybuf)) { errno = ENOENT; return NULL; }

    int idx = find_entry(keybuf);
    int is_dir = (idx >= 0 && mz_zip_reader_is_file_a_directory(&g_zip, (mz_uint)idx));
    if (!is_dir && !is_implicit_dir(keybuf)) { errno = ENOENT; return NULL; }

    struct vfs_dir *d = calloc(1, sizeof *d);
    if (!d) { errno = ENOMEM; return NULL; }
    d->magic = VFS_DIR_MAGIC;
    d->prefix_len = kl;
    memcpy(d->prefix, keybuf, kl + 1);
    return (DIR *)d;
}

struct dirent *READDIR_FN(DIR *dir) {
    if (!dir) { errno = EBADF; return NULL; }
    struct vfs_dir *d = (struct vfs_dir *)dir;
    if (d->magic != VFS_DIR_MAGIC) return REAL_READDIR(dir);

    mz_uint n = mz_zip_reader_get_num_files(&g_zip);
    char seg[256];
    while (d->cursor < n) {
        mz_uint i = d->cursor++;
        int is_dir = 0;
        if (!vfs_child_seg(i, d->prefix, d->prefix_len, seg, sizeof seg, &is_dir))
            continue;
        size_t seg_len = strlen(seg);
        if (seg_len >= sizeof d->ent.d_name) continue;  /* d_name is 260 on mingw */

        /* One slot absorbs the common contiguous run without searching; the
         * set catches a run broken by a sibling that sorts in between. */
        if (d->last_emitted[0] && strcmp(d->last_emitted, seg) == 0) continue;
        if (seen_has(d, seg, seg_len)) continue;
        memcpy(d->last_emitted, seg, seg_len + 1);
        seen_add(d, seg, seg_len);

        memcpy(d->ent.d_name, seg, seg_len + 1);
#if defined(__APPLE__)
        d->ent.d_namlen = seg_len;                  /* perl reads this, not the NUL */
#endif
        d->ent.d_ino = i + 1;                       /* nonzero, stable */
        d->ent.d_type = is_dir ? DT_DIR : DT_REG;
        return &d->ent;
    }
    return NULL;
}

int CLOSEDIR_FN(DIR *dir) {
    if (!dir) { errno = EBADF; return -1; }
    struct vfs_dir *d = (struct vfs_dir *)dir;
    if (d->magic != VFS_DIR_MAGIC) return REAL_CLOSEDIR(dir);
    free(d->seen);
    free(d);
    return 0;
}

/* fopen: inflate to an anonymous fd, then fdopen it. Avoids fopencookie,
 * whose seek-callback signature differs between glibc and musl. */
FILE *FOPEN_FN(const char *path, const char *mode) {
    const char *key = posix_key(path);
    if (!key) return REAL_FOPEN(path, mode);
    if (mode && mode[0] != 'r') { errno = EROFS; return NULL; }
    int fd = vfs_open_virtual(key);
    if (fd < 0) return NULL;
    FILE *fp = fdopen(fd, "rb");
    if (!fp) { int e = errno; close(fd); errno = e; return NULL; }
    return fp;
}

/* Explicit API for these (style 2). */
DIR           *unpin_vfs_opendir(const char *p)               { return OPENDIR_FN(p); }
struct dirent *unpin_vfs_readdir(DIR *d)                      { return READDIR_FN(d); }
int            unpin_vfs_closedir(DIR *d)                     { return CLOSEDIR_FN(d); }
FILE          *unpin_vfs_fopen(const char *p, const char *m) { return FOPEN_FN(p, m); }
#endif /* UNPIN_VFS_DIRS */

#ifdef UNPIN_WRAP_TIME64
/* 32-bit musl (armv7l, i686) is _REDIR_TIME64: <sys/stat.h> renames stat/lstat
 * to __stat_time64/__lstat_time64 via __asm__ labels, so the program's stat()
 * references THOSE symbols. Wrap them too (struct stat is already time64). */
extern int __real___stat_time64(const char *path, struct stat *st);
extern int __real___lstat_time64(const char *path, struct stat *st);
int __wrap___stat_time64(const char *path, struct stat *st) {
    const char *key = posix_key(path);
    if (key) return vfs_stat_virtual(key, st);
    return __real___stat_time64(path, st);
}
int __wrap___lstat_time64(const char *path, struct stat *st) {
    const char *key = posix_key(path);
    if (key) return vfs_stat_virtual(key, st);
    return __real___lstat_time64(path, st);
}
#endif /* UNPIN_WRAP_TIME64 */

/* Explicit API (style 2). On Linux these resolve to the same __wrap_* symbols
 * --wrap already redirects; on macOS they call the unpinvfs_* definitions. */
int unpin_vfs_open(const char *path, int flags, ...) {
    if (flags & O_CREAT) {
        va_list ap; va_start(ap, flags); int m = va_arg(ap, int); va_end(ap);
        return OPEN_FN(path, flags, m);
    }
    return OPEN_FN(path, flags);
}
int unpin_vfs_stat(const char *path, struct stat *st)  { return STAT_FN(path, st); }
int unpin_vfs_lstat(const char *path, struct stat *st) { return LSTAT_FN(path, st); }
int unpin_vfs_access(const char *path, int mode)       { return ACCESS_FN(path, mode); }

#endif /* _WIN32 vs POSIX */
