/* libcompat (docs/libs/LIBCOMPAT.md): <sys/types.h>. time_t and clock_t are
 * libc's (time.h). */
#ifndef _SYS_TYPES_H
#define _SYS_TYPES_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stddef.h>

#ifndef __libc_time_t_defined
#define __libc_time_t_defined
typedef long time_t;
typedef long clock_t;
#endif

typedef long ssize_t;
typedef long off_t;
typedef long suseconds_t;
typedef unsigned int mode_t;
typedef int pid_t;
typedef unsigned int uid_t;
typedef unsigned int gid_t;
typedef unsigned long dev_t;
typedef unsigned long ino_t;
typedef unsigned long nlink_t;
typedef long blksize_t;
typedef long blkcnt_t;
typedef int clockid_t;

#ifdef __cplusplus
}
#endif

#endif
