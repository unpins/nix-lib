/* SPDX-License-Identifier: MIT */
/* Layout shared by the native core (fdl.c), its trampolines (fdl_tramp.S)
   and the foreign helper (helper.c). The asm uses the FDL_OFF_* numbers;
   fdl.c checks them with _Static_assert. */
#ifndef FDL_H
#define FDL_H

#define FDL_MAXD    64     /* nesting depth (forward and reverse) per thread */
#define FDL_NSTUB   16384  /* forward stubs: foreign fn called from native */
#define FDL_NREV    256    /* reverse stubs: native fn called from foreign */
#define FDL_NPA     64     /* GetProcAddr-style wrappers */
#define FDL_MAXSLOT 4096   /* live borrowed foreign TCBs */
#define FDL_NND     64     /* native TCBs lent to host threads */

/* struct fdl_slot (native memory) */
#define FDL_OFF_FTP    0
#define FDL_OFF_CTX    8
#define FDL_OFF_RDEPTH 16
#define FDL_OFF_ND     24
#define FDL_OFF_RST    32
/* struct fdl_ctx (foreign TLS, at TP + ctx_off in every foreign thread) */
#define FDL_OFF_DEPTH  0
#define FDL_OFF_ST     8
/* struct fdl_frame: 1 << FDL_FRAME_SHIFT bytes */
#define FDL_FRAME_SHIFT 5
/* program counter in the kernel's ucontext */
#if defined(__x86_64__)
#define FDL_UC_PC 168
#else
#define FDL_UC_PC 440
#endif

#ifndef __ASSEMBLER__
/* sp: the stack pointer at the crossing, so a longjmp can drop dead frames */
struct fdl_frame { void *tp; void *ret; void *sp; void *pad; };

/* In the helper's static TLS: zero in every foreign thread, so a depth of 0
   marks a thread no native thread is borrowing. */
struct fdl_ctx {
  long depth;
  struct fdl_frame st[FDL_MAXD];
};

/* park: 0 parked, 1 exit, 2 run xcmd (a raw syscall) then back to 0,
   3 left (the donor no longer reads it) */
struct fdl_donor { void *tp; int tid; volatile int park; };
struct fdl_xcmd { long nr, a, b, c; };
enum { FDL_XUID, FDL_XGID, FDL_XREUID, FDL_XREGID, FDL_XRESUID, FDL_XRESGID, FDL_XGROUPS, FDL_NX };

/* Native memory, filled by the helper during init and by grow(). */
struct fdl_shared {
  void *(*dlopen)(const char *, int);
  void *(*dlsym)(void *, const char *);
  int (*dlclose)(void *);
  char *(*dlerror)(void);
  int (*dladdr)(const void *, void *);
  int (*grow)(int);        /* start donors for fill[0..n-1] */
  long ctx_off;
  void *admin_tp;
  int admin_tid;
  int want;
  void *rseq_area;
  unsigned rseq_len, rseq_sig;
  volatile int ready;
  int status;              /* 0, or why the helper could not start donors */
  void *xid[FDL_NX];       /* the host's set*id family */
  int (*volatile xid_hook)(int, long, long, long); /* native set*id: 0 or -errno */
  struct fdl_xcmd xcmd;
  int fill[FDL_MAXSLOT];
  struct fdl_donor donor[FDL_MAXSLOT];
};
#endif
#endif
