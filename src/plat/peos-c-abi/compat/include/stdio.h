/* libcompat (docs/libs/LIBCOMPAT.md): <stdio.h> is libc's and POSIX's additions:
 * streams on descriptors, lines of any length, off_t positions, formatting
 * to a descriptor or new memory, the streams' locks. */
#include_next <stdio.h>

#ifndef _LIBCOMPAT_STDIO_H
#define _LIBCOMPAT_STDIO_H

#ifdef __cplusplus
extern "C" {
#endif

#include <sys/types.h>

FILE *fdopen(int fd, const char *mode);
int fileno(FILE *f);
ssize_t getline(char **line, size_t *cap, FILE *f);
ssize_t getdelim(char **line, size_t *cap, int delim, FILE *f);
int fseeko(FILE *f, off_t offset, int whence);
off_t ftello(FILE *f);
int dprintf(int fd, const char *fmt, ...) __attribute__((__format__(__printf__, 2, 3)));
int vdprintf(int fd, const char *fmt, va_list ap);
int asprintf(char **out, const char *fmt, ...) __attribute__((__format__(__printf__, 2, 3)));
int vasprintf(char **out, const char *fmt, va_list ap);

/* libc's stream locks (file.h's stream_lock): every function on a stream
 * takes it; flockfile holds it across several calls (recursive). The
 * _unlocked ones take it too (a recursive lock costs little). */
void flockfile(FILE *f);
int ftrylockfile(FILE *f);
void funlockfile(FILE *f);
int getc_unlocked(FILE *f);
int getchar_unlocked(void);
int putc_unlocked(int c, FILE *f);
int putchar_unlocked(int c);

#ifdef __cplusplus
}
#endif

#endif
