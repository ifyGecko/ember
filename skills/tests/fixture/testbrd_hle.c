/*
 * testbrd_hle.c - firmware functions replaced by native code (PC hooks). Each entry is a
 * place where the emulation does NOT behave like the hardware: keep the list short, cite
 * the function and the iteration that justified it.
 *
 *   0x800001c0 puts_  -> returns at once (iter-07: example only)
 *   system call 1     -> adds a0 to a total and returns it (example only, -o calls=1)
 */
#include <string.h>

#include "testbrd_hle.h"
#include "uam/calls.h"

static const uam_regdesc *reg(uam_cpu *cpu, const char *name)
{
    for (size_t i = 0; i < cpu->isa->n_regs; i++)
        if (strcmp(cpu->isa->regs[i].name, name) == 0)
            return &cpu->isa->regs[i];
    return NULL;
}

/* Emulate "return v": result register, then jump to the return address. Hook a
 * function's first instruction (never a delay slot). */
static void hle_return(uam_cpu *cpu, uint64_t v)
{
    const uam_regdesc *ret = reg(cpu, "v0"), *ra = reg(cpu, "ra");   /* RISC-V: "a0", "ra" */
    uam_cpu_reg_write(cpu, ret->offset, ret->width, v);
    cpu->pc = uam_cpu_reg_read(cpu, ra->offset, ra->width);
}

static uam_hook_action skip_puts(void *ctx, uam_cpu *cpu, uint64_t pc)
{
    (void)ctx;
    (void)pc;
    hle_return(cpu, 0);
    return UAM_HOOK_CONTINUE;
}

/* The guest's system calls, by the number its software puts in v0 (r2 to the debugger's names). */
static uam_call_verdict sys_call(void *ctx, uam_hart *h, uam_call *c)
{
    testbrd_sys *s = ctx;                          /* the board's: state, so saved */
    uint64_t number, arg;
    uam_hart_reg_read(h, "r2", &number);
    if (number != 1)
        return UAM_CALL_DECLINED;                  /* nothing changed: the guest's own vector */
    uam_hart_reg_read(h, "r4", &arg);
    s->total += (uint32_t)arg;
    uam_hart_reg_write(h, "r2", s->total);
    (void)c;                                       /* c->number is the instruction's code field */
    return UAM_CALL_ANSWERED;                      /* on behind the syscall */
}

static void sys_save(void *ctx, uam_state_writer *w)
{
    uam_state_put_u32(w, ((testbrd_sys *)ctx)->total);
}

static void sys_restore(void *ctx, uam_state_reader *r)
{
    ((testbrd_sys *)ctx)->total = uam_state_get_u32(r);
}

uam_status testbrd_hle_install(uam_machine *m, const uam_board_config *cfg, testbrd_sys *s)
{
    if (uam_board_config_option(cfg, "calls")) {
        uam_instrument *i = uam_calls_create(m, "sys0", NULL, &(uam_calls_config){
            .fn = sys_call, .ctx = s, .save = sys_save, .restore = sys_restore });
        if (!i || uam_instrument_save_as(i, "sys0") != UAM_OK)
            return UAM_ERR_INVALID;
    }
    if (!uam_board_config_option(cfg, "hle"))       /* opt-in while it is being evaluated */
        return UAM_OK;
    /* It replaces guest behaviour: the board's altering hook, on every processor (NULL). */
    uam_instrument *hle = uam_hook_create(m, "hle", NULL);
    return hle ? uam_hook_add(hle, 0x800001c0, skip_puts, NULL) : UAM_ERR_INVALID;
}
