/* libcompat (docs/libs/LIBCOMPAT.md): <fcntl.h>. Linux's flag values. O_BINARY is 0 (there is
 * no text mode); there are no permissions, so open's mode is ignored. */
#ifndef _FCNTL_H
#define _FCNTL_H

#ifdef __cplusplus
extern "C" {
#endif

#include <sys/types.h>

#define O_RDONLY     0x0000
#define O_WRONLY     0x0001
#define O_RDWR       0x0002
#define O_ACCMODE    0x0003
#define O_CREAT      0x0040
#define O_EXCL       0x0080
#define O_NOCTTY     0x0100
#define O_TRUNC      0x0200
#define O_APPEND     0x0400
#define O_NONBLOCK   0x0800
#define O_DIRECTORY  0x10000
#define O_CLOEXEC    0x80000
#define O_BINARY     0
#define O_TEXT       0


int open(const char *path, int flags, ...);
int creat(const char *path, mode_t mode);

#ifdef __cplusplus
}
#endif

#endif
