/* libcompat (docs/libs/LIBCOMPAT.md): <unistd.h>. File descriptors 0, 1 and 2 are
 * the stdio channel; others are libc's native files (file.h). No
 * processes, users or permissions: access() checks only that a path
 * exists. */
#ifndef _UNISTD_H
#define _UNISTD_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stddef.h>
#include <sys/types.h>

#define STDIN_FILENO  0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2

#ifndef SEEK_SET
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2
#endif

#define F_OK 0
#define X_OK 1
#define W_OK 2
#define R_OK 4

ssize_t read(int fd, void *buf, size_t n);
ssize_t write(int fd, const void *buf, size_t n);
off_t lseek(int fd, off_t offset, int whence);
int close(int fd);
int unlink(const char *path);
int rmdir(const char *path);
int access(const char *path, int mode);
char *getcwd(char *buf, size_t size);
int chdir(const char *path);
int isatty(int fd);
int fsync(int fd);
pid_t getpid(void);
unsigned sleep(unsigned seconds);
int usleep(unsigned long usec);
__attribute__((__noreturn__)) void _exit(int status);

/* Phase TH: the CPUs running threads (libc's os_cpu_count); other names
 * fail with EINVAL. Linux's numbers. */
#define _SC_NPROCESSORS_CONF 83
#define _SC_NPROCESSORS_ONLN 84
long sysconf(int name);

/* No processes to run: fails with ENOSYS (pecc's -m32 and -ar redirections
 * call it). */
int execvp(const char *file, char *const argv[]);

/* The environment, "NAME=value" strings, NULL-terminated (libc's
 * __libc_environ, program.h: a library exports no variables,
 * docs/libs/LIBRARIES.md L5). */
char ***__libc_environ(void);
#define environ (*__libc_environ())

#ifdef __cplusplus
}
#endif

#endif
