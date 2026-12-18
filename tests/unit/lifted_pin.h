/*
 * lifted_pin.h - A pin test's cases through lifted code (REDESIGN 20.12): each case's
 * instruction is put in guest memory, followed by an instruction that stops (one that
 * raises an exception: x86 UD2, MIPS BREAK, PowerPC trap, Xtensa ILL), and run from its
 * first byte on the machine, on the interpreter or on the JIT, so that it goes through the
 * lifter, the optimiser and the backend as a guest's code does. An exception observer
 * stops the run at the first exception without delivering it: at the stop instruction
 * the case's instruction completed (LP_DONE); at the case's instruction it raised one
 * (LP_FAULT, the exception in lp->exc); anything else is LP_OTHER.
 *
 * Each distinct encoding is placed once, in a code area the test names, and run again
 * from there by later cases with the same encoding (its translation found in the cache);
 * when the area is full it starts over, and the hart's translations are dropped.
 *
 *   lp_init(l, m, phys, size, voff)   the code area [phys, phys + size), run at
 *                                     virtual address phys + voff; adds the observer
 *   lp_place(l, code, n, stop, sn)    the virtual address of `code` followed by `stop`
 *   lp_run(l, pc, end)                run from pc; end is where the stop instruction is
 */
#ifndef LIFTED_PIN_H
#define LIFTED_PIN_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/machine_core.h"

enum { LP_DONE, LP_FAULT, LP_OTHER };

typedef struct lp_slot {
    uint8_t *key;           /* the bytes placed (code and stop); NULL: empty */
    unsigned len;
    uint64_t addr;          /* virtual */
} lp_slot;

typedef struct lp_ctx {
    uam_machine  *m;
    uint64_t      phys, size, used, voff;
    lp_slot      *tab;
    unsigned      cap, n;
    uam_exception exc;
    unsigned      n_exc;
} lp_ctx;

static uam_hook_action lp_exc_hook(void *ctx, uam_cpu *cpu, const uam_exception *e)
{
    lp_ctx *l = ctx;
    (void)cpu;
    l->exc = *e;
    l->n_exc++;
    return UAM_HOOK_STOP;
}

static inline void lp_init(lp_ctx *l, uam_machine *m, uint64_t phys, uint64_t size, uint64_t voff)
{
    memset(l, 0, sizeof *l);
    l->m = m;
    l->phys = phys;
    l->size = size;
    l->voff = voff;
    l->cap = 1u << 16;
    l->tab = calloc(l->cap, sizeof *l->tab);
    if (!l->tab || uam_machine_add_exc_hook(m, lp_exc_hook, l) < 0) {
        fprintf(stderr, "lifted: out of memory\n");
        exit(1);
    }
}

static inline void lp_clear(lp_ctx *l)
{
    for (unsigned i = 0; i < l->cap; i++) {
        free(l->tab[i].key);
        l->tab[i].key = NULL;
    }
    l->n = 0;
    l->used = 0;
}

static inline void lp_fini(lp_ctx *l)
{
    lp_clear(l);
    free(l->tab);
    l->tab = NULL;
}

static inline uint64_t lp_place(lp_ctx *l, const uint8_t *code, unsigned n, const uint8_t *stop,
                                unsigned sn)
{
    uint8_t key[256];
    const unsigned len = n + sn;
    if (len > sizeof key) {
        fprintf(stderr, "lifted: %u bytes of code\n", len);
        exit(1);
    }
    memcpy(key, code, n);
    memcpy(key + n, stop, sn);
    uint64_t h = UINT64_C(0xCBF29CE484222325);
    for (unsigned i = 0; i < len; i++) {
        h ^= key[i];
        h *= UINT64_C(0x100000001B3);
    }
    unsigned i = (unsigned)(h ^ (h >> 32)) & (l->cap - 1);
    while (l->tab[i].key) {
        if (l->tab[i].len == len && !memcmp(l->tab[i].key, key, len))
            return l->tab[i].addr;
        i = (i + 1) & (l->cap - 1);
    }
    const uint64_t at = (l->used + 7) & ~UINT64_C(7);
    if (at + len > l->size || l->n + 1 > l->cap / 2) {   /* full: start over */
        lp_clear(l);
        uam_hart_flush(uam_machine_hart(l->m, 0));
        return lp_place(l, code, n, stop, sn);
    }
    if (uam_bus_load_bytes(uam_machine_bus(l->m), l->phys + at, key, len) != UAM_OK) {
        fprintf(stderr, "lifted: cannot place code at 0x%llx\n", (unsigned long long)(l->phys + at));
        exit(1);
    }
    l->used = at + len;
    l->tab[i].key = malloc(len);
    if (!l->tab[i].key) {
        fprintf(stderr, "lifted: out of memory\n");
        exit(1);
    }
    memcpy(l->tab[i].key, key, len);
    l->tab[i].len = len;
    l->tab[i].addr = l->phys + at + l->voff;
    l->n++;
    return l->tab[i].addr;
}

/* Run from pc until the first exception (at most 1024 instructions). */
static inline int lp_run(lp_ctx *l, uint64_t pc, uint64_t end)
{
    uam_cpu *cpu = uam_machine_cpu(l->m, 0);
    cpu->pc = pc;
    l->n_exc = 0;
    uam_stop_reason r = uam_machine_run(l->m, 1024);
    if (r != UAM_STOP_EXC_HOOK || l->n_exc != 1)
        return LP_OTHER;
    if (l->exc.pc == end && cpu->pc == end)
        return LP_DONE;
    if (l->exc.pc == pc && cpu->pc == pc)
        return LP_FAULT;
    return LP_OTHER;
}

/* Did the runs go where they were meant to: on the interpreter no native block, on the JIT
 * every block compiled and run natively? Prints the counts; false if not. */
static inline bool lp_backend_held(lp_ctx *l, int jit)
{
    uam_exec_stats s;
    uam_machine_get_stats(l->m, &s);
    printf("lifted: %llu blocks translated, %llu executed, %llu native, %llu interpreted\n",
           (unsigned long long)s.blocks_translated, (unsigned long long)s.blocks_executed,
           (unsigned long long)s.blocks_native, (unsigned long long)s.blocks_interp);
    if (jit)
        return s.blocks_translated > 0 && s.blocks_interp == 0 && s.blocks_native == s.blocks_executed;
    return s.blocks_translated > 0 && s.blocks_native == 0;
}

/* "interp" or "jit": the backend a lifted run uses (-1: neither). */
static inline int lp_backend(const char *s)
{
    return !strcmp(s, "interp") ? 0 : !strcmp(s, "jit") ? 1 : -1;
}

#endif /* LIFTED_PIN_H */
