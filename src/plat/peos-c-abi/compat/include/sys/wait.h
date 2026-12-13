/* libcompat (docs/libs/LIBCOMPAT.md): <sys/wait.h>. Waiting for the children
 * posix_spawn started (spawn.h). The status is encoded as on Linux:
 *
 *   exited with code N      WIFEXITED, WEXITSTATUS = N (0..255)
 *   crashed                 WIFSIGNALED, WTERMSIG = SIGSEGV (11), whatever the fault
 *   stopped or killed       WIFSIGNALED, WTERMSIG = SIGKILL (9) (Ctrl+C, stop, kill)
 *
 * A child is reaped once the supervisor said it ended (SUP_MSG_TOOL_END)
 * and its output is all relayed, so its last line is out before waitpid
 * returns its pid. */
#ifndef _SYS_WAIT_H
#define _SYS_WAIT_H

#ifdef __cplusplus
extern "C" {
#endif

#include <sys/types.h>
#include <signal.h>

#define WNOHANG    1
#define WUNTRACED  2

#define WEXITSTATUS(s)  (((s) >> 8) & 0xff)
#define WTERMSIG(s)     ((s) & 0x7f)
#define WIFEXITED(s)    (WTERMSIG(s) == 0)
#define WIFSIGNALED(s)  (WTERMSIG(s) != 0 && WTERMSIG(s) != 0x7f)
#define WIFSTOPPED(s)   0
#define WIFCONTINUED(s) 0
#define WCOREDUMP(s)    0
#define WSTOPSIG(s)     WEXITSTATUS(s)

/* pid > 0: that child; -1 (or 0, or another negative: there are no
 * process groups): any. With WNOHANG 0 when none has ended yet. -1 with
 * ECHILD when there is no such child (or none at all). */
pid_t waitpid(pid_t pid, int *status, int options);
pid_t wait(int *status);

#ifdef __cplusplus
}
#endif

#endif
