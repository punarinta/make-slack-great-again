/* libcompat (docs/libs/LIBCOMPAT.md): <pthread.h>, POSIX threads as thin wrappers
 * over libc's C11 threads (threads.h, os_thrd_create) and the native locks
 * (os.h: os_mutex, os_cond, os_once; phase SMP2, docs/kernel/SMP.md 4; phase TH:
 * os_rwlock, os_barrier, os_spin, os_thread_yield, os_thread_set_name); keys are
 * libc's tss. Every type starts zero, so the static initializers are zeros.
 * No cancellation, signals, scheduling parameters or process-shared objects
 * (a futex is the Space's). */
#ifndef _PTHREAD_H
#define _PTHREAD_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <time.h>

typedef unsigned long pthread_t;       /* the thread's record (pthread.c) */

typedef struct { size_t stacksize; int detached; } pthread_attr_t;
#define PTHREAD_CREATE_JOINABLE 0
#define PTHREAD_CREATE_DETACHED 1
#define PTHREAD_STACK_MIN       16384

typedef struct { uint32_t state, type, depth, reserved; uint64_t owner; } pthread_mutex_t;
typedef struct { int type; } pthread_mutexattr_t;
#define PTHREAD_MUTEX_NORMAL     0
#define PTHREAD_MUTEX_RECURSIVE  1
#define PTHREAD_MUTEX_ERRORCHECK 2
#define PTHREAD_MUTEX_DEFAULT    PTHREAD_MUTEX_NORMAL
#define PTHREAD_MUTEX_INITIALIZER { 0, 0, 0, 0, 0 }
#define PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP { 0, PTHREAD_MUTEX_RECURSIVE, 0, 0, 0 }

typedef struct { uint32_t seq, waiters; int clock, reserved; } pthread_cond_t;
typedef struct { int clock; } pthread_condattr_t;
#define PTHREAD_COND_INITIALIZER { 0, 0, 0, 0 }

typedef struct { uint32_t state; } pthread_once_t;
#define PTHREAD_ONCE_INIT { 0 }

typedef unsigned pthread_key_t;
#define PTHREAD_KEYS_MAX 64            /* libc's tss keys */
#define PTHREAD_DESTRUCTOR_ITERATIONS 4

/* Phase TH: libc's struct os_rwlock, os_barrier and os_spin (os.h) */
typedef struct { uint32_t state, writers_waiting, wseq; } pthread_rwlock_t;
typedef struct { int unused; } pthread_rwlockattr_t;
#define PTHREAD_RWLOCK_INITIALIZER { 0, 0, 0 }

typedef struct { uint32_t count, waiting, round; } pthread_barrier_t;
typedef struct { int unused; } pthread_barrierattr_t;
#define PTHREAD_BARRIER_SERIAL_THREAD (-1)

typedef volatile uint32_t pthread_spinlock_t;

int pthread_create(pthread_t *t, const pthread_attr_t *attr, void *(*fn)(void *), void *arg);
int pthread_join(pthread_t t, void **ret);
int pthread_detach(pthread_t t);
void pthread_exit(void *ret) __attribute__((noreturn));
pthread_t pthread_self(void);
int pthread_equal(pthread_t a, pthread_t b);

int pthread_attr_init(pthread_attr_t *a);
int pthread_attr_destroy(pthread_attr_t *a);
int pthread_attr_setstacksize(pthread_attr_t *a, size_t size);
int pthread_attr_getstacksize(const pthread_attr_t *a, size_t *size);
int pthread_attr_setdetachstate(pthread_attr_t *a, int state);
int pthread_attr_getdetachstate(const pthread_attr_t *a, int *state);

int pthread_mutex_init(pthread_mutex_t *m, const pthread_mutexattr_t *attr);
int pthread_mutex_destroy(pthread_mutex_t *m);
int pthread_mutex_lock(pthread_mutex_t *m);
int pthread_mutex_trylock(pthread_mutex_t *m);
int pthread_mutex_timedlock(pthread_mutex_t *m, const struct timespec *abstime);
int pthread_mutex_unlock(pthread_mutex_t *m);
int pthread_mutexattr_init(pthread_mutexattr_t *a);
int pthread_mutexattr_destroy(pthread_mutexattr_t *a);
int pthread_mutexattr_settype(pthread_mutexattr_t *a, int type);
int pthread_mutexattr_gettype(const pthread_mutexattr_t *a, int *type);

int pthread_cond_init(pthread_cond_t *c, const pthread_condattr_t *attr);
int pthread_cond_destroy(pthread_cond_t *c);
int pthread_cond_wait(pthread_cond_t *c, pthread_mutex_t *m);
int pthread_cond_timedwait(pthread_cond_t *c, pthread_mutex_t *m, const struct timespec *abstime);
int pthread_cond_signal(pthread_cond_t *c);
int pthread_cond_broadcast(pthread_cond_t *c);
int pthread_condattr_init(pthread_condattr_t *a);
int pthread_condattr_destroy(pthread_condattr_t *a);
int pthread_condattr_setclock(pthread_condattr_t *a, clockid_t clock);
int pthread_condattr_getclock(const pthread_condattr_t *a, clockid_t *clock);

int pthread_once(pthread_once_t *o, void (*fn)(void));

int pthread_key_create(pthread_key_t *k, void (*destructor)(void *));
int pthread_key_delete(pthread_key_t k);
void *pthread_getspecific(pthread_key_t k);
int pthread_setspecific(pthread_key_t k, const void *v);

int pthread_rwlock_init(pthread_rwlock_t *l, const pthread_rwlockattr_t *attr);
int pthread_rwlock_destroy(pthread_rwlock_t *l);
int pthread_rwlock_rdlock(pthread_rwlock_t *l);
int pthread_rwlock_tryrdlock(pthread_rwlock_t *l);
int pthread_rwlock_timedrdlock(pthread_rwlock_t *l, const struct timespec *abstime);
int pthread_rwlock_wrlock(pthread_rwlock_t *l);
int pthread_rwlock_trywrlock(pthread_rwlock_t *l);
int pthread_rwlock_timedwrlock(pthread_rwlock_t *l, const struct timespec *abstime);
int pthread_rwlock_unlock(pthread_rwlock_t *l);

int pthread_barrier_init(pthread_barrier_t *b, const pthread_barrierattr_t *attr, unsigned count);
int pthread_barrier_destroy(pthread_barrier_t *b);
int pthread_barrier_wait(pthread_barrier_t *b);

int pthread_spin_init(pthread_spinlock_t *s, int pshared);
int pthread_spin_destroy(pthread_spinlock_t *s);
int pthread_spin_lock(pthread_spinlock_t *s);
int pthread_spin_trylock(pthread_spinlock_t *s);
int pthread_spin_unlock(pthread_spinlock_t *s);

/* Phase TH (docs/kernel/SMP.md 4.6.5): libc's os_thread_yield (also in <sched.h>,
 * which glibc's pthread.h includes), a thread's name (1-23 bytes of
 * printable ASCII, shown where the system shows threads: ERANGE longer,
 * EINVAL refused) */
int sched_yield(void);
int pthread_setname_np(pthread_t t, const char *name);

#ifdef __cplusplus
}
#endif

#endif
