/* libcompat (docs/libs/LIBCOMPAT.md): <sched.h>, sched_yield alone: libc's
 * os_thread_yield (phase TH). No scheduling policies or affinity: the
 * kernel places threads (docs/kernel/SMP.md 4.6). pthread.h declares it too, as
 * glibc's does by including this, for a tree whose -Ikernel/include has
 * a sched.h of its own before libcompat's -isystem. */
#ifndef _SCHED_H
#define _SCHED_H

#ifdef __cplusplus
extern "C" {
#endif

int sched_yield(void);

#ifdef __cplusplus
}
#endif

#endif
