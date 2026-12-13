/* libcompat (docs/libs/LIBCOMPAT.md): <sys/random.h>. getrandom fills from the CPU (RDSEED,
 * else RDRAND); without either it fails with ENOSYS rather than return
 * guessable bytes. */
#ifndef _SYS_RANDOM_H
#define _SYS_RANDOM_H

#ifdef __cplusplus
extern "C" {
#endif

#include <sys/types.h>

#define GRND_NONBLOCK 1
#define GRND_RANDOM   2

ssize_t getrandom(void *buf, size_t n, unsigned flags);
int getentropy(void *buf, size_t n);

#ifdef __cplusplus
}
#endif

#endif
