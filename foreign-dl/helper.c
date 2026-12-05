/* SPDX-License-Identifier: MIT */
/* Foreign helper: a tiny dynamic program the host's own ld.so loads inside
   our process. It hands back the host's dl* and donor threads whose TCBs the
   native side borrows. Built twice (glibc, musl); no strtol, no stdio. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <grp.h>
#include <stdlib.h>
#include <sys/types.h>
#include <unistd.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stddef.h>
#include <sys/syscall.h>
#include <linux/futex.h>
#include "fdl.h"

__thread struct fdl_ctx fdl_ctx __attribute__((tls_model("local-exec")));
static struct fdl_shared *sh;
#ifdef UNPIN_GLIBC
static ptrdiff_t rseq_off;
static unsigned rseq_size;
#endif

/* Raw syscalls: errno lives in the TCB a native thread may be borrowing. */
static long sys4(long n, long a, long b, long c, long d)
{
#if defined(__x86_64__)
  register long r10 __asm__("r10") = d;
  long r;
  __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10)
                   : "rcx", "r11", "memory");
  return r;
#elif defined(__aarch64__)
  register long x8 __asm__("x8") = n, x0 __asm__("x0") = a, x1 __asm__("x1") = b,
                x2 __asm__("x2") = c, x3 __asm__("x3") = d;
  __asm__ volatile("svc 0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3) : "memory");
  return x0;
#endif
}

static void *tp(void)
{
  void *p;
#if defined(__x86_64__)
  __asm__("mov %%fs:0,%0" : "=r"(p));
#else
  __asm__("mrs %0,tpidr_el0" : "=r"(p));
#endif
  return p;
}

#ifdef UNPIN_GLIBC
#if defined(__x86_64__)
#define RSEQ_SIG 0x53053053
#else
#define RSEQ_SIG 0xd428bc00
#endif
/* A borrowed TCB's rseq area would report the parked donor's CPU: drop the
   registration and mark it failed, so sched_getcpu asks the kernel. */
static void rseq_off_here(void)
{
  char *a;
  if (!rseq_size) return;
  a = (char *)tp() + rseq_off;
  if (sys4(SYS_rseq, (long)a, 32, 1, RSEQ_SIG) && sys4(SYS_rseq, (long)a, rseq_size, 1, RSEQ_SIG))
    return;
  *(volatile unsigned *)(a + 4) = -2U; /* RSEQ_CPU_ID_REGISTRATION_FAILED */
}
#endif

/* Parks until the native side retires it (its native thread exited), then
   exits through the host libc so the host's thread-exit cleanup runs. While
   parked it also runs set*id commands: a borrowed donor's TCB carries the
   native thread's tid, so neither libc reaches the donor thread itself. */
static void *donor(void *arg)
{
  long i = (long)arg;
  volatile int *park = &sh->donor[i].park;
  sigset_t m;
  sigfillset(&m); /* the host libc's own policy: it keeps its internal signals open */
  pthread_sigmask(SIG_SETMASK, &m, 0);
#ifdef UNPIN_GLIBC
  rseq_off_here();
#endif
  sh->donor[i].tp = tp();
  sh->donor[i].tid = (int)sys4(SYS_gettid, 0, 0, 0, 0);
  *park = 0;
  __atomic_add_fetch(&sh->ready, 1, __ATOMIC_SEQ_CST);
  sys4(SYS_futex, (long)&sh->ready, FUTEX_WAKE_PRIVATE, INT_MAX, 0);
  for (;;) {
    int p = __atomic_load_n(park, __ATOMIC_ACQUIRE);
    if (p == 1) { /* the slot may be reused once this word is let go */
      __atomic_store_n(park, 3, __ATOMIC_RELEASE);
      sys4(SYS_futex, (long)park, FUTEX_WAKE_PRIVATE, INT_MAX, 0);
      break;
    }
    if (p == 2) {
      sys4(sh->xcmd.nr, sh->xcmd.a, sh->xcmd.b, sh->xcmd.c, 0);
      __atomic_store_n(park, 0, __ATOMIC_RELEASE);
      sys4(SYS_futex, (long)park, FUTEX_WAKE_PRIVATE, INT_MAX, 0);
      continue;
    }
    sys4(SYS_futex, (long)park, FUTEX_WAIT_PRIVATE, 0, 0);
  }
  pthread_exit(0);
  return 0;
}

/* Runs on the admin TCB with every signal blocked by the caller (raw), which
   the new threads inherit until they set their own mask. */
static int grow(int n)
{
  pthread_attr_t a;
  int made = 0, r;
  sh->ready = 0;
  pthread_attr_init(&a);
  pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
  if (pthread_attr_setstacksize(&a, 131072)) pthread_attr_setstacksize(&a, 262144);
  for (; made < n; made++) {
    pthread_t t;
    if (pthread_create(&t, &a, donor, (void *)(long)sh->fill[made])) break;
  }
  pthread_attr_destroy(&a);
  while ((r = __atomic_load_n(&sh->ready, __ATOMIC_SEQ_CST)) < made)
    sys4(SYS_futex, (long)&sh->ready, FUTEX_WAIT_PRIVATE, r, 0);
  return made;
}

/* set*id from host code: this executable's definitions come first, so the
   host libraries' calls land here. glibc: glibc reaches its own threads, then
   the native side the rest (native threads, donors whose TCB is lent). musl:
   its own set*id cannot reach past the native threads, so the native side
   does all of it. */
static int xid_none(void) { errno = ENOSYS; return -1; }
static int xid_run(int k, long a, long b, long c, int real)
{
  int (*h)(int, long, long, long) = sh ? sh->xid_hook : 0;
  int r;
#ifdef UNPIN_GLIBC
  if (real || !h) return real;
#else
  if (!h) return real;
#endif
  r = h(k, a, b, c);
  if (r < 0) { errno = -r; return -1; }
  return 0;
}
#ifdef UNPIN_GLIBC
#define XREAL(k, T, call) ((T)sh->xid[k] ? ((T)sh->xid[k])call : xid_none())
#else
/* the host's own runs only before the native side is up */
#define XREAL(k, T, call) (sh && sh->xid_hook ? 0 : (T)(sh ? sh->xid[k] : 0) ? ((T)sh->xid[k])call : xid_none())
#endif
#define XDEF1(name, k, T)                                                   \
  __attribute__((visibility("default"))) int name(T a)                      \
  { if (!sh) return xid_none();                                             \
    return xid_run(k, (long)a, 0, 0, XREAL(k, int (*)(T), (a))); }
#define XDEF2(name, k, T)                                                   \
  __attribute__((visibility("default"))) int name(T a, T b)                 \
  { if (!sh) return xid_none();                                             \
    return xid_run(k, (long)a, (long)b, 0, XREAL(k, int (*)(T, T), (a, b))); }
#define XDEF3(name, k, T)                                                   \
  __attribute__((visibility("default"))) int name(T a, T b, T c)            \
  { if (!sh) return xid_none();                                             \
    return xid_run(k, (long)a, (long)b, (long)c, XREAL(k, int (*)(T, T, T), (a, b, c))); }
XDEF1(setuid, FDL_XUID, uid_t)
XDEF1(setgid, FDL_XGID, gid_t)
XDEF2(setreuid, FDL_XREUID, uid_t)
XDEF2(setregid, FDL_XREGID, gid_t)
XDEF3(setresuid, FDL_XRESUID, uid_t)
XDEF3(setresgid, FDL_XRESGID, gid_t)
__attribute__((visibility("default"))) int setgroups(size_t n, const gid_t *l)
{
  if (!sh) return xid_none();
  return xid_run(FDL_XGROUPS, (long)n, (long)l, 0,
                 XREAL(FDL_XGROUPS, int (*)(size_t, const gid_t *), (n, l)));
}
#ifdef UNPIN_GLIBC
/* sets the groups inside glibc, past the setgroups above */
__attribute__((visibility("default"))) int initgroups(const char *u, gid_t g)
{
  static int (*f)(const char *, gid_t);
  gid_t *l;
  int n, r;
  if (!f) f = (int (*)(const char *, gid_t))dlsym(RTLD_NEXT, "initgroups");
  if (!f) return xid_none();
  if ((r = f(u, g)) || !sh || !sh->xid_hook) return r;
  n = getgroups(0, 0);
  if (n < 0 || !(l = malloc(((size_t)n + 1) * sizeof *l))) return r;
  n = getgroups(n, l);
  if (n >= 0) sh->xid_hook(FDL_XGROUPS, n, (long)l, 0);
  free(l);
  return r;
}
#else
/* musl's own, through the setgroups above */
__attribute__((visibility("default"))) int initgroups(const char *u, gid_t g)
{
  gid_t l[NGROUPS_MAX];
  int n = NGROUPS_MAX;
  if (getgrouplist(u, g, l, &n) < 0) return -1;
  return setgroups((size_t)n, l);
}
#endif

static unsigned long num(const char *s)
{
  unsigned long v = 0;
  if (!s) return 0;
  for (; *s >= '0' && *s <= '9'; s++) v = v * 10 + (unsigned long)(*s - '0');
  return *s ? 0 : v;
}

int main(int argc, char **argv)
{
  void (*cb)(struct fdl_shared *);
  if (argc != 3) return 1;
  cb = (void (*)(struct fdl_shared *))num(argv[1]);
  sh = (struct fdl_shared *)num(argv[2]);
  if (!cb || !sh) return 2;
  sh->dlopen = dlopen;
  sh->dlsym = dlsym;
  sh->dlclose = dlclose;
  sh->dlerror = dlerror;
  sh->dladdr = (int (*)(const void *, void *))dladdr;
  sh->grow = grow;
  {
    static const char *const xn[FDL_NX] = { "setuid", "setgid", "setreuid", "setregid",
                                            "setresuid", "setresgid", "setgroups" };
    int k;
    for (k = 0; k < FDL_NX; k++) sh->xid[k] = dlsym(RTLD_NEXT, xn[k]);
  }
  sh->ctx_off = (char *)&fdl_ctx - (char *)tp();
  sh->admin_tp = tp();
  sh->admin_tid = (int)sys4(SYS_gettid, 0, 0, 0, 0);
#ifdef UNPIN_GLIBC
  {
    const ptrdiff_t *off = dlsym(RTLD_DEFAULT, "__rseq_offset");
    const unsigned *size = dlsym(RTLD_DEFAULT, "__rseq_size");
    if (off && size && *size) {
      rseq_off = *off;
      rseq_size = *size;
      sh->rseq_area = (char *)tp() + *off;
      sh->rseq_len = *size;
      sh->rseq_sig = RSEQ_SIG;
    }
  }
#endif
  /* Always back to native: returning would exit the whole process. */
  if (grow(sh->want) < 1) sh->status = 3;
  cb(sh);
  for (;;) sys4(SYS_exit_group, 127, 0, 0, 0);
}
