/* libc (docs/libs/LIBC.md 6): <setjmp.h>. A jmp_buf holds the callee-saved
 * registers of the System V x86-64 ABI (rbx, rbp, r12-r15), the stack
 * pointer, the return address and the CET shadow stack pointer (0 without
 * one; Phase HD, setjmp.S); the floating point control words are not saved
 * (nothing here changes them). sigsetjmp is libcompat's. */
#ifndef _SETJMP_H
#define _SETJMP_H

#ifdef __cplusplus
extern "C" {
#endif

typedef long jmp_buf[9];

__attribute__((__returns_twice__)) int setjmp(jmp_buf env);
__attribute__((__noreturn__)) void longjmp(jmp_buf env, int value);

#ifdef __cplusplus
}
#endif

#endif
