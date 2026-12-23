/*
 * hot.h - The run's hot path, placed together in the executable (core-private).
 *
 * UAM_HOT(key) before a function's definition: a function a busy guest goes through for
 * most blocks, exits, memory slow paths, sysreg accesses or exceptions (the run loop, the
 * JIT's entry, bridges and linking, the translation cache, the bus's slow paths, the
 * scheduler's next deadline, an ISA's translation and exception code, the interpreter's
 * cycle form). Every such
 * function goes to a section of its own key, and the linker places those sections
 * together, ordered by key, ahead of the rest of the code (the default ELF link script
 * sorts .text.sorted.*), so that:
 *
 *   - they lie together, a few pages that stay in the caches together, and
 *   - their layout is theirs: it changes only with them, not with whatever the link puts
 *     between them (an object added to a module, a function grown in another file).
 *
 * Without it the hot functions of the executor, the bus and an ISA lay in four objects
 * far apart, in an order the archive's member extraction decides, and code added anywhere
 * between them moved them against each other: an OS guest that leaves native code often
 * (a software-refilled TLB) ran up to 3 % slower or faster from one build to the next
 * with every function it runs byte for byte the same. Grouped, moving the whole group
 * within the executable changes that time by about 1 % at most.
 *
 * The key orders the groups (two digits, then a name: "10_run" before "20_cpu"); within
 * one key, a file's functions keep their order. Such a function is not split into hot and
 * cold parts by the compiler (a function of a named section is not). Keep the list to
 * what a profile shows: a function here that the run does not go through only takes room
 * from those it does.
 *
 * On hosts whose executables are not ELF (Mach-O) it does nothing.
 */
#ifndef UAM_HOT_H
#define UAM_HOT_H

#if defined(__ELF__) && defined(__GNUC__)
#define UAM_HOT(key) __attribute__((section(".text.sorted.uam_hot." key)))
#else
#define UAM_HOT(key)
#endif

#endif /* UAM_HOT_H */
