/*
 * hostwait.h - The host's side of waiting between threads, internal to the library: a
 * word to sleep on until another thread changes it, the processors online, a pause for a
 * spinning loop and a monotonic clock in nanoseconds (REDESIGN 22.3; the threaded runner,
 * threaded_runner.c, is its one user).
 *
 * uam_hostwait_wait(word, seen) sleeps while *word still holds `seen` (it may return early,
 * spuriously, or on a signal: the caller looks again); uam_hostwait_wake(word) wakes every
 * thread asleep on it. A waker changes the word first (an atomic store or add), then wakes.
 * On Linux the two are the futex's wait and wake (no lock, a system call only to sleep or to
 * wake a sleeper); elsewhere a mutex and condition variable picked by the word's address,
 * the wait bounded to a millisecond so that a change made where no lock may be taken (a
 * signal handler: uam_hostwait_wake_signal_safe) is seen within one.
 *
 * The asymmetric fence: where one side of a store-then-load pair between two threads runs
 * often and the other seldom, the frequent side needs only a compiler barrier
 * (uam_host_fence_light) when the seldom side issues uam_host_fence_heavy, which makes
 * every thread of the process that runs pass a full memory barrier (Linux: the
 * membarrier system call, private expedited). uam_host_fence_asym() says whether the host
 * has it (registering the process the first time); where it does not, both fences are a
 * full fence. Safe in a signal handler.
 */
#ifndef UAM_HOSTWAIT_H
#define UAM_HOSTWAIT_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

void     uam_hostwait_wait(_Atomic uint32_t *word, uint32_t seen);
void     uam_hostwait_wake(_Atomic uint32_t *word);
/* A wake that is safe in a signal handler: on Linux the same; elsewhere no wake (the
 * sleeper's bounded wait sees the word changed). */
void     uam_hostwait_wake_signal_safe(_Atomic uint32_t *word);
/* The processors online (at least 1). */
unsigned uam_host_processors(void);
/* A monotonic clock, in nanoseconds. */
uint64_t uam_host_now_ns(void);

bool     uam_host_fence_asym(void);
void     uam_host_fence_heavy(bool asym);
static inline void uam_host_fence_light(bool asym)
{
    if (asym)
        atomic_signal_fence(memory_order_seq_cst);
    else
        atomic_thread_fence(memory_order_seq_cst);
}

/* One pause of a spinning loop: a hint to the processor that the thread spins. */
static inline void uam_host_pause(void)
{
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    __asm__ __volatile__("yield" ::: "memory");
#else
    atomic_signal_fence(memory_order_seq_cst);
#endif
}

#endif /* UAM_HOSTWAIT_H */
