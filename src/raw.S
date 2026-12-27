/*
 * raw.S - low-level kernel call, context resume, and vDSO assembly.
 * Supports both x86_64 and arm64 (Apple Silicon) macOS.
 */
#ifdef __aarch64__

    .text
    .p2align 2

/*
 * long ilx_rawcall(long nr, const long args[6], int *cf_out);
 *   x0 = Darwin BSD syscall number (passed in x16)
 *   x1 = pointer to args[0..5]
 *   x2 = optional pointer to store carry flag (0/1) — thread-safe, zero globals!
 *   Carry flag (C=1) indicates error with errno in x0.
 */
    .globl _ilx_rawcall
_ilx_rawcall:
    stp     x19, x30, [sp, #-16]!
    mov     x19, x2
    mov     x16, x0
    mov     x9, x1
    ldp     x0, x1, [x9, #0]
    ldp     x2, x3, [x9, #16]
    ldp     x4, x5, [x9, #32]
    svc     #0x80
    cset    w9, cs
    cbz     x19, 1f
    str     w9, [x19]
1:
    ldp     x19, x30, [sp], #16
    ret

/*
 * ilx_child_restack - move a clone(CLONE_VFORK) child onto its caller-supplied stack.
 */
    .globl _ilx_child_restack
_ilx_child_restack:
    adrp    x16, _g_child_stack@PAGE
    ldr     x16, [x16, _g_child_stack@PAGEOFF]
    mov     sp, x16
    adrp    x16, _g_child_resume@PAGE
    ldr     x16, [x16, _g_child_resume@PAGEOFF]
    br      x16

/*
 * ilx_sig_restorer - default signal return trampoline (aarch64 __NR_rt_sigreturn = 139).
 * Uses brk #0x11 (same opcode as a patched svc #0).
 */
    .globl _ilx_sig_restorer
_ilx_sig_restorer:
    mov     x8, #139
    brk     #0x11
    brk     #0x99

/*
 * ilx_call_on_stack(void *stack_top, void (*fn)(void *), void *arg)
 */
    .globl _ilx_call_on_stack
_ilx_call_on_stack:
    mov     sp, x0
    mov     x29, #0
    mov     x30, #0
    mov     x0, x2
    br      x1

/*
 * ilx_thread_resume(const uint64_t *regs, uint64_t pc, uint64_t sp, uint64_t ret0)
 *   regs[0..30] = x0..x30, regs[31] = cpsr (NZCV).
 */
    .globl _ilx_thread_resume
_ilx_thread_resume:
    mov     x16, x0
    mov     x17, x1
    mov     sp, x2
    mov     x0, x3
    ldr     x9, [x16, #248]
    msr     nzcv, x9
    ldr     x1, [x16, #8]
    ldp     x2,  x3,  [x16, #16]
    ldp     x4,  x5,  [x16, #32]
    ldp     x6,  x7,  [x16, #48]
    ldp     x8,  x9,  [x16, #64]
    ldp     x10, x11, [x16, #80]
    ldp     x12, x13, [x16, #96]
    ldp     x14, x15, [x16, #112]
    ldp     x18, x19, [x16, #144]
    ldp     x20, x21, [x16, #160]
    ldp     x22, x23, [x16, #176]
    ldp     x24, x25, [x16, #192]
    ldp     x26, x27, [x16, #208]
    ldp     x28, x29, [x16, #224]
    ldr     x30, [x16, #240]
    br      x17

/*
 * ilx_fork_resume(const uint64_t regs[34], const void *neon_state)
 *   regs[0..30] = x0..x30, regs[31] = sp, regs[32] = pc, regs[33] = cpsr
 *   neon_state  = arm_neon_state64_t (q0..q31 at +0, fpsr at +512, fpcr at +516)
 */
    .globl _ilx_fork_resume
_ilx_fork_resume:
    cbz     x1, 1f
    ldp     q0,  q1,  [x1, #0]
    ldp     q2,  q3,  [x1, #32]
    ldp     q4,  q5,  [x1, #64]
    ldp     q6,  q7,  [x1, #96]
    ldp     q8,  q9,  [x1, #128]
    ldp     q10, q11, [x1, #160]
    ldp     q12, q13, [x1, #192]
    ldp     q14, q15, [x1, #224]
    ldp     q16, q17, [x1, #256]
    ldp     q18, q19, [x1, #288]
    ldp     q20, q21, [x1, #320]
    ldp     q22, q23, [x1, #352]
    ldp     q24, q25, [x1, #384]
    ldp     q26, q27, [x1, #416]
    ldp     q28, q29, [x1, #448]
    ldp     q30, q31, [x1, #480]
    ldr     w9, [x1, #512]
    msr     fpsr, x9
    ldr     w9, [x1, #516]
    msr     fpcr, x9
1:
    mov     x16, x0
    ldr     x9, [x16, #248]         /* sp */
    mov     sp, x9
    ldr     x17, [x16, #256]        /* resume pc */
    ldr     x9, [x16, #264]         /* cpsr */
    msr     nzcv, x9
    ldp     x0,  x1,  [x16, #0]
    ldp     x2,  x3,  [x16, #16]
    ldp     x4,  x5,  [x16, #32]
    ldp     x6,  x7,  [x16, #48]
    ldp     x8,  x9,  [x16, #64]
    ldp     x10, x11, [x16, #80]
    ldp     x12, x13, [x16, #96]
    ldp     x14, x15, [x16, #112]
    ldp     x18, x19, [x16, #144]
    ldp     x20, x21, [x16, #160]
    ldp     x22, x23, [x16, #176]
    ldp     x24, x25, [x16, #192]
    ldp     x26, x27, [x16, #208]
    ldp     x28, x29, [x16, #224]
    ldr     x30, [x16, #240]
    br      x17

/*
 * Position-independent Linux aarch64 vDSO code (copied to page + 0x700 by
 * vdso.c; calibration struct ilx_vdso_data lives at page + 0xf00 = +0x800).
 * Uses cntvct_el0 (24 MHz on Apple Silicon) with zero syscalls and zero stack.
 */
    .globl _ilx_vdso_code_start
    .globl _ilx_vdso_clock_gettime
    .globl _ilx_vdso_gettimeofday
    .globl _ilx_vdso_clock_getres
    .globl _ilx_vdso_rt_sigreturn
    .globl _ilx_vdso_code_end

    .p2align 4
_ilx_vdso_code_start:

_ilx_vdso_clock_gettime:
    adr     x8, _ilx_vdso_code_start
    add     x8, x8, #0x800
    cmp     w0, #0                  /* CLOCK_REALTIME */
    b.eq    1f
    cmp     w0, #5                  /* CLOCK_REALTIME_COARSE */
    b.eq    1f
    cmp     w0, #1                  /* CLOCK_MONOTONIC */
    b.eq    2f
    cmp     w0, #4                  /* CLOCK_MONOTONIC_RAW */
    b.eq    2f
    cmp     w0, #6                  /* CLOCK_MONOTONIC_COARSE */
    b.eq    2f
    cmp     w0, #7                  /* CLOCK_BOOTTIME */
    b.eq    2f
    mov     x8, #113                /* fallback: aarch64 __NR_clock_gettime */
    brk     #0x11
    ret
1:
    ldr     x9, [x8, #16]           /* real_ns_base */
    b       3f
2:
    ldr     x9, [x8, #8]            /* mono_ns_base */
3:
    cbz     x1, 4f
    mrs     x10, cntvct_el0
    ldr     x11, [x8, #0]           /* cnt_base */
    subs    x10, x10, x11
    csel    x10, x10, xzr, hs
    ldr     x11, [x8, #24]          /* mult = (1e9 << 32) / cntfrq */
    mul     x12, x10, x11
    umulh   x13, x10, x11
    lsr     x12, x12, #32
    orr     x10, x12, x13, lsl #32  /* (dt * mult) >> 32 */
    add     x10, x10, x9
    movz    x11, #0xca00
    movk    x11, #0x3b9a, lsl #16   /* 1000000000 */
    udiv    x12, x10, x11           /* sec */
    msub    x13, x12, x11, x10      /* nsec */
    stp     x12, x13, [x1]
    mov     x0, #0
    ret
4:
    mov     x0, #-14                /* -EFAULT */
    ret

    .p2align 4
_ilx_vdso_gettimeofday:
    cbz     x1, 1f
    str     xzr, [x1]               /* zero struct timezone */
1:
    cbz     x0, 2f
    adr     x8, _ilx_vdso_code_start
    add     x8, x8, #0x800
    mrs     x10, cntvct_el0
    ldr     x11, [x8, #0]
    subs    x10, x10, x11
    csel    x10, x10, xzr, hs
    ldr     x11, [x8, #24]
    mul     x12, x10, x11
    umulh   x13, x10, x11
    lsr     x12, x12, #32
    orr     x10, x12, x13, lsl #32
    ldr     x9, [x8, #16]           /* real_ns_base */
    add     x10, x10, x9
    movz    x11, #0xca00
    movk    x11, #0x3b9a, lsl #16   /* 1000000000 */
    udiv    x12, x10, x11           /* tv_sec */
    msub    x13, x12, x11, x10      /* rem nsec */
    mov     x11, #1000
    udiv    x13, x13, x11           /* tv_usec */
    stp     x12, x13, [x0]
2:
    mov     x0, #0
    ret

    .p2align 4
_ilx_vdso_clock_getres:
    cbz     x1, 1f
    mov     x9, #1
    stp     xzr, x9, [x1]
1:
    mov     x0, #0
    ret

    .p2align 4
_ilx_vdso_rt_sigreturn:
    mov     x8, #139
    brk     #0x11
    brk     #0x99

_ilx_vdso_code_end:

/*
 * int64_t ilx_hostcall_trampoline(uint64_t mod_id, uint64_t op_id,
 *                                 uint64_t a0, uint64_t a1,
 *                                 uint64_t a2, uint64_t a3,
 *                                 uint64_t a4, uint64_t a5);
 *
 * Direct userland guest -> Darwin host bridge (NO SIGTRAP / signal handler):
 *   1. Saves guest callee-saved regs (x18..x30), sp, tpidrro_el0, and args.
 *   2. Resolves this thread's Darwin host_tcb and Darwin pthread host_sp.
 *   3. Switches tpidrro_el0 -> host_tcb via machdep fast trap (svc #0x80)
 *      and switches sp -> host_sp (authentic Darwin stack).
 *   4. Calls ilx_hostcall_dispatch() in full normal macOS C thread context
 *      (safe for GCD, Accelerate/AMX, Metal GPU, IOKit, CoreML, etc.).
 *   5. Restores guest sp, tpidrro_el0, and x18..x30, returning x0.
 */
    .p2align 4
    .globl _ilx_hostcall_trampoline
_ilx_hostcall_trampoline:
    stp     x29, x30, [sp, #-160]!
    mov     x29, sp
    stp     x18, x19, [sp, #16]
    stp     x20, x21, [sp, #32]
    stp     x22, x23, [sp, #48]
    stp     x24, x25, [sp, #64]
    stp     x26, x27, [sp, #80]
    str     x28,      [sp, #96]
    stp     x0,  x1,  [sp, #112]
    stp     x2,  x3,  [sp, #128]
    stp     x4,  x5,  [sp, #144]
    mov     x26, x6
    mov     x27, x7

    mrs     x19, tpidrro_el0        /* x19 = guest_tp */
    mov     x20, sp                 /* x20 = saved guest frame */
    mov     x0, x20
    add     x1, sp, #104            /* &host_sp_out */
    bl      _ilx_hostcall_get_ctx   /* returns host_tcb in x0 */
    mov     x21, x0                 /* x21 = host_tcb */
    ldr     x22, [x20, #104]        /* x22 = host_sp */

    cbz     x21, 1f
    cmp     x21, x19
    b.eq    1f
    mov     x0, x21
    mov     x3, #2                  /* thread_fast_set_cthread_self64 */
    movz    x16, #0x8000, lsl #16
    svc     #0x80
1:
    cbz     x22, 2f
    mov     sp, x22
2:
    ldp     x0, x1, [x20, #112]
    ldp     x2, x3, [x20, #128]
    ldp     x4, x5, [x20, #144]
    mov     x6, x26
    mov     x7, x27
    bl      _ilx_hostcall_dispatch
    mov     x23, x0

    mov     sp, x20
    cbz     x19, 3f
    cmp     x19, x21
    b.eq    3f
    mov     x0, x19
    mov     x3, #2
    movz    x16, #0x8000, lsl #16
    svc     #0x80
3:
    mov     x0, x23
    ldr     x28,      [sp, #96]
    ldp     x26, x27, [sp, #80]
    ldp     x24, x25, [sp, #64]
    ldp     x22, x23, [sp, #48]
    ldp     x20, x21, [sp, #32]
    ldp     x18, x19, [sp, #16]
    ldp     x29, x30, [sp], #160
    ret

#if defined(ILX_MOD_GPU) || defined(ILX_MOD_GLES)
/*
 * Universal ARM64 -> ARM64 host-function thunk table (1536 x 8B = 12 KB),
 * shared by Vulkan (MoltenVK) and native OpenGL ES (OpenGLES.framework).
 *
 * Each host function pointer is mapped to a unique 8-byte stub below.  When
 * Linux guest code invokes the stub, _ilx_vk_thunk_common preserves ALL
 * AAPCS64 arguments (x0..x7, q0..q7, and up to 8 stack overflow words),
 * switches tpidrro_el0 -> Darwin TCB and sp -> Darwin pthread stack, invokes
 * the native Darwin function directly via BLR, and restores guest state on
 * return.  Requires zero MAP_JIT.
 */
    .p2align 4
    .globl _ilx_vk_stub_base
_ilx_vk_stub_base:
    .set _vk_i, 0
    .rept 1536
    movz    w17, #_vk_i
    b       _ilx_vk_thunk_common
    .set _vk_i, _vk_i + 1
    .endr

    .p2align 4
_ilx_vk_thunk_common:
    sub     sp, sp, #320
    stp     x29, x30, [sp, #0]
    mov     x29, sp
    stp     x18, x19, [sp, #16]
    stp     x20, x21, [sp, #32]
    stp     x22, x23, [sp, #48]
    stp     x24, x25, [sp, #64]
    stp     x26, x27, [sp, #80]
    adrp    x16, _ilx_vk_targets@PAGE
    add     x16, x16, _ilx_vk_targets@PAGEOFF
    ldr     x16, [x16, x17, lsl #3]
    stp     x28, x16, [sp, #96]     /* [sp+104] = host_fn */
    stp     x0,  x1,  [sp, #112]
    stp     x2,  x3,  [sp, #128]
    stp     x4,  x5,  [sp, #144]
    stp     x6,  x7,  [sp, #160]
    stp     q0,  q1,  [sp, #176]
    stp     q2,  q3,  [sp, #208]
    stp     q4,  q5,  [sp, #240]
    stp     q6,  q7,  [sp, #272]

    mrs     x19, tpidrro_el0        /* x19 = guest_tp */
    mov     x20, sp                 /* x20 = saved guest frame */
    mov     x0, x20
    add     x1, sp, #304            /* &host_sp_out */
    bl      _ilx_hostcall_get_ctx   /* returns host_tcb in x0 */
    mov     x21, x0                 /* x21 = host_tcb */
    ldr     x22, [x20, #304]        /* x22 = host_sp */

    cbz     x21, 1f
    cmp     x21, x19
    b.eq    1f
    mov     x0, x21
    mov     x3, #2                  /* thread_fast_set_cthread_self64 */
    movz    x16, #0x8000, lsl #16
    svc     #0x80
1:
    cbz     x22, 2f
    sub     sp, x22, #64            /* switch to Darwin stack + copy 8 overflow args */
    ldp     x9,  x10, [x20, #320]
    stp     x9,  x10, [sp,  #0]
    ldp     x9,  x10, [x20, #336]
    stp     x9,  x10, [sp,  #16]
    ldp     x9,  x10, [x20, #352]
    stp     x9,  x10, [sp,  #32]
    ldp     x9,  x10, [x20, #368]
    stp     x9,  x10, [sp,  #48]
2:
    bl      _ilx_runtime_enter

    ldr     x16,      [x20, #104]   /* host_fn */
    ldp     x0,  x1,  [x20, #112]
    ldp     x2,  x3,  [x20, #128]
    ldp     x4,  x5,  [x20, #144]
    ldp     x6,  x7,  [x20, #160]
    ldp     q0,  q1,  [x20, #176]
    ldp     q2,  q3,  [x20, #208]
    ldp     q4,  q5,  [x20, #240]
    ldp     q6,  q7,  [x20, #272]
    blr     x16
    mov     x23, x0                 /* save integer return */
    str     q0,  [x20, #176]        /* save FP return */

    bl      _ilx_runtime_leave

    mov     sp, x20
    cbz     x19, 3f
    cmp     x19, x21
    b.eq    3f
    mov     x0, x19
    mov     x3, #2
    movz    x16, #0x8000, lsl #16
    svc     #0x80
3:
    mov     x0, x23
    ldr     q0,       [sp, #176]
    ldr     x28,      [sp, #96]
    ldp     x26, x27, [sp, #80]
    ldp     x24, x25, [sp, #64]
    ldp     x22, x23, [sp, #48]
    ldp     x20, x21, [sp, #32]
    ldp     x18, x19, [sp, #16]
    ldp     x29, x30, [sp, #0]
    add     sp, sp, #320
    ret
#endif /* ILX_MOD_GPU || ILX_MOD_GLES */

#else /* __x86_64__ */

    .text
    .globl _ilx_rawcall
_ilx_rawcall:
    pushq   %rbx
    pushq   %rdx                    /* save cf_out pointer (thread-safe!) */
    movq    %rdi, %rax              /* syscall number                    */
    movq    0(%rsi), %rdi           /* arg 1                             */
    movq    8(%rsi), %rbx           /* arg 2 -- park it, rsi is busy      */
    movq    16(%rsi), %rdx          /* arg 3                             */
    movq    24(%rsi), %r10          /* arg 4                             */
    movq    32(%rsi), %r8           /* arg 5                             */
    movq    40(%rsi), %r9           /* arg 6                             */
    movq    %rbx, %rsi              /* arg 2 into place                  */
    syscall
    setc    %dl
    movzbl  %dl, %edx
    popq    %rcx
    testq   %rcx, %rcx
    jz      1f
    movl    %edx, (%rcx)
1:
    popq    %rbx
    ret

    .globl _ilx_sig_restorer
    .globl _ilx_child_restack
_ilx_child_restack:
    movq    _g_child_stack(%rip), %rsp
    jmpq    *_g_child_resume(%rip)

_ilx_sig_restorer:
    movq    $15, %rax
    int3
    nop
    ud2

    .globl _ilx_call_on_stack
_ilx_call_on_stack:
    movq    %rdi, %rax              /* stack top   */
    movq    %rsi, %r11              /* fn          */
    movq    %rdx, %rdi              /* arg         */
    movq    %rax, %rsp
    xorq    %rbp, %rbp
    jmpq    *%r11

    .globl _ilx_thread_resume
_ilx_thread_resume:
    movq    %rdx, %rsp              /* onto the guest's stack      */
    pushq   %rsi                    /* ... park rip there          */
    pushq   %rcx                    /* ... and the return value    */
    movq    0(%rdi), %rbx
    movq    8(%rdi), %rbp
    movq    16(%rdi), %r12
    movq    24(%rdi), %r13
    movq    32(%rdi), %r14
    movq    40(%rdi), %r15
    movq    56(%rdi), %rsi
    movq    64(%rdi), %rdx
    movq    72(%rdi), %rcx
    movq    80(%rdi), %r8
    movq    88(%rdi), %r9
    movq    96(%rdi), %r10
    movq    104(%rdi), %r11
    pushq   112(%rdi)               /* rflags */
    popfq
    movq    48(%rdi), %rdi          /* rdi last: it was the table pointer */
    popq    %rax                    /* the clone syscall's answer: 0 */
    popq    %r11                    /* where to continue */
    jmpq    *%r11
    hlt

    .globl _ilx_fork_resume
_ilx_fork_resume:
    testq   %rsi, %rsi
    jz      1f
    fxrstor (%rsi)
1:
    pushq   104(%rdi)               /* regs[13]: rflags (on runtime stack) */
    popfq
    movq    0(%rdi),   %rbx         /* regs[0]  */
    movq    8(%rdi),   %rbp         /* regs[1]  */
    movq    16(%rdi),  %r12         /* regs[2]  */
    movq    24(%rdi),  %r13         /* regs[3]  */
    movq    32(%rdi),  %r14         /* regs[4]  */
    movq    40(%rdi),  %r15         /* regs[5]  */
    movq    56(%rdi),  %rsi         /* regs[7]  */
    movq    64(%rdi),  %rdx         /* regs[8]  */
    movq    72(%rdi),  %r8          /* regs[9]  */
    movq    80(%rdi),  %r9          /* regs[10] */
    movq    88(%rdi),  %r10         /* regs[11] */
    movq    96(%rdi),  %r11         /* regs[12]: rflags (syscall ABI) */
    movq    112(%rdi), %rcx         /* regs[14]: resume_rip (syscall ABI) */
    movq    120(%rdi), %rsp         /* regs[15]: guest rsp */
    movq    128(%rdi), %rax         /* regs[16]: syscall return value (0) */
    movq    48(%rdi),  %rdi         /* regs[6]:  guest rdi (must be last) */
    jmpq    *%rcx
    hlt

    .globl _ilx_vdso_code_start
    .globl _ilx_vdso_clock_gettime
    .globl _ilx_vdso_gettimeofday
    .globl _ilx_vdso_time
    .globl _ilx_vdso_getcpu
    .globl _ilx_vdso_code_end

    .p2align 4
_ilx_vdso_code_start:

_ilx_vdso_clock_gettime:
    leaq    _ilx_vdso_code_start(%rip), %r8
    addq    $0x800, %r8
    cmpl    $0, %edi
    je      1f
    cmpl    $5, %edi
    je      1f
    cmpl    $1, %edi
    je      2f
    cmpl    $4, %edi
    je      2f
    cmpl    $6, %edi
    je      2f
    cmpl    $7, %edi
    je      2f
    movl    $228, %eax
    int3
    nop
    ret
1:
    movq    16(%r8), %r9
    jmp     3f
2:
    movq    8(%r8), %r9
3:
    testq   %rsi, %rsi
    jz      4f
    rdtsc
    shlq    $32, %rdx
    orq     %rdx, %rax
    subq    0(%r8), %rax
    jnb     5f
    xorl    %eax, %eax
5:
    mulq    24(%r8)
    shrdq   $32, %rdx, %rax
    addq    %r9, %rax
    xorl    %edx, %edx
    movl    $1000000000, %ecx
    divq    %rcx
    movq    %rax, 0(%rsi)
    movq    %rdx, 8(%rsi)
    xorl    %eax, %eax
    ret
4:
    movq    $-14, %rax
    ret

    .p2align 4
_ilx_vdso_gettimeofday:
    testq   %rsi, %rsi
    jz      1f
    movq    $0, 0(%rsi)
1:
    testq   %rdi, %rdi
    jz      3f
    leaq    _ilx_vdso_code_start(%rip), %r8
    addq    $0x800, %r8
    rdtsc
    shlq    $32, %rdx
    orq     %rdx, %rax
    subq    0(%r8), %rax
    jnb     2f
    xorl    %eax, %eax
2:
    mulq    24(%r8)
    shrdq   $32, %rdx, %rax
    addq    16(%r8), %rax
    xorl    %edx, %edx
    movl    $1000000000, %ecx
    divq    %rcx
    movq    %rax, 0(%rdi)
    movq    %rdx, %rax
    xorl    %edx, %edx
    movl    $1000, %ecx
    divq    %rcx
    movq    %rax, 8(%rdi)
3:
    xorl    %eax, %eax
    ret

    .p2align 4
_ilx_vdso_time:
    leaq    _ilx_vdso_code_start(%rip), %r8
    addq    $0x800, %r8
    rdtsc
    shlq    $32, %rdx
    orq     %rdx, %rax
    subq    0(%r8), %rax
    jnb     1f
    xorl    %eax, %eax
1:
    mulq    24(%r8)
    shrdq   $32, %rdx, %rax
    addq    16(%r8), %rax
    xorl    %edx, %edx
    movl    $1000000000, %ecx
    divq    %rcx
    testq   %rdi, %rdi
    jz      2f
    movq    %rax, 0(%rdi)
2:
    ret

    .p2align 4
_ilx_vdso_getcpu:
    testq   %rdi, %rdi
    jz      1f
    movl    $0, 0(%rdi)
1:
    testq   %rsi, %rsi
    jz      2f
    movl    $0, 0(%rsi)
2:
    xorl    %eax, %eax
    ret

_ilx_vdso_code_end:

    .zerofill __ILX_LOW, __reserve, _ilx_low_reserve, 0xfc00000, 12

#endif
