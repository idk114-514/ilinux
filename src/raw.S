/*
 * raw.S - the single place where ilinux talks to the Darwin kernel.
 *
 * This used to be inline asm, but clang 4.2 would sometimes allocate the "=r"
 * flags output and the "=a" return value to the same register, so `popq` ate the
 * syscall's return value and callers saw rflags (0x202, 0x206, ...) instead of a
 * result.  Hand-written asm cannot be mis-allocated.
 *
 *   long ilx_rawcall(long nr, const long args[6]);
 *        rax = nr, rdi/rsi/rdx/r10/r8/r9 = args[0..5]
 *        returns the raw rax; ilx_rawcall_cf holds the carry flag
 *        (Darwin reports errors by setting carry with rax = errno)
 */
    .text
    .globl _ilx_rawcall
_ilx_rawcall:
    pushq   %rbx
    movq    %rdi, %rax              /* syscall number                    */
    movq    0(%rsi), %rdi           /* arg 1                             */
    movq    8(%rsi), %rbx           /* arg 2 -- park it, rsi is busy      */
    movq    16(%rsi), %rdx          /* arg 3                             */
    movq    24(%rsi), %r10          /* arg 4                             */
    movq    32(%rsi), %r8           /* arg 5                             */
    movq    40(%rsi), %r9           /* arg 6                             */
    movq    %rbx, %rsi              /* arg 2 into place                  */
    syscall
    setc    _ilx_rawcall_cf(%rip)
    popq    %rbx
    ret

/* ilx_rawcall_cf is defined in gs.c (C is easier than .zerofill here). */

/*
 * ilx_sig_restorer - the return path for a guest signal handler.
 *
 * Linux handlers do not return; they `ret` into a restorer that issues
 * rt_sigreturn.  glibc always supplies one (SA_RESTORER), but a guest that
 * raises a signal by hand need not, so the frame we build points here instead.
 * The byte pair is the same `int3;nop` a rewritten syscall has, which is
 * exactly what the trap handler looks for; 15 is __NR_rt_sigreturn.
 */
    .globl _ilx_sig_restorer
/*
 * Where a clone() child goes to pick up the stack its caller gave it.
 *
 * This has to touch *no* register but %rsp and %rip.  glibc's clone3 wrapper
 * keeps the function to call in %rdx and its argument in %r8 across the syscall,
 * and its child path goes straight to `call *%rdx` -- no stack preparation at
 * all.  An earlier version of this stub was written as an inline-asm statement
 * with "r" operands, which let the compiler pick the registers: it picked %rdx,
 * and the child called the *stack address* it had just been handed.
 */
    .globl _ilx_child_restack
_ilx_child_restack:
    movq    _g_child_stack(%rip), %rsp
    jmpq    *_g_child_resume(%rip)

_ilx_sig_restorer:
    movq    $15, %rax
    int3
    nop
    ud2

/*
 * ilx_call_on_stack(void *stack_top, void (*fn)(void *), void *arg)
 *
 * Run fn(arg) on a different stack and never come back.  Needed by execve: the
 * new guest stack is mapped with MAP_FIXED over the region the trap handler is
 * currently standing on, so the mmap return address gets popped off a fresh
 * zeroed stack -- which is how "rip=0" crashes happened (see src/probe/trap.c).
 */
    .globl _ilx_call_on_stack
_ilx_call_on_stack:
    movq    %rdi, %rax              /* stack top   */
    movq    %rsi, %r11              /* fn          */
    movq    %rdx, %rdi              /* arg         */
    movq    %rax, %rsp
    xorq    %rbp, %rbp
    jmpq    *%r11

/*
 * ilx_thread_resume(const uint64_t *regs, uint64_t rip, uint64_t rsp, uint64_t rax)
 *
 * Start a guest thread.  The caller has already pointed %gs at that thread's
 * Linux thread pointer; this restores the register state the clone syscall's
 * child must see (glibc keeps the start routine and its argument in r8/r9
 * across the call), moves onto the stack clone() was given, makes the syscall's
 * return value 0 and jumps back to the instruction after the syscall -- which
 * is glibc's own clone wrapper, so it calls the start routine and exits when
 * that returns.  Never returns.
 *
 * The order matters: the stack is switched first and the two values that are
 * not part of the saved state (the new rip and the new rax) are parked on the
 * new stack, because every other register is about to be overwritten by the
 * restore -- including the ones holding them.  (The first version of this used
 * r8 as both the table pointer and a restored register, which sent guest
 * threads into the middle of a Darwin library.)
 */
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

/*
 * ilx_fork_resume(const uint64_t regs[17], const void *fxstate)
 *
 * Resume a fork()/vfork()/clone() child directly in guest code without
 * returning through Darwin's _sigtramp/sigreturn.  On macOS 11+, XNU assigns
 * a new per-process sigreturn token in fork(), so returning through _sigtramp
 * in the child fails sigreturn() with EINVAL and aborts with ud2 (SIGILL).
 *
 * Does not touch the guest stack or its 128-byte red zone: rflags is loaded
 * while still on the runtime stack, and %rcx / %r11 carry resume_rip / rflags
 * as required by the Linux x86_64 syscall ABI.  Never returns.
 */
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

/*
 * Position-independent Linux x86_64 vDSO code (copied to page + 0x700 by
 * vdso.c; calibration struct ilx_vdso_data lives at page + 0xf00 = +0x800).
 * Uses only caller-saved registers, zero stack, zero %gs accesses.
 */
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
    cmpl    $0, %edi                /* CLOCK_REALTIME */
    je      1f
    cmpl    $5, %edi                /* CLOCK_REALTIME_COARSE */
    je      1f
    cmpl    $1, %edi                /* CLOCK_MONOTONIC */
    je      2f
    cmpl    $4, %edi                /* CLOCK_MONOTONIC_RAW */
    je      2f
    cmpl    $6, %edi                /* CLOCK_MONOTONIC_COARSE */
    je      2f
    cmpl    $7, %edi                /* CLOCK_BOOTTIME */
    je      2f
    movl    $228, %eax              /* fallback: __NR_clock_gettime */
    int3
    nop
    ret
1:
    movq    16(%r8), %r9            /* real_ns_base */
    jmp     3f
2:
    movq    8(%r8), %r9             /* mono_ns_base */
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
    mulq    24(%r8)                 /* rdx:rax = dt * mult */
    shrdq   $32, %rdx, %rax         /* rax = (dt * mult) >> 32 */
    addq    %r9, %rax
    xorl    %edx, %edx
    movl    $1000000000, %ecx
    divq    %rcx
    movq    %rax, 0(%rsi)
    movq    %rdx, 8(%rsi)
    xorl    %eax, %eax
    ret
4:
    movq    $-14, %rax              /* -EFAULT */
    ret

    .p2align 4
_ilx_vdso_gettimeofday:
    testq   %rsi, %rsi
    jz      1f
    movq    $0, 0(%rsi)             /* zero struct timezone */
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
    addq    16(%r8), %rax           /* real_ns_base */
    xorl    %edx, %edx
    movl    $1000000000, %ecx
    divq    %rcx
    movq    %rax, 0(%rdi)           /* tv_sec */
    movq    %rdx, %rax
    xorl    %edx, %edx
    movl    $1000, %ecx
    divq    %rcx
    movq    %rax, 8(%rdi)           /* tv_usec */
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

/*
 * Reserve 0x400000..0x10000000 (252 MB) as a zero-file-size PROT_NONE Mach-O
 * segment at load time, before dyld / libSystem / libmalloc initialize.
 * This keeps Darwin's malloc zones completely out of the non-PIE Linux ELF
 * address range on every macOS version (10.8 through 15+).
 */
    .zerofill __ILX_LOW, __reserve, _ilx_low_reserve, 0xfc00000, 12
