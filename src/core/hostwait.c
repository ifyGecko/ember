/*
 * hostwait.c - Waiting between threads on the host (hostwait.h): the futex on Linux, a
 * mutex and condition variable elsewhere.
 */
#include <time.h>
#include <unistd.h>

#include "uam/hostwait.h"

#if defined(__linux__)
#include <linux/futex.h>
#include <linux/membarrier.h>
#include <sys/syscall.h>

/* 0: not asked yet, 1: available and registered, 2: not available */
static _Atomic int fence_state;

bool uam_host_fence_asym(void)
{
    int s = atomic_load_explicit(&fence_state, memory_order_acquire);
    if (!s) {
        const long q = syscall(SYS_membarrier, MEMBARRIER_CMD_QUERY, 0, 0);
        s = q > 0 && (q & MEMBARRIER_CMD_PRIVATE_EXPEDITED)
                    && syscall(SYS_membarrier, MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED, 0, 0) == 0
            ? 1 : 2;
        atomic_store_explicit(&fence_state, s, memory_order_release);
    }
    return s == 1;
}

void uam_host_fence_heavy(bool asym)
{
    if (!asym || syscall(SYS_membarrier, MEMBARRIER_CMD_PRIVATE_EXPEDITED, 0, 0) != 0)
        atomic_thread_fence(memory_order_seq_cst);   /* (asym is false where it fails) */
}

void uam_hostwait_wait(_Atomic uint32_t *word, uint32_t seen)
{
    syscall(SYS_futex, (uint32_t *)word, FUTEX_WAIT_PRIVATE, seen, NULL, NULL, 0);
}

void uam_hostwait_wake(_Atomic uint32_t *word)
{
    syscall(SYS_futex, (uint32_t *)word, FUTEX_WAKE_PRIVATE, 0x7fffffff, NULL, NULL, 0);
}

void uam_hostwait_wake_signal_safe(_Atomic uint32_t *word)
{
    uam_hostwait_wake(word);
}

#else
#include <pthread.h>

bool uam_host_fence_asym(void)
{
    return false;
}

void uam_host_fence_heavy(bool asym)
{
    (void)asym;
    atomic_thread_fence(memory_order_seq_cst);
}

/* A lock and a condition per stripe, the stripe picked by the word's address. */
#define STRIPES 64u
static struct stripe {
    pthread_mutex_t mu;
    pthread_cond_t  cv;
} stripes[STRIPES];
static pthread_once_t stripes_once = PTHREAD_ONCE_INIT;

static void stripes_init(void)
{
    for (unsigned i = 0; i < STRIPES; i++) {
        pthread_mutex_init(&stripes[i].mu, NULL);
        pthread_cond_init(&stripes[i].cv, NULL);
    }
}

static struct stripe *stripe_of(const void *word)
{
    pthread_once(&stripes_once, stripes_init);
    return &stripes[((uintptr_t)word >> 6) % STRIPES];
}

void uam_hostwait_wait(_Atomic uint32_t *word, uint32_t seen)
{
    struct stripe *s = stripe_of(word);
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_nsec += 1000000;
    if (until.tv_nsec >= 1000000000) {
        until.tv_sec++;
        until.tv_nsec -= 1000000000;
    }
    pthread_mutex_lock(&s->mu);
    if (atomic_load(word) == seen)
        pthread_cond_timedwait(&s->cv, &s->mu, &until);
    pthread_mutex_unlock(&s->mu);
}

void uam_hostwait_wake(_Atomic uint32_t *word)
{
    struct stripe *s = stripe_of(word);
    pthread_mutex_lock(&s->mu);
    pthread_cond_broadcast(&s->cv);
    pthread_mutex_unlock(&s->mu);
}

void uam_hostwait_wake_signal_safe(_Atomic uint32_t *word)
{
    (void)word;   /* the sleeper's wait is bounded: it sees the word changed */
}
#endif

unsigned uam_host_processors(void)
{
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? (unsigned)n : 1u;
}

uint64_t uam_host_now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}
