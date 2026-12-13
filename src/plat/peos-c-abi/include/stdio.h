/* libc (docs/libs/LIBC.md 4, 5): <stdio.h>. Files are those libc reaches
 * (file.h: mounts, granted directories, /esp); stdin, stdout and stderr are
 * the program's stdio channel or, for a component started without one, the
 * kernel log (stdout and stderr unbuffered there: one printf, one log
 * write). POSIX's additions (fdopen, fileno, getline, ...) are libcompat's
 * (docs/libs/LIBCOMPAT.md). */
#ifndef _STDIO_H
#define _STDIO_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdarg.h>
#include <stddef.h>

typedef struct libc_file FILE;
typedef long fpos_t;

#define EOF          (-1)
#define BUFSIZ       4096
#define FILENAME_MAX 256
#define FOPEN_MAX    64
#define _IOFBF       0
#define _IOLBF       1
#define _IONBF       2
#define SEEK_SET     0
#define SEEK_CUR     1
#define SEEK_END     2

/* A library exports no variables (docs/libs/LIBRARIES.md L5). */
FILE *__libc_stdfile(int fd);
#define stdin  (__libc_stdfile(0))
#define stdout (__libc_stdfile(1))
#define stderr (__libc_stdfile(2))

FILE *fopen(const char *path, const char *mode);
FILE *freopen(const char *path, const char *mode, FILE *f);
int fclose(FILE *f);
int fflush(FILE *f);
size_t fread(void *buf, size_t size, size_t n, FILE *f);
size_t fwrite(const void *buf, size_t size, size_t n, FILE *f);
int fgetc(FILE *f);
int getc(FILE *f);
int getchar(void);
char *fgets(char *s, int n, FILE *f);
int ungetc(int c, FILE *f);
int fputc(int c, FILE *f);
int putc(int c, FILE *f);
int putchar(int c);
int fputs(const char *s, FILE *f);
int puts(const char *s);
int fseek(FILE *f, long offset, int whence);
long ftell(FILE *f);
void rewind(FILE *f);
int fgetpos(FILE *f, fpos_t *pos);
int fsetpos(FILE *f, const fpos_t *pos);
int feof(FILE *f);
int ferror(FILE *f);
void clearerr(FILE *f);
int setvbuf(FILE *f, char *buf, int mode, size_t size);
void setbuf(FILE *f, char *buf);
void perror(const char *s);
int remove(const char *path);
int rename(const char *from, const char *to);

int printf(const char *fmt, ...) __attribute__((__format__(__printf__, 1, 2)));
int fprintf(FILE *f, const char *fmt, ...) __attribute__((__format__(__printf__, 2, 3)));
int sprintf(char *buf, const char *fmt, ...) __attribute__((__format__(__printf__, 2, 3)));
int snprintf(char *buf, size_t size, const char *fmt, ...) __attribute__((__format__(__printf__, 3, 4)));
int vprintf(const char *fmt, va_list ap);
int vfprintf(FILE *f, const char *fmt, va_list ap);
int vsprintf(char *buf, const char *fmt, va_list ap);
int vsnprintf(char *buf, size_t size, const char *fmt, va_list ap);

int sscanf(const char *s, const char *fmt, ...);
int vsscanf(const char *s, const char *fmt, va_list ap);

#ifdef __cplusplus
}
#endif

#endif
