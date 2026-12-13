/* libcompat (docs/libs/LIBCOMPAT.md): <signal.h> is libc's numbers and POSIX's
 * (Linux's values). There are no signals: waitpid reports a child's crash
 * as SIGSEGV and a kill as SIGKILL (sys/wait.h). */
#include_next <signal.h>

#ifndef _LIBCOMPAT_SIGNAL_H
#define _LIBCOMPAT_SIGNAL_H

#ifdef __cplusplus
extern "C" {
#endif

#define SIGHUP   1
#define SIGQUIT  3
#define SIGKILL  9
#define SIGPIPE  13
#define SIGALRM  14
#define SIGCHLD  17

#ifdef __cplusplus
}
#endif

#endif
