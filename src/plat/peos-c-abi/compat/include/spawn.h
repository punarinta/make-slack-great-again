/* libcompat (docs/libs/LIBCOMPAT.md): <spawn.h>. Programs start programs: a child is a
 * program (abi/tool.h) started through the supervisor, its pid the
 * child's component id. No fork, exec or process groups.
 *
 * `path` names the child: with a '/' it is a signed component (.peosc) on
 * the volume, relative paths against the current directory; without one it
 * is a program of the bundle by name (there is no PATH: a file in the
 * current directory is "./name"). posix_spawn and posix_spawnp do the
 * same. The child gets argv, envp (NULL: the parent's environment) with
 * PWD set to its working directory (the parent's, or the last addchdir),
 * and of its manifest's lines each `connect-service` the parent may open
 * (its own manifest names the interface, SUP_MSG_OPEN); any other line is
 * refused by the supervisor (EPERM, posix_spawn_error_np names the line).
 *
 * The return value is 0 or an errno value (errno itself is not set, as
 * POSIX says): ENOENT (no such program or file), ENOEXEC (not a program,
 * not signed, not launchable), EPERM (a manifest line the parent cannot
 * grant), EAGAIN (too many components), ENOMEM, or a file's error. */
#ifndef _SPAWN_H
#define _SPAWN_H

#ifdef __cplusplus
extern "C" {
#endif

#include <sys/types.h>

/* The child's descriptors 0, 1 and 2, as the actions leave them, in order
 * (POSIX's semantics; every descriptor of the parent counts as inherited):
 * standard output and error go to the parent's descriptor they end on (by
 * default the parent's 1 and 2; a file a file action opened; or nowhere
 * after addclose), relayed by the parent's libc a line at a time;
 * standard input ends at once unless descriptor 0 ends on the parent's
 * standard input (adddup2(fa, 0, 0): relayed as it comes) or on a file
 * (its content from the current position). */
typedef struct {
    int __n, __cap;
    void *__actions;
} posix_spawn_file_actions_t;

/* Accepted for portability: flags are kept and change nothing (there are
 * no signals, process groups or schedulers). */
typedef struct {
    short __flags;
} posix_spawnattr_t;

#define POSIX_SPAWN_RESETIDS      0x01
#define POSIX_SPAWN_SETPGROUP     0x02
#define POSIX_SPAWN_SETSIGDEF     0x04
#define POSIX_SPAWN_SETSIGMASK    0x08
#define POSIX_SPAWN_SETSCHEDPARAM 0x10
#define POSIX_SPAWN_SETSCHEDULER  0x20

int posix_spawn(pid_t *pid, const char *path, const posix_spawn_file_actions_t *actions,
                const posix_spawnattr_t *attr, char *const argv[], char *const envp[]);
int posix_spawnp(pid_t *pid, const char *file, const posix_spawn_file_actions_t *actions,
                 const posix_spawnattr_t *attr, char *const argv[], char *const envp[]);

int posix_spawn_file_actions_init(posix_spawn_file_actions_t *actions);
int posix_spawn_file_actions_destroy(posix_spawn_file_actions_t *actions);
/* The child's descriptor `fd` is `path` opened with `oflag` (the parent
 * opens it when the child starts and writes it back when the child is
 * reaped). */
int posix_spawn_file_actions_addopen(posix_spawn_file_actions_t *actions, int fd, const char *path,
                                     int oflag, mode_t mode);
/* The child's `newfd` is what its `fd` is (2, 1: standard error into
 * standard output). */
int posix_spawn_file_actions_adddup2(posix_spawn_file_actions_t *actions, int fd, int newfd);
int posix_spawn_file_actions_addclose(posix_spawn_file_actions_t *actions, int fd);
/* The child's working directory (its PWD); relative to the one before.
 * The directory is checked when the child starts (ENOENT, ENOTDIR). */
int posix_spawn_file_actions_addchdir_np(posix_spawn_file_actions_t *actions, const char *path);
int posix_spawn_file_actions_addchdir(posix_spawn_file_actions_t *actions, const char *path);

int posix_spawnattr_init(posix_spawnattr_t *attr);
int posix_spawnattr_destroy(posix_spawnattr_t *attr);
int posix_spawnattr_setflags(posix_spawnattr_t *attr, short flags);
int posix_spawnattr_getflags(const posix_spawnattr_t *attr, short *flags);

/* Why the last posix_spawn of this program failed, in words, or "" after
 * one that succeeded: "E_COMPONENT_GRANT_MISSING at connect-service
 * test.echo", "/x.peosc: E_COMPONENT_BAD_SIGNATURE". */
const char *posix_spawn_error_np(void);

#ifdef __cplusplus
}
#endif

#endif
