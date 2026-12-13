/* libc (docs/libs/LIBC.md 6): <signal.h>, C's numbers only (Linux's values).
 * There are no signals: a child's crash and kill are reported as SIGSEGV
 * and SIGKILL by libcompat's waitpid, whose <signal.h> adds POSIX's
 * numbers. */
#ifndef _SIGNAL_H
#define _SIGNAL_H

#ifdef __cplusplus
extern "C" {
#endif

#define SIGINT   2
#define SIGILL   4
#define SIGABRT  6
#define SIGFPE   8
#define SIGSEGV  11
#define SIGTERM  15

/* the type C names for a flag a handler sets (there are no handlers) */
typedef int sig_atomic_t;

#ifdef __cplusplus
}
#endif

#endif
