/*
 * spu_system.c - The SPU's system side and the uam_isa descriptor: the model, reset, run
 * control (start, stop, status), the exceptions, the debugger view and snapshots.
 *
 * References are to the SPU ISA, Version 1.2, and the CBEA, Version 1.02 (uam/isa/spu.h).
 *
 * A stopped hart is one that waits (cpu->waiting) with `running` false, for which
 * irq_wakeup says no until uam_spu_run: the run loop needs to know nothing of it, and a
 * snapshot has both. So does one that waits for a channel (spu_chan.c), with `running` true.
 *
 * The one interrupt (ISA 12) is taken between instructions while the count of channel 0 is
 * not 0 and interrupts are enabled. What can make that so requests an exit: a change of the
 * enable bit here, one of the events in spu_channels_update. A hart that waits for a channel
 * is interrupted before the instruction that waits: SRR0 is its address.
 *
 * In single-step mode (CBEA 16.1) a block is one instruction and begins by noting that
 * (SPU_SYS_STEP); spu_irq_take, asked behind it, stops the hart instead of looking for an
 * interrupt. Other code is lifted for this mode, so cpu->code_key tells the two apart.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "spu.h"
#include "uam/machine.h"

/* ---- the model ------------------------------------------------------------------- */

const uam_spu_config uam_spu_base = {
    .name = "spu-base", .ls_size = 256u << 10, .dec_div = 1, .inbox = 4, .outbox = 1, .outbox_intr = 1,
};

uam_status uam_spu_configure(uam_hart *hart, const uam_spu_config *cfg)
{
    uam_cpu *cpu = spu_cpu(hart);
    if (!cpu || !cfg || cfg->ls_size < UINT32_C(4) << 10 || cfg->ls_size > UINT32_C(2) << 30
        || (cfg->ls_size & (cfg->ls_size - 1)) || (cfg->options & ~UAM_SPU_OPT_DFCMP)
        || cfg->inbox > UAM_SPU_MAILBOX_MAX || cfg->outbox > UAM_SPU_MAILBOX_MAX
        || cfg->outbox_intr > UAM_SPU_MAILBOX_MAX
        || (cfg->signal_or & ~(UAM_SPU_SIGNAL_OR_1 | UAM_SPU_SIGNAL_OR_2)))
        return UAM_ERR_INVALID;
    uam_status model = uam_cpu_model_check(cpu, "uam_spu_configure");
    if (model != UAM_OK)
        return model;
    uam_spu_config *c = &spu_st(cpu)->cfg;
    *c = *cfg;
    if (!c->dec_div)
        c->dec_div = uam_spu_base.dec_div;
    if (!c->inbox)
        c->inbox = uam_spu_base.inbox;
    if (!c->outbox)
        c->outbox = uam_spu_base.outbox;
    if (!c->outbox_intr)
        c->outbox_intr = uam_spu_base.outbox_intr;
    return UAM_OK;
}

const uam_spu_config *uam_spu_config_of(uam_hart *hart)
{
    uam_cpu *cpu = spu_cpu(hart);
    return cpu ? &spu_st(cpu)->cfg : NULL;
}

/* ---- run control (CBEA 8.5) --------------------------------------------------------- */

static bool waits(const uam_cpu *cpu, const spu_state *s) { return s->running && cpu->waiting && s->ch.stalled; }

/* Stop the hart for the reasons `why`. The caller leaves in cpu->pc where it continues, or
 * the instruction that is under way does. */
static void stop(uam_cpu *cpu, uint32_t why)
{
    spu_state *s = spu_st(cpu);
    s->why = why | (s->stepped ? UAM_SPU_STATUS_STEPPED : 0) | (waits(cpu, s) ? UAM_SPU_STATUS_WAITING : 0);
    s->running = false;
    s->stepped = false;
    s->ch.stalled = false;
    cpu->waiting = true;
    spu_channels_update(cpu);
    uam_cpu_request_exit(cpu);
    if (uam_port_joined(&s->stopped.ref)) {
        s->stopping = true;
        uam_port_call_notify(&s->stopped, s->why);
        s->stopping = false;
    }
}

static void set_stepping(uam_cpu *cpu, bool on)
{
    spu_st(cpu)->stepping = on;
    cpu->code_key = on;
}

void spu_note_changed(uam_hart *hart)
{
    uam_machine *m = uam_brick_machine(uam_hart_brick(hart));
    if (m)
        uam_machine_note_changed(m);
}

uam_status uam_spu_run(uam_hart *hart, uint32_t npc)
{
    uam_cpu *cpu = spu_cpu(hart);
    if (!cpu || spu_st(cpu)->running || spu_st(cpu)->stopping)
        return UAM_ERR_INVALID;
    spu_state *s = spu_st(cpu);
    s->running = true;
    s->why = 0;
    s->int_enable = npc & 1;
    cpu->pc = spu_pc(s, npc);
    cpu->waiting = false;
    s->ch.stalled = false;
    set_stepping(cpu, s->step_mode);
    spu_channels_update(cpu);
    uam_cpu_request_exit(cpu);
    spu_note_changed(hart);
    return UAM_OK;
}

void uam_spu_request_stop(uam_hart *hart)
{
    uam_cpu *cpu = spu_cpu(hart);
    if (!cpu || !spu_st(cpu)->running)
        return;
    stop(cpu, 0);
    spu_note_changed(hart);
}

uint32_t uam_spu_status(uam_hart *hart)
{
    uam_cpu *cpu = spu_cpu(hart);
    if (!cpu)
        return 0;
    const spu_state *s = spu_st(cpu);
    return !s->running ? s->why : UAM_SPU_STATUS_RUNNING | (waits(cpu, s) ? UAM_SPU_STATUS_WAITING : 0);
}

void uam_spu_set_single_step(uam_hart *hart, bool on)
{
    uam_cpu *cpu = spu_cpu(hart);
    if (!cpu)
        return;
    spu_st(cpu)->step_mode = on;
    spu_note_changed(hart);
}

uint32_t uam_spu_next_pc(uam_hart *hart)
{
    uam_cpu *cpu = spu_cpu(hart);
    return cpu ? spu_pc(spu_st(cpu), cpu->pc) | spu_st(cpu)->int_enable : 0;
}

/* ---- system registers, exceptions, interrupts ----------------------------------------- */

static uam_status spu_sysreg_read(uam_cpu *cpu, uint32_t id, uint64_t *val)
{
    if (id == SPU_SYS_EVENT) {
        spu_channels_update(cpu);   /* the decrementer event as of this instruction */
        *val = spu_st(cpu)->ch.event_count;
        return UAM_OK;
    }
    if (id != SPU_SYS_SRR0)
        return UAM_ERR_ILLEGAL;
    *val = spu_pc(spu_st(cpu), spu_st(cpu)->srr0);   /* wrch writes all of its bits */
    return UAM_OK;
}

static uam_status spu_sysreg_write(uam_cpu *cpu, uint32_t id, uint64_t val)
{
    switch (id) {
    case SPU_SYS_STOP:   /* the pc as the WAIT behind it sets it, for who is told */
        cpu->pc = val >> 32;
        stop(cpu, UAM_SPU_STATUS_STOPPED | (uint32_t)val << UAM_SPU_STATUS_CODE_SHIFT);
        return UAM_OK;
    case SPU_SYS_IE:
        spu_st(cpu)->int_enable = val & 1;
        uam_cpu_request_exit(cpu);
        return UAM_OK;
    case SPU_SYS_STEP:
        spu_st(cpu)->stepped = true;
        uam_cpu_request_exit(cpu);
        return UAM_OK;
    default:
        return UAM_ERR_ILLEGAL;
    }
}

/* The SPU has no handler for any of these: it stops. A halt may stop after further
 * instructions (ISA 7); here none runs. */
static void spu_take_exception(uam_cpu *cpu, const uam_exception *e)
{
    cpu->pc = e->pc;
    if (e->kind == UAM_EXC_TRAP && e->cause == UAM_SPU_EXC_HALT) {
        cpu->pc = spu_pc(spu_st(cpu), e->pc + 4);
        stop(cpu, UAM_SPU_STATUS_HALTED);
    } else if (e->kind == UAM_EXC_TRAP) {
        stop(cpu, e->cause == UAM_SPU_EXC_CHANNEL ? UAM_SPU_STATUS_CHANNEL : UAM_SPU_STATUS_INVALID);
    } else {   /* the board maps less than the model's local store */
        uam_log(UAM_LOG_ERROR, "spu", "pc=0x%05llx: %s 0x%05llx, where the local store is not mapped: stopped",
                (unsigned long long)e->pc,
                e->kind == UAM_EXC_FETCH_FAULT ? "fetch at" : e->kind == UAM_EXC_STORE_FAULT ? "store to" : "load from",
                (unsigned long long)e->tval);
        stop(cpu, 0);
    }
}

static bool interrupted(const spu_state *s) { return s->running && s->int_enable && s->ch.event_count; }

static bool spu_irq_take(uam_cpu *cpu)
{
    spu_state *s = spu_st(cpu);
    if (s->running && s->stepped) {
        stop(cpu, 0);
        return false;
    }
    if (!interrupted(s))
        return false;
    s->srr0 = spu_pc(s, cpu->pc);
    s->int_enable = false;
    s->ch.stalled = false;
    cpu->pc = 0;
    return true;
}

static bool spu_irq_wakeup(uam_cpu *cpu)
{
    const spu_state *s = spu_st(cpu);
    return s->running && (interrupted(s) || !spu_channel_stalled(cpu));
}

/* The pc was moved from outside: a wait for a channel was the instruction's it left. */
static void spu_pc_moved(uam_cpu *cpu)
{
    spu_state *s = spu_st(cpu);
    if (s->running && s->ch.stalled) {
        s->ch.stalled = false;
        cpu->waiting = false;
    }
}

/* The hart publishes no input lines. */
static void spu_irq_input(uam_cpu *cpu, unsigned line, int level) { (void)cpu; (void)line; (void)level; }

/* ---- lifecycle ------------------------------------------------------------------------ */

static uam_status spu_init(uam_cpu *cpu)
{
    spu_state *s = calloc(1, sizeof(*s));
    if (!s)
        return UAM_ERR_NOMEM;
    s->cfg = uam_spu_base;
    cpu->isa_state = s;
    spu_channels_init(cpu);
    return UAM_OK;
}

static void spu_fini(uam_cpu *cpu)
{
    free(cpu->isa_state);
    cpu->isa_state = NULL;
}

/* The documents leave the registers undefined: zeros, but for what the model asks for. The
 * ABI's program start (2.5.1) wants a minimal stack at the top of the local store; the back
 * chain there reads 0, its end, where nothing was loaded. */
static void spu_reset(uam_cpu *cpu, uint64_t entry)
{
    spu_state *s = spu_st(cpu);
    memset(cpu->regfile, 0, cpu->regfile_size);
    if (s->cfg.abi_start) {
        uam_cpu_reg_write(cpu, SPU_R_WORD(1, 0), 32, s->cfg.ls_size - 0x30);
        uam_cpu_reg_write(cpu, SPU_R_WORD(1, 1), 32, s->cfg.ls_size - 0x30);
    }
    uam_cpu_reg_write(cpu, SPU_R_WORD(3, 0), 32, s->cfg.args[0]);
    uam_cpu_reg_write(cpu, SPU_R_WORD(4, 0), 32, s->cfg.args[1]);
    s->running = !s->cfg.start_stopped;
    s->why = 0;
    s->srr0 = 0;
    s->int_enable = false;
    s->step_mode = s->stepped = false;
    set_stepping(cpu, false);
    spu_channels_reset(cpu);
    cpu->priv = 0;
    cpu->pc = spu_pc(s, entry);
    cpu->waiting = !s->running;
    cpu->resv.valid = false;
}

/* ---- registers by name ------------------------------------------------------------------ */

/* X(n) for n from 0 to 127 */
#define TEN(X, t) X(t##0) X(t##1) X(t##2) X(t##3) X(t##4) X(t##5) X(t##6) X(t##7) X(t##8) X(t##9)
#define ALL_REGISTERS(X)                                                             \
    TEN(X, ) TEN(X, 1) TEN(X, 2) TEN(X, 3) TEN(X, 4) TEN(X, 5) TEN(X, 6) TEN(X, 7)   \
    TEN(X, 8) TEN(X, 9) TEN(X, 10) TEN(X, 11)                                        \
    X(120) X(121) X(122) X(123) X(124) X(125) X(126) X(127)

static const uam_regdesc spu_regs[] = {
#define X(n) { "r" #n ".hi", SPU_R_HI(n), 64, UAM_REG_GPR }, { "r" #n ".lo", SPU_R_LO(n), 64, UAM_REG_GPR },
    ALL_REGISTERS(X)
#undef X
    { "fpscr.hi", SPU_R_HI(SPU_FPSCR), 64, UAM_REG_OTHER },
    { "fpscr.lo", SPU_R_LO(SPU_FPSCR), 64, UAM_REG_OTHER },
};

/*
 * The debugger's view: r0-r127 whole, pc, srr0, fpscr, and s0-s127, the registers' preferred
 * slots, for what takes registers of up to 64 bits only (uam_hart_reg_read, --on rules). It
 * names no architecture, since a gdb without support for this one refuses a description
 * that does: such a gdb shows registers and memory and disassembles nothing.
 */
enum { G_R0 = 0, G_PC = SPU_NREGS, G_SRR0, G_FPSCR, G_S0, G_N = G_S0 + SPU_NREGS };

#define R(n) "<reg name=\"r" #n "\" bitsize=\"128\" type=\"vec128\"/>"
#define S(n) "<reg name=\"s" #n "\" bitsize=\"32\" type=\"uint32\"/>"
static const char spu_target_xml[] =
    "<?xml version=\"1.0\"?><!DOCTYPE target SYSTEM \"gdb-target.dtd\">"
    "<target><feature name=\"org.uam.spu.core\">"
    "<vector id=\"v2i64\" type=\"int64\" count=\"2\"/>"
    "<vector id=\"v4i32\" type=\"int32\" count=\"4\"/>"
    "<vector id=\"v8i16\" type=\"int16\" count=\"8\"/>"
    "<vector id=\"v16i8\" type=\"int8\" count=\"16\"/>"
    "<vector id=\"v2f64\" type=\"ieee_double\" count=\"2\"/>"
    "<vector id=\"v4f32\" type=\"ieee_single\" count=\"4\"/>"
    "<union id=\"vec128\">"
    "<field name=\"uint128\" type=\"uint128\"/><field name=\"v2_int64\" type=\"v2i64\"/>"
    "<field name=\"v4_int32\" type=\"v4i32\"/><field name=\"v8_int16\" type=\"v8i16\"/>"
    "<field name=\"v16_int8\" type=\"v16i8\"/><field name=\"v2_double\" type=\"v2f64\"/>"
    "<field name=\"v4_float\" type=\"v4f32\"/></union>"
    ALL_REGISTERS(R)
    "<reg name=\"pc\" bitsize=\"32\" type=\"code_ptr\"/>"
    "<reg name=\"srr0\" bitsize=\"32\" type=\"code_ptr\"/>"
    "<reg name=\"fpscr\" bitsize=\"128\" type=\"uint128\"/>"
    ALL_REGISTERS(S)
    "</feature></target>";
#undef R
#undef S

static const uint8_t spu_gdb_sizes[G_N] = {
#define X(n) [G_R0 + n] = 16, [G_S0 + n] = 4,
    ALL_REGISTERS(X)
#undef X
    [G_PC] = 4, [G_SRR0] = 4, [G_FPSCR] = 16,
};

static bool spu_gdb_read(uam_cpu *cpu, unsigned n, uint64_t *v)
{
    if (n == G_PC)
        *v = cpu->pc;
    else if (n == G_SRR0)
        *v = spu_st(cpu)->srr0;
    else if (n >= G_S0 && n < G_N)
        *v = uam_cpu_reg_read(cpu, SPU_R_WORD(n - G_S0, 0), 32);
    else
        return false;
    return true;
}

static bool spu_gdb_write(uam_cpu *cpu, unsigned n, uint64_t v)
{
    if (n == G_PC)
        uam_cpu_set_pc(cpu, spu_pc(spu_st(cpu), v));
    else if (n == G_SRR0)
        spu_st(cpu)->srr0 = spu_pc(spu_st(cpu), v);
    else if (n >= G_S0 && n < G_N)
        uam_cpu_reg_write(cpu, SPU_R_WORD(n - G_S0, 0), 32, v & UINT32_MAX);
    else
        return false;
    return true;
}

/* A wide register's number in the register file, or -1; its bytes in target order are byte
 * element 0 first. */
static int wide(unsigned n) { return n < SPU_NREGS ? (int)n : n == G_FPSCR ? (int)SPU_FPSCR : -1; }

static bool spu_gdb_read_wide(uam_cpu *cpu, unsigned n, uint8_t *buf)
{
    const int r = wide(n);
    for (unsigned k = 0; r >= 0 && k < 16; k++)
        buf[k] = cpu->regfile[SPU_R_BYTE((unsigned)r, k)];
    return r >= 0;
}

static bool spu_gdb_write_wide(uam_cpu *cpu, unsigned n, const uint8_t *buf)
{
    const int r = wide(n);
    for (unsigned k = 0; r >= 0 && k < 16; k++)
        cpu->regfile[SPU_R_BYTE((unsigned)r, k)] = buf[k];
    return r >= 0;
}

static const uam_gdb_arch spu_gdb = {
    .target_xml = spu_target_xml, .n_regs = G_N, .reg_bytes = 4, .reg_sizes = spu_gdb_sizes,
    .read_reg = spu_gdb_read, .write_reg = spu_gdb_write,
    .read_wide = spu_gdb_read_wide, .write_wide = spu_gdb_write_wide,
};

static void spu_dump_state(uam_cpu *cpu, FILE *out)
{
    const spu_state *s = spu_st(cpu);
    fprintf(out, "pc=%05llx srr0=%05x ie=%d status=%08x icount=%llu model=%s", (unsigned long long)cpu->pc,
            s->srr0, s->int_enable, uam_spu_status(uam_cpu_hart(cpu)), (unsigned long long)cpu->icount,
            s->cfg.name ? s->cfg.name : "?");
    spu_channels_dump(cpu, out);
    for (unsigned n = 0; n <= SPU_NREGS; n++) {
        char name[8] = "fpscr";
        if (n < SPU_NREGS)
            snprintf(name, sizeof(name), "r%u", n);
        fprintf(out, "%s%5s=%016llx%016llx", n % 3 ? " " : "\n", name,
                (unsigned long long)uam_cpu_reg_read(cpu, SPU_R_HI(n), 64),
                (unsigned long long)uam_cpu_reg_read(cpu, SPU_R_LO(n), 64));
    }
    fputc('\n', out);
}

/* ---- snapshots ----------------------------------------------------------------------------- */

static void spu_save(uam_cpu *cpu, uam_state_writer *w)
{
    const spu_state *s = spu_st(cpu);
    uam_state_put_u32(w, s->cfg.ls_size);
    uam_state_put_u32(w, s->cfg.options);
    uam_state_put_bool(w, s->running);
    uam_state_put_u32(w, s->why);
    uam_state_put_u32(w, s->srr0);
    uam_state_put_bool(w, s->int_enable);
    uam_state_put_bool(w, s->step_mode);
    uam_state_put_bool(w, s->stepping);
    uam_state_put_bool(w, s->stepped);
    spu_channels_save(cpu, w);
}

static void spu_restore(uam_cpu *cpu, uam_state_reader *r)
{
    spu_state *s = spu_st(cpu);
    uam_state_expect_u32(r, s->cfg.ls_size, "SPU local store size");
    uam_state_expect_u32(r, s->cfg.options, "SPU options");
    s->running = uam_state_get_bool(r);
    s->why = uam_state_get_u32(r);
    s->srr0 = uam_state_get_u32(r);
    s->int_enable = uam_state_get_bool(r);
    s->step_mode = uam_state_get_bool(r);
    set_stepping(cpu, uam_state_get_bool(r));
    s->stepped = uam_state_get_bool(r);
    spu_channels_restore(cpu, r);
}

static const uam_helper_desc helper_descs[SPU_HELPER__COUNT] = {
    [SPU_HELPER_DATA] = { .name = "spu.data", .n_args = 1, .arg_width = { 64 },
                          .effect = UAM_HELPER_READS_STATE | UAM_HELPER_WRITES_STATE, .fn = spu_helper_data },
    [SPU_HELPER_FP]   = { .name = "spu.fp", .n_args = 1, .arg_width = { 64 },
                          .effect = UAM_HELPER_READS_STATE | UAM_HELPER_WRITES_STATE, .fn = spu_helper_fp },
    [SPU_HELPER_FP64] = { .name = "spu.fp64", .n_args = 1, .arg_width = { 64 },
                          .effect = UAM_HELPER_READS_STATE | UAM_HELPER_WRITES_STATE, .fn = spu_helper_fp64 },
    [SPU_HELPER_CHANNEL] = { .name = "spu.channel", .n_args = 1, .arg_width = { 64 }, .result_width = 64,
                             .effect = UAM_HELPER_READS_STATE | UAM_HELPER_WRITES_STATE, .fn = spu_helper_channel },
};
const uam_helper_table spu_helpers = { helper_descs, SPU_HELPER__COUNT };

const uam_isa uam_isa_spu = {
    .name           = "spu",
    .addr_width     = 32,
    .byte_order     = UAM_ORDER_BIG,
    .regfile_size   = SPU_REGFILE_SIZE,
    .regs           = spu_regs,
    .n_regs         = UAM_ARRAY_LEN(spu_regs),
    .helpers        = { helper_descs, SPU_HELPER__COUNT },
    .init           = spu_init,
    .fini           = spu_fini,
    .reset          = spu_reset,
    .lift           = spu_lift,
    .take_exception = spu_take_exception,
    .irq_take       = spu_irq_take,
    .irq_wakeup     = spu_irq_wakeup,
    .irq_input      = spu_irq_input,
    .pc_moved       = spu_pc_moved,
    .sysreg_read    = spu_sysreg_read,
    .sysreg_write   = spu_sysreg_write,
    .gdb            = &spu_gdb,
    .dump_state     = spu_dump_state,
    .save           = spu_save,
    .restore        = spu_restore,
};
