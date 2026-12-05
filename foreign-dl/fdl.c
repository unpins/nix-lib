/* SPDX-License-Identifier: MIT */
/* Foreign dlopen for a static musl binary: loads the host's own ld.so in
   process (through an embedded glibc or musl helper) and calls into the
   libraries it opens on a borrowed host TCB. Linked with the --wrap list
   of default.nix (passthru.wraps); built with -fno-stack-protector (code here
   runs on, and switches between, both libcs' TCBs). */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <dirent.h>
#include <grp.h>
#include <limits.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>
#include <linux/futex.h>
#include "fdl.h"

#define FDL_INIT_DONORS 4
#define FDL_INIT_ND 2
#define FDL_MAXH 1024
#if defined(__x86_64__)
#define FDL_STUBSZ 16
#define FDL_EM EM_X86_64
#define JB_SP 6
#else
#define FDL_STUBSZ 8
#define FDL_EM EM_AARCH64
#define JB_SP 13
#endif
#ifndef __WALL
#define __WALL 0x40000000
#endif
#define HIDDEN __attribute__((visibility("hidden")))
#define NOINLINE __attribute__((noinline))

struct fdl_slot {
  void *ftp;              /* borrowed host TCB */
  struct fdl_ctx *ctx;
  long rdepth;
  int nd, pad;            /* nd: a native TCB lent to a host thread */
  struct fdl_frame rst[FDL_MAXD];
  int idx, dtid;          /* donor index and its own tid */
  void *ntp;              /* nd: the native TCB */
  int ntid;               /* nd: its own tid */
  volatile int pk;        /* nd: its parked thread's word, as fdl_donor.park */
  struct fdl_slot *next;
};
_Static_assert(offsetof(struct fdl_slot, ftp) == FDL_OFF_FTP, "ftp");
_Static_assert(offsetof(struct fdl_slot, ctx) == FDL_OFF_CTX, "ctx");
_Static_assert(offsetof(struct fdl_slot, rdepth) == FDL_OFF_RDEPTH, "rdepth");
_Static_assert(offsetof(struct fdl_slot, nd) == FDL_OFF_ND, "nd");
_Static_assert(offsetof(struct fdl_slot, rst) == FDL_OFF_RST, "rst");
_Static_assert(offsetof(struct fdl_ctx, depth) == FDL_OFF_DEPTH, "depth");
_Static_assert(offsetof(struct fdl_ctx, st) == FDL_OFF_ST, "st");
_Static_assert(sizeof(struct fdl_frame) == 1 << FDL_FRAME_SHIFT, "frame");
#if defined(__x86_64__)
_Static_assert(offsetof(ucontext_t, uc_mcontext.gregs[REG_RIP]) == FDL_UC_PC, "pc");
#else
_Static_assert(offsetof(ucontext_t, uc_mcontext.pc) == FDL_UC_PC, "pc");
#endif
#define UC_PC(uc) (*(uintptr_t *)((char *)(uc) + FDL_UC_PC))

typedef void (*sigfn)(int, siginfo_t *, void *);

/* Read by fdl_tramp.S. */
HIDDEN uintptr_t fdl_ncanary;
HIDDEN unsigned char fdl_fsgsbase;
HIDDEN long fdl_ctx_off;
HIDDEN void *fdl_target[FDL_NSTUB];
HIDDEN void *fdl_rtarget[FDL_NREV];
HIDDEN void *fdl_pareal[FDL_NPA];
HIDDEN void *fdl_sighand[65];
HIDDEN __thread struct fdl_slot *fdl_cur __attribute__((tls_model("local-exec")));
extern char fdl_stub0[], fdl_rstub0[], fdl_pstub0[];
extern void fdl_sigtramp(int);

/* Embedded helpers. */
extern const unsigned char fdl_helper_glibc[], fdl_helper_musl[];
extern const unsigned int fdl_helper_glibc_len, fdl_helper_musl_len;

/* Basenames handed to the host loader; everything else keeps musl's stub. */
__attribute__((weak)) const char *const unpin_fdl_allow[] = {
  "libvulkan.so.1", "libvulkan.so", "*_drv_video.so", 0
};

extern volatile int __thread_list_lock; /* musl's clear_child_tid target */
/* Referencing it links musl's real __init_ssp, which fills the TCB canary
   the trampolines tell the sides apart by; otherwise it stays 0. */
extern uintptr_t __stack_chk_guard;

void *__real_dlopen(const char *, int);
void *__real_dlsym(void *__restrict, const char *__restrict);
int __real_dlclose(void *);
char *__real_dlerror(void);
int __real_sigaction(int, const struct sigaction *__restrict, struct sigaction *__restrict);
int __real___sigaction(int, const struct sigaction *__restrict, struct sigaction *__restrict);
int __real___libc_sigaction(int, const struct sigaction *__restrict, struct sigaction *__restrict);
_Noreturn void __real_longjmp(jmp_buf, int);
_Noreturn void __real__longjmp(jmp_buf, int);
int __real_pthread_kill(pthread_t, int);
int __real___setxid(int, int, int, int);
void __real___synccall(void (*)(void *), void *);
int __real_setgroups(size_t, const gid_t *);

static struct fdl_shared *sh;
static struct fdl_slot fdl_slots[FDL_MAXSLOT];
static struct fdl_slot *fdl_free;
static int fdl_unused[FDL_MAXSLOT], fdl_nunused, fdl_live;
static long fdl_tid_off;
static int fdl_ok, fdl_forked, fdl_probing, fdl_started, fdl_mapdeny;
static volatile int *fdl_probe_word;
static pthread_mutex_t fdl_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t fdl_siglock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t nd_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t stub_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t xid_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_key_t fdl_key;
static void *fw_dlopen, *fw_dlsym, *fw_dlerror, *fw_dladdr;
static char fdl_initerr[160];
static __thread char fdl_err[256];
static __thread int fdl_errset;
static void *fdl_handles[FDL_MAXH];
static int fdl_nhandles;

/* glibc's internal signals 32 (SIGCANCEL) and 33 (SIGSETXID) are musl's
   SIGTIMER and SIGCANCEL: on a glibc host both go through fdl_sig_internal,
   which hands each to the right libc. */
static unsigned long fdl_disp;     /* bit n: signal n is dispatched */
static int fdl_hmusl;              /* the host libc is musl */
static uintptr_t fdl_xcookie;      /* marks the set*id sweep's signals */
/* Signals the init thread took on the host's start (host musl's first
   pthread_create unblocks 32-34 there), sent again once it is native. */
#define FDL_NISI 32
static int fdl_init_tid, fdl_nisi;
static unsigned long fdl_ibits; /* past the table: the number only */
static siginfo_t fdl_isi[FDL_NISI];
static sigfn fdl_gh[34];           /* glibc's handlers, from its startup */
static void *fdl_mh[35];           /* musl's dispositions */
static __thread int fdl_creq __attribute__((tls_model("local-exec")));    /* musl SIGCANCELs sent, not yet seen */
static __thread int fdl_reraise __attribute__((tls_model("local-exec"))); /* musl's own re-raises pending */
static __thread void *fdl_retired;  /* the donor TCB given back, for a late SIGSETXID */
static long fdl_creq_self, fdl_creq_tp, fdl_rr_tp;
static void *fdl_admin_ntp;         /* the native TP admin_grow runs for */
static __thread int fdl_insig;

/* ---- raw syscalls: no errno, no locks (usable in the probe child and on a
   foreign TP) ---- */
static long rsys(long n, long a, long b, long c, long d, long e, long f)
{
#if defined(__x86_64__)
  register long r10 __asm__("r10") = d, r8 __asm__("r8") = e, r9 __asm__("r9") = f;
  long r;
  __asm__ volatile("syscall" : "=a"(r)
                   : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9)
                   : "rcx", "r11", "memory");
  return r;
#else
  register long x8 __asm__("x8") = n, x0 __asm__("x0") = a, x1 __asm__("x1") = b,
                x2 __asm__("x2") = c, x3 __asm__("x3") = d, x4 __asm__("x4") = e,
                x5 __asm__("x5") = f;
  __asm__ volatile("svc 0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5)
                   : "memory");
  return x0;
#endif
}
#define S0(n) rsys(n, 0, 0, 0, 0, 0, 0)
#define S1(n, a) rsys(n, (long)(a), 0, 0, 0, 0, 0)
#define S2(n, a, b) rsys(n, (long)(a), (long)(b), 0, 0, 0, 0)
#define S3(n, a, b, c) rsys(n, (long)(a), (long)(b), (long)(c), 0, 0, 0)
#define S4(n, a, b, c, d) rsys(n, (long)(a), (long)(b), (long)(c), (long)(d), 0, 0)
#define S6(n, a, b, c, d, e, f) rsys(n, (long)(a), (long)(b), (long)(c), (long)(d), (long)(e), (long)(f))
#define RFAIL(r) ((unsigned long)(r) > -4096UL)
#define BLOCK_ALL(old) do { unsigned long all_ = -1UL; S4(SYS_rt_sigprocmask, SIG_SETMASK, &all_, &(old), 8); } while (0)
#define SETMASK(m) S4(SYS_rt_sigprocmask, SIG_SETMASK, &(m), 0, 8)

static void *get_tp(void)
{
  void *p;
#if defined(__x86_64__)
  __asm__ volatile("mov %%fs:0,%0" : "=r"(p));
#else
  __asm__ volatile("mrs %0,tpidr_el0" : "=r"(p));
#endif
  return p;
}

__attribute__((noreturn)) HIDDEN
#if defined(__x86_64__)
__attribute__((force_align_arg_pointer))
#endif
void fdl_tp_abort(void)
{
  static const char m[] = "unpin: cannot switch the thread pointer\n";
  rsys(SYS_write, 2, (long)m, sizeof m - 1, 0, 0, 0);
  for (;;) rsys(SYS_exit_group, 127, 0, 0, 0, 0, 0);
}

static void set_tp(void *p)
{
#if defined(__x86_64__)
  if (fdl_fsgsbase) __asm__ volatile("wrfsbase %0" : : "r"(p) : "memory");
  else if (S2(SYS_arch_prctl, 0x1002, p)) fdl_tp_abort();
#else
  __asm__ volatile("msr tpidr_el0,%0" : : "r"(p) : "memory");
#endif
}

/* musl's TCB canary: equal to fdl_ncanary means a native TP */
#if defined(__x86_64__)
#define CANARY(tp) (*(uintptr_t *)((char *)(tp) + 0x28))
#else
#define CANARY(tp) (*(uintptr_t *)((char *)(tp) - 16))
#endif
#define TID_AT(tp, off) (*(volatile int *)((char *)(tp) + (off)))

static size_t slen(const char *s) { size_t n = 0; while (s[n]) n++; return n; }

static void rwrite(const char *a, const char *b)
{
  S3(SYS_write, 2, a, slen(a));
  if (b) S3(SYS_write, 2, b, slen(b));
  S3(SYS_write, 2, "\n", 1);
}

__attribute__((noreturn)) HIDDEN
#if defined(__x86_64__)
__attribute__((force_align_arg_pointer))
#endif
void fdl_depth_abort(void)
{
  rwrite("unpin: foreign call nesting too deep", 0);
  for (;;) S1(SYS_exit_group, 127);
}

__attribute__((noreturn)) static void fdl_die(const char *m, const char *a)
{
  S3(SYS_write, 2, "unpin: ", 7);
  rwrite(m, a);
  for (;;) S1(SYS_exit_group, 127);
}

static void initerr(const char *m, const char *a)
{
  size_t n = 0;
  for (const char *p = "unpin foreign dlopen: "; *p && n < sizeof fdl_initerr - 1; p++) fdl_initerr[n++] = *p;
  for (; m && *m && n < sizeof fdl_initerr - 1; m++) fdl_initerr[n++] = *m;
  for (; a && *a && n < sizeof fdl_initerr - 1; a++) fdl_initerr[n++] = *a;
  fdl_initerr[n] = 0;
}

static char *utoa(unsigned long v, char *end)
{
  *--end = 0;
  do *--end = (char)('0' + v % 10); while (v /= 10);
  return end;
}

static void creq_init(void)
{
  if (!fdl_creq_tp) {
    fdl_creq_self = (char *)&fdl_creq - (char *)pthread_self();
    fdl_rr_tp = (char *)&fdl_reraise - (char *)get_tp();
    fdl_creq_tp = (char *)&fdl_creq - (char *)get_tp();
  }
}

/* ---- fork: our locks are taken around it. The host libc's own locks are
   not (its fork handlers never run), so once init has begun the child gets
   no host calls at all; a child forked before that starts its own.
   fdl_siglock is not taken: musl's __synccall holds its thread-list lock
   across a sigaction, and fork takes that lock after these handlers. ---- */
static void fdl_prefork(void)
{
  pthread_mutex_lock(&xid_lock);
  pthread_mutex_lock(&fdl_lock);
  pthread_mutex_lock(&nd_lock);
  pthread_mutex_lock(&stub_lock);
}
static void fdl_postfork(void)
{
  pthread_mutex_unlock(&stub_lock);
  pthread_mutex_unlock(&nd_lock);
  pthread_mutex_unlock(&fdl_lock);
  pthread_mutex_unlock(&xid_lock);
}
static void fdl_childfork(void)
{
  fdl_postfork();
  pthread_mutex_init(&fdl_siglock, 0);
  if (__atomic_load_n(&fdl_started, __ATOMIC_ACQUIRE)) fdl_forked = 1;
  if (fdl_cur && fdl_tid_off && !fdl_cur->nd) TID_AT(fdl_cur->ftp, fdl_tid_off) = (int)S0(SYS_gettid);
}

__attribute__((constructor)) static void fdl_ctor(void)
{
  if (!fdl_ncanary) fdl_ncanary = __stack_chk_guard;
  creq_init();
  pthread_atfork(fdl_prefork, fdl_postfork, fdl_childfork);
}

/* ---- host loader: chosen by content, not by path ---- */
enum { FL_NONE, FL_GLIBC, FL_MUSL };

static int classify(int fd)
{
  struct { Elf64_Ehdr h; } e;
  Elf64_Phdr ph[32];
  long size = S3(SYS_lseek, fd, 0, SEEK_END);
  int kind = FL_NONE, interp = 0, i;
  const Elf64_Phdr *dyn = 0;
  unsigned char *m;
  if (size < (long)sizeof e || size > (64L << 20)) return FL_NONE;
  m = (void *)S6(SYS_mmap, 0, size, PROT_READ, MAP_PRIVATE, fd, 0);
  if (RFAIL(m)) return FL_NONE;
  memcpy(&e.h, m, sizeof e.h);
  if (memcmp(e.h.e_ident, ELFMAG, SELFMAG) || e.h.e_ident[EI_CLASS] != ELFCLASS64 ||
      e.h.e_type != ET_DYN || e.h.e_machine != FDL_EM || e.h.e_phnum > 32 ||
      e.h.e_phoff + e.h.e_phnum * sizeof(Elf64_Phdr) > (unsigned long)size)
    goto out;
  memcpy(ph, m + e.h.e_phoff, e.h.e_phnum * sizeof(Elf64_Phdr));
  for (i = 0; i < e.h.e_phnum; i++) {
    if (ph[i].p_type == PT_INTERP) interp = 1;
    if (ph[i].p_type == PT_DYNAMIC) dyn = &ph[i];
  }
  if (interp || !dyn || dyn->p_offset + dyn->p_filesz > (unsigned long)size) goto out;
  {
    /* vaddr -> file offset through the PT_LOADs */
    unsigned long strtab = 0, verdef = 0, verdefnum = 0;
    const Elf64_Dyn *d = (const void *)(m + dyn->p_offset);
    for (; (const unsigned char *)(d + 1) <= m + dyn->p_offset + dyn->p_filesz && d->d_tag; d++) {
      if (d->d_tag == DT_STRTAB) strtab = d->d_un.d_ptr;
      if (d->d_tag == DT_VERDEF) verdef = d->d_un.d_ptr;
      if (d->d_tag == DT_VERDEFNUM) verdefnum = d->d_un.d_val;
    }
#define V2O(v, o) do { o = 0; for (i = 0; i < e.h.e_phnum; i++) \
      if (ph[i].p_type == PT_LOAD && (v) >= ph[i].p_vaddr && (v) < ph[i].p_vaddr + ph[i].p_filesz) \
        { o = (v) - ph[i].p_vaddr + ph[i].p_offset; break; } } while (0)
    if (verdef && strtab) {
      unsigned long vo, so, n;
      V2O(verdef, vo);
      V2O(strtab, so);
      for (n = 0; vo && so && n < verdefnum && vo + sizeof(Elf64_Verdef) <= (unsigned long)size; n++) {
        const Elf64_Verdef *vd = (const void *)(m + vo);
        unsigned long ao = vo + vd->vd_aux;
        if (ao + sizeof(Elf64_Verdaux) <= (unsigned long)size) {
          const Elf64_Verdaux *va = (const void *)(m + ao);
          if (so + va->vda_name + 8 < (unsigned long)size &&
              !memcmp(m + so + va->vda_name, "GLIBC_2.", 8)) { kind = FL_GLIBC; break; }
        }
        if (!vd->vd_next) break;
        vo += vd->vd_next;
      }
    } else if (!verdef && memmem(m, size, "/etc/ld-musl-", 13)) {
      kind = FL_MUSL;
    }
  }
out:
  S2(SYS_munmap, m, size);
  return kind;
}

/* The system's own libc, by what /bin/sh is linked against: its drivers are
   the ones to load (a glibc next to musl is usually for foreign programs). */
static int musl_system(void)
{
  Elf64_Ehdr h;
  Elf64_Phdr ph;
  char in[64];
  int fd = (int)S4(SYS_openat, AT_FDCWD, "/bin/sh", O_RDONLY | O_CLOEXEC, 0), i, r = 0;
  if (fd < 0) return 0;
  if (S4(SYS_pread64, fd, &h, sizeof h, 0) == sizeof h && !memcmp(h.e_ident, ELFMAG, SELFMAG) &&
      h.e_phentsize == sizeof ph)
    for (i = 0; i < h.e_phnum && i < 64; i++) {
      long n;
      if (S4(SYS_pread64, fd, &ph, sizeof ph, h.e_phoff + i * sizeof ph) != sizeof ph) break;
      if (ph.p_type != PT_INTERP) continue;
      n = S4(SYS_pread64, fd, in, sizeof in - 1, ph.p_offset);
      if (n > 0) { in[n] = 0; r = strstr(in, "ld-musl-") != 0; }
      break;
    }
  S1(SYS_close, fd);
  return r;
}

static int pick_loader(int *flavor, int secure)
{
  static const char *const cand[] = {
#if defined(__x86_64__)
    "/lib64/ld-linux-x86-64.so.2", "/lib/x86_64-linux-gnu/ld-linux-x86-64.so.2",
    "/usr/lib64/ld-linux-x86-64.so.2", "/lib/ld-musl-x86_64.so.1",
#else
    "/lib/ld-linux-aarch64.so.1", "/lib64/ld-linux-aarch64.so.1",
    "/usr/lib/ld-linux-aarch64.so.1", "/lib/aarch64-linux-gnu/ld-linux-aarch64.so.1",
    "/lib/ld-musl-aarch64.so.1",
#endif
    0
  };
  const char *want = secure ? 0 : getenv("UNPIN_FOREIGN_LIBC");
  const char *nixld = secure ? 0 : getenv("NIX_LD");
  int pass, i, first = musl_system() ? FL_MUSL : FL_GLIBC;
  for (pass = 0; pass < 2; pass++) {
    for (i = -1; i < 0 || cand[i]; i++) {
      const char *p = i < 0 ? nixld : cand[i];
      int fd, k;
      if (!p || !*p) continue;
      fd = (int)S4(SYS_openat, AT_FDCWD, p, O_RDONLY | O_CLOEXEC, 0);
      if (fd < 0) continue;
      k = classify(fd);
      if (k == (pass == 0 ? first : FL_GLIBC + FL_MUSL - first) &&
          !(want && strcmp(want, k == FL_GLIBC ? "glibc" : "musl"))) {
        *flavor = k;
        return fd;
      }
      S1(SYS_close, fd);
    }
  }
  return -1;
}

/* mode 0: sealed memfd; mode 1: O_TMPFILE (for when memfd exec mappings are
   denied) */
static int helper_fd(const unsigned char *b, unsigned len, int secure, int mode)
{
  int fd = -1;
  unsigned off = 0;
  if (mode == 0) {
    fd = (int)S2(SYS_memfd_create, "unpin-fdl", MFD_CLOEXEC | 0x8U /* MFD_NOEXEC_SEAL */);
    if (fd < 0) fd = (int)S2(SYS_memfd_create, "unpin-fdl", MFD_CLOEXEC | MFD_ALLOW_SEALING);
  } else {
    const char *d = secure ? 0 : getenv("XDG_RUNTIME_DIR");
    if (d && *d) fd = (int)S4(SYS_openat, AT_FDCWD, d, O_TMPFILE | O_RDWR | O_CLOEXEC, 0700);
  }
  if (fd < 0) return -1;
  while (off < len) {
    long w = S3(SYS_write, fd, b + off, len - off);
    if (w <= 0) { S1(SYS_close, fd); return -1; }
    off += (unsigned)w;
  }
  S3(SYS_fcntl, fd, F_ADD_SEALS, F_SEAL_SEAL | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE);
  return fd;
}

/* ---- in-process ELF loading ---- */
struct loaded { char *base, *entry, *map; unsigned long maplen; Elf64_Ehdr eh; Elf64_Phdr ph[32]; };

static int elf_load(struct loaded *l, int fd)
{
  Elf64_Phdr *ph = l->ph;
  unsigned long lo = -1UL, hi = 0, pg = 4096, mend = 0;
  char *base;
  int i;
  l->map = 0;
  if (S4(SYS_pread64, fd, &l->eh, sizeof l->eh, 0) != sizeof l->eh ||
      memcmp(l->eh.e_ident, ELFMAG, SELFMAG) || l->eh.e_machine != FDL_EM ||
      l->eh.e_phnum > 32 || l->eh.e_phentsize != sizeof *ph ||
      S4(SYS_pread64, fd, ph, l->eh.e_phnum * sizeof *ph, l->eh.e_phoff) !=
        (long)(l->eh.e_phnum * sizeof *ph))
    return 0;
  if (getauxval(AT_PAGESZ)) pg = getauxval(AT_PAGESZ);
  for (i = 0; i < l->eh.e_phnum; i++)
    if (ph[i].p_type == PT_LOAD) {
      if ((ph[i].p_vaddr & -pg) < lo) lo = ph[i].p_vaddr & -pg;
      if (ph[i].p_vaddr + ph[i].p_memsz > hi) hi = ph[i].p_vaddr + ph[i].p_memsz;
    }
  if (hi <= lo) return 0;
  base = (char *)S6(SYS_mmap, 0, hi - lo, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (RFAIL(base)) return 0;
  l->map = base;
  l->maplen = hi - lo;
  base -= lo;
  for (i = 0; i < l->eh.e_phnum; i++) {
    const Elf64_Phdr *p = &ph[i];
    unsigned long skew, a, b, c;
    int prot, prot1;
    if (p->p_type != PT_LOAD) continue;
    skew = p->p_vaddr & (pg - 1);
    a = p->p_vaddr + p->p_filesz;
    b = (a + pg - 1) & -pg;
    c = p->p_vaddr + p->p_memsz;
    prot = (p->p_flags & PF_R ? PROT_READ : 0) | (p->p_flags & PF_W ? PROT_WRITE : 0) |
           (p->p_flags & PF_X ? PROT_EXEC : 0);
    if (!p->p_filesz) {
      /* bss-only: its first page may be the previous segment's last one */
      unsigned long ps = p->p_vaddr & -pg;
      if (ps < mend) {
        memset(base + p->p_vaddr, 0, (c < mend ? c : mend) - p->p_vaddr);
        ps = mend;
      }
      if (c > ps && RFAIL(S6(SYS_mmap, base + ps, c - ps, prot, MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS, -1, 0)))
        goto fail;
      if (c > mend) mend = (c + pg - 1) & -pg;
      continue;
    }
    prot1 = b > a && c > a ? (prot | PROT_WRITE) & ~PROT_EXEC : prot;
    {
      long m = S6(SYS_mmap, base + p->p_vaddr - skew, skew + p->p_filesz, prot1,
                  MAP_FIXED | MAP_PRIVATE, fd, p->p_offset - skew);
      if (RFAIL(m)) {
        if ((m == -EPERM || m == -EACCES) && (prot1 & PROT_EXEC)) fdl_mapdeny = 1;
        goto fail;
      }
    }
    if (c > a && b > a) memset(base + a, 0, b - a);
    if (c > b && RFAIL(S6(SYS_mmap, base + b, c - b, prot, MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS, -1, 0)))
      goto fail;
    if (prot1 != prot && RFAIL(S3(SYS_mprotect, base + p->p_vaddr - skew, skew + p->p_filesz, prot))) {
      if (prot & PROT_EXEC) fdl_mapdeny = 1;
      goto fail;
    }
    mend = ((c > b ? c : b) + pg - 1) & -pg;
  }
  l->base = base;
  l->entry = base + l->eh.e_entry;
  return 1;
fail:
  S2(SYS_munmap, l->map, l->maplen);
  l->map = 0;
  return 0;
}

static void elf_unload(struct loaded *l)
{
  if (l->map) S2(SYS_munmap, l->map, l->maplen);
  l->map = 0;
}

/* AT_PHDR: PT_PHDR if present, else e_phoff through the PT_LOAD holding it */
static char *phdr_addr(const struct loaded *l)
{
  int i;
  for (i = 0; i < l->eh.e_phnum; i++)
    if (l->ph[i].p_type == PT_PHDR) return l->base + l->ph[i].p_vaddr;
  for (i = 0; i < l->eh.e_phnum; i++)
    if (l->ph[i].p_type == PT_LOAD && l->eh.e_phoff >= l->ph[i].p_offset &&
        l->eh.e_phoff < l->ph[i].p_offset + l->ph[i].p_filesz)
      return l->base + l->ph[i].p_vaddr + (l->eh.e_phoff - l->ph[i].p_offset);
  return 0;
}

static jmp_buf fdl_jb;
static unsigned char fdl_random[16];
#define PROBE_OK 42
#define PROBE_MAPDENY 43

static void fdl_cb(struct fdl_shared *s)
{
  (void)s;
  if (fdl_probing) {
    *fdl_probe_word = PROBE_OK;
    for (;;) S1(SYS_exit_group, PROBE_OK);
  }
  __real_longjmp(fdl_jb, 1);
}

/* Variables meant for the host's own programs, not for this in-process
   start: tracing/debug modes print and exit, preloads and audit modules
   would run inside us. LD_LIBRARY_PATH is how drivers are found. */
static int env_drop(const char *e)
{
  return e[0] == 'L' && e[1] == 'D' && e[2] == '_' && strncmp(e, "LD_LIBRARY_PATH=", 16);
}

/* Returns only on failure. */
static void fdl_exec(int hfd, int lfd)
{
  static char name[] = "unpin-fdl";
  static char cbs[24], shs[24];
  struct loaded prog, ld;
  static const unsigned long copy[] = {
    AT_HWCAP, AT_HWCAP2, 29 /* AT_HWCAP3 */, 30 /* AT_HWCAP4 */, AT_SYSINFO_EHDR,
    AT_CLKTCK, AT_PLATFORM, 51 /* AT_MINSIGSTKSZ */, 27 /* AT_RSEQ_FEATURE_SIZE */,
    28 /* AT_RSEQ_ALIGN */, AT_SECURE, AT_UID, AT_EUID, AT_GID, AT_EGID, AT_PAGESZ,
  };
  unsigned long pg = getauxval(AT_PAGESZ) ? getauxval(AT_PAGESZ) : 4096, size, esz = 1;
  long *top, *sp;
  char *stk, *a1, *a2, *phdr, *eb, *ep;
  char **env = environ;
  int envc = 0, i;
  if (!elf_load(&prog, hfd)) return;
  if (!elf_load(&ld, lfd)) { elf_unload(&prog); return; }
  phdr = phdr_addr(&prog);
  while (env && env[envc]) esz += slen(env[envc++]) + 1;
  /* the host's environ is a copy: musl frees what setenv replaces */
  eb = (char *)S6(SYS_mmap, 0, esz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (RFAIL(eb)) { elf_unload(&prog); elf_unload(&ld); return; }
  /* argv/env/auxv plus room for the host's start; growsdown also lets a
     glibc before 2.41 make it executable for an execstack library */
  size = ((unsigned long)(envc + 128) * sizeof(long) + (256 << 10) + pg - 1) & -pg;
  stk = (char *)S6(SYS_mmap, 0, size, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK | MAP_GROWSDOWN, -1, 0);
  if (!phdr || RFAIL(stk)) {
    if (!RFAIL(stk)) S2(SYS_munmap, stk, size);
    S2(SYS_munmap, eb, esz);
    elf_unload(&prog);
    elf_unload(&ld);
    return;
  }
  a1 = utoa((unsigned long)(uintptr_t)fdl_cb, cbs + sizeof cbs);
  a2 = utoa((unsigned long)(uintptr_t)sh, shs + sizeof shs);
  top = (long *)(stk + size);
  sp = top - (envc + 2 * 32 + 16);
  sp = (long *)((uintptr_t)sp & -16UL);
  {
    long *w = sp;
    *w++ = 3;
    *w++ = (long)name;
    *w++ = (long)a1;
    *w++ = (long)a2;
    *w++ = 0;
    for (ep = eb, i = 0; i < envc; i++) {
      size_t n = slen(env[i]) + 1;
      if (env_drop(env[i])) continue;
      memcpy(ep, env[i], n);
      *w++ = (long)ep;
      ep += n;
    }
    *w++ = 0;
#define AUX(k, v) (*w++ = (long)(k), *w++ = (long)(v))
    /* ids and page size always: musl's ld.so takes a missing id as setuid */
    for (i = 0; i < (int)(sizeof copy / sizeof *copy); i++) {
      unsigned long v = getauxval(copy[i]);
      if (v || copy[i] == AT_SECURE || copy[i] == AT_PAGESZ || (copy[i] >= AT_UID && copy[i] <= AT_EGID))
        AUX(copy[i], v);
    }
    AUX(AT_PHDR, phdr);
    AUX(AT_PHENT, prog.eh.e_phentsize);
    AUX(AT_PHNUM, prog.eh.e_phnum);
    AUX(AT_BASE, ld.base);
    AUX(AT_FLAGS, 0);
    AUX(AT_ENTRY, prog.entry);
    AUX(AT_RANDOM, fdl_random);
    AUX(AT_EXECFN, name);
    AUX(AT_NULL, 0);
  }
#if defined(__x86_64__)
  __asm__ volatile("mov %0,%%rsp\n xor %%edx,%%edx\n jmp *%%rax" : : "r"(sp), "a"(ld.entry) : "rdx", "memory");
#else
  {
    register long x0 __asm__("x0") = 0;
    register long x9 __asm__("x9") = (long)sp;
    register long x16 __asm__("x16") = (long)ld.entry;
    __asm__ volatile("mov sp,x9\n br x16" : : "r"(x0), "r"(x9), "r"(x16) : "memory");
  }
#endif
  __builtin_unreachable();
}

/* The whole start in a throwaway child first: a host ld.so that dies takes
   only the child. No exit signal: invisible to SIGCHLD handling and
   waitpid(-1), never auto-reaped. qemu-user insists on SIGCHLD, which an
   ignored SIGCHLD reaps on its own, so the verdict is a shared word and the
   exit status only confirms it when there is one.
   1: works; 0: the host loader failed; -1: exec mappings of the helper were
   denied; -2: no child. */
static int fdl_probe(int hfd, int lfd)
{
  unsigned long old;
  long pid, r, me = S0(SYS_getpid);
  int st = 0, n, ok = 0;
  void *w = (void *)S6(SYS_mmap, 0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  if (RFAIL(w)) return -2;
  fdl_probe_word = w;
  *fdl_probe_word = 0;
  BLOCK_ALL(old);
  pid = S2(SYS_clone, 0, 0);
  if (pid == -EINVAL) pid = S2(SYS_clone, SIGCHLD, 0); /* qemu-user wants one */
  if (pid == 0) {
    fdl_probing = 1;
    S2(SYS_prctl, PR_SET_PDEATHSIG, SIGKILL);
    if (S0(SYS_getppid) == me) fdl_exec(hfd, lfd);
    *fdl_probe_word = fdl_mapdeny ? PROBE_MAPDENY : 1;
    for (;;) S1(SYS_exit_group, 3);
  }
  SETMASK(old);
  if (pid < 0) { S2(SYS_munmap, w, 4096); fdl_probe_word = 0; return -2; }
  for (n = 0; n < 1000; n++) {
    struct timespec ts = { 0, 10000000 };
    r = S4(SYS_wait4, pid, &st, WNOHANG | __WALL, 0);
    if (r == pid || r == -ECHILD) { ok = 1; break; } /* ECHILD: reaped for us */
    if (r < 0 && r != -EINTR) break;
    S2(SYS_nanosleep, &ts, 0);
  }
  if (!ok) {
    S2(SYS_kill, pid, SIGKILL);
    while (S4(SYS_wait4, pid, &st, __WALL, 0) == -EINTR) {}
  }
  r = *fdl_probe_word;
  fdl_probe_word = 0;
  S2(SYS_munmap, w, 4096);
  return !ok ? 0 : r == PROBE_OK ? 1 : r == PROBE_MAPDENY ? -1 : 0;
}

/* glibc and musl must not share brk: one shrinking it unmaps the other's
   heap. A PROT_NONE page at the break makes both fall back to mmap. A plain
   hint (MAP_FIXED_NOREPLACE is unknown before 4.17) is honoured when the
   range is free; another thread moving the break means trying again. */
static int brk_wall(void)
{
  unsigned long pg = getauxval(AT_PAGESZ) ? getauxval(AT_PAGESZ) : 4096, at;
  int n;
  for (n = 0; n < 16; n++) {
    void *m;
    at = ((unsigned long)S1(SYS_brk, 0) + pg - 1) & -pg;
    m = (void *)S6(SYS_mmap, at, pg, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if ((unsigned long)m == at) return 1;
    if (!RFAIL(m)) S2(SYS_munmap, m, pg);
  }
  return 0;
}

/* ---- borrowed host TCBs: one per live native thread, never shared ---- */

static void sig_drain(void *ftp);
static int xid_hook(int k, long a, long b, long c);
static int xsw_take(int sig, siginfo_t *si);
static void fdl_sig34(int sig, siginfo_t *si, void *uc);
void *unpin_native_wrap(void *fn);

/* Native thread exit: its donor exits through the host libc, so no other
   thread ever sees the host state (TLS, thread-specific data, held locks)
   it left behind. A SIGSETXID glibc aimed at this thread through the
   borrowed tid is taken here or, later, on fdl_retired: glibc keeps that
   donor waiting until its handler has run. */
static void fdl_release(void *p)
{
  struct fdl_slot *s = p;
  volatile int *park = &sh->donor[s->idx].park;
  unsigned long old;
  int z, dtid = s->dtid;
  void *ftp = s->ftp;
  BLOCK_ALL(old);
  s->ctx->depth = 0;
  if (fdl_tid_off) TID_AT(s->ftp, fdl_tid_off) = s->dtid;
  sig_drain(s->ftp);
  fdl_retired = s->ftp;
  fdl_cur = 0;
  while (z = 0, !__atomic_compare_exchange_n(park, &z, 1, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
    S4(SYS_futex, park, FUTEX_WAIT_PRIVATE, z, 0); /* 2: running a set*id command */
  S4(SYS_futex, park, FUTEX_WAKE_PRIVATE, INT_MAX, 0);
  {
    /* a late SIGSETXID must get through while fdl_lock is awaited: its
       sender may hold what the lock's holder is waiting for */
    unsigned long open = ~(1UL << 32);
    SETMASK(open);
    pthread_mutex_lock(&fdl_lock);
    fdl_unused[fdl_nunused++] = s->idx;
    fdl_live--;
    pthread_mutex_unlock(&fdl_lock);
    /* glibc may have read this thread's tid from the TCB just before it was
       given back and signal it any time later. The donor's own exit waits
       for its SETXID bit, so once the kernel has cleared its tid none is in
       flight. Futex only: the TCB may be unmapped by then. */
    if (fdl_gh[33] && fdl_tid_off && !fdl_forked) { /* no donor threads after fork */
      long r;
      do r = S4(SYS_futex, &TID_AT(ftp, fdl_tid_off), FUTEX_WAIT, dtid, 0);
      while (r == 0 || r == -EINTR);
    }
  }
  SETMASK(old);
}

static int add_slot(int idx)
{
  struct fdl_slot *s = &fdl_slots[idx];
  if (CANARY(sh->donor[idx].tp) == fdl_ncanary) return 0;
  memset(s, 0, sizeof *s);
  s->idx = idx;
  s->ftp = sh->donor[idx].tp;
  s->ctx = (struct fdl_ctx *)((char *)s->ftp + fdl_ctx_off);
  s->dtid = sh->donor[idx].tid;
  s->next = fdl_free;
  fdl_free = s;
  return 1;
}

/* First offset from TP (outwards, inside the libc's thread struct) holding
   each thread's tid, checked on two TCBs. */
static long find_tid_off(void *tp1, int tid1, void *tp2, int tid2)
{
  long o;
  for (o = 4; o < 2560; o += 4) {
#if defined(__x86_64__)
    long off = o;
#else
    long off = -o;
#endif
    if (TID_AT(tp1, off) == tid1 && TID_AT(tp2, off) == tid2) return off;
  }
  return 0;
}

/* Host pthread_create runs on the helper's own main TCB, under fdl_lock.
   The admin TCB's tid is 0 at rest, so a host set*id never signals it;
   meanwhile it carries this thread's, and SIGSETXID stays open: glibc's
   set*id holds the lock pthread_create waits for until every thread it
   signalled has answered. */
static int admin_grow(int n)
{
  unsigned long old, open = ~(1UL << 32);
  void *me = get_tp();
  int r;
  BLOCK_ALL(old);
  fdl_admin_ntp = me;
  if (fdl_tid_off) TID_AT(sh->admin_tp, fdl_tid_off) = (int)S0(SYS_gettid);
  set_tp(sh->admin_tp);
  if (fdl_gh[33]) SETMASK(open);
  r = sh->grow(n);
  BLOCK_ALL(open);
  set_tp(me);
  if (fdl_tid_off) TID_AT(sh->admin_tp, fdl_tid_off) = 0;
  fdl_admin_ntp = 0;
  SETMASK(old);
  return r;
}

/* fdl_lock held */
static void grow_slots(void)
{
  int n = fdl_live / 2 < 4 ? 4 : fdl_live / 2, made, i;
  if (n > fdl_nunused) n = fdl_nunused;
  for (i = 0; i < n; i++) {
    volatile int *pk = &sh->donor[sh->fill[i] = fdl_unused[--fdl_nunused]].park;
    while (__atomic_load_n(pk, __ATOMIC_ACQUIRE) == 1) /* its old donor has not left yet */
      S4(SYS_futex, pk, FUTEX_WAIT_PRIVATE, 1, 0);
  }
  made = n ? admin_grow(n) : 0;
  for (i = 0; i < made; i++)
    if (!add_slot(sh->fill[i])) fdl_die("host TCB looks native", 0);
  for (i = made; i < n; i++) fdl_unused[fdl_nunused++] = sh->fill[i];
}

/* A native thread's first call across: 0 when no host thread can be had
   (a thread limit). Signals are blocked throughout: a handler calling
   across meanwhile would take a second slot or deadlock on fdl_lock. */
static struct fdl_slot *fdl_try_acquire(void)
{
  struct fdl_slot *s;
  unsigned long old;
  BLOCK_ALL(old);
  if (!(s = fdl_cur)) {
    pthread_mutex_lock(&fdl_lock);
    if (!fdl_free) grow_slots();
    s = fdl_free;
    if (s) { fdl_free = s->next; fdl_live++; }
    pthread_mutex_unlock(&fdl_lock);
    if (s) {
      if (fdl_tid_off) TID_AT(s->ftp, fdl_tid_off) = (int)S0(SYS_gettid);
      fdl_cur = s;
      pthread_setspecific(fdl_key, s);
    }
  }
  SETMASK(old);
  return s;
}

/* the trampolines' slow path: nobody to tell */
HIDDEN struct fdl_slot *fdl_acquire(void)
{
  struct fdl_slot *s;
  if (!fdl_ok) fdl_die("foreign call before init", 0);
  if (!(s = fdl_try_acquire())) fdl_die("no host thread left to borrow (thread limit)", 0);
  return s;
}

/* ---- native TCBs lent to host threads nobody borrows (a driver's own
   threads): callbacks and signal handlers there need a musl TCB too. Parked
   musl threads lend theirs; taken and given back with atomics and raw
   syscalls only, since the taker is on a host TP. nd_gate holds new lending
   while a native __synccall needs every parked thread under its own tid. ---- */
static struct fdl_slot fdl_nd[FDL_NND];
static unsigned long nd_free, nd_ready;
static int nd_n, nd_seq, nd_wait, nd_gate;
static long fdl_ntid_off;

static void nd_bump(void)
{
  __atomic_add_fetch(&nd_seq, 1, __ATOMIC_SEQ_CST);
  if (__atomic_load_n(&nd_wait, __ATOMIC_SEQ_CST))
    S4(SYS_futex, &nd_seq, FUTEX_WAKE_PRIVATE, INT_MAX, 0);
}

static void nd_sleep(int seq)
{
  __atomic_add_fetch(&nd_wait, 1, __ATOMIC_SEQ_CST);
  S4(SYS_futex, &nd_seq, FUTEX_WAIT_PRIVATE, seq, 0);
  __atomic_sub_fetch(&nd_wait, 1, __ATOMIC_SEQ_CST);
}

static void *nd_main(void *p)
{
  struct fdl_slot *s = p;
  sigset_t m;
  sigfillset(&m); /* musl's own: its internal signals stay open */
  pthread_sigmask(SIG_SETMASK, &m, 0);
  fdl_cur = s;
  s->nd = 1;
  s->ntp = get_tp();
  s->ntid = (int)S0(SYS_gettid);
  __atomic_fetch_or(&nd_free, 1UL << (s - fdl_nd), __ATOMIC_SEQ_CST);
  __atomic_fetch_or(&nd_ready, 1UL << (s - fdl_nd), __ATOMIC_SEQ_CST);
  __atomic_add_fetch(&nd_seq, 1, __ATOMIC_SEQ_CST);
  S4(SYS_futex, &nd_seq, FUTEX_WAKE_PRIVATE, INT_MAX, 0);
  for (;;) {
    if (__atomic_load_n(&s->pk, __ATOMIC_ACQUIRE) == 2) {
      rsys(sh->xcmd.nr, sh->xcmd.a, sh->xcmd.b, sh->xcmd.c, 0, 0, 0);
      __atomic_store_n(&s->pk, 0, __ATOMIC_RELEASE);
      S4(SYS_futex, &s->pk, FUTEX_WAKE_PRIVATE, INT_MAX, 0);
    }
    S4(SYS_futex, &s->pk, FUTEX_WAIT_PRIVATE, 0, 0);
  }
  return 0;
}

/* native TP */
static NOINLINE int nd_spawn(void)
{
  pthread_attr_t a;
  pthread_t t;
  int r = 0;
  pthread_mutex_lock(&nd_lock);
  if (nd_n < FDL_NND) {
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&a, 65536);
    if (!pthread_create(&t, &a, nd_main, &fdl_nd[nd_n])) { nd_n++; r = 1; }
    pthread_attr_destroy(&a);
  }
  pthread_mutex_unlock(&nd_lock);
  return r;
}

/* Signals blocked by the caller. A slot taken while the gate closed goes
   back: the closer either sees it taken or the taker sees the gate. */
static struct fdl_slot *nd_get(void)
{
  for (;;) {
    int seq = __atomic_load_n(&nd_seq, __ATOMIC_SEQ_CST);
    unsigned long m = __atomic_load_n(&nd_free, __ATOMIC_SEQ_CST);
    if (!__atomic_load_n(&nd_gate, __ATOMIC_SEQ_CST))
      while (m) {
        int i = __builtin_ctzl(m);
        if (__atomic_compare_exchange_n(&nd_free, &m, m & ~(1UL << i), 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
          if (!__atomic_load_n(&nd_gate, __ATOMIC_SEQ_CST)) return &fdl_nd[i];
          __atomic_fetch_or(&nd_free, 1UL << i, __ATOMIC_SEQ_CST);
          nd_bump();
          break;
        }
      }
    nd_sleep(seq);
  }
}

static void nd_bind(struct fdl_slot *s, void *ftp)
{
  s->ftp = ftp;
  s->ctx = (struct fdl_ctx *)((char *)ftp + fdl_ctx_off);
  TID_AT(s->ntp, fdl_ntid_off) = (int)S0(SYS_gettid);
}

static void nd_put(struct fdl_slot *s)
{
  TID_AT(s->ntp, fdl_ntid_off) = s->ntid;
  s->ftp = 0;
  __atomic_fetch_or(&nd_free, 1UL << (s - fdl_nd), __ATOMIC_SEQ_CST);
  nd_bump();
}

/* Callback on a host thread: enters on its TP, returns on the lent one with
   frame 0 pushed (ret, sp: the host caller's). Signals stay blocked until
   the frame is live, so a handler there never sees a bound slot with no
   frame. Last free one taken: start another for the next (not from a
   signal). */
HIDDEN struct fdl_slot *fdl_nd_enter(void *ftp, void *ret, void *sp)
{
  unsigned long old;
  struct fdl_slot *s;
  BLOCK_ALL(old);
  s = nd_get();
  nd_bind(s, ftp);
  s->rst[0].tp = ftp;
  s->rst[0].ret = ret;
  s->rst[0].sp = sp;
  s->rdepth = 1;
  set_tp(s->ntp);
  SETMASK(old);
  if (!__atomic_load_n(&nd_free, __ATOMIC_ACQUIRE)) nd_spawn();
  return s;
}

/* Outermost callback return on a lent TCB: back to the host TP and give it
   back, signals blocked across both. */
HIDDEN void fdl_nd_leave(struct fdl_slot *s, void *ftp)
{
  unsigned long old;
  BLOCK_ALL(old);
  s->rdepth = 0;
  set_tp(ftp);
  nd_put(s);
  SETMASK(old);
}

/* Native __synccall: wait until every parked thread is back under its own
   tid (the caller's own lent one aside), so musl's signal reaches it. */
static void nd_quiesce(int on)
{
  unsigned long mine;
  if (!on) {
    __atomic_sub_fetch(&nd_gate, 1, __ATOMIC_SEQ_CST);
    nd_bump();
    return;
  }
  mine = fdl_cur && fdl_cur->nd ? 1UL << (fdl_cur - fdl_nd) : 0;
  __atomic_add_fetch(&nd_gate, 1, __ATOMIC_SEQ_CST);
  for (;;) {
    int seq = __atomic_load_n(&nd_seq, __ATOMIC_SEQ_CST);
    unsigned long r = __atomic_load_n(&nd_ready, __ATOMIC_SEQ_CST);
    if (((__atomic_load_n(&nd_free, __ATOMIC_SEQ_CST) | mine) & r) == r) return;
    nd_sleep(seq);
  }
}

/* ---- signals ---- */
static void sig_default(int sig)
{
  unsigned long dfl[4] = { 0, 0, 0, 0 }, m = 1UL << (sig - 1);
  S4(SYS_rt_sigaction, sig, dfl, 0, 8);
  S4(SYS_rt_sigprocmask, SIG_UNBLOCK, &m, 0, 8);
  S3(SYS_tgkill, S0(SYS_getpid), S0(SYS_gettid), sig);
}

/* glibc's handler on the host TCB this thread uses */
static void run_gh(int sig, siginfo_t *si, void *uc, void *ftp)
{
  void *tp = get_tp();
  set_tp(ftp);
  fdl_gh[sig](sig, si, uc);
  set_tp(tp);
}

/* musl's SIGCANCEL handler. When the cancel cannot act yet it blocks 33 in
   the interrupted context and re-raises: that pending 33 is musl's too. */
static void musl_cancel(siginfo_t *si, void *uc)
{
  unsigned long *m = (unsigned long *)&((ucontext_t *)uc)->uc_sigmask;
  unsigned long had = m[0] >> 32 & 1;
  uintptr_t pc = UC_PC(uc);
  void *h = fdl_mh[33];
  if (h == (void *)SIG_IGN || h == (void *)SIG_DFL) return;
  ((sigfn)h)(33, si, uc);
  if (!had && (m[0] >> 32 & 1) && UC_PC(uc) == pc) fdl_reraise++;
}

/* Is the next 33 to this native thread musl's (counted, consumed)? Both
   libcs send it with tkill, so it is told apart by count: every musl send
   is counted before it leaves (pthread_kill wrap, musl_cancel). Should a
   glibc one overtake it, the two handlers swap and both still run once. */
static int musl_owned(int *rr, int *cq)
{
  if (*rr) { --*rr; return 1; }
  if (__atomic_load_n(cq, __ATOMIC_SEQ_CST)) { __atomic_sub_fetch(cq, 1, __ATOMIC_SEQ_CST); return 1; }
  return 0;
}

/* 32/33 on a glibc host, native TP: 33 is musl's SIGCANCEL or glibc's
   SIGSETXID for the host TCB this thread borrows (glibc signals it by the
   tid written there); 32 is musl's SIGTIMER, or glibc's SIGCANCEL to a host
   thread on a lent TCB. */
static void fdl_sig_internal(int sig, siginfo_t *si, void *uc)
{
  struct fdl_slot *s = fdl_cur;
  void *h;
  if (fdl_gh[sig]) {
    if (s && s->nd) { run_gh(sig, si, uc, s->ftp); return; } /* a host thread */
    if (sig == 33) {
      void *ftp = s && s->ftp ? s->ftp : fdl_retired;
      if (musl_owned(&fdl_reraise, &fdl_creq) || !ftp) { musl_cancel(si, uc); return; }
      run_gh(33, si, uc, ftp);
      return;
    }
  }
  h = fdl_mh[sig];
  if (h == (void *)SIG_IGN) return;
  if (h == (void *)SIG_DFL) { if (sig != 33) sig_default(sig); return; }
  ((sigfn)h)(sig, si, uc);
}

/* Signals blocked: a SIGSETXID that arrived for a borrowed TCB being given
   back runs glibc's handler now, before the thread can lose it. */
static void sig_drain(void *ftp)
{
  unsigned long m = 1UL << 32;
  struct timespec z = { 0, 0 };
  siginfo_t si;
  if (!fdl_gh[33]) return;
  while (S4(SYS_rt_sigtimedwait, &m, &si, &z, 8) == 33)
    if (!musl_owned(&fdl_reraise, &fdl_creq)) run_gh(33, &si, 0, ftp);
}

/* A signal on a host TP. A native thread inside a host call gets its
   handler on its own TP; a host thread nobody borrows gets glibc's own
   handler for glibc's internal signals, else the native handler on a lent
   native TCB. Raw syscalls only while on the host TP. */
HIDDEN void fdl_sig_foreign(int sig, siginfo_t *si, void *uc)
{
  void *tp = get_tp(), *ntp;
  struct fdl_ctx *c;
  struct fdl_slot *s;
  unsigned long m;
  if (!fdl_ctx_off) { /* the host's own start: init is still running */
    int k;
    if ((int)S0(SYS_gettid) != fdl_init_tid || !si) return; /* a donor: nothing native aims there yet */
    k = __atomic_fetch_add(&fdl_nisi, 1, __ATOMIC_SEQ_CST);
    if (k < FDL_NISI) {
      long *d = (long *)&fdl_isi[k];
      const long *o = (const long *)si;
      unsigned j;
      for (j = 0; j < sizeof *si / sizeof *d; j++) d[j] = o[j];
    } else __atomic_fetch_or(&fdl_ibits, 1UL << (sig - 1), __ATOMIC_SEQ_CST);
    return;
  }
  if (xsw_take(sig, si)) return;
  if (tp == sh->admin_tp) {
    /* admin_grow: only 33 is open. A musl cancel is noted in its flag
       already and acts at the next cancellation point. */
    ntp = fdl_admin_ntp;
    if (!ntp || !fdl_gh[sig]) return;
    if (musl_owned((int *)((char *)ntp + fdl_rr_tp), (int *)((char *)ntp + fdl_creq_tp))) return;
    fdl_gh[sig](sig, si, uc);
    return;
  }
  c = (struct fdl_ctx *)((char *)tp + fdl_ctx_off);
  if (c->depth > 0) {
    ntp = c->st[c->depth - 1].tp;
    if (sig == 33 && fdl_gh[33] && !*(int *)((char *)ntp + fdl_rr_tp) &&
        !__atomic_load_n((int *)((char *)ntp + fdl_creq_tp), __ATOMIC_SEQ_CST)) {
      fdl_gh[33](sig, si, uc);
      return;
    }
    set_tp(ntp);
    ((sigfn)fdl_sighand[sig])(sig, si, uc);
    set_tp(tp);
    return;
  }
  if (sig >= 32 && sig <= 33 && fdl_gh[sig]) {
    fdl_gh[sig](sig, si, uc);
    return;
  }
  /* rst[0] pins the slot: a callback inside the handler never returns it */
  BLOCK_ALL(m);
  s = nd_get();
  nd_bind(s, tp);
  s->rst[0].tp = tp;
  s->rst[0].ret = 0;
  s->rst[0].sp = (void *)-1;
  s->rdepth = 1;
  set_tp(s->ntp);
  SETMASK(m);
  ((sigfn)fdl_sighand[sig])(sig, si, uc);
  BLOCK_ALL(m);
  s->rdepth = 0;
  set_tp(tp);
  nd_put(s);
  SETMASK(m);
}

/* fdl_sigtramp always takes SA_SIGINFO: the context it needs is only passed
   with it (aarch64). Which handlers were set without it, for `old`. */
static unsigned long fdl_nosi;

static void nosi_set(int sig, const struct sigaction *sa, struct sigaction *old, int was, int r)
{
  unsigned long b = 1UL << (sig - 1);
  if (r) return;
  if (old && was && old->sa_handler == (void (*)(int))fdl_sigtramp) old->sa_flags &= ~SA_SIGINFO;
  if (sa) fdl_nosi = sa->sa_flags & SA_SIGINFO ? fdl_nosi & ~b : fdl_nosi | b;
}

/* signals blocked, fdl_siglock held */
static int sigwrap_locked(int sig, const struct sigaction *sa, struct sigaction *old,
                          int (*real)(int, const struct sigaction *, struct sigaction *))
{
  struct sigaction tmp;
  void *prev;
  int r, was = fdl_nosi >> (sig - 1) & 1;
  if (sig <= 34 && (fdl_disp >> sig & 1)) {
    /* the kernel keeps the dispatcher; musl's choice is recorded */
    prev = fdl_mh[sig];
    if (sa) {
      tmp = *sa;
      tmp.sa_handler = fdl_sigtramp;
      tmp.sa_flags |= SA_SIGINFO;
    }
    r = real(sig, sa ? &tmp : 0, old);
    nosi_set(sig, sa, old, was, r);
    if (!r && sa) fdl_mh[sig] = (void *)sa->sa_handler;
    if (!r && old) old->sa_handler = (void (*)(int))prev;
    return r;
  }
  prev = fdl_sighand[sig];
  if (
      sa && sa->sa_handler != SIG_DFL && sa->sa_handler != SIG_IGN &&
      sa->sa_handler != (void (*)(int))fdl_sigtramp) {
    /* published first: a signal right after the switch must find it */
    tmp = *sa;
    __atomic_store_n(&fdl_sighand[sig], (void *)sa->sa_handler, __ATOMIC_RELEASE);
    tmp.sa_handler = fdl_sigtramp;
    tmp.sa_flags |= SA_SIGINFO;
    r = real(sig, &tmp, old);
    if (r) __atomic_store_n(&fdl_sighand[sig], prev, __ATOMIC_RELEASE);
  } else {
    r = real(sig, sa, old);
  }
  nosi_set(sig, sa, old, was, r);
  if (!r && old && old->sa_handler == (void (*)(int))fdl_sigtramp) old->sa_handler = (void (*)(int))prev;
  return r;
}

static int sigwrap(int sig, const struct sigaction *sa, struct sigaction *old,
                   int (*real)(int, const struct sigaction *, struct sigaction *), int pub)
{
  unsigned long m;
  int r;
  if (!fdl_ncanary) fdl_ncanary = __stack_chk_guard;
  /* the public entries refuse 32-34 before anything changes; musl's own
     sigaction() reaches __libc_sigaction through the wrap again */
  if (sig < 1 || sig > 64 || (pub && sig - 32U < 3) || fdl_insig) return real(sig, sa, old);
  BLOCK_ALL(m);
  pthread_mutex_lock(&fdl_siglock);
  fdl_insig = 1;
  r = sigwrap_locked(sig, sa, old, real);
  fdl_insig = 0;
  pthread_mutex_unlock(&fdl_siglock);
  SETMASK(m);
  return r;
}

int __wrap_sigaction(int s, const struct sigaction *restrict a, struct sigaction *restrict o)
{ return sigwrap(s, a, o, __real_sigaction, 1); }
int __wrap___sigaction(int s, const struct sigaction *restrict a, struct sigaction *restrict o)
{ return sigwrap(s, a, o, __real___sigaction, 1); }
int __wrap___libc_sigaction(int s, const struct sigaction *restrict a, struct sigaction *restrict o)
{ return sigwrap(s, a, o, __real___libc_sigaction, 0); }

/* musl's pthread_cancel sends its SIGCANCEL through here: counted on the
   target before it leaves (fdl_sig_internal). */
int __wrap_pthread_kill(pthread_t t, int sig)
{
  int *c, r;
  if (sig != 33 || !(__atomic_load_n(&fdl_disp, __ATOMIC_ACQUIRE) >> 33 & 1)) return __real_pthread_kill(t, sig);
  c = (int *)((char *)t + fdl_creq_self);
  __atomic_add_fetch(c, 1, __ATOMIC_SEQ_CST);
  r = __real_pthread_kill(t, sig);
  if (r) __atomic_sub_fetch(c, 1, __ATOMIC_SEQ_CST);
  return r;
}

/* ---- longjmp out of a crossing: drop the frames it skips. A frame is dead
   when its sp is at or below the target's; frames on an alternate signal
   stack are compared only with a target on that stack. ---- */
static void prune(struct fdl_frame *f, long *d, uintptr_t sp, const stack_t *ss)
{
#define INALT(p) (ss && (uintptr_t)(p) - (uintptr_t)ss->ss_sp < ss->ss_size)
  int talt = INALT(sp);
  while (*d > 0) {
    uintptr_t fs = (uintptr_t)f[*d - 1].sp;
    if (talt ? !INALT(fs) || fs > sp : !INALT(fs) && fs > sp) break;
    --*d;
  }
#undef INALT
}

static void fdl_unwind(uintptr_t sp)
{
  struct fdl_slot *s = fdl_cur;
  stack_t ss;
  const stack_t *alt = 0;
  if (!s) return;
  if (!S2(SYS_sigaltstack, 0, &ss) && (ss.ss_flags & SS_ONSTACK)) alt = &ss;
  prune(s->rst, &s->rdepth, sp, alt);
  if (s->ctx) prune(s->ctx->st, &s->ctx->depth, sp, alt);
}

_Noreturn void __wrap_longjmp(jmp_buf b, int v)
{
  fdl_unwind(((unsigned long *)b)[JB_SP]);
  __real_longjmp(b, v);
}
_Noreturn void __wrap__longjmp(jmp_buf b, int v)
{
  fdl_unwind(((unsigned long *)b)[JB_SP]);
  __real__longjmp(b, v);
}

/* ---- init ---- */
static void *wrap_fwd(void *real);

/* Signals blocked, native TP: what fdl_sig_foreign kept goes back pending.
   Past the table a signal still gets through, without its siginfo. */
static void init_requeue(void)
{
  int i, n = __atomic_exchange_n(&fdl_nisi, 0, __ATOMIC_SEQ_CST), pid = (int)S0(SYS_getpid);
  unsigned long b = __atomic_exchange_n(&fdl_ibits, 0, __ATOMIC_SEQ_CST);
  for (i = 0; i < n && i < FDL_NISI; i++) {
    siginfo_t *si = &fdl_isi[i];
    /* tgkill says the same for these; a kernel code (> 0) is refused off
       the leader, so it goes that way too */
    if (si->si_code == SI_TKILL || si->si_code == SI_USER ||
        S4(SYS_rt_tgsigqueueinfo, pid, fdl_init_tid, si->si_signo, si))
      S3(SYS_tgkill, pid, fdl_init_tid, si->si_signo);
  }
  for (; b; b &= b - 1) S3(SYS_tgkill, pid, fdl_init_tid, __builtin_ctzl(b) + 1);
}

static void fdl_setup(void)
{
  static unsigned char act[65][32], cur[32];
  static unsigned long mask;
  static void *rhead, *mytp;
  static size_t rlen;
  static int hfd = -1, lfd = -1;
  const unsigned char *blob;
  unsigned blen;
  int secure = getauxval(AT_SECURE) != 0, flavor, i, mode, pr;
  const char *off = secure ? 0 : getenv("UNPIN_FOREIGN_LIBC");

  __atomic_store_n(&fdl_started, 1, __ATOMIC_RELEASE);
  fdl_init_tid = (int)S0(SYS_gettid);

  if (off && !strcmp(off, "off")) { initerr("disabled by UNPIN_FOREIGN_LIBC=off", 0); return; }
  lfd = pick_loader(&flavor, secure);
  if (lfd < 0) { initerr("no usable host dynamic loader", 0); return; }
  blob = flavor == FL_GLIBC ? fdl_helper_glibc : fdl_helper_musl;
  blen = flavor == FL_GLIBC ? fdl_helper_glibc_len : fdl_helper_musl_len;
  if (S3(SYS_getrandom, fdl_random, sizeof fdl_random, 0) != sizeof fdl_random) {
    int r = (int)S4(SYS_openat, AT_FDCWD, "/dev/urandom", O_RDONLY | O_CLOEXEC, 0);
    long n = r < 0 ? -1 : S3(SYS_read, r, fdl_random, sizeof fdl_random);
    if (r >= 0) S1(SYS_close, r);
    if (n != sizeof fdl_random) { initerr("no randomness for AT_RANDOM", 0); goto fail; }
  }
  sh = (void *)S6(SYS_mmap, 0, sizeof *sh, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (RFAIL(sh)) { sh = 0; initerr("out of memory", 0); goto fail; }
  for (i = 0; i < FDL_INIT_DONORS; i++) sh->fill[i] = i;
  for (i = FDL_INIT_DONORS; i < FDL_MAXSLOT; i++) fdl_unused[fdl_nunused++] = FDL_MAXSLOT - 1 - (i - FDL_INIT_DONORS);
  sh->want = FDL_INIT_DONORS;

  /* A failing host ld.so exits the process: try it in a child first. */
  for (mode = 0; mode < 2 && hfd < 0; mode++) {
    hfd = helper_fd(blob, blen, secure, mode);
    if (hfd < 0) continue;
    fdl_mapdeny = 0;
    pr = fdl_probe(hfd, lfd);
    if (pr == 1) break;
    S1(SYS_close, hfd);
    hfd = -1;
    initerr(pr == -2 ? "cannot start a probe child (out of memory?)" :
            pr == -1 ? "the helper cannot be mapped executable" :
                       "host loader failed in a probe child", 0);
    if (pr != -1) break; /* O_TMPFILE only helps against denied exec mappings */
  }
  if (hfd < 0) { if (!fdl_initerr[0]) initerr("cannot create the helper image", 0); goto fail; }
  fdl_initerr[0] = 0;

  /* sigaction() elsewhere waits until the host's start is undone */
  pthread_mutex_lock(&fdl_siglock);
  BLOCK_ALL(mask);
  for (i = 1; i <= 64; i++) S4(SYS_rt_sigaction, i, 0, act[i], 8);
  S3(SYS_get_robust_list, 0, &rhead, &rlen);
  mytp = get_tp();
  if (!brk_wall()) {
    SETMASK(mask);
    pthread_mutex_unlock(&fdl_siglock);
    initerr("cannot fence the program break", 0);
    goto fail;
  }
  if (!setjmp(fdl_jb)) {
    fdl_exec(hfd, lfd);
    init_requeue();
    SETMASK(mask);
    pthread_mutex_unlock(&fdl_siglock);
    initerr("cannot load the host loader", 0);
    goto fail;
  }
  /* Back from the helper, still on its TP: undo what the host ld.so did to
     this thread before touching anything thread-local. Host musl's first
     pthread_create opened 32-34 here, and fdl_siglock is held. */
  {
    unsigned long all = -1UL;
    S4(SYS_rt_sigprocmask, SIG_SETMASK, &all, 0, 8);
  }
  set_tp(mytp);
  S1(SYS_set_tid_address, &__thread_list_lock);
  S2(SYS_set_robust_list, rhead, rlen ? rlen : 24);
  if (sh->rseq_area) {
    /* Should both fail, the kernel keeps writing into the admin TCB, which
       is never freed. */
    if (!RFAIL(S4(SYS_rseq, sh->rseq_area, 32, 1, sh->rseq_sig)) ||
        !RFAIL(S4(SYS_rseq, sh->rseq_area, sh->rseq_len, 1, sh->rseq_sig)))
      *(volatile unsigned *)((char *)sh->rseq_area + 4) = -2U;
  }
  /* What the host's start changed goes back, except glibc's own handlers
     for 32/33, which are kept for its threads (fdl_sig_internal). */
  for (i = 1; i <= 64; i++) {
    S4(SYS_rt_sigaction, i, 0, cur, 8);
    if (!memcmp(cur, act[i], sizeof cur)) continue;
    S4(SYS_rt_sigaction, i, act[i], 0, 8);
    if (flavor == FL_GLIBC && (i == 32 || i == 33)) {
      void *h;
      memcpy(&h, cur, sizeof h);
      if ((uintptr_t)h > 1) fdl_gh[i] = (sigfn)h;
    }
  }
  S1(SYS_close, hfd);
  S1(SYS_close, lfd);
  hfd = lfd = -1;

#if defined(__x86_64__)
  fdl_fsgsbase = (getauxval(AT_HWCAP2) & 2) != 0;
#endif
  if (!fdl_ncanary || CANARY(mytp) != fdl_ncanary || fdl_ncanary != __stack_chk_guard)
    { initerr("native canary unset", 0); goto unlock; }
  if (CANARY(sh->admin_tp) == fdl_ncanary) { initerr("host TCB looks native", 0); goto unlock; }
  if (sh->status) { initerr("host threads could not start", 0); goto unlock; }
  fdl_ctx_off = sh->ctx_off;
  fdl_tid_off = find_tid_off(sh->admin_tp, sh->admin_tid, sh->donor[0].tp, sh->donor[0].tid);
  if (!fdl_tid_off) { initerr("no tid in the host TCB", 0); goto unlock; }
  if (fdl_tid_off) TID_AT(sh->admin_tp, fdl_tid_off) = 0;
  /* the helper started donors for fill[0..made-1]; the rest stay unused */
  for (i = 0; i < FDL_INIT_DONORS; i++) {
    if (!sh->donor[i].tp) { fdl_unused[fdl_nunused++] = i; continue; }
    if (!add_slot(i)) { initerr("host TCB looks native", 0); goto unlock; }
  }
  if (pthread_key_create(&fdl_key, fdl_release)) { initerr("no thread key left", 0); goto unlock; }
  fw_dlopen = wrap_fwd((void *)sh->dlopen);
  fw_dlsym = wrap_fwd((void *)sh->dlsym);
  fw_dlerror = wrap_fwd((void *)sh->dlerror);
  fw_dladdr = wrap_fwd((void *)sh->dladdr);
  if (!fw_dlopen || !fw_dlsym || !fw_dlerror || !fw_dladdr) { initerr("no stubs", 0); goto unlock; }
  if (!(sh->xid_hook = (int (*)(int, long, long, long))unpin_native_wrap((void *)xid_hook)))
    { initerr("no stubs", 0); goto unlock; }
  /* glibc host: its 32/33 and musl's share the kernel slot from now on */
  for (i = 32; i <= 33; i++) {
    struct sigaction sa;
    void *h;
    if (!fdl_gh[i]) continue;
    memcpy(&h, act[i], sizeof h);
    fdl_mh[i] = h == (void *)fdl_sigtramp ? fdl_sighand[i] : h;
    fdl_sighand[i] = (void *)fdl_sig_internal;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = (sigfn)(void *)fdl_sigtramp;
    sa.sa_flags = SA_SIGINFO | SA_RESTART | SA_ONSTACK;
    memset(&sa.sa_mask, -1, sizeof sa.sa_mask);
    __real___libc_sigaction(i, &sa, 0);
    __atomic_fetch_or(&fdl_disp, 1UL << i, __ATOMIC_RELEASE);
  }
  /* musl host: 34 stays ours for the set*id sweep; musl's own synccall
     handler goes through it */
  if (flavor == FL_MUSL) {
    struct sigaction sa;
    void *h;
    if (S3(SYS_getrandom, &fdl_xcookie, sizeof fdl_xcookie, 0) != sizeof fdl_xcookie)
      memcpy(&fdl_xcookie, fdl_random, sizeof fdl_xcookie);
    fdl_xcookie |= 1;
    memcpy(&h, act[34], sizeof h);
    fdl_mh[34] = h == (void *)fdl_sigtramp ? fdl_sighand[34] : h;
    fdl_sighand[34] = (void *)fdl_sig34;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = (sigfn)(void *)fdl_sigtramp;
    sa.sa_flags = SA_SIGINFO | SA_RESTART | SA_ONSTACK;
    memset(&sa.sa_mask, -1, sizeof sa.sa_mask);
    __real___libc_sigaction(34, &sa, 0);
    __atomic_fetch_or(&fdl_disp, 1UL << 34, __ATOMIC_RELEASE);
    fdl_hmusl = 1;
  }
  init_requeue();
  pthread_mutex_unlock(&fdl_siglock);
  SETMASK(mask);
  /* Outside the lock, signals open: musl's pthread_create can wait for a
     __synccall that waits for this thread. No host code runs yet. */
  for (i = 0; i < FDL_INIT_ND; i++) nd_spawn();
  if (nd_n < FDL_INIT_ND) { initerr("cannot start native threads", 0); return; }
  for (;;) {
    int seq = __atomic_load_n(&nd_seq, __ATOMIC_SEQ_CST);
    if (__builtin_popcountl(__atomic_load_n(&nd_ready, __ATOMIC_ACQUIRE)) >= FDL_INIT_ND) break;
    S4(SYS_futex, &nd_seq, FUTEX_WAIT_PRIVATE, seq, 0);
  }
  fdl_ntid_off = find_tid_off(fdl_nd[0].ntp, fdl_nd[0].ntid, fdl_nd[1].ntp, fdl_nd[1].ntid);
  if (!fdl_ntid_off) { initerr("no tid in the native TCB", 0); return; }
  fdl_ok = 1;
  return;
unlock:
  init_requeue();
  pthread_mutex_unlock(&fdl_siglock);
  SETMASK(mask);
  return;
fail:
  if (hfd >= 0) S1(SYS_close, hfd);
  if (lfd >= 0) S1(SYS_close, lfd);
  hfd = lfd = -1;
  if (sh) S2(SYS_munmap, sh, sizeof *sh);
  sh = 0;
}

static pthread_once_t fdl_once = PTHREAD_ONCE_INIT;
static int fdl_init(void) { pthread_once(&fdl_once, fdl_setup); return fdl_ok; }

/* ---- stub tables ---- */
struct map { void *k; int v; };
static struct map fmap[FDL_NSTUB * 2], rmap[FDL_NREV * 2], pmap[FDL_NPA * 2];
static int nfwd, nrev, npa;
static struct { void *fwd; int kind; } patab[FDL_NPA];

static int map_get(struct map *m, int cap, void *k)
{
  unsigned h = (unsigned)(((uintptr_t)k >> 4) * 2654435761u) & (unsigned)(cap - 1);
  for (; m[h].k; h = (h + 1) & (unsigned)(cap - 1))
    if (m[h].k == k) return m[h].v;
  return -1;
}

static void map_put(struct map *m, int cap, void *k, int v)
{
  unsigned h = (unsigned)(((uintptr_t)k >> 4) * 2654435761u) & (unsigned)(cap - 1);
  while (m[h].k) h = (h + 1) & (unsigned)(cap - 1);
  m[h].k = k;
  m[h].v = v;
}

/* All three return 0 once their table is full. */
static void *wrap_fwd(void *real)
{
  int i;
  if (!real) return 0;
  pthread_mutex_lock(&stub_lock);
  i = map_get(fmap, FDL_NSTUB * 2, real);
  if (i < 0 && nfwd < FDL_NSTUB) {
    i = nfwd++;
    fdl_target[i] = real;
    map_put(fmap, FDL_NSTUB * 2, real, i);
  }
  pthread_mutex_unlock(&stub_lock);
  return i < 0 ? 0 : fdl_stub0 + (size_t)i * FDL_STUBSZ;
}

void *unpin_foreign_wrap(void *fn) { return fdl_ok ? wrap_fwd(fn) : 0; }

void *unpin_native_wrap(void *fn)
{
  int i;
  if (!fn) return 0;
  pthread_mutex_lock(&stub_lock);
  i = map_get(rmap, FDL_NREV * 2, fn);
  if (i < 0 && nrev < FDL_NREV) {
    i = nrev++;
    fdl_rtarget[i] = fn;
    map_put(rmap, FDL_NREV * 2, fn, i);
  }
  pthread_mutex_unlock(&stub_lock);
  return i < 0 ? 0 : fdl_rstub0 + (size_t)i * FDL_STUBSZ;
}

/* kind: 0 = f(handle, name), 1 = f(name), -1 = not a GetProcAddr */
static int pa_kind(const char *n)
{
  static const char *const two[] = { "vkGetInstanceProcAddr", "vkGetDeviceProcAddr",
    "vk_icdGetInstanceProcAddr", "vk_icdGetPhysicalDeviceProcAddr", 0 };
  static const char *const one[] = { "eglGetProcAddress", "glXGetProcAddress",
    "glXGetProcAddressARB", 0 };
  int i;
  for (i = 0; two[i]; i++) if (!strcmp(n, two[i])) return 0;
  for (i = 0; one[i]; i++) if (!strcmp(n, one[i])) return 1;
  return -1;
}

static void *wrap_pa(void *real, int kind)
{
  void *f = wrap_fwd(real);
  int i;
  if (!f) return 0;
  pthread_mutex_lock(&stub_lock);
  i = map_get(pmap, FDL_NPA * 2, real);
  if (i < 0 && npa < FDL_NPA) {
    i = npa++;
    patab[i].kind = kind;
    patab[i].fwd = f;
    fdl_pareal[i] = real;
    map_put(pmap, FDL_NPA * 2, real, i);
  }
  pthread_mutex_unlock(&stub_lock);
  return i < 0 ? 0 : fdl_pstub0 + (size_t)i * FDL_STUBSZ;
}

/* native TP only: a host caller goes straight to fdl_pareal */
HIDDEN void *fdl_procaddr(int i, void *a, void *b)
{
  const char *name = patab[i].kind ? a : b;
  void *r = patab[i].kind ? ((void *(*)(void *))patab[i].fwd)(a)
                          : ((void *(*)(void *, void *))patab[i].fwd)(a, b);
  int k;
  if (!r || !name) return r;
  k = pa_kind(name);
  return k >= 0 ? wrap_pa(r, k) : wrap_fwd(r);
}

/* ---- dlfcn ---- */
/* dlerror reports the latest failure of either side: a foreign one drops
   musl's pending error, a native one drops ours. */
static void seterr(const char *a, const char *b)
{
  size_t n = 0;
  for (; a && *a && n < sizeof fdl_err - 1; a++) fdl_err[n++] = *a;
  for (; b && *b && n < sizeof fdl_err - 1; b++) fdl_err[n++] = *b;
  fdl_err[n] = 0;
  fdl_errset = 1;
  (void)__real_dlerror();
}

static int is_foreign(void *h)
{
  int i, n = __atomic_load_n(&fdl_nhandles, __ATOMIC_ACQUIRE);
  for (i = 0; i < n; i++) if (fdl_handles[i] == h) return 1;
  return 0;
}

void *unpin_foreign_dlopen(const char *path, int flags)
{
  void *h;
  int full = 0;
  if (fdl_forked) { seterr("unpin foreign dlopen: unavailable after fork", 0); return 0; }
  if (!fdl_init()) { seterr(fdl_initerr, 0); return 0; }
  if (!fdl_try_acquire()) { seterr("unpin foreign dlopen: no host thread left to borrow", 0); return 0; }
  h = ((void *(*)(const char *, int))fw_dlopen)(path, flags);
  if (!h) {
    const char *e = ((char *(*)(void))fw_dlerror)();
    seterr(e ? e : "unpin foreign dlopen: failed", 0);
    return 0;
  }
  pthread_mutex_lock(&stub_lock);
  if (!is_foreign(h)) {
    if (fdl_nhandles == FDL_MAXH) full = 1;
    else {
      fdl_handles[fdl_nhandles] = h;
      __atomic_store_n(&fdl_nhandles, fdl_nhandles + 1, __ATOMIC_RELEASE);
    }
  }
  pthread_mutex_unlock(&stub_lock);
  if (full) { seterr("unpin foreign dlopen: too many host libraries", 0); return 0; }
  return h;
}

static int allowed(const char *path)
{
  const char *b = strrchr(path, '/');
  int i;
  b = b ? b + 1 : path;
  for (i = 0; unpin_fdl_allow[i]; i++)
    if (!fnmatch(unpin_fdl_allow[i], b, 0)) return 1;
  return 0;
}

void *__wrap_dlopen(const char *path, int flags)
{
  void *h;
  if (path && allowed(path)) return unpin_foreign_dlopen(path, flags);
  if (!(h = __real_dlopen(path, flags))) fdl_errset = 0;
  return h;
}

/* Function or data, by the symbol's type in the dynsym of the object that
   holds the address. No object (a TLS address) is data; a symbol the hash
   cannot find falls back to "inside an executable PT_LOAD". */
static uint32_t gnu_hash(const char *s)
{
  uint32_t h = 5381;
  for (; *s; s++) h = h * 33 + (unsigned char)*s;
  return h;
}
static uint32_t sysv_hash(const char *s)
{
  uint32_t h = 0, g;
  for (; *s; s++) { h = (h << 4) + (unsigned char)*s; g = h & 0xf0000000; if (g) h ^= g >> 24; h &= ~g; }
  return h;
}
/* 1 code, 0 data, 2 untyped (asm without .type), -1 not this entry */
static int sym_verdict(const Elf64_Sym *y, uintptr_t bias, void *r)
{
  int t = ELF64_ST_TYPE(y->st_info);
  if (!y->st_shndx) return -1;
  if (t == STT_GNU_IFUNC) return 1;
  if (bias + y->st_value != (uintptr_t)r) return -1;
  return t == STT_NOTYPE ? 2 : t == STT_FUNC;
}

static int is_code(void *r, const char *name)
{
  void *info[4] = { 0, 0, 0, 0 };
  const Elf64_Ehdr *eh;
  const Elf64_Phdr *ph;
  uintptr_t lo = -1UL, bias;
  const Elf64_Dyn *d = 0;
  const Elf64_Sym *sym = 0;
  const char *str = 0;
  const uint32_t *gh = 0, *hh = 0;
  int i, v;
  if (!((int (*)(const void *, void *))fw_dladdr)(r, info) || !info[1]) return 0;
  eh = info[1];
  ph = (const void *)((const char *)eh + eh->e_phoff);
  for (i = 0; i < eh->e_phnum; i++)
    if (ph[i].p_type == PT_LOAD && ph[i].p_vaddr < lo) lo = ph[i].p_vaddr;
  bias = (uintptr_t)eh - (lo & -4096UL);
  for (i = 0; i < eh->e_phnum; i++)
    if (ph[i].p_type == PT_DYNAMIC) d = (const void *)(bias + ph[i].p_vaddr);
  /* glibc relocates these in place, musl does not */
#define DPTR(x) ((x) < bias ? (x) + bias : (x))
  for (; d && d->d_tag; d++) {
    if (d->d_tag == DT_SYMTAB) sym = (const void *)DPTR(d->d_un.d_ptr);
    if (d->d_tag == DT_STRTAB) str = (const void *)DPTR(d->d_un.d_ptr);
    if (d->d_tag == DT_GNU_HASH) gh = (const void *)DPTR(d->d_un.d_ptr);
    if (d->d_tag == DT_HASH) hh = (const void *)DPTR(d->d_un.d_ptr);
  }
#undef DPTR
  if (sym && str && gh) {
    uint32_t h = gnu_hash(name), nb = gh[0], so = gh[1], bs = gh[2], k;
    const uint32_t *bk = (const uint32_t *)((const uint64_t *)(gh + 4) + bs), *ch = bk + nb;
    for (k = nb ? bk[h % nb] : 0; k && k >= so; k++) {
      uint32_t h2 = ch[k - so];
      if ((h | 1) == (h2 | 1) && !strcmp(name, str + sym[k].st_name) &&
          (v = sym_verdict(&sym[k], bias, r)) >= 0) {
        if (v == 2) break;
        return v;
      }
      if (h2 & 1) break;
    }
  } else if (sym && str && hh) {
    uint32_t nb = hh[0], k;
    for (k = nb ? hh[2 + sysv_hash(name) % nb] : 0; k; k = hh[2 + nb + k])
      if (!strcmp(name, str + sym[k].st_name) && (v = sym_verdict(&sym[k], bias, r)) >= 0) {
        if (v == 2) break;
        return v;
      }
  }
  for (i = 0; i < eh->e_phnum; i++)
    if (ph[i].p_type == PT_LOAD && (uintptr_t)r - bias - ph[i].p_vaddr < ph[i].p_memsz)
      return (ph[i].p_flags & PF_X) != 0;
  return 0;
}

void *__wrap_dlsym(void *restrict h, const char *restrict name)
{
  void *r, *w;
  int k;
  if (!is_foreign(h)) {
    if (!(r = __real_dlsym(h, name))) fdl_errset = 0;
    return r;
  }
  if (fdl_forked) { seterr("unpin foreign dlopen: unavailable after fork", 0); return 0; }
  if (!fdl_try_acquire()) { seterr("unpin foreign dlopen: no host thread left to borrow", 0); return 0; }
  r = ((void *(*)(void *, const char *))fw_dlsym)(h, name);
  if (!r) {
    const char *e = ((char *(*)(void))fw_dlerror)();
    seterr(e ? e : "symbol not found", 0);
    return 0;
  }
  if (!is_code(r, name)) return r; /* data */
  k = pa_kind(name);
  w = k >= 0 ? wrap_pa(r, k) : wrap_fwd(r);
  if (!w) seterr("unpin foreign dlopen: out of call stubs", 0);
  return w;
}

int __wrap_dlclose(void *h)
{
  int r;
  if (is_foreign(h)) return 0; /* never unload: stubs outlive it */
  if ((r = __real_dlclose(h))) fdl_errset = 0;
  return r;
}

char *__wrap_dlerror(void)
{
  if (fdl_errset) { fdl_errset = 0; return fdl_err; }
  return __real_dlerror();
}

/* ---- set*id. Credentials are per thread in Linux, and each libc changes
   only the threads on its own list. musl's (this one's) misses the donor
   threads and any thread the host libc started; and a parked native thread
   whose TCB is lent carries the host thread's tid. So: no lending during a
   native __synccall; after it, on a glibc host, glibc's own set*id for its
   threads, and the parked donors and the caller's own lent parked thread
   run the raw syscall themselves. */
void __wrap___synccall(void (*f)(void *), void *c)
{
  int q = fdl_ok && !fdl_forked && !(fdl_cur && fdl_cur->nd);
  if (q) nd_quiesce(1);
  __real___synccall(f, c);
  if (q) nd_quiesce(0);
}

static void cmd_park(volatile int *pk)
{
  int z = 0;
  if (!__atomic_compare_exchange_n(pk, &z, 2, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) return;
  S4(SYS_futex, pk, FUTEX_WAKE_PRIVATE, INT_MAX, 0);
  while (__atomic_load_n(pk, __ATOMIC_ACQUIRE) == 2) S4(SYS_futex, pk, FUTEX_WAIT_PRIVATE, 2, 0);
}

static __thread int fdl_xhost; /* inside xid_hook: the host side is done */

/* musl host: its own set*id cannot reach past our threads, so every task in
   /proc/self/task runs the command from a signal (34, queued with a cookie)
   until a pass finds no new task. Repeating an id change on a thread that
   has it already is allowed; a failure leaves mixed ids, so like musl it
   kills the process. */
struct xsw { volatile int tid, done; };
#define XSW_MAX 65536
static struct xsw *xsw;
static volatile int xsw_n, xsw_err;

/* any TP: raw syscalls only */
static int xsw_take(int sig, siginfo_t *si)
{
  int me, i, n;
  if (sig != 34 || !si || si->si_code != SI_QUEUE || !fdl_xcookie ||
      (uintptr_t)si->si_value.sival_ptr != fdl_xcookie)
    return 0;
  me = (int)S0(SYS_gettid);
  n = __atomic_load_n(&xsw_n, __ATOMIC_ACQUIRE);
  for (i = 0; i < n; i++)
    if (xsw[i].tid == me && !xsw[i].done) {
      if (rsys(sh->xcmd.nr, sh->xcmd.a, sh->xcmd.b, sh->xcmd.c, 0, 0, 0) < 0) xsw_err = 1;
      __atomic_store_n(&xsw[i].done, 1, __ATOMIC_RELEASE);
      S4(SYS_futex, &xsw[i].done, FUTEX_WAKE_PRIVATE, 1, 0);
      break;
    }
  return 1;
}

static void fdl_sig34(int sig, siginfo_t *si, void *uc)
{
  void *h = fdl_mh[34];
  if (xsw_take(sig, si)) return;
  if (h == (void *)SIG_IGN) return;
  if (h == (void *)SIG_DFL) { sig_default(sig); return; }
  ((sigfn)h)(sig, si, uc);
}

static void xsw_arm(void)
{
  struct sigaction sa;
  unsigned long m;
  memset(&sa, 0, sizeof sa);
  sa.sa_sigaction = (sigfn)(void *)fdl_sigtramp;
  sa.sa_flags = SA_SIGINFO | SA_RESTART | SA_ONSTACK;
  memset(&sa.sa_mask, -1, sizeof sa.sa_mask);
  BLOCK_ALL(m);
  pthread_mutex_lock(&fdl_siglock);
  __real___libc_sigaction(34, &sa, 0); /* host code may have reset it */
  pthread_mutex_unlock(&fdl_siglock);
  SETMASK(m);
}

static void xid_sweep(void)
{
  int me = (int)S0(SYS_gettid), pid = (int)S0(SYS_getpid), n = 0, start, i;
  siginfo_t si;
  if (!xsw) {
    void *p = (void *)S6(SYS_mmap, 0, XSW_MAX * sizeof *xsw, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (RFAIL(p)) fdl_die("set*id: out of memory reaching the host's threads", 0);
    xsw = p;
  }
  xsw_arm();
  xsw_err = 0;
  for (;;) {
    DIR *d = opendir("/proc/self/task");
    struct dirent *e;
    if (!d) fdl_die("set*id: no /proc/self/task to reach the host's threads", 0);
    start = n;
    while ((e = readdir(d))) {
      int t = atoi(e->d_name);
      if (t <= 0 || t == me) continue;
      for (i = 0; i < n && xsw[i].tid != t; i++) {}
      if (i < n) continue;
      if (n == XSW_MAX) fdl_die("set*id: too many threads", 0);
      xsw[n].tid = t;
      xsw[n].done = 0;
      n++;
    }
    closedir(d);
    if (n == start) break;
    __atomic_store_n(&xsw_n, n, __ATOMIC_RELEASE);
    for (i = start; i < n; i++) {
      long r;
      memset(&si, 0, sizeof si);
      si.si_signo = 34;
      si.si_code = SI_QUEUE;
      si.si_pid = pid;
      si.si_uid = (uid_t)S0(SYS_getuid);
      si.si_value.sival_ptr = (void *)fdl_xcookie;
      while ((r = S4(SYS_rt_tgsigqueueinfo, pid, xsw[i].tid, 34, &si)) == -EAGAIN) S0(SYS_sched_yield);
      if (r) xsw[i].done = 1; /* gone */
    }
    for (i = start; i < n; i++)
      while (!__atomic_load_n(&xsw[i].done, __ATOMIC_ACQUIRE)) {
        struct timespec ts = { 0, 10000000 };
        S4(SYS_futex, &xsw[i].done, FUTEX_WAIT_PRIVATE, 0, &ts);
        if (!xsw[i].done && S3(SYS_tgkill, pid, xsw[i].tid, 0) == -ESRCH) xsw[i].done = 1;
      }
  }
  __atomic_store_n(&xsw_n, 0, __ATOMIC_RELEASE);
  if (xsw_err) {
    unsigned long all = -1UL;
    S4(SYS_rt_sigprocmask, SIG_BLOCK, &all, 0, 8);
    S2(SYS_kill, pid, SIGKILL);
  }
}

static void xid_rest(int k, long nr, long a, long b, long c)
{
  unsigned long old, lent;
  void *f;
  int i;
  if (!fdl_ok || fdl_forked) return;
  pthread_mutex_lock(&xid_lock);
  if (!fdl_xhost && fdl_gh[33] && sh->xid[k] && (f = wrap_fwd(sh->xid[k]))) {
    if (k == FDL_XGROUPS) ((int (*)(size_t, const void *))f)((size_t)a, (const void *)b);
    else ((int (*)(long, long, long))f)(a, b, c);
  }
  sh->xcmd.nr = nr;
  sh->xcmd.a = a;
  sh->xcmd.b = b;
  sh->xcmd.c = c;
  BLOCK_ALL(old);
  pthread_mutex_lock(&fdl_lock); /* no donor starts meanwhile with the old ids */
  for (i = 0; i < FDL_MAXSLOT; i++)
    if (fdl_slots[i].ftp) cmd_park(&sh->donor[i].park);
  pthread_mutex_unlock(&fdl_lock);
  lent = ~__atomic_load_n(&nd_free, __ATOMIC_SEQ_CST) & __atomic_load_n(&nd_ready, __ATOMIC_SEQ_CST);
  for (i = 0; i < FDL_NND; i++)
    if (lent >> i & 1) cmd_park(&fdl_nd[i].pk);
  SETMASK(old);
  if (fdl_hmusl) xid_sweep();
  pthread_mutex_unlock(&xid_lock);
}

int __wrap___setxid(int nr, int id, int eid, int sid)
{
  int r = __real___setxid(nr, id, eid, sid), k;
  if (r) return r;
  switch (nr) {
  case SYS_setuid: k = FDL_XUID; break;
  case SYS_setgid: k = FDL_XGID; break;
  case SYS_setreuid: k = FDL_XREUID; break;
  case SYS_setregid: k = FDL_XREGID; break;
  case SYS_setresuid: k = FDL_XRESUID; break;
  case SYS_setresgid: k = FDL_XRESGID; break;
  default: return r;
  }
  xid_rest(k, nr, id, eid, sid);
  return r;
}

int __wrap_setgroups(size_t n, const gid_t *l)
{
  int r = __real_setgroups(n, l);
  if (!r) xid_rest(FDL_XGROUPS, SYS_setgroups, (long)n, (long)l, 0);
  return r;
}

/* Host code changed its ids: the host libc has done its threads; musl's
   own set*id does the native ones, then the donors as above. */
static int xid_hook(int k, long a, long b, long c)
{
  int r = -1;
  fdl_xhost = 1;
  switch (k) {
  case FDL_XUID: r = setuid((uid_t)a); break;
  case FDL_XGID: r = setgid((gid_t)a); break;
  case FDL_XREUID: r = setreuid((uid_t)a, (uid_t)b); break;
  case FDL_XREGID: r = setregid((gid_t)a, (gid_t)b); break;
  case FDL_XRESUID: r = setresuid((uid_t)a, (uid_t)b, (uid_t)c); break;
  case FDL_XRESGID: r = setresgid((gid_t)a, (gid_t)b, (gid_t)c); break;
  case FDL_XGROUPS: r = setgroups((size_t)a, (const gid_t *)b); break;
  }
  fdl_xhost = 0;
  return r < 0 ? -errno : 0;
}
