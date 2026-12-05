/* SPDX-License-Identifier: MIT */
/* The musl _start below follows musl's crt/crt1.c and arch/<arch>/crt_arch.h:
 *   Copyright (c) 2005-2020 Rich Felker, et al. -- MIT, same terms as LICENSE.
 * The glibc one is only the register handoff the ABI fixes for
 * __libc_start_main, in the shape of glibc's sysdeps/<arch>/start.S. */
#ifdef UNPIN_GLIBC
/* csu/start.S in its 2.34+ form: no init/fini, rtld_fini in rdx/x0. */
#if defined(__x86_64__)
__asm__(".text\n.global _start\n.type _start,@function\n_start:\n"
        " xor %ebp,%ebp\n mov %rdx,%r9\n pop %rsi\n mov %rsp,%rdx\n"
        " andq $-16,%rsp\n push %rax\n push %rsp\n xor %r8d,%r8d\n xor %ecx,%ecx\n"
        " mov main@GOTPCREL(%rip),%rdi\n call *__libc_start_main@GOTPCREL(%rip)\n hlt\n");
#elif defined(__aarch64__)
__asm__(".text\n.global _start\n.type _start,%function\n_start:\n"
        " mov x29,#0\n mov x30,#0\n mov x5,x0\n ldr x1,[sp]\n add x2,sp,#8\n mov x6,sp\n"
        " mov x3,#0\n mov x4,#0\n adrp x0,:got:main\n ldr x0,[x0,:got_lo12:main]\n"
        " bl __libc_start_main\n bl abort\n");
#endif
#else
/* musl's crt1.c + crt_arch.h. */
int main();
int __libc_start_main(int (*)(), int, char **, void (*)(void), void (*)(void), void (*)(void));
__attribute__((used, visibility("hidden"))) void _start_c(long *p)
{
  __libc_start_main(main, p[0], (char **)(p + 1), 0, 0, 0);
}
#if defined(__x86_64__)
__asm__(".text\n.global _start\n_start:\n xor %rbp,%rbp\n mov %rsp,%rdi\n"
        " andq $-16,%rsp\n call _start_c\n hlt\n");
#elif defined(__aarch64__)
__asm__(".text\n.global _start\n.type _start,%function\n_start:\n"
        " mov x29,#0\n mov x30,#0\n mov x0,sp\n and sp,x0,#-16\n b _start_c\n");
#endif
#endif
          
