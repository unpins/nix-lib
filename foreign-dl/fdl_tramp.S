/* SPDX-License-Identifier: MIT */
/* Trampolines between native (static musl) and foreign (host libc) code.

   Which side a thread is on is read from the canary musl keeps in its TCB
   (x86_64 fs:0x28, aarch64 tp-16): equal to fdl_ncanary means native.
   Forward call (native -> foreign): push {native TP, return, sp} onto the
   borrowed TCB's fdl_ctx, switch TP, and make the callee return to us.
   A frame is written in full and then made live by one store of the depth
   (the commit); a signal that lands before the commit restarts the sequence
   on return (fdl_sigtramp rewinds the pc), so a handler that calls across or
   longjmps meanwhile never sees a half-written frame and never leaves one
   behind. Depth is lowered only after the switch back: a handler that finds
   a foreign TP always finds its frame. sp and the argument registers are
   never touched on the fast path. A host thread nobody borrows gets a native
   TCB lent for the call (fdl_nd_enter / fdl_nd_leave). */
#include "fdl.h"

	.text

#if defined(__x86_64__)

/* TP <- reg. The arch_prctl path clobbers rax rcx rdi rsi r11: they are kept
   in the red zone below \base. */
.macro SETFS reg, base
	cmpb	$0, fdl_fsgsbase(%rip)
	je	1f
	wrfsbase \reg
	jmp	2f
1:	mov	%rax, \base-8(%rsp)
	mov	%rcx, \base-16(%rsp)
	mov	%rdi, \base-24(%rsp)
	mov	%rsi, \base-32(%rsp)
	mov	%r11, \base-40(%rsp)
	mov	\reg, %rsi
	mov	$0x1002, %edi
	mov	$158, %eax
	syscall
	test	%rax, %rax
	jnz	fdl_tp_abort
	mov	\base-8(%rsp), %rax
	mov	\base-16(%rsp), %rcx
	mov	\base-24(%rsp), %rdi
	mov	\base-32(%rsp), %rsi
	mov	\base-40(%rsp), %r11
2:
.endm

/* Argument registers around a C call; rsp is 8 mod 16 on entry. */
.macro SAVEARGS
	sub	$200, %rsp
	mov	%rdi, 0(%rsp)
	mov	%rsi, 8(%rsp)
	mov	%rdx, 16(%rsp)
	mov	%rcx, 24(%rsp)
	mov	%r8, 32(%rsp)
	mov	%r9, 40(%rsp)
	mov	%rax, 48(%rsp)
	mov	%r11, 56(%rsp)
	movaps	%xmm0, 64(%rsp)
	movaps	%xmm1, 80(%rsp)
	movaps	%xmm2, 96(%rsp)
	movaps	%xmm3, 112(%rsp)
	movaps	%xmm4, 128(%rsp)
	movaps	%xmm5, 144(%rsp)
	movaps	%xmm6, 160(%rsp)
	movaps	%xmm7, 176(%rsp)
.endm
.macro RESTARGS
	mov	0(%rsp), %rdi
	mov	8(%rsp), %rsi
	mov	16(%rsp), %rdx
	mov	24(%rsp), %rcx
	mov	32(%rsp), %r8
	mov	40(%rsp), %r9
	mov	48(%rsp), %rax
	mov	56(%rsp), %r11
	movaps	64(%rsp), %xmm0
	movaps	80(%rsp), %xmm1
	movaps	96(%rsp), %xmm2
	movaps	112(%rsp), %xmm3
	movaps	128(%rsp), %xmm4
	movaps	144(%rsp), %xmm5
	movaps	160(%rsp), %xmm6
	movaps	176(%rsp), %xmm7
	add	$200, %rsp
.endm

	.p2align 4
	.globl	fdl_fwd
	.hidden	fdl_fwd
fdl_fwd:				/* r11 = stub index */
	mov	fdl_ncanary(%rip), %r10
	cmp	%fs:0x28, %r10
	jne	.Lf_foreign
	mov	%fs:fdl_cur@tpoff, %r10
	test	%r10, %r10
	jz	.Lf_slow
.Lf_go:					/* r10 = slot */
	mov	%rax, -8(%rsp)
	mov	%rcx, -16(%rsp)
	mov	%rdx, -24(%rsp)
.Lf_rs:					/* restartable: reads r10 r11 (%rsp) only */
	mov	FDL_OFF_CTX(%r10), %rax
	mov	FDL_OFF_DEPTH(%rax), %rcx
	cmp	$FDL_MAXD, %rcx
	jae	fdl_depth_abort
	mov	%rcx, %rdx
	shl	$FDL_FRAME_SHIFT, %rdx
	lea	FDL_OFF_ST(%rax,%rdx), %rdx
	mov	%rsp, 16(%rdx)
	mov	(%rsp), %rax
	mov	%rax, 8(%rdx)
	mov	%fs:0, %rax
	mov	%rax, (%rdx)
	inc	%rcx
	mov	FDL_OFF_CTX(%r10), %rax
	mov	%rcx, FDL_OFF_DEPTH(%rax)	/* commit */
.Lf_rs_end:
	lea	.Lf_ret(%rip), %rdx
	mov	%rdx, (%rsp)
	lea	fdl_target(%rip), %rdx
	mov	(%rdx,%r11,8), %r11
	mov	%r11, -32(%rsp)
	mov	FDL_OFF_FTP(%r10), %r10
	SETFS	%r10, -32
	mov	-8(%rsp), %rax
	mov	-16(%rsp), %rcx
	mov	-24(%rsp), %rdx
	jmp	*-32(%rsp)

.Lf_ret:				/* foreign TP; results in rax rdx xmm0 xmm1 st0 */
	mov	%rax, -8(%rsp)
	mov	%rdx, -16(%rsp)
	mov	%fs:0, %r10
	add	fdl_ctx_off(%rip), %r10
	mov	FDL_OFF_DEPTH(%r10), %rcx
	shl	$FDL_FRAME_SHIFT, %rcx
	lea	FDL_OFF_ST-(1<<FDL_FRAME_SHIFT)(%r10,%rcx), %rcx
	mov	8(%rcx), %rdx
	mov	%rdx, -24(%rsp)
	mov	%r10, -32(%rsp)
	mov	(%rcx), %r11
	SETFS	%r11, -32
	mov	-32(%rsp), %r10
	decq	FDL_OFF_DEPTH(%r10)
	mov	-8(%rsp), %rax
	mov	-16(%rsp), %rdx
	jmp	*-24(%rsp)

.Lf_foreign:				/* already on the foreign side */
	lea	fdl_target(%rip), %r10
	jmp	*(%r10,%r11,8)

.Lf_slow:				/* native thread without a slot yet */
	SAVEARGS
	call	fdl_acquire
	mov	%rax, %r10
	RESTARGS
	jmp	.Lf_go

	.p2align 4
	.globl	fdl_rev
	.hidden	fdl_rev
fdl_rev:				/* r11 = reverse stub index */
	mov	fdl_ncanary(%rip), %r10
	cmp	%fs:0x28, %r10
	jne	.Lr_foreign
	lea	fdl_rtarget(%rip), %r10
	jmp	*(%r10,%r11,8)
.Lr_foreign:
	mov	%rax, -8(%rsp)
	mov	%rcx, -16(%rsp)
	mov	%rdx, -24(%rsp)
	mov	%r11, -32(%rsp)
	mov	%fs:0, %rax
	mov	%rax, -40(%rsp)
	mov	%rax, %r10
	add	fdl_ctx_off(%rip), %r10
	mov	FDL_OFF_DEPTH(%r10), %rcx
	test	%rcx, %rcx
	jz	.Lr_orphan
	shl	$FDL_FRAME_SHIFT, %rcx
	mov	FDL_OFF_ST-(1<<FDL_FRAME_SHIFT)(%r10,%rcx), %r10
	SETFS	%r10, -40
.Lr_native:				/* native TP; -40(%rsp) = foreign TP */
.Lr_rs:					/* restartable: reads the red zone and (%rsp) only */
	mov	%fs:fdl_cur@tpoff, %r10
	mov	FDL_OFF_RDEPTH(%r10), %rcx
	cmp	$FDL_MAXD, %rcx
	jae	fdl_depth_abort
	mov	%rcx, %rax
	shl	$FDL_FRAME_SHIFT, %rax
	lea	FDL_OFF_RST(%r10,%rax), %rax
	mov	-40(%rsp), %rdx
	mov	%rdx, (%rax)
	mov	(%rsp), %rdx
	mov	%rdx, 8(%rax)
	mov	%rsp, 16(%rax)
	inc	%rcx
	mov	%rcx, FDL_OFF_RDEPTH(%r10)	/* commit */
.Lr_rs_end:
	lea	.Lr_ret(%rip), %rdx
	mov	%rdx, (%rsp)
	mov	-32(%rsp), %r11
	lea	fdl_rtarget(%rip), %r10
	mov	(%r10,%r11,8), %r11
	mov	-8(%rsp), %rax
	mov	-16(%rsp), %rcx
	mov	-24(%rsp), %rdx
	jmp	*%r11
.Lr_ret:				/* native TP; results in rax rdx xmm0 xmm1 st0 */
	mov	%rax, -8(%rsp)
	mov	%rdx, -16(%rsp)
	mov	%fs:fdl_cur@tpoff, %r10
	mov	FDL_OFF_RDEPTH(%r10), %rcx
	dec	%rcx
	mov	%rcx, %rax
	shl	$FDL_FRAME_SHIFT, %rax
	lea	FDL_OFF_RST(%r10,%rax), %rax
	mov	8(%rax), %rdx
	mov	%rdx, -24(%rsp)
	mov	(%rax), %r11
	test	%rcx, %rcx
	jnz	.Lr_pop
	cmpl	$0, FDL_OFF_ND(%r10)
	jnz	.Lr_ndret
.Lr_pop:	mov	%rcx, FDL_OFF_RDEPTH(%r10)
	mov	%r10, -32(%rsp)
	SETFS	%r11, -32
	mov	-8(%rsp), %rax
	mov	-16(%rsp), %rdx
	jmp	*-24(%rsp)
.Lr_ndret:
	sub	$128, %rsp		/* last frame on a lent native TCB (rsp is 0 mod 16) */
	movaps	%xmm0, 0(%rsp)
	movaps	%xmm1, 16(%rsp)
	mov	%r10, %rdi
	mov	%r11, %rsi
	call	fdl_nd_leave		/* returns on the host TP */
	movaps	0(%rsp), %xmm0
	movaps	16(%rsp), %xmm1
	add	$128, %rsp
	mov	-8(%rsp), %rax
	mov	-16(%rsp), %rdx
	jmp	*-24(%rsp)
.Lr_orphan:				/* a host thread nobody borrows: lend it a native TCB */
	mov	-8(%rsp), %rax
	mov	-16(%rsp), %rcx
	mov	-24(%rsp), %rdx
	SAVEARGS
	mov	%fs:0, %rdi
	mov	200(%rsp), %rsi		/* return address */
	lea	200(%rsp), %rdx		/* sp at entry */
	call	fdl_nd_enter		/* pushes frame 0; returns on the lent native TP */
	RESTARGS
	lea	.Lr_ret(%rip), %r10
	mov	%r10, (%rsp)
	lea	fdl_rtarget(%rip), %r10
	jmp	*(%r10,%r11,8)

	.p2align 4
	.globl	fdl_pa
	.hidden	fdl_pa
fdl_pa:					/* r11 = procaddr index */
	mov	fdl_ncanary(%rip), %r10
	cmp	%fs:0x28, %r10
	jne	1f
	mov	%rsi, %rdx
	mov	%rdi, %rsi
	mov	%r11d, %edi
	jmp	fdl_procaddr
1:	lea	fdl_pareal(%rip), %r10	/* host caller: the plain host function */
	jmp	*(%r10,%r11,8)

	.p2align 4
	.globl	fdl_sigtramp
	.hidden	fdl_sigtramp
fdl_sigtramp:				/* edi = signal, rsi = info, rdx = context */
	mov	fdl_ncanary(%rip), %r10
	cmp	%fs:0x28, %r10
	jne	fdl_sig_foreign
	mov	FDL_UC_PC(%rdx), %r10	/* inside a sequence before its commit: rewind */
	lea	.Lf_rs(%rip), %r11
	sub	%r11, %r10
	cmp	$(.Lf_rs_end-.Lf_rs), %r10
	jae	1f
	mov	%r11, FDL_UC_PC(%rdx)
1:	mov	FDL_UC_PC(%rdx), %r10
	lea	.Lr_rs(%rip), %r11
	sub	%r11, %r10
	cmp	$(.Lr_rs_end-.Lr_rs), %r10
	jae	2f
	mov	%r11, FDL_UC_PC(%rdx)
2:
	movslq	%edi, %r10
	lea	fdl_sighand(%rip), %r11
	jmp	*(%r11,%r10,8)

	.p2align 4
	.globl	fdl_stub0
	.hidden	fdl_stub0
fdl_stub0:
	.set	fdl_i, 0
	.rept	FDL_NSTUB
	.p2align 4
	mov	$fdl_i, %r11d
	jmp	fdl_fwd
	.set	fdl_i, fdl_i+1
	.endr

	.p2align 4
	.globl	fdl_rstub0
	.hidden	fdl_rstub0
fdl_rstub0:
	.set	fdl_j, 0
	.rept	FDL_NREV
	.p2align 4
	mov	$fdl_j, %r11d
	jmp	fdl_rev
	.set	fdl_j, fdl_j+1
	.endr

	.p2align 4
	.globl	fdl_pstub0
	.hidden	fdl_pstub0
fdl_pstub0:
	.set	fdl_k, 0
	.rept	FDL_NPA
	.p2align 4
	mov	$fdl_k, %r11d
	jmp	fdl_pa
	.set	fdl_k, fdl_k+1
	.endr

#elif defined(__aarch64__)

.macro NCANARY tp, tmp, tmp2
	ldur	\tmp, [\tp, #-16]
	adrp	\tmp2, fdl_ncanary
	ldr	\tmp2, [\tmp2, :lo12:fdl_ncanary]
	cmp	\tmp, \tmp2
.endm

/* x0-x9, q0-q7 (and fp/lr) around a C call */
.macro SAVEARGS
	stp	x29, x30, [sp, #-224]!
	mov	x29, sp
	stp	x0, x1, [sp, #16]
	stp	x2, x3, [sp, #32]
	stp	x4, x5, [sp, #48]
	stp	x6, x7, [sp, #64]
	stp	x8, x9, [sp, #80]
	stp	q0, q1, [sp, #96]
	stp	q2, q3, [sp, #128]
	stp	q4, q5, [sp, #160]
	stp	q6, q7, [sp, #192]
.endm
.macro RESTARGS
	ldp	x0, x1, [sp, #16]
	ldp	x2, x3, [sp, #32]
	ldp	x4, x5, [sp, #48]
	ldp	x6, x7, [sp, #64]
	ldp	x8, x9, [sp, #80]
	ldp	q0, q1, [sp, #96]
	ldp	q2, q3, [sp, #128]
	ldp	q4, q5, [sp, #160]
	ldp	q6, q7, [sp, #192]
	ldp	x29, x30, [sp], #224
.endm

	.p2align 4
	.globl	fdl_fwd
	.hidden	fdl_fwd
fdl_fwd:				/* x9 = stub index */
	mrs	x10, tpidr_el0
	NCANARY	x10, x11, x12
	b.ne	.Lf_foreign
	add	x11, x10, #:tprel_hi12:fdl_cur
	add	x11, x11, #:tprel_lo12_nc:fdl_cur
	ldr	x11, [x11]
	cbz	x11, .Lf_slow
.Lf_go:					/* x10 = native TP, x11 = slot */
.Lf_rs:					/* restartable: reads x9 x10 x11 x30 only */
	ldr	x12, [x11, #FDL_OFF_CTX]
	ldr	x13, [x12, #FDL_OFF_DEPTH]
	cmp	x13, #FDL_MAXD
	b.hs	.Ldepth
	add	x14, x12, x13, lsl #FDL_FRAME_SHIFT
	stp	x10, x30, [x14, #FDL_OFF_ST]
	mov	x15, sp
	str	x15, [x14, #FDL_OFF_ST+16]
	add	x13, x13, #1
	str	x13, [x12, #FDL_OFF_DEPTH]	/* commit */
.Lf_rs_end:
	adrp	x14, fdl_target
	add	x14, x14, :lo12:fdl_target
	ldr	x16, [x14, x9, lsl #3]
	ldr	x11, [x11, #FDL_OFF_FTP]
	msr	tpidr_el0, x11
	adr	x30, .Lf_ret
	br	x16
.Lf_ret:
	mrs	x9, tpidr_el0
	adrp	x10, fdl_ctx_off
	ldr	x10, [x10, :lo12:fdl_ctx_off]
	add	x10, x9, x10
	ldr	x11, [x10, #FDL_OFF_DEPTH]
	sub	x11, x11, #1
	add	x12, x10, x11, lsl #FDL_FRAME_SHIFT
	ldp	x13, x30, [x12, #FDL_OFF_ST]
	msr	tpidr_el0, x13
	str	x11, [x10, #FDL_OFF_DEPTH]
	ret
.Lf_foreign:
	adrp	x14, fdl_target
	add	x14, x14, :lo12:fdl_target
	ldr	x16, [x14, x9, lsl #3]
	br	x16
.Lf_slow:
	SAVEARGS
	bl	fdl_acquire
	mov	x11, x0
	RESTARGS
	mrs	x10, tpidr_el0
	b	.Lf_go

	.p2align 4
	.globl	fdl_rev
	.hidden	fdl_rev
fdl_rev:				/* x9 = reverse stub index */
	mrs	x10, tpidr_el0
	NCANARY	x10, x11, x12
	b.ne	.Lr_foreign
	adrp	x14, fdl_rtarget
	add	x14, x14, :lo12:fdl_rtarget
	ldr	x16, [x14, x9, lsl #3]
	br	x16
.Lr_foreign:				/* x10 = foreign TP */
	adrp	x12, fdl_ctx_off
	ldr	x12, [x12, :lo12:fdl_ctx_off]
	add	x12, x10, x12
	ldr	x13, [x12, #FDL_OFF_DEPTH]
	cbz	x13, .Lr_orphan
	add	x14, x12, x13, lsl #FDL_FRAME_SHIFT
	ldur	x14, [x14, #FDL_OFF_ST-(1<<FDL_FRAME_SHIFT)]
	msr	tpidr_el0, x14
.Lr_native:				/* x14 = native TP, x10 = foreign TP */
.Lr_rs:					/* restartable: reads x9 x10 x14 x30 only */
	add	x12, x14, #:tprel_hi12:fdl_cur
	add	x12, x12, #:tprel_lo12_nc:fdl_cur
	ldr	x12, [x12]
	ldr	x13, [x12, #FDL_OFF_RDEPTH]
	cmp	x13, #FDL_MAXD
	b.hs	.Ldepth
	add	x15, x12, x13, lsl #FDL_FRAME_SHIFT
	stp	x10, x30, [x15, #FDL_OFF_RST]
	mov	x16, sp
	str	x16, [x15, #FDL_OFF_RST+16]
	add	x13, x13, #1
	str	x13, [x12, #FDL_OFF_RDEPTH]	/* commit */
.Lr_rs_end:
	adrp	x14, fdl_rtarget
	add	x14, x14, :lo12:fdl_rtarget
	ldr	x16, [x14, x9, lsl #3]
	adr	x30, .Lr_ret
	br	x16
.Lr_ret:				/* results in x0 x1 q0-q3, x8 untouched */
	mrs	x9, tpidr_el0
	add	x12, x9, #:tprel_hi12:fdl_cur
	add	x12, x12, #:tprel_lo12_nc:fdl_cur
	ldr	x12, [x12]
	ldr	x13, [x12, #FDL_OFF_RDEPTH]
	sub	x13, x13, #1
	add	x15, x12, x13, lsl #FDL_FRAME_SHIFT
	ldp	x10, x30, [x15, #FDL_OFF_RST]
	cbnz	x13, 1f
	ldr	w14, [x12, #FDL_OFF_ND]
	cbnz	w14, 2f
1:	str	x13, [x12, #FDL_OFF_RDEPTH]
	msr	tpidr_el0, x10
	ret
2:	stp	x29, x30, [sp, #-112]!	/* last frame on a lent native TCB */
	mov	x29, sp
	stp	x0, x1, [sp, #16]
	stp	q0, q1, [sp, #32]
	stp	q2, q3, [sp, #64]
	str	x8, [sp, #96]
	mov	x0, x12
	mov	x1, x10
	bl	fdl_nd_leave		/* returns on the host TP */
	ldp	x0, x1, [sp, #16]
	ldp	q0, q1, [sp, #32]
	ldp	q2, q3, [sp, #64]
	ldr	x8, [sp, #96]
	ldp	x29, x30, [sp], #112
	ret
.Lr_orphan:				/* a host thread nobody borrows: lend it a native TCB */
	SAVEARGS
	mov	x0, x10
	mov	x1, x30
	add	x2, sp, #224
	bl	fdl_nd_enter		/* pushes frame 0; returns on the lent native TP */
	RESTARGS
	adrp	x14, fdl_rtarget
	add	x14, x14, :lo12:fdl_rtarget
	ldr	x16, [x14, x9, lsl #3]
	adr	x30, .Lr_ret
	br	x16

	.p2align 4
	.globl	fdl_pa
	.hidden	fdl_pa
fdl_pa:					/* x9 = procaddr index */
	mrs	x10, tpidr_el0
	NCANARY	x10, x11, x12
	b.ne	1f
	mov	x2, x1
	mov	x1, x0
	mov	w0, w9
	b	fdl_procaddr
1:	adrp	x14, fdl_pareal		/* host caller: the plain host function */
	add	x14, x14, :lo12:fdl_pareal
	ldr	x16, [x14, x9, lsl #3]
	br	x16

	.p2align 4
	.globl	fdl_sigtramp
	.hidden	fdl_sigtramp
fdl_sigtramp:				/* w0 = signal, x1 = info, x2 = context */
	mrs	x9, tpidr_el0
	NCANARY	x9, x10, x11
	b.ne	2f
	ldr	x10, [x2, #FDL_UC_PC]	/* inside a sequence before its commit: rewind */
	adr	x11, .Lf_rs
	sub	x10, x10, x11
	cmp	x10, #(.Lf_rs_end-.Lf_rs)
	b.hs	1f
	str	x11, [x2, #FDL_UC_PC]
1:	ldr	x10, [x2, #FDL_UC_PC]
	adr	x11, .Lr_rs
	sub	x10, x10, x11
	cmp	x10, #(.Lr_rs_end-.Lr_rs)
	b.hs	3f
	str	x11, [x2, #FDL_UC_PC]
3:
	adrp	x10, fdl_sighand
	add	x10, x10, :lo12:fdl_sighand
	ldr	x16, [x10, w0, sxtw #3]
	br	x16
2:	b	fdl_sig_foreign		/* far: no veneer for b.cond */
.Ldepth:
	b	fdl_depth_abort

	.p2align 4
	.globl	fdl_stub0
	.hidden	fdl_stub0
fdl_stub0:
	.set	fdl_i, 0
	.rept	FDL_NSTUB
	mov	x9, #fdl_i
	b	fdl_fwd
	.set	fdl_i, fdl_i+1
	.endr

	.p2align 4
	.globl	fdl_rstub0
	.hidden	fdl_rstub0
fdl_rstub0:
	.set	fdl_j, 0
	.rept	FDL_NREV
	mov	x9, #fdl_j
	b	fdl_rev
	.set	fdl_j, fdl_j+1
	.endr

	.p2align 4
	.globl	fdl_pstub0
	.hidden	fdl_pstub0
fdl_pstub0:
	.set	fdl_k, 0
	.rept	FDL_NPA
	mov	x9, #fdl_k
	b	fdl_pa
	.set	fdl_k, fdl_k+1
	.endr

#endif

	.section .note.GNU-stack,"",%progbits
