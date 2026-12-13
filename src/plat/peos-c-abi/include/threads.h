/* libc (docs/libs/LIBC.md 8): <threads.h>, C11 threads over the native threads
 * and locks (os.h: os_thread_spawn, os_mutex, os_rmutex, os_cond, os_once;
 * docs/kernel/SMP.md 4). Every type starts zero. libcompat's <pthread.h> is a
 * wrapper over these and the native calls. */
#ifndef _THREADS_H
#define _THREADS_H

#ifdef __cplusplus
extern "C" {
#endif

#include <time.h>

#if !defined __cplusplus && (!defined __STDC_VERSION__ || __STDC_VERSION__ < 202311L)
#define thread_local _Thread_local
#endif

enum { thrd_success = 0, thrd_nomem, thrd_timedout, thrd_busy, thrd_error };
enum { mtx_plain = 0, mtx_recursive = 1, mtx_timed = 2 };

typedef unsigned long thrd_t;                 /* the thread's record (threads.c) */
typedef int (*thrd_start_t)(void *);
typedef struct { unsigned int state, type, depth, reserved; unsigned long owner; } mtx_t;
typedef struct { unsigned int seq, waiters; } cnd_t;
typedef unsigned int tss_t;
typedef void (*tss_dtor_t)(void *);
typedef struct { unsigned int state; } once_flag;
#define ONCE_FLAG_INIT { 0 }
#define TSS_DTOR_ITERATIONS 4

int thrd_create(thrd_t *t, thrd_start_t fn, void *arg);
int thrd_join(thrd_t t, int *res);
int thrd_detach(thrd_t t);
thrd_t thrd_current(void);
int thrd_equal(thrd_t a, thrd_t b);
void thrd_exit(int res) __attribute__((__noreturn__));
int thrd_sleep(const struct timespec *duration, struct timespec *remaining);
void thrd_yield(void);

int mtx_init(mtx_t *m, int type);
void mtx_destroy(mtx_t *m);
int mtx_lock(mtx_t *m);
int mtx_trylock(mtx_t *m);
int mtx_timedlock(mtx_t *__restrict m, const struct timespec *__restrict abstime);
int mtx_unlock(mtx_t *m);

int cnd_init(cnd_t *c);
void cnd_destroy(cnd_t *c);
int cnd_signal(cnd_t *c);
int cnd_broadcast(cnd_t *c);
int cnd_wait(cnd_t *c, mtx_t *m);
int cnd_timedwait(cnd_t *__restrict c, mtx_t *__restrict m, const struct timespec *__restrict abstime);

int tss_create(tss_t *k, tss_dtor_t dtor);
void tss_delete(tss_t k);
void *tss_get(tss_t k);
int tss_set(tss_t k, void *v);

void call_once(once_flag *o, void (*fn)(void));

#ifdef __cplusplus
}
#endif

#endif
