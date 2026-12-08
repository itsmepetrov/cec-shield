/*
 * Minimal ARMv7 Linux glibc _start shim for cross-linking without a full sysroot crt1.o.
 * Only linked when building with `clang + rust-lld + tvlibs`; standard gcc/musl/zig builds
 * use their own CRT automatically and do NOT compile this file.
 */
#if defined(__arm__)
    .text
    .syntax unified
    .arm
    .global _start
    .type _start, %function
_start:
    mov     fp, #0
    mov     lr, #0
    mov     r4, sp          /* save original stack_end */
    ldr     r1, [sp]        /* argc */
    add     r2, sp, #4      /* argv */
    mov     r5, r0          /* rtld_fini passed by ld.so in r0 */
    bic     sp, sp, #7      /* 8-byte AAPCS stack alignment */
    sub     sp, sp, #16
    mov     r3, #0          /* init = NULL */
    str     r3, [sp, #0]    /* fini = NULL */
    str     r5, [sp, #4]    /* rtld_fini */
    str     r4, [sp, #8]    /* stack_end */
    ldr     r0, =main
    bl      __libc_start_main
    bl      abort
    .size _start, . - _start
#endif
