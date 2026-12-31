# Calls answered

A guest enters other software with an instruction made for it: a system call, a software
interrupt, a breakpoint, a conditional trap. ember runs the software it finds there: the
exception is taken and the guest's own handler runs. A board may answer some of these calls itself
(`uam/calls.h`): a host function does the work, and the hart goes on behind the instruction as if
it had returned from the handler. It is for a guest whose other half is not there, a program
without its operating system, or firmware that asks a monitor in a ROM nobody has.

It is opt-in. A board that places no such **instrument** runs as it did; a hart without one pays a
test where it takes an exception and nothing elsewhere. ember knows no call numbers and no
conventions: which registers hold the number and the arguments is the handler's.

Contents: [an example](#an-example) · [which instructions](#which-instructions) ·
[the handler](#the-handler) · [what an answered call leaves undone](#what-an-answered-call-leaves-undone) ·
[time](#time) · [repeatability](#repeatability) · [seeing them](#seeing-them---trace-call) ·
[refusals](#refusals) · [limits](#limits) · [API](#api-map)

## An example

A program that adds up what it is given through call 1, and handles every other number itself.
The guest and its handler are the words of `guest`.

```c
/* calls.c - A board that answers its guest's system calls. */
#include <stdio.h>
#include <stdlib.h>

#include "uam/calls.h"
#include "uam/isa/riscv.h"
#include "uam/machine.h"
#include "uam/world.h"

#define TRY(call) do { \
        if ((call) != UAM_OK) { fprintf(stderr, "failed: %s\n", #call); exit(1); } \
    } while (0)

typedef struct server { uint32_t total; } server;      /* kept from call to call: state */

static void server_save(void *ctx, uam_state_writer *w)
{
    uam_state_put_u32(w, ((server *)ctx)->total);
}

static void server_restore(void *ctx, uam_state_reader *r)
{
    ((server *)ctx)->total = uam_state_get_u32(r);
}

static uam_call_verdict serve(void *ctx, uam_hart *h, uam_call *c)
{
    server *s = ctx;
    uint64_t number, arg;
    uam_hart_reg_read(h, "a7", &number);
    if (number != 1) {
        printf("call %u at 0x%x: declined\n", (unsigned)number, (unsigned)c->pc);
        return UAM_CALL_DECLINED;                      /* the guest's own handler */
    }
    uam_hart_reg_read(h, "a0", &arg);
    uam_hart_reg_write(h, "a0", s->total += (uint32_t)arg);
    printf("call 1 at 0x%x: answered, on at 0x%x\n", (unsigned)c->pc, (unsigned)c->next);
    return UAM_CALL_ANSWERED;
}

static const uint32_t guest[] = {
    0x800002b7, 0x04028293, 0x30529073,                /* mtvec = 0x80000040 */
    0x00100893, 0x01400513, 0x00000073,                /* a7 = 1, a0 = 20, ecall */
    0x00000073,                                        /* ecall again: a0 is now 20 */
    0x00900893, 0x00000073,                            /* a7 = 9, ecall */
    0x0000006f,                                        /* loop */
    0, 0, 0, 0, 0, 0,
    0x34102373, 0x00430313, 0x34131073,                /* 0x80000040: mepc += 4 */
    0x00148493, 0x30200073,                            /* s1 += 1, mret */
};

int main(void)
{
    static server mine;
    uam_world *w = uam_world_new();
    uam_machine *m = w ? uam_machine_new(w, "main") : NULL;
    if (!m || !uam_machine_add_hart(m, "hart0", &uam_isa_rv32))
        return 1;
    TRY(uam_space_map_ram(uam_machine_space(m), "ram", 0x80000000, 0x1000));
    uam_machine_set_reset_pc(m, 0x80000000);
    uam_instrument *i = uam_calls_create(m, "sys0", NULL, &(uam_calls_config){
        .fn = serve, .ctx = &mine, .save = server_save, .restore = server_restore });
    if (!i)
        return 1;
    TRY(uam_instrument_save_as(i, "sys0"));
    TRY(uam_world_seal(w));
    for (unsigned k = 0; k < sizeof(guest) / 4; k++)
        TRY(uam_space_write(uam_machine_space(m), 0x80000000 + 4 * k, 4, UAM_ACC_LE, guest[k]));

    uam_machine_run(m, 20);
    uint64_t a0, s1;
    uam_hart_reg_read(uam_machine_hart(m, 0), "a0", &a0);
    uam_hart_reg_read(uam_machine_hart(m, 0), "s1", &s1);
    printf("a0 %u, traps taken by the guest %u, calls answered %u\n", (unsigned)a0, (unsigned)s1,
           (unsigned)uam_calls_answered(i));
    uam_world_free(w);
    return 0;
}
```

```
$ ./calls
call 1 at 0x80000014: answered, on at 0x80000018
call 1 at 0x80000018: answered, on at 0x8000001c
call 9 at 0x80000020: declined
a0 40, traps taken by the guest 1, calls answered 2
```

It builds against the library alone (`tests/guide-check.sh` takes it out of this page, builds it,
runs it and compares what it prints):

```sh
cc -std=c11 -D_DEFAULT_SOURCE -Iinclude calls.c build/libuam.a -lm -lpthread -o calls
```

`uam_calls_create(m, name, target, &config)` places the instrument: on a hart (`uam_hart_brick(h)`),
or with NULL on every hart whose ISA has call instructions. It may be placed and removed at any
time. Several on one hart are asked in the order placed, until one answers.

## Which instructions

`classes` in the configuration says which are offered: `UAM_CALL_SYSTEM` (the default),
`UAM_CALL_BREAK`, `UAM_CALL_TRAP`.

| ISA | System | Break | Trap | `number` |
|---|---|---|---|---|
| RISC-V | `ecall` | `ebreak`, `c.ebreak` | | 0 |
| MIPS, all three encodings | `syscall` | `break` | `teq` ... `tnei` | the code field |
| PowerPC | `sc` | | `tw`, `twi`, `td`, `tdi` | `sc`: its level on 64-bit; `twi`, `tdi`: the immediate |
| ARM, Thumb | `svc` | `bkpt` | | the immediate |
| x86 | `int n`; `syscall` in 64-bit code with EFER.SCE set | `int3`, `int1` | `into` | the vector |
| AVR32 | `scall` | `breakpoint`, unless debug events are masked | | 0 |
| Xtensa | `syscall` | `break`, `break.n`, below the debug level | | the immediates s and t, s in the high four bits |
| 6502 | `brk` | | | the byte behind the opcode |
| Z80 | `rst` | | | its vector, 00h to 38h |

A conditional trap is offered when its condition held. x86's `sysenter` stays the undefined opcode
it is here. An `rst` a device puts on the bus in the Z80's interrupt mode 0 is an interrupt and is
not offered. An illegal instruction, a fault and an arithmetic exception are no calls. 8-bit AVR,
8-bit PIC, the 8051 and the SPU have no call instruction (an SPU's `stop` reaches its board through
the port end `stopped`, [`spu.md`](spu.md)).

## The handler

It gets the hart and a `uam_call`: `cls`, `number`, `pc` (the instruction), `next` (where the hart
goes on, which it may change), `cycles` ([time](#time)). It returns `UAM_CALL_ANSWERED` or
`UAM_CALL_DECLINED`.

- **It may** read and write the hart's registers (by the debugger's names: `a7` on RISC-V, `r2` on MIPS; an unknown one
  returns `UAM_ERR_INVALID`) and memory, drive devices and lines, arm timers, and
  ask for a stop (`uam_machine_stop`, seen behind the call).
- **It must not** take or restore a snapshot or run the machine: the instruction is not over.
- **To decline it must have changed nothing.** The guest's own vector is taken then, exactly as with no
  instrument. A tool that stops the run at that exception and goes on has the call offered again.
- **In a branch delay slot** (MIPS) the branch's target is gone: `next_known` is false, and the handler
  has to set `next` to answer.

A call the guest waits in, or one that starts other work of the host's, is not built.

## What an answered call leaves undone

It was no exception: nothing counts one, no history has it, no exception observer sees it. What the
instruction does to enter other software does not happen: nothing is pushed, no mode or mask
changes. x86's `syscall` writes neither RCX nor R11; the 6502's `brk` leaves the I flag, and D on a
65C02; the Z80's `rst` leaves its internal WZ. The Z80's R counts the fetches as ever. A
reservation (load-reserved, `lwarx`) is lost, as over an exception.

## Time

An answered call costs its own instruction: one of the count, and on a cycle clock
([`clock.md`](clock.md)) its static cycles (`brk` 7, `rst` 11). The handler may charge more: it sets
`c->cycles`, at most `max_cycles` of the configuration (0: none). The next instruction starts that much
later, with the timers due in between fired first. The instruction clock counts instructions and
ignores the charge, though not its bound. What the handler reads and writes itself takes no time.

On a bus-timed hart the accesses that would enter the handler (the pushes, the vector) are not made.
A line the handler drives has changed at the instruction's end, so such a hart takes the interrupt one
instruction later.

## Repeatability

A snapshot and a recording name the instrument, and a replay runs the handler again. So it must do
the same every time:

- it sees time through the machine's clock and the world through backends only;
- what it keeps from call to call is state: `save` and `restore` of the configuration, with
  `uam_instrument_save_as(i, "NAME")`, keep it in snapshots as the record `state/NAME`. The level of a
  line it drives is part of that (`uam_state_put_signal`);
- a handler that consults the host in another way (a file, the host's time) says so with `uses_host`.
  Its type is then `calls-host`, and recording, replaying and fuzzing refuse the machine:

```
$ build/tests/uam-test-run -b rv32-test -o calls=host --record c.log build/tests/firmware/callstest.elf
[error] fit: /recorder (recorder): main/calls0 (calls-host) is nondeterministic, and determinism is needed
...
```

On the threaded runner ([`threads.md`](threads.md)) a handler runs on its machine's thread: give each
machine a `ctx` of its own.

## Seeing them: `--trace call`

One line for each call and what became of it. `rv32-test -o calls=1` is ember's test board with a
handler; its firmware makes calls it answers and one it does not:

```
$ build/tests/uam-test-run -b rv32-test -o calls=1 --trace call build/tests/firmware/callstest.elf
call: system number=0 pc=0x800003c2 answered by calls0 icount=90
call: break number=0 pc=0x800003f2 answered by calls0 icount=104
call: system number=0 pc=0x80000438 declined icount=127
...
```

`not offered` stands there where no instrument asks for that class. Only a declined call, or one not
offered, is an exception, so `--trace call,exc` shows those twice. The trace is not part of
`--trace all`. The monitor's `bricks` lists the instrument.

## Refusals

`uam_calls_create` gives NULL, with an error line, for: no handler, one of `save` and `restore` alone,
a class that does not exist, a name taken, a target that is no hart of the machine, a hart whose ISA
has no call instruction (`calls sys0: hart0 (avr): its ISA has no call instruction`), and NULL where
no hart has one.

The run stops with an error, the hart at the call, when the handler answered in a delay slot without
setting `next`, charged more than `max_cycles`, or restored a snapshot.

## Limits

- Placing or removing the instrument on x86, the 6502 and the Z80, where the instruction is offered by
  translated code, discards the hart's translations.
- A handler that declines after changing something is not found out.
- A guest that counts on what is left undone above (RCX and R11 after `syscall`, say) sees the
  difference.
- The answers of a `calls-host` handler are not logged: such a run is not recorded.

## API map

| Header | What |
|---|---|
| `uam/calls.h` | `uam_calls_create`, `uam_calls_config`, `uam_call`, `uam_call_verdict`, `uam_calls_answered`, `uam_call_class_name` |
| `uam/instrument.h` | `uam_instrument_save_as`, `uam_instrument_remove` |
| `uam/hart.h` | `uam_hart_reg_read`, `uam_hart_reg_write`, `uam_hart_brick` |

Sources: `src/exec/call.c`, `src/machine/calls.c`; an ISA's part is in [`uam-isa.md`](uam-isa.md),
section 9. Tests: `tests/unit/test_calls.c`, `tests/runner/calls-run.py`, the world `calls` of the
determinism tester. Worked boards: `tests/boards/test_boards.c` (`rv32-test -o calls=1`),
`tests/boards/calls8.c` (`6502-test`, `z80-test`).
