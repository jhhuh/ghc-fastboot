/* Custom setjmp/longjmp without glibc's PTR_MANGLE.
 *
 * glibc's setjmp XORs saved pointers (RSP, RIP) with a per-process
 * random cookie. This breaks cross-process restore because the
 * mangling cookie differs between runs. These raw versions save
 * registers directly without mangling.
 *
 * Buffer layout (uint64_t[8]):
 *   [0] = RIP (return address)
 *   [1] = RSP (after return)
 *   [2] = RBP
 *   [3] = RBX
 *   [4] = R12
 *   [5] = R13
 *   [6] = R14
 *   [7] = R15
 */

#if defined(__x86_64__)

    .text
    .globl fastboot_setjmp
    .type  fastboot_setjmp, @function
    .align 16
fastboot_setjmp:
    mov  (%rsp), %rax          /* return address */
    mov  %rax,    0(%rdi)
    lea  8(%rsp), %rax         /* RSP after return */
    mov  %rax,    8(%rdi)
    mov  %rbp,   16(%rdi)
    mov  %rbx,   24(%rdi)
    mov  %r12,   32(%rdi)
    mov  %r13,   40(%rdi)
    mov  %r14,   48(%rdi)
    mov  %r15,   56(%rdi)
    xor  %eax, %eax            /* return 0 */
    ret
    .size fastboot_setjmp, .-fastboot_setjmp

    .globl fastboot_longjmp
    .type  fastboot_longjmp, @function
    .align 16
fastboot_longjmp:
    mov  %esi, %eax            /* return value */
    test %eax, %eax
    jnz  1f
    inc  %eax                  /* if val==0, return 1 instead */
1:
    mov   8(%rdi), %rsp        /* restore stack pointer */
    mov  16(%rdi), %rbp
    mov  24(%rdi), %rbx
    mov  32(%rdi), %r12
    mov  40(%rdi), %r13
    mov  48(%rdi), %r14
    mov  56(%rdi), %r15
    jmp  *0(%rdi)              /* jump to saved return address */
    .size fastboot_longjmp, .-fastboot_longjmp

#elif defined(__aarch64__)

    .text
    .globl fastboot_setjmp
    .type  fastboot_setjmp, %function
    .align 4
fastboot_setjmp:
    mov  x2, sp
    stp  x19, x20, [x0, #0]
    stp  x21, x22, [x0, #16]
    stp  x23, x24, [x0, #32]
    stp  x25, x26, [x0, #48]
    stp  x27, x28, [x0, #64]
    stp  x29, x30, [x0, #80]     /* FP and LR */
    str  x2,       [x0, #96]     /* SP */
    stp  d8,  d9,  [x0, #104]
    stp  d10, d11, [x0, #120]
    stp  d12, d13, [x0, #136]
    stp  d14, d15, [x0, #152]
    mov  w0, #0
    ret
    .size fastboot_setjmp, .-fastboot_setjmp

    .globl fastboot_longjmp
    .type  fastboot_longjmp, %function
    .align 4
fastboot_longjmp:
    ldp  x19, x20, [x0, #0]
    ldp  x21, x22, [x0, #16]
    ldp  x23, x24, [x0, #32]
    ldp  x25, x26, [x0, #48]
    ldp  x27, x28, [x0, #64]
    ldp  x29, x30, [x0, #80]
    ldr  x2,       [x0, #96]
    mov  sp, x2
    ldp  d8,  d9,  [x0, #104]
    ldp  d10, d11, [x0, #120]
    ldp  d12, d13, [x0, #136]
    ldp  d14, d15, [x0, #152]
    cmp  w1, #0
    csinc w0, w1, wzr, ne        /* return max(val, 1) */
    br   x30
    .size fastboot_longjmp, .-fastboot_longjmp

#else
#error "Unsupported architecture for fastboot setjmp/longjmp"
#endif
