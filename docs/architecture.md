# UAM Firmware Emulator — Architecture

Status (the phases are the plan of section 7): phases 1 and 2 implemented, plus more ISAs (MIPS32 with a TLB, ARMv7-A with an
MMU, x86-64, 32-bit PowerPC with the classic and the Book E MMU, 64-bit PowerPC with the segment
lookaside buffer and the hashed page table, 8-bit AVR in every core family, AVR32A
and AVR32B, 8-bit PIC in four core families, the 8051 in three core models, the 6502 in
three core models, the Z80, Xtensa in three core models and both byte orders),
phase 3 (snapshots, coverage, compare logging, the fuzz harness, guards, site
lists, boundary files and the fuzz brain) and the JIT from phase 4. IR, interpreter and optimizer, a
JIT with block chaining for x86-64 and AArch64 hosts, bus (priorities, device byte order, ROM devices, aliases,
watchpoints, dirty-page tracking), RV32IMAC (`rv32-ref` board), MIPS32 big/little-endian
(`mips-ref` / `mipsel-ref` boards), ARMv7-A, ARM and Thumb-2, little-endian and BE8
(`arm-ref` / `armeb-ref` boards), x86-64 (`x86_64-ref`), 32-bit PowerPC (`ppc-ref`), 64-bit PowerPC (`ppc64-ref`),
both with the vector facility as an option, 8-bit AVR
(`avr-ref`), AVR32 (`avr32-ref`), 8-bit PIC (`pic-ref`), PIC32 (`pic32-ref`, on the MIPS32
module), the 8051 (`mcs51-ref`), the 6502
(`6502-ref`), the Z80 (`z80-ref`), Xtensa (`xtensa-ref` / `xtensaeb-ref`), the SPU (`spu-ref`), host
I/O backends (console, tap/tun/UDP networking), links between emulations
([`link.md`](link.md)), boards of several machines in one process
([`world.md`](world.md)), a gdb stub, a reusable runner, machine snapshots,
IR passes with edge coverage and an exception observer, and a library build for out-of-tree
boards. Section 7 says what of the plan remains; what is open is in
[`../TODO.md`](../TODO.md).
Language: C11 (no C++). Goal: analysis and fuzzing of raw firmware images.

## 1. Core idea

The **Universal Abstract Machine (UAM)** only knows *computation*. Every guest ISA is lifted
into one small, ISA-neutral IR (see [`uam-isa.md`](uam-isa.md)). Everything else about the
emulated system leaves the machine through a few explicit **interfaces**. Each aspect lives in a
**module** behind one of them, and modules never reach around an interface to touch each other.

```
 firmware image ─► Loader ─► guest memory (via Bus)

 guest code ─► ISA module ──lift──► UAM-IR blocks ──► optimizer ──► Executor (interpreter or JIT)
                  │                       ▲                    │
                  │ arch hooks             │ IR passes          │ the only ways out of the machine:
                  ▼                       │ (analysis)         ▼
        take_exception / irq_take /       │        ┌──────────────────────────────┐
        sysreg / translate                │        │ Bus     memory & MMIO        │
                                          │        │ Sched   virtual time, events │
                                          │        │ Signal  interrupt lines      │
                                          │        └──────────────┬───────────────┘
                                          │                       ▼
                                          │          Devices (one module each),
                                          │          composed by a Board
                                          └── coverage, cmp-log, taint, tracing
```

## 2. Interfaces

Each interface is one public header containing a C vtable (a struct of function pointers)
plus opaque handles. Implementations are selected at run time by the board.

**Headers: three audiences and the core.** `include/uam` (installed) serves the three
audiences outside the core, and they reach a machine only through functions taking a handle
(`uam_machine *`, `uam_hart *`, `uam_space *`, `uam_clock *`), never through its fields:

- boards compose a machine: `world.h` (the world a board fills, its machines, sealing),
  `machine.h` (setters, the handles, devices, resets), `space.h`,
  `clock.h`, `hart.h`, `wire.h` (wires between named line ends, the wired-OR and fan-out), `port.h` (joins between named port ends), `calls.h` (a guest's calls answered), `dma_map.h` (a hart's translation offered to a device), the ISA's `isa/*.h` (whose functions take the hart), the devices'
  `dev/*.h`, `boards.h`, `loader.h`;
- device and ISA authors write bricks: a device `brick.h`, `device.h`, `signal.h`, `wire.h`
  (its line ends), `port.h` (its port ends), `clock.h`,
  `space.h` (DMA, a region it owns), `state.h`, `backend.h`, `chardev.h`, `netdev.h`,
  `link.h`, `blockdev.h`, `media.h` (requests on a store and what is in a drive), `video.h`, `audio.h`, `input.h`, `access.h` (who makes the access it serves), `regs.h` (a register
  table), `dma_map.h` (addresses another brick translates), and `machine.h` for its create function (`uam_reg_device_new` for a table
  device, `uam_device_new`, the machine's clock); an ISA module `isa.h`, `cpu.h` (`uam_cpu` stays an author type: what an ISA
  module works on; a board passes harts), `ir.h`, `fp.h` (the software floating-point core
  its float helpers may compute on, and the rule set an FPU on the F profile declares);
- tools run and inspect a machine: `machine.h` (`uam_machine_run`, `_stop`, `_set_max_time`,
  ...), `hart.h` (pc, registers by name, hooks, how a hart runs, statistics, history),
  `space.h` (regions, reads, watches), `runner.h`, `debug.h`, `gdbstub.h`, `monitor.h`,
  `host.h`, `instrument.h` and the instruments' headers (`coverage.h`, `guard.h`,
  `rules.h`, `frames.h`, `heap.h`, `uninit.h`, `mmio_rule.h`), `wait.h` (run until), `name.h` (the names every
  tool takes), the fuzz headers.

`src/include/uam` is the core's: the layouts of a machine and of its bus,
scheduler and executor (`machine_core.h`, `bus.h`, `sched.h`, `exec.h`) and the accessors only
the core uses (`uam_machine_bus`, `uam_machine_sched`, `uam_machine_exec`, `uam_hart_exec`,
`uam_space_bus`, `uam_clock_sched`). The core (`src/` apart from the tools below, `analysis/`)
includes them; an in-tree ISA module may include `bus.h` for its own processor's bus
(`cpu->bus`: page-table walks) and reaches time through its hart's clock (`cpu->clock`, the
public `clock.h`: CPU timers); the host loop
(`src/host/hostloop.c`) is the core's side of the host bridge; unit tests take their machines
from `tests/unit/test_machine.h` (`tm_new`: a world of one machine and one hart; `tm_free`) and reach inside through the core's
accessors. No installed header includes one of them, and they are not installed.

The build holds to it: the targets outside the core (`devices/`, `boards/`, `fuzz/`, the
tools in `src/runner`, `src/monitor`, `src/debug` and `src/host`, `tests/boards`,
`tools/`, `examples/`) are compiled with `include/` alone, as an outside board is, so a
machine, its address space, clock and executors are incomplete types there and `m->bus`
does not compile. `meson.build` adds `src/include` only to the core's targets (`core_inc`)
and `tests/meson.build` to the unit tests and the ISA modules' own harnesses (`core_dep`).
The `unit` suite checks it: every installed header compiles on its own with `include/`
alone, and a board-side program that names `m->bus` fails to compile
(`tests/headers/header-check.sh`).

| Interface | Responsibility | Implemented by |
|---|---|---|
| `ir.h` | IR types, opcodes, block builder API, verifier, printer; instruction costs for a hart on a cycle clock (an IMARK's static cost in its flags, `UAM_OP_COST`, the lifter's `uam_lift_cycles`, `uam_cost`, `uam_cost_dyn`; see [`clock.md`](clock.md)); a bus-timed block's access offsets (`uam_lift_bus`, `uam_bus_at`: an `LD`'s or `ST`'s `aux`, [`uam-isa.md`](uam-isa.md) 6.2); the F profile's ops (`FADD` to `FENV`, `UAM_PROFILE_F`, the `UAM_F_*` aux bits and `UAM_F_ENV`; [`uam-isa.md`](uam-isa.md) 7.8), the V profile's op (`VOP`, `UAM_PROFILE_V`, the table `UAM_VOPS`, `uam_vop`, `uam_vld`, `uam_vst`; 7.9) | the core (data only) |
| `isa.h` | `lift`, optional scratch bytes behind the register file for a block's ops (`regfile_scratch`, no state), register descriptor table (and register lookup by the gdb description's names, `uam_isa_reg_by_name`: `--log-pc ADDR,REG`), `take_exception`, `irq_take`/`irq_wakeup`/`irq_input`, `sysreg_read`/`sysreg_write`, `byte_order` (fixed little or big, chosen per hart before sealing, or switchable at run time, so one descriptor serves both orders: `uam_isa_mips32` and `uam_isa_xtensa` chosen, `uam_isa_arm` switchable; `fetch_endian` when code and data differ: ARM BE8), optional `translate` (v->p, with fault sub-causes; each answer's `scope`, for an ISA that supplies the optional `keeps_scopes`: what a hart whose caches are kept may keep across a switch), optional `gdb` register view (`uam_gdb_arch`: the target description, register numbering and widths a gdb stub serves for the harts of the ISA), `save`/`restore` of ISA-private state, optional `call_of`/`call_answered` and `lifts_calls` (call instructions a handler may answer, `calls.h`), optional `view`/`view_privs` (its translation as a device asks for it, `dma_map.h`), optional `restored` (after every record of a restore is read: x86 tells the board its APIC base and SMM state again), optional `regs_written` (registers written from outside the guest: recompute the privilege and code keys), optional `switch_in` (multiprocessor: state the platform keeps once for all processors follows the running one, such as a chipset's SMIACT# tracking), optional `irq_lines` (what an interrupt observer sees), optional `access_state` (the state a device sees the hart's access made in: `UAM_ACC_USER` in the least privileged mode, `UAM_ACC_SECURE` in x86 system-management mode; called on the way to a device only; RISC-V, MIPS, ARM, x86, PowerPC and AVR32 have it), optional `reg_spaces` (the hart's register spaces that are not memory, each a name and a register width: x86 `msr` 8, PowerPC `spr` and `dcr` 4 (64-bit: `spr` 8), Xtensa `eri` 4), the IR profiles the lifter may emit (`profiles`) and for the F profile the core's rule set and the fold of the hart's float flags into the status register (`fp_arch`, `fp_fold`: x86, MIPS, PowerPC, Xtensa; [`uam-isa.md`](uam-isa.md) 10l). An ISA must request an exit (`uam_cpu_request_exit`) on any change that can make `irq_take` newly succeed. An ISA with bus schedules sets `bus_timing` and may give `irq_sample`, `irq_held` and `steal_halts` ([`uam-isa.md`](uam-isa.md) 6.2). The `gdb` view can name pc bits that select an instruction-set state (`pc_state_bits`: ARM Thumb) | `isa/riscv`, `isa/mips32`, `isa/arm`, `isa/x86`, `isa/ppc32`, `isa/avr8`, `isa/avr32`, `isa/pic8`, `isa/mcs51`, `isa/m6502`, `isa/z80`, `isa/xtensa`, `isa/spu` |
| `space.h` | A machine's address space as boards, devices and tools see it (`uam_space`, `uam_machine_space`): mapping RAM, ROM, ROMD and aliases (`uam_space_map_*`, the priorities; at once), devices and ROM devices (`uam_space_map_device(as, dev, base, size, attrs)`, `uam_space_map_romd`; the region named by `attrs.name` or after the device; recorded and carried out at sealing), the fallback for unmapped addresses (`uam_space_set_unmapped`, recorded), regions (found by name, enabled and moved at run time where a decode changes, refused onto another enabled region of their priority; ROMD mode, `uam_region_info`), reads and writes, DMA naming the device that masters it (`uam_space_dma_read/write(s, dev, ...)`, which DMA observers are told with its `UAM_ACC_BOARD` bits), watches and observers; further spaces of a machine (`uam_space_new`, `uam_machine_nspaces`, `uam_machine_space_at`; the first, "bus", is the machine's), a RAM or ROM store mapped into another space (`uam_space_map_shared`: one store, its dirty, written and code pages shared, each space's translations told of a write through the other); a remote window onto another machine of the world (`uam_space_map_remote`: a device region of the reader whose accesses catch the owner up and are made in its space; `uam_remote_read/write`, `uam_remote_get_stats`; [world.md](world.md#remote-windows)); which hart executes in a space and which hart a register space is of (`uam_space_hart`, `uam_space_reg_hart`: a tool that takes a space translates a virtual address through the first), a debugger's read of one device region (`uam_space_region_peek`), the map of every space (`uam_machine_dump_map`); the core's `bus.h` is behind it | the core (`src/machine/handles.c`, `src/machine/seal.c`, `src/machine/remote.c`) |
| `clock.h` | A machine's clock (`uam_clock`, `uam_machine_clock`; a hart's, `uam_hart_clock`): its rate, ticks per emulated second (`uam_clock_set_hz` before sealing, 100 M by default; `uam_clock_hz`), virtual time (`uam_clock_now`), timers (`uam_timer`, `uam_clock_arm`/`_cancel`, armed in the count of their clock), the next deadline; clocks derived from it: clock nodes (`uam_clock_node`, a multiplier, a divider and a gate, changed at any time with `uam_clock_node_set`, `_gate`, `_node_set_parent`, every timer below rescaled exactly) and cycle clocks (`uam_cycle_clock`, the time of one hart, which it advances by the cost of what it runs); passive timers (`uam_clock_arm_passive`, `_cancel_passive`, `uam_machine_settled`: periodic, for the host's sake, never seen by the guest's run, in no snapshot); `uam_clock_parent`, `uam_clock_rate` (see [`clock.md`](clock.md)); the core's `sched.h` is behind it. `dev/clock.h` converts a clock's ticks to a device's own rate (`uam_clock_cycles`, `uam_clock_ticks`) | the core (`src/machine/handles.c`, `src/machine/seal.c`) |
| `hart.h` | A machine's processors as handles (`uam_hart`, `uam_machine_hart`): index (its place in the machine), architectural id (`uam_hart_set_arch_id`, before sealing; by default the index: what its guest reads as its own number), reset pc (`uam_hart_set_reset_pc`; by default the machine's), byte order (`uam_hart_set_big_endian` before sealing, for an ISA whose order is chosen or switchable; `uam_hart_big_endian`), how its memory caches meet an address-space switch (`uam_hart_set_caches` before sealing: `UAM_CACHES_FLUSHED`, the default, or `UAM_CACHES_KEPT`, refused at sealing on an ISA that cannot keep; `uam_hart_caches_of`), ISA, pc, icount, whether it waits, registers by the debugger view's names (`uam_hart_reg_read`/`_write`), the places on this hart alone beside their machine-wide forms (pc hooks, `uam_hart_add_exc_hook`, `_add_irq_hook`, `_add_cpu_observer`, `_add_pass`), the address space it executes in (`uam_hart_set_space` before sealing, a space of its own machine, checked at sealing; the first space by default), its register spaces (`uam_hart_reg_space(h, "msr")`: a space of the hart, "hart0.msr", placed when first asked for before sealing, device regions only, register n at n times its width; the ISA module reads and writes it for the instructions that reach those registers with `uam_cpu_reg_space_read`/`_write` (the core's `uam/bus.h`), the hart as master, and what nothing maps is the module's own policy), the clock it counts on (`uam_hart_set_clock` before sealing: on a cycle clock it keeps time of its own; `uam_hart_set_unit_cost`: one cycle per instruction whatever its model's costs; `uam_hart_cycles`, `uam_hart_idle_cycles`, `uam_hart_stalled_cycles` (the cycles devices stalled it by, a diagnostic); bus timing, each access at its cycle inside its instruction, `uam_hart_set_bus_timing` before sealing, on a 6502 or Z80 hart alone in its machine ([`clock.md`](clock.md) "Bus timing"); steals, cycles a device that holds the bus takes from the hart from a time on, `uam_hart_steal`, `uam_hart_steal_pending`), how it runs (`uam_hart_set_jit`, `_set_chain`, `_set_optimize`, `_set_verify`, `_set_max_block`: each hart's own, nothing copied from another; `uam_machine_set_jit` and the others set every hart), the trace output; the executor traces and the history as observing instruments on a hart or on every hart (`uam_trace_create`, type `trace`, with flags and range; `uam_history_create`, type `history`; one of each per hart), statistics; the stop reasons, hook types and trace flags; the core's `exec.h` is behind it | the core (`src/machine/handles.c`) |
| `bus.h` | The core's (`src/include/uam`). Region map (RAM / ROM / MMIO / ROMD / alias) with priorities (real devices, then per-register MMIO rules from `UAM_PRIO_STUB`, then catch-all windows at `UAM_PRIO_BACKGROUND`), regions removed at run time (`uam_bus_unmap_mmio`, for a rule removed), software TLB, device byte order and access widths, watchpoints, fault reporting, DMA master access (`uam_bus_dma_read`/`_write`), observers of the accesses devices serve and of DMA transfers (`uam_bus_add_dev_observer`, `uam_bus_add_dma_observer`: `--trace mmio`, `--trace dma`), dirty-page tracking for snapshots, a record of the RAM pages ever written and pages that fill themselves with a pattern on first access (`uam_bus_written_*`, `uam_bus_lazy_arm`: `--fuzz-uninit`), a digest of what devices are sent (`uam_bus_set_digest`); a watch with `UAM_WATCH_FAULT` refuses the access instead of observing it (what guards are built on); the last device read (what a polling loop saw) | the core |
| `brick.h` | The common base of every brick (`uam_brick`, first member of each) and of every brick type (`uam_brick_type`: kind, one of a closed list (`uam_kind`: machine, hart, space, clock, wire, device, port, instrument, runner, backend, recorder), type name, flags such as `UAM_BRICK_STATELESS`, and the ops every brick owes: `reset`, `save`/`restore`, `describe`, `destroy`; `fit` and `seal`, which sealing calls (`uam/world.h`); a fit op looks over the machine with `uam_fit_next`, `uam_fit_world_next`, `uam_fit_joined` and refuses with `uam_fit_refuse`, naming both bricks); the machine's namespace: every hart (`hart0` ..), the address space (`bus`), the clock (`clock`), every device and every other brick and instrument (a wire brick, `reset`, `stop`, a reset domain) has a name unique in its machine (`[a-z0-9_.-]+`, a second one refused with `UAM_ERR_EXISTS`), found with `uam_machine_find` and walked in the order placed with `uam_machine_next`; the per-kind casts (`uam_brick_device`, `_hart`, `_space`, `_clock`) | the core (`src/machine/machine.c`) |
| `device.h` | A device is a brick: its ops begin with its brick type (`reset`, `destroy`, `save`/`restore` or `UAM_BRICK_STATELESS`, optional `describe`: its state as text lines, for the monitor's `dev NAME`), then what is a device's alone: `read`, `write`, optional `write_masked`, optional `peek` (a side-effect-free read for `--dump-mem` and gdb), optional `sync` (brought up to the time of an access, which the address space calls before a `read`, `write` or `write_masked` of the device), the record of the access it is serving (`uam_device_access`: the master, a hart or NULL for a tool, and the flags with the master's state bits, `uam/access.h`; also for a tool's access a device makes while serving one, `uam_space_read`/`_write`: a device reaching memory on its own account uses the DMA calls, which name it; worked out only when asked: the path to a device sets two fields of its bus and restores them), declared `endian` and implemented access sizes, optional `regs` (its registers' names for tools, a view of a register table, `regs.h`; never called on an access); the device's clock (`uam_device_clock`), the time of the access (`uam_device_now`, what a device reads while serving one) and stall cycles an access costs (`uam_device_stall`: added to the accessing hart's time on a cycle clock; the instruction clock ignores them), and, before sealing, the most a device adds an access in stalls and the steals it arms (`uam_device_max_stall`: what the time limit's rule adds for each access of an instruction, so that no stall or steal carries a hart past the limit) | one file per device |
| `state.h` | State streams: how a component writes and reads back its state (fixed-width little-endian fields, byte arrays, timers with their tie order, signal levels; sticky errors; `uam_state_put_raw` and `uam_state_take` write and read a run of fixed-width fields in one piece, for layouts generated from register tables) | the core |
| `regs.h` | Register tables: a device's registers as constant data (offset, width, storage in the device's struct by `offsetof`, write masks `wmask`/`w1c`/`w1s`, read-to-clear and self-clearing bits, set/clear/invert aliases, overlays by a condition on device state, arrays, banks, index/data windows, read/peek/write callbacks, fields). `uam_reg_device_new` checks a table and indexes it; the library's functions are the device's ops (`read`, `write`, `write_masked`, `peek`: byte lanes in the device's order, whole registers, or slots; `reset`; `save`/`restore` from a plan compiled at creation: the default layout, an explicit item list with hidden fields, or the device's own kept functions; `describe`: the register listing; `regs`: the view). A view of another brick's state sets `base` and saves nothing; a view in no machine is readied with `uam_reg_device_init`. How a device declares its registers: as a table the library serves (the normal way; a device may keep its own `read`/`write` in front for a hot register and hand the rest to `uam_regs_read`/`_write`, the 16550, PLIC and I/O APIC do), or, for a device whose accesses stay written by hand, as a names-only table (`UAM_REGS_DESCRIBE`: names, offsets, directions, conditions on state a read does not move, fields; no storage, never validated or used on an access) given by its own `regs` op: the 8259, 8254, 8042, local APIC, GIC, IDE, floppy controller, 8051 timer, Z80 CTC, and PCI's CAM and ECAM, whose tables are built when a tool asks from the configuration spaces then (each function's standard header and capabilities, and the function model's own registers from the names-only table in its `uam_pci_func_ops.names`, which wins the bytes it covers and is checked by `uam_pci_register`; `CONFIG_DATA:BB:DD.F:NAME` and `BB:DD.F:NAME`). Tools' calls: `uam_device_reg_name` (on a slot-shift device only the lane that reaches the slot's register is named), `_each`, `_lines` | `src/core/regs.c` (the engine), `src/core/regs_names.c` (the tools' side, which uses nothing of the engine) |
| `sched.h` | The core's (`src/include/uam`). The machine's timeline: the instruction-count clock (saturating at a 2^62-tick horizon), or on a machine whose harts count on cycle clocks the time of the running hart; event queue with a per-call firing budget, a kick when the earliest deadline moves (the machine turns it into an exit request), cancel-all, list consistency checks; clock nodes and cycle clocks behind `clock.h` (`uam_node_clock`, `uam_cycle_node`: ratio to the root, epoch, exact count and tick, the rescale of a change, parked timers) | the core |
| `signal.h` | Interrupt, GPIO and reset lines: connect a line to one sink (moving it drives the old sink low; `uam_signal_disconnect`), set its level (the sink is called on a change; a sink that needs edges detects them) | the core |
| `wire.h` | Line ends and wires: a brick publishes its named outputs (a signal it drives) and inputs (a sink) while it is created (`uam_line_out`, `_in`, `_outs`, `_ins`; a hart's are published by its ISA module's init), a board draws wires between them by handle or path (`uam_line_of`, `uam_wire`, `uam_wire_named(m, "uart0:irq", "plic:in10")`; recorded, carried out at sealing as a direct signal connection, refused at sealing when an output or an input is wired twice, an end is of another machine, or a wire runs the wrong way), cross wires between two machines of a world (`uam_wire_cross`, `uam_wire_cross_named(w, "a/uart0:irq", "b/pic:in3", latency)`: a brick of the output's machine, type `cross-wire`; each change delivered at the sender's world time plus the latency as a timer of the receiving machine, after that machine's own timers at the tick and before its link messages; an edge of the world's lookahead graph; refused at sealing below one tick of the receiving machine, between ends of one machine, into an input already driven but one that takes many, from an output also wired in its machine; what is in flight saved by the receiving machine as `state/cross-wires`; `uam_line_latency`), the wired-OR and fan-out wire bricks (`uam_wire_or`, `uam_wire_fanout`: no state of their own, their outputs set from the drivers after a restore), listing a brick's ends with their levels and peers (`uam_brick_nlines`, `uam_brick_line_at`, `uam_brick_input_line`, `uam_line_level`, `uam_line_peer`, `uam_line_path`), and for tools an observer of every change a wire carries (`uam_machine_add_line_observer`: `--trace irq`) and an input a tool holds high, ORed with its wires (`uam_line_drive`: the monitor's `irq`); either one taps the machine's wires (each signal's sink swapped for one that tells the observers and forwards) while it is there, and the wires are plain signals again once none is | `src/machine/wire.c`, `src/machine/seal.c` |
| `port.h` | Port ends and joins: a brick declares the ends it calls through (`uam_port_need`, with a `uam_port_ref` sealing fills, `UAM_PORT_REQUIRED` for an end that cannot stay open) and the ends it serves (`uam_port_offer`, a struct of its type's functions and their context) while it is created (a hart's by its ISA module's init); a port type is a named struct of functions (`uam_port_type`, compared by address; the set is open: a header declares its own); a board joins a need to an offer by handle or path (`uam_port_of`, `uam_port_join`, `uam_port_join_named(m, "hart0:inta", "ctc:inta")`; recorded, carried out at sealing after the wires, refused at sealing for unlike types, a need joined twice, an offer joined twice unless its type is `UAM_PORT_MANY`, a required end left open, ends of two machines, a join the wrong way round); the caller makes one indirect call through the filled reference. The types ember ships, each with typed offer, need, reference and call: `uam_port_irq_ack` (`ack(ctx, arg)` returning a small reply), `uam_port_notify` (`notify(ctx, arg)`, several needs per offer), `uam_port_value` (`read(ctx)`, several needs per offer). Listing a brick's ends and their peers (`uam_brick_nports`, `uam_brick_port_at`, `uam_port_peer`, `uam_port_path`: the monitor's `ports`) | `src/machine/port.c`, `src/machine/seal.c` |
| `calls.h` | Calls answered: an altering instrument on a hart or on every hart with call instructions (`uam_calls_create`, type `calls`, or `calls-host` for a handler that consults the host, which recording, replaying and fuzzing refuse), asked before a system call, breakpoint or conditional trap enters the guest's own software: answered, the hart goes on behind it, declined, the exception is taken as ever. [`calls.md`](calls.md) | `src/exec/call.c`, `src/machine/calls.c` |
| `dma_map.h` | A device's addresses translated: the port type `dma-map` (`uam_port_need_dma_map`, `uam_port_offer_dma_map`), the asking and moving (`uam_dma_move`, `uam_dma_translate`), a hart's own translation as the answerer (`uam_hart_offer_dma_map`). [`dma-map.md`](dma-map.md) | `src/machine/dma_map.c` |
| `wait.h` | Running a machine until a time, a frame, a place in the guest's run or a condition (`uam_machine_run_until`), in the words of the scripted input file; the names its conditions know (`uam_machine_set_wait_symbols`). [`record.md`](record.md#waiting-for-the-guest) | `src/machine/wait.c` |
| `slot.h` | Slots (guide to these, the two buses and the media base: [`slots-buses-media.md`](slots-buses-media.md)): a device brick (`uam_slot_add`, type `slot`) between the board and the devices that may sit in it, its occupants, all placed and declared before sealing (`uam_slot_occupant`, `_initial`); it switches their regions (`uam_slot_map`, `uam_slot_region`), lines (`uam_slot_line_out`/`_line_in` with an idle level, `_line_to`; the output `present`) and ports (`uam_slot_port`, `_port_to`: a change writes the needing ends' references). A change is a request of the run at a tick of the machine's clock (`uam_slot_request`: a device, a hook, `--plug`), carried out by a timer between two blocks; or it comes from outside the run (`uam_slot_change`: a person at the monitor's `slot`, a tool, the host program), input that enters at the next tick from a host timer of the class `UAM_TIMER_ORDER_INPUT` and is logged by a recorder (`uam_slot_asked`: one not entered yet, in no snapshot; refused on the threaded runner and while a replay follows its log); the occupant taken out has its brick type's `detach` op called, the one put in its reset. A parked occupant is skipped by every reset, arms no timer and saves its record as any brick; the slot's record holds which is in, the request and the levels, so a restore puts the occupancy back. Refused at sealing: an occupant without `detach`, a required port end into a slot, a region overlapping another brick's. Tools watch with `uam_machine_add_slot_observer` (`--trace slot`) | `src/machine/slot.c`, `src/machine/seal.c` |
| `i2c.h` | The I2C bus: a device brick (`uam_i2c_bus_create`, type `i2c-bus`, 1 to 64 positions) between one controller, which needs its offer `bus` (`uam_port_need_i2c_bus`), and the targets joined to its needing ends `t0`, `t1`, ... (`uam_port_offer_i2c_target`, or a slot's end). Whole transactions, as calls: the controller's `uam_i2c_start`, `_write`, `_read` and `_stop`; a start is offered to every target, those that acknowledge are selected and hear the rest alone, an acknowledge is any's and a byte read the AND of what they send, nobody selected reads 0xFF. Time is the controller's: the bus arms no timer. A slot changed in the middle of a transaction takes its position out of it. The bus's record holds the selected positions and the direction. Tools watch with `uam_machine_add_i2c_observer` (`--trace i2c`). The controller and the targets are a board's; ember has none beyond its tests' | `src/machine/i2c.c`, `src/machine/positions.c` |
| `spi.h` | The SPI bus: a device brick (`uam_spi_bus_create`, type `spi-bus`, 1 to 64 positions) between one controller, which needs its offer `bus` (`uam_port_need_spi_bus`), and the targets joined to its needing ends `t0`, `t1`, ... (`uam_port_offer_spi_target`, or a slot's end). A transfer is a call, `uam_spi_transfer`: 1 to 32 bits out and in at once, in a mode each target is told. The select of a position is an input line of the bus, `select0`, `select1`, ... (1: selected), so the controller's outputs or any other device's pin drive it; a target is told when its select changes. Every selected target is sent the word and the AND of what they send comes back, ones where none is. Time is the controller's: the bus arms no timer. A target a slot puts in under a select that is up is selected as it comes in. The bus's record holds the levels of the selects; a reset leaves them, being their drivers'. Tools watch with `uam_machine_add_spi_observer` (`--trace spi`). The controller and the targets are a board's; ember has none beyond its tests' | `src/machine/spi.c`, `src/machine/positions.c` |
| `backend.h` | Backends, bricks of the world (kind backend): each begins with a `uam_backend` (its brick, its world, its class: chardev, netdev, blockdev, video, audio or input, a store's mode, the device that took it) and its type's ops with a `uam_backend_ops` (the brick type, named after the constructor: `chardev-stdio`, `netdev-udp`, `blockdev-file`, ...; a stream's `live` op); opened in a world under a name (each constructor takes the world and the name first), in no machine's list and in no snapshot's brick list, listed by `uam_world_next`, found as `/name` (`uam_world_find`), a name clash refused naming the holder, opened at any time (before or after the machines, after sealing), closed by the world after its machines, the last opened first, or early (`uam_backend_close`); taken by the device whose seal op sets a stream's frontend, or by a storage controller (`uam_backend_take`); live streams (`uam_backend_live`: input from the host now, not held, not output only) are what `UAM_NEED_DETERMINISTIC` refuses once a device took them; a store says it is read-only, volatile or persistent (`uam_backend_store_mode`), and a persistent store taken by a device notes its machine unrestorable itself; input enters a stream only through `uam_stream_input(backend, time, data, len)`, stamped with the time on the clock of the machine whose device took it (`uam_backend_now`), and a stream's observers (`uam_stream_add_observer`, a subscriber list) see it with that time; what a stream holds undelivered, and a script's place mid-way, is saved with that machine as the record `backend/NAME`, only when there is any; so is an output stream's chain (the `chain` and `set_chain` ops: the video and audio digest sinks), last and left out of the state digest | `src/machine/backend.c`, `src/machine/snapshot.c` |
| `media.h` | The media base, a library a device that keeps sectors embeds, one `uam_media` for each drive it has (`uam_media_init`, in its create function): the media a drive may hold, stores declared before sealing (`uam_media_declare`) and taken by the device; requests (`uam_media_read`, `_write`) that complete in order, inside the call or, with a latency (`uam_media_set_latency`), at a tick of the device's clock, by the device's `done`; a change of medium, asked for by the run (`uam_media_request`, `--medium`) or from outside it (`uam_media_change`, the monitor's `medium`: input, logged by a recorder), made as a change of a slot is and by the same code: what waits fails, the new medium goes in, `changed` is called; and the state of it all (`uam_media_save`, `_restore`, the last things of the device's own), the bytes of a controller that saves its store itself where one medium is declared, in, and nothing waits. A drive's name to tools and logs is `DEVICE.DRIVE`. No partitions, geometry or erase blocks: the device's | `src/machine/media.c`, `src/machine/change.c` |
| `record.h` | The recorder and the replayer of live input ([`record.md`](record.md)), bricks of the world (kind recorder, one per world, in no snapshot's brick list): a recorder (`uam_world_add_recorder`, `uam_recorder_watch`/`_watch_all`, `_script_spec`, `_begin`, `_end`) keeps what a host poll reads from a watched live stream and enters it from a host timer of the taking machine's root clock at the poll's time plus one tick (order class `UAM_TIMER_ORDER_INPUT`), as much as the stream has room for, takes what a hub outside the process sends a link node at the node's gate (`uam_recorder_watch_node`; a message goes into the node's saved queue as it comes), each entry written to the log (format 4: brick lists, start and its digest, sources (the watched streams, the link nodes, and every slot and drive of the world: `uam_slot_change`'s and `uam_media_change`'s entries) and their places at the start, scripted streams' digests, the stores devices took with their images' digests, entries, a closing record with every machine's digest, the world's digest, time and last bound, pending times, every digest sink's chain, every source's place; a machine that writes through to a host file is refused); a replayer (`uam_world_add_replayer`, `_begin`, `_until`, `_compare_media`: also compare the digest sinks' chains, `uam_replayer_result`) enters the logged entries at their times and reads no host input on those streams, puts the logged messages into the queues of the nodes connected to it (`uam_replayer_connect`: no hub), refusing a world that differs from the log; each stream's place (entries and a chained hash) is the taking machine's state (`replay/STREAM`), so a snapshot taken while recording or replaying replays from the middle of the log, a restore during a replay puts it at the snapshot's place, and a restore while recording ends the log and begins the next (`uam_recorder_log`: PATH, PATH.1, ...); `uam_recorder_stop_input` for a signal's stop; any board on the turn runner, replay on the threaded runner too; `uam_record_tool_write`, the check the monitor and gdb make before a write (refused while recording, ending a replay as diverged); a node on a hub that keeps time is refused at begin where its machine has several harts on cycle clocks or is one of several | `src/machine/record.c` |
| `blockdev.h` | Fixed-size sectors between a storage controller (AHCI, NVMe, IDE, floppy) or a flash and the host, a store backend (`backend.h`): read, write, flush; volatile (the default: writes in an in-memory overlay, the image file never changed), written through (`UAM_BLK_WRITE_THROUGH`, a persistent store) or read-only; or in host memory, zeroed (`uam_blockdev_create_memory`), a volatile store without a file; a volatile overlay is saved and restored with its controller's snapshot state; a digest of the image as it was opened (`uam_blockdev_identity`); what of the image is no whole sector (`cut`) | core interface; the file backend in `src/host` |
| `chardev.h` | Byte streams between a device and the host (UART consoles), a stream backend (`backend.h`); input can be held back until the run starts (`uam_chardev_hold`); any number of observers of guest output (`uam_chardev_add_tap`, a subscriber list: `--trace console`, the monitor's expect and tap) | core plumbing; backends in `src/host` |
| `netdev.h` | Ethernet frames between a device and the host (NICs, switches, radio "air"), a stream backend (`backend.h`) | core plumbing; backends in `src/host` |
| `video.h` | Video streams, a backend class (`UAM_BACKEND_VIDEO`): frames out of a machine with their virtual times (`uam_video_frame(v, time, w, h, format, pixels, stride)`; XRGB8888, what `uam_vga_render` gives, or RGB888), output only (never live, no input, no observer, not watched by a recorder); a digest sink's chain (its count and running digest) state of the machine that took it, saved as `backend/NAME` once begun and left out of the state digest (a restore puts it back), every other sink keeping what it wrote; the frame digest (format- and stride-independent); the sinks `digest` (each frame's time and digest, a running digest, the count), `file:PREFIX` (a binary PPM a frame, `PREFIX<n>.ppm`) and `pipe:PATH` / `fd:N` (a 32-byte header and RGB888 pixels a frame, a frame the reader has no room for dropped whole, never blocking) | `src/machine/backend.c`; sinks in `src/host/video_backends.c` |
| `audio.h` | Audio streams, a backend class (`UAM_BACKEND_AUDIO`): samples out of a machine in chunks with their virtual times, at the device's rate (`uam_audio_samples(a, time, rate, channels, format, data, n)`: n frames of `channels` interleaved samples, signed 16-bit in host order or unsigned 8-bit), output only (never live, no input, no observer, not watched by a recorder); a digest sink's chain state of the machine that took it, as video's; no resampling, pacing or host audio; the chunk digest (of the samples' values: format- and host-independent); the sinks `digest` (each chunk's time, digest and frames, a running digest, the counts), `wav:PATH` (16-bit PCM, its header right after every chunk; a new rate or channel count begins `PATH.1`, `PATH.2`, ...) and `pipe:PATH` / `fd:N` (a 40-byte header and S16 little-endian samples a chunk, a chunk the reader has no room for dropped whole, never blocking; the pipe writer shared with the video sinks) | `src/machine/backend.c`; sinks in `src/host/audio_backends.c`, `src/host/media_sink.c` |
| `gfx_sink.h` | Streams of 3D calls, a backend class (`UAM_BACKEND_GFX`), output only and in no snapshot, digest or recording: the sinks `digest`, `file:PATH` and `pipe:PATH` (whose slow reader is waited for on the host, up to a limit), `uam-run --gfx`. The stream itself is `gfx_stream.h`, a device joins it with `dev/gfx_capture.h` ([`gfx.md`](gfx.md#the-capture-stream)) | `src/machine/backend.c`; sinks in `src/host/gfx_backends.c`; `src/gfx/capture.c`, `reader.c`, `stream.c`; `devices/gfx_capture.c` |
| `input.h` | Input streams, a backend class (`UAM_BACKEND_INPUT`): typed events into a machine, `{device, kind, code, value}` of four kinds (a key, a pointer button, relative motion along X, Y or the wheel, an absolute axis), keys in ember's own numbering (`uam_key`, `uam_key_name`, `uam_key_from_name`; what a key becomes is the frontend's); an entry is a list of events in a fixed encoding (8 bytes an event, little-endian, `uam_input_encode`/`_decode`) entered with `uam_stream_input`, so the recorder and the replayer take it as a chardev's bytes; the frontend (`uam_input_set_frontend` in a device's seal op, `uam_input_accept_input`) takes whole events, the rest queued (256), the queue the taking machine's state as a chardev's ring; held until the run starts (`uam_input_hold`); a live source is a program's (`uam_input_new` with its ops, `uam_input_push`, `uam_host_add_input`); a tool's events (`uam_input_enter`: one entry at the machine's time plus one, recorded and replayed as live input is; `uam_input_parse` an event line; `uam_input_tool_open` a stream nothing else feeds); the scripted input file (`uam_input_script_open`/`_create`, `_watch`: a console script's grammar, steps `expect`, `wait`, `at`, `down`/`up`/`press`, `type`, `button`, `click`, `move`, `wheel`, `axis`, `device`, and the waits `frame N`, `wait N frames`, `on WHERE`, `poll TIME COND`; `uam_input_script_check` reads one without opening it; its wait a timer of the taking machine, its place saved, named in a recorder's log by its digest) | `src/core/input.c`, `src/machine/input_tool.c`, `src/machine/backend.c`, `src/machine/snapshot.c`; the script in `src/host/input_script.c` (its text shared with the console script, `src/host/script_text.c`) |
| `link.h` | Links: timestamped messages (a payload of exact length, a key, flags, a kind; no protocol) between a device model and whatever it is connected to. Ports with a frontend and an unbounded queue; a node per machine with its clock (ticks to the hub's time unit and back), delivery at a message's time, after the tick's ordinary timers and cross-wire changes and before input, the grant it may run to and the waiting for more (an idle machine's promise to stay quiet), its saved state; the transport interface a hub connection implements; the hub (buses and their media, granting in the loose and exact modes, members, a node of this process attached). Three ways of keeping time, the hub's choice: free (default), loose, exact (see [`link.md`](link.md)) | `src/core/link.c`, `src/core/link_hub.c`; transports to other processes in `src/host` |
| `world.h` | The world a board fills (`uam_board.build(world, config)`): `uam_world_new`, `uam_world_free` (its machines in the reverse order of creation, each with its bricks, the last placed first), machines created in it by name (`uam_machine_new(w, "main")`, names unique in the world), `uam_world_machine`, `uam_world_nmachines`, `uam_machine_world`, bricks found by path (`uam_world_find`: `machine/brick`, `brick` in a world of one machine, or `/name` for a brick of the world: its runner, its backends); links between its machines: a machine's link ports (`uam_machine_add_link_port`, its node named after it and held by the world, bound at the rate of the machine's clock), the world's hub (`uam_world_link_hub`), sealing (`uam_world_seal`: the recorded joins carried out, fit, the seal ops, the nodes bound, the first reset; after it nothing is placed and nothing joined (`UAM_ERR_SEALED`, one line), and before it a machine neither resets nor runs; `uam_world_sealed`, `uam_world_require` for a tool's needs; `uam_link_node_bind` for a node of the caller's own), detaching and attaching them (`uam_world_unlink`, `_relink`); the world's own bricks, of no machine, in the order placed (`uam_world_next`): its backends (`backend.h`, freed after the machines) and its runner, a brick of kind runner (`uam_world_runner`; the turn runner, type `turn-runner`, placed with `uam_world_add_turn_runner` or made by sealing, one per world), which runs one machine's harts (`uam_machine_run`) and the machines in turn (`uam_world_run`, where each machine's turns stand; the lookahead graph, grants, `uam_world_set_end`, `_stop`, `_resume`, `_step`, `_step_until`, `_caught_stop`, world time: [world.md](world.md#time-and-turns)) and holds the host loop (`uam_host_attach(h, w)`), or the threaded runner, type `threaded-runner` (`uam_world_add_threaded_runner` with its config: workers, `group_below`, `spin_ns`, `perturb_seed`), which runs the same turns over thread groups on several host threads with the turn runner's result, and its queries `uam_world_workers`, `_thread_groups`, `_thread_group`, `_ahead`, `_worker_stats` ([threads.md](threads.md#the-threaded-runner)) | `src/machine/world.c`, `src/machine/world_link.c`, `src/machine/turn_runner.c`, `src/machine/threaded_runner.c`, `src/machine/crossing.c`, `src/machine/seal.c` |
| `name.h` | Names in the tools, one grammar for every tool: `[MACHINE/]BRICK[:END]` (a brick, or a line or port end of it; `/NAME` a brick of the world) and the selectors `hart=NAME` and `space=NAME` on an option, a rule or a command that acts on one. `uam_name_resolve(w, in, path, want, &ref, err, n)` finds a brick, a line end or a port end (the machine part optional in one machine or where the name is read in one; a bare name ambiguous in a world of several), with errors that name what was not found and list what there is; `uam_name_hart`, `uam_name_space` take one of a machine's harts or spaces; `uam_name_take` takes the selectors off a comma list (the one parser of them) and `uam_name_select` resolves them with their defaults: without `hart=` what runs on harts runs on every hart, without `space=` what watches memory is on the space of `hart=`, else the machine's first; a virtual address translates through `hart=`, else the first hart of the space. The runner's options, rules and the wiring calls (`uam_wire_named`, `uam_port_join_named`) resolve through it | `src/machine/name.c` |
| `machine.h` | Composition: a machine's harts, all equal (`uam_machine_add_hart` by name, `uam_machine_add_harts` named `hart<i>`; of any ISAs, unlike ones together; a hart after sealing or after any hart's instrument is refused; a tool that cannot name a hart takes `uam_machine_default_hart`, the first), the joins a device's create function or a board records (wires between line ends, `wire.h`; ports between port ends, `port.h`; `uam_device_set_clock`; carried out at sealing), the machine's reset requests as a brick (`uam_machine_resets`: inputs "reset:system" and "reset:cpu", which take any number of wires, and notify offers of the same names), reset domains (`uam_reset_domain(m, name, parent)`, a brick of kind machine and type `reset-domain` with the line input `reset`, its pending request saved as the record `state/reset-domain/NAME`; `uam_reset_domain_add` puts a device, a hart or a domain under one, a recorded join refused at sealing for a brick under two domains, one of another machine, a cycle; a rising edge or `uam_reset_domain_pulse` resets what is under it, between blocks, with `UAM_RESET_DOMAIN`, a hart at its reset pc; `uam_reset_domain_of`, `_member`), its stop request as a brick (`uam_machine_stops`: the notify offer "stop:status", whose argument is the exit status), a device's `UAM_ACC_BOARD` bits as a master (`uam_device_set_access_bits`, before sealing), devices created in their machine before sealing (`uam_device_new`, the common part of every device's create function: allocate, name, place; the machine frees the device after its `destroy` op, which frees only what the device allocated itself), what a board sets (`uam_machine_set_board_name`, `_set_reset_pc`, `_set_board_data`; reset hooks, any number, told the kind and the domain: `uam_machine_add_reset_hook`; a reset as the guest requests it, done now: `uam_machine_perform_reset`), the handles (`uam_machine_hart`, `_space`, `_clock`), running it (`uam_machine_run`, the world runner's entry for one machine; `_stop`, `_set_max_time`, `_set_max_stall`: a stop or reset request is the machine's and ends the block of whichever hart runs; `_ended_by`: the hart that ended the last run, NULL when no one hart did), what a frame is (`_set_frames`, `_frame_at`), resets (device reset line, board reset hook), board registry (process-wide: written before any world is sealed, read by any thread after; a registration while a sealed world is alive is refused with `UAM_ERR_SEALED` and a line), board config (RAM, unknown-MMIO policy, console, options, named images, named network ports, named link ports), extra snapshot state (`uam_machine_add_state`), named inputs a board publishes (`uam_machine_add_input`: a UART FIFO, a DMA buffer), several harts (each with its own translation cache, sharing the clock and, unless set to another space, the address space; a per-processor device tells them apart by the master of the access it serves, `uam_device_access`, and `uam_machine_current_cpu` is for diagnostics) and observers on all of them (`uam_machine_add_pc_hook`, `_add_exc_hook`, `_add_irq_hook`, `_add_cpu_observer`, `_add_pass`, `_get_stats`), ABI handshake | `src/machine`, `boards/*` |
| `snapshot.h` | Machine snapshots: take / restore in memory (incremental against the last baseline), save / load files; snapshot file format version 6; a world's snapshot (`uam_world_snapshot_take`, `_restore`, `_save`, `_load`, `_digest`: every machine, the runner's turns and the messages the hub holds on an arbitrated bus, between two runs of the world; machines matched by name; `_restore_changed` restores only the machines something reached; one machine of a world of several restored alone is refused); each carries its machine's brick list, the sealed bricks then the altering instruments, compared whole on restore (`uam_snapshot_get_info`, `uam_snapshot_brick_at`), and the last refusal's line (`uam_snapshot_error`) | `src/machine` |
| `cpu.h` | ISA-neutral hart state (including the coverage state `UAM_OP_COV` counts into, and `insn_pc`, the instruction a bus, system register or helper access is made for), the core services ISA modules may call (`uam_cpu_xlate_changed`, `uam_cpu_xlate_changed_scopes` for a switch on a hart whose caches are kept, ...; the hart's register spaces' `uam_cpu_reg_space_read`/`_write` are in the core's `uam/bus.h`, for ISA modules alone), the hart's clock (`cpu->clock`: an ISA's timers), its line and port ends (`uam_cpu_brick`, where the module's init publishes them; its inputs go into `uam_cpu_irq_sink`), its architectural id (`uam_cpu_arch_id`), its float context (`cpu->fp`: the rule set and the flags and reports F ops leave for the fold; `uam_cpu_fp_fold`, which the core calls before any read or write of the hart's state from outside), the refusal of a CPU model setter after sealing (`uam_cpu_model_check`), and observers of system register accesses, interrupt input lines, exceptions taken and interrupt handlers entered (`uam_cpu_observer`, added with `uam_hart_add_cpu_observer` or on every hart `uam_machine_add_cpu_observer`: `--trace sysreg`, `--trace irq`, the `--trace exc` summary) | the core |
| `loader.h` | ELF / raw images into guest memory, translated through a hart's reset state (a hart not reset yet is refused), and images a machine places after every system reset (`uam_machine_add_image`) | `src/loader` |
| `exec.h` | The core's (`src/include/uam`). Each hart's translator (`uam_exec`, its settings its own): translation cache (up to eight blocks per pc: those of other privilege keys and address spaces stay), block execution (interpreter, or JIT with optional block chaining), result handling, spin-loop skipping, reset requests, PC hooks, IR passes, edge coverage (`uam_exec_set_coverage`), compare logging (`uam_exec_set_cmp`, `uam_exec_cmp_attach`: the compare pass and the state `CMPLOG` reports to), the exception and interrupt observers (`uam_exec_add_exc_hook`, `uam_exec_add_irq_hook`), an execution history ring (`uam_exec_set_history`: `--history N`), stops at the faulting instruction, requested from inside a refused access (`uam_exec_request_fault_stop`, `uam_exec_request_stop_at_fault`: guards with `UAM_STOP_GUARD`, `--unknown-mmio stop`), a callback at the next instruction boundary, requested from inside an access (`uam_exec_request_call`: access rules), translation counters, F ops (a call of the core's entry point on both backends; on the x86-64 JIT a host instruction where REDESIGN 20.4's run-time checks pass, `UAM_JIT_FNATIVE=0` to turn that off); and a machine's run state (`uam_run`, one per machine, no hart's): the harts in order, stop and reset requests (they end the block of whichever hart runs; one asked from a timer or the host bridge is seen at its tick, before a hart runs, idles or skips a spin's passes), the host bridge (polling, idle), instruction / virtual-time / stall (livelock) bounds, the idle and reset counters, the `uam_origin` provider of its host thread while it runs; the clock counts the running hart's instructions and stands still between runs (on cycle clocks the run loop's cycle form, `run_cycles.c`: the hart's own time, the instruction limit read as a time bound); with several processors the run state interleaves them deterministically in instruction slices on the shared clock (idle skips only when all wait; on cycle clocks rounds of `--quantum` root ticks, timers as barriers), calling `isa->switch_in` for the hart about to run whenever the running hart changes; where the interleaving stands is machine state, so split and restored runs interleave as one run, and a processor's load-reserved reservation ends with its slice | `src/exec` (`interp.c`, `tcache.c`, `run.c`, `jit.c` with the code generators `jit_x86.c`, `jit_a64.c`) |
| `host.h` | Host side: the chardev/netdev backends' constructors (each takes the world and the backend's name first; which are live; one stdio backend at a time owns the raw terminal, a second refused with a line), the host loop (attached to a sealed world, whose runner holds it, one per world: `uam_host_attach(h, w)`; every machine of the world polls it between blocks and waits in it while idle; either may be freed first), virtual and real-time pacing; for links: the connection of a node to a hub in another process and the server side of it, a port as a chardev or a netdev, a time as written on a command line, the host loop's part (servicing the connection; where an idle machine waits for its grant) | `src/host` |
| `debug.h` | A debugger's access to a machine: a hart's memory read and written without device side effects, in the space it executes in (virtual through its translation, or physical), the `[p:]ADDR+LEN` range syntax, registers of the ISA's debugger view; used by the gdb stub, `--dump-mem` and the monitor | `src/debug` |
| `gdbstub.h` | gdb remote protocol server on top of hooks, watchpoints and `isa->gdb`; a stub serves the processors of one ISA in one byte order, each a thread (all-stop); a machine of several ISAs or orders takes a stub per ISA and order, served together; on a world of several machines a stub per machine, served together all-stop through the world's runner (`uam_gdb_serve_world`) | `src/debug` |
| `monitor.h` | The monitor: a live command channel into a run (Unix socket, loopback TCP, stdio, Ctrl-A m on a raw stdio console), its line / JSON protocol, the run loop that stops and goes on (`uam_monitor_serve`), and commands a board adds (`uam_monitor_add_command`); one monitor over a world of several machines (`uam_monitor_create_world`: a machine's monitor per machine, run control the world's); `docs/monitor.md` | `src/monitor` |
| `runner.h` | The stock command line as a library entry point (`uam_run_main`; one call at a time per process, [`threads.md`](threads.md)), and runner extensions: options plus setup/attach/finish callbacks that contribute coverage sites, iteration boundaries or a fuzz frontend without the runner knowing what they are for | `src/runner`; stock extensions in `fuzz/stock_exts.c` |
| `boards.h` | The stock boards and their registration, and board helpers (`uam_board_add_mmio_rules`, `uam_board_add_uart_input`, `uam_board_open_disk`, `uam_board_clock_option`: `-o clock=insn\|unit`) | `boards/stock.c`, `boards/mmio_rules.c` |
| `pass.h` | IR → IR transformations run on every new block, after the optimizer and before native compilation (instrumentation); the IR profiles a pass knows (`uam_pass.profiles`: sealing refuses a hart whose ISA emits a profile one of its passes does not know); block editing helpers | `analysis/*`; placed with `uam_hart_add_pass` or on every hart `uam_machine_add_pass` |
| `coverage.h` | Edge coverage as an observing instrument on one hart or on every hart of the machine (`uam_coverage_create` with sites, `uam_coverage_create_blocks` with block options): the first hart it covers counts in the caller's state, the others in copies of it the instrument keeps (`uam_coverage_state`), one coverage per hart; removed, the harts count no more. Each group of harts counts in buckets of its own (`uam_cov_groups` works the groups out by ISA, by hart or as one; `uam_coverage_set_groups`) | `src/machine/coverage.c` |
| `instrument.h` | Instruments: bricks of kind instrument placed on a hart, an address space or the whole machine at any time, sealed or not (`uam_instrument_new`, what an instrument's own create function calls; `uam_instrument_remove`, `_target`), named in the machine's namespace beside its bricks and listed apart from them in the order placed (`uam_machine_ninstruments`, `_instrument_at`, `_find_instrument`; `uam_machine_find` and `uam_world_find` reach them too); observing, or altering (`UAM_BRICK_ALTERING` on the type, or the `altering` op per instance: the altering ones placed when a snapshot is taken are part of its brick list); state kept in snapshots as a named record through the brick's save and restore ops (`uam_instrument_save_as(i, "NAME")`: the record `state/NAME`); `uam_machine_find_instrument_type` finds the first of a type. Every tool that sits on a hart, a space or the machine is one, each with its own create call: `coverage`, `mmio-rule`, `cmp`, `history`, `trace` (executor traces), `frames`, `guards`, `heap`, `rules`, `uninit`, `hook` (a board's altering pc hooks, `uam_hook_create`), and the runner's `uam-run,trace`; the monitor's `bricks` lists them with their targets | `src/machine/instrument.c` |
| `guard.h` | Guarded and watched guest memory: byte ranges of one address space (virtual or physical, around an anchor) whose data accesses stop the run at the instruction (`UAM_STOP_GUARD`), become a bus fault for the guest, or are logged, held by a guard set (`uam_guard_set_create`, an observing instrument of type `guards` on a space, the machine's first by default; `uam_guard_add` and `uam_guard_remove` put guards in and take them out); the machine's record of hits and its observers; the text form `--guard`/`--watch` and fuzz redzones use | `src/machine` (on bus fault watches and `uam_exec_request_fault_stop`) |
| `mmio_rule.h` | Per-register MMIO rules (`zero`, `echo`, `fixed:VALUE`, `fault`, `input`, with `set`/`clear` masks and a register width), their text form (`uam_mmio_rule_parse`), the input stream `input` rules read (`uam_mmio_input`), and each rule as an altering instrument on an address space, placed and removed at any time (`uam_mmio_rule_create`, `uam_instrument_remove`, `uam_mmio_rule_info`): not a device of the machine, its state the record `state/mmio:NAME` | `src/machine/mmio_rule.c` |
| `rules.h` | Rules: at a guest pc or after a data access to a range, an optional condition on the processor's registers and memory, and actions (store into a register or RAM, at once or a number of ticks later; log values; dump memory; stop), written as text (`pc=ADDR,if COND,set DST=EXPR,...`, `write=p:ADDR,len=N,...`) with C's expressions; rule sets, per-rule counts, rules turned off and on again (`uam_rules_enable`: the monitor's `rule off`), and what a snapshot must keep (the fire counts of `count=N` rules, the pending stores of `delay=N` rules). A rule set is an instrument on the whole machine (type `rules`, `uam_rules_create`), altering from its first rule with a `set` action. What `--on`/`--on-file` use, and what a board can carry to stand in for something it does not model | `src/machine/rules.c` (on PC hooks, bus watches with `uam_exec_request_call`, scheduler timers and debug accesses) |
| `frames.h` | Call tracking: the frame pass (`UAM_OP_FRAME` before every exit a lifter marked a call, a return or an exception return), the per-processor stack of frames it keeps, the set of return addresses, and on a machine the observing instrument `uam_frames_create` (type `frames`, on a hart or every hart, the record `state/frames`) and its backtrace; the return guard on top is `guard.h`'s `uam_frames_guard` | `analysis/frames.c` (the pass), `src/exec/frames.c` (the state), `src/machine/frames.c` (the instrument, snapshots, the guard) |
| `uninit.h` | The check for reads of memory nothing wrote (`--fuzz-uninit`, opt-in), an instrument of type `uninit` (`uam_uninit_create`, one per machine) on a space or on every space of memory, observing while disarmed and altering while armed: which RAM pages the boot wrote (a bitmap per RAM store, in every address space it covers but the harts' register spaces, saved in snapshots as its record `state/uninit`), exclusions (physical ranges of one space), and arming the bus's lazily filled pages for a second run of an input; the fuzz harness does the comparison (`uam_fuzz_result.uninit`), the guarded heap fills fresh allocations while it is armed | `src/machine/uninit.c` (on `bus.h`: `uam_bus_written_*`, `uam_bus_lazy_arm`, and `uam_bus_set_digest` for what the devices were sent) |
| `heap.h` | The guarded heap: an allocator for an arena of guest memory that a board runs in place of the firmware's own (the board hooks the firmware's functions; ember names none), with redzones, a quarantine and byte-exact checks of every guest access to the arena (in one address space, the instrument's target: the machine's first by default); an altering instrument of type `heap` (`uam_heap_create`, the record `state/heap/NAME`); hits are guard hits | `src/machine/heap.c` (on a checked bus watch, `uam_bus_add_check`) |
| `fuzz.h` | The persistent-mode fuzz harness (boot to a begin pc, snapshot, one restore per input, verdicts with the hart that crashed and its group) and its frontend interface; an input read as events of an input stream (`uam_fuzz_events`); the replay frontend | `fuzz/` (see [`fuzzing.md`](fuzzing.md)) |
| `cov.h` | The edge-coverage pass: `UAM_OP_COV` at a table of guest pcs (or at every block start), knowing nothing about where the table came from | `analysis/cov.c` |
| `fuzz_campaign.h` | The campaign engine: what a fuzzer keeps between runs (the coverage classes, paths and crashes seen), the judgement of each new run against it, and batches of mutations of one corpus entry, with the input-to-state and trim stages | `fuzz/campaign.c` |
| `fuzz_mutate.h` | The input mutator: havoc operators picked by weight, splicing, dictionaries; deterministic from its seed | `fuzz/mutate.c` |
| `fuzz_i2s.h` | Input-to-state candidates: for each compare a run logged (`cmp.h`), the inputs that put one operand where the other was found | `fuzz/i2s.c` |
| `common.h` | Types every module shares: status codes, the bit-vector helpers that implement the IR's width rules, logging (a threshold and a stamp switch, atomic, `uam_log_get_threshold`/`_set_threshold`, `uam_log_get_stamp`/`_set_stamp`; each line written with one call), the origin of the current access (`uam_origin_get`, a provider per host thread), subscriber lists, the ABI version (`UAM_ABI_VERSION`) | the core |
| `access.h` | Memory access attributes (byte order, alignment, physical, unprivileged, ...): the vocabulary the IR's memory ops and the bus share, so that neither header includes the other; and the record of an access (`uam_access`: the master, a hart or a DMA device or NULL for a tool, and the flags with the master's state bits, `UAM_ACC_USER`, `UAM_ACC_SECURE` and the board's four `UAM_ACC_BOARD`) | data only |
| `cmp.h` | The compare pass (`UAM_OP_CMPLOG` in front of each compare it recognises in the IR, flags ISAs' compares and constant offsets included) and the state it reports to: the log of a run's distinct (site, a, b), for a fuzzer's input-to-state stage; on a machine, the observing instrument `uam_cmp_create` (type `cmp`, on a hart or every hart; `uam_cmp_attach` detaches and attaches its state) | `analysis/cmp.c` (the pass), `src/exec/cmp.c` (the state, `uam_exec_set_cmp`), `src/machine/hart_tools.c` (the instrument) |
| `fp.h` | The software floating-point core: binary32, binary64 and the x87's 80-bit format as raw bits (`uam_fpv`), an architecture's parameter set (`uam_fp_arch`: the NaN rule and default NaN, the signalling-NaN convention, tininess before or after rounding, the invalid result of infinity times zero plus a quiet NaN, when a denormal operand is reported: always, or only where nothing of higher precedence is there as SSE's MXCSR.DE) and the five sets ember defines (`uam_fp_mips`, `_ppc`, `_xtensa`, `_sse`, `_x87`), the context of a call (`uam_fp_ctx`: the set, the rounding mode, flush-to-zero and denormals-are-zero, the exponent-wrapped results, the x87 precision) and the flag word it accumulates (the IEEE exceptions, the invalid operation's causes, `TINY`, `ROUNDED_UP`, `DENORMAL`); the operations: add, subtract, multiply, divide, square root, fused multiply-add (with the negations and NaN orders of the architectures), conversions between formats and with integers, make-integral, scale, exponent, significand, the partial and full remainders, compare, min/max, class, quiet; and the 80-bit format's elementary functions for the x87 transcendentals (2^x - 1, y log2 x, y log2(x + 1), atan2, tan, sin and cos: below one unit in the last place, not correctly rounded, the argument of tan, sin and cos reduced with the mathematical pi). and, apart from these, binary32 with the SPU's extended range (`uam_fpxr_*`: exponent 255 an ordinary exponent, truncation, no subnormal, infinity or NaN). Integer arithmetic only, no floating point of the host: the same bits on every host; linked by every program that runs a hart, through the F profile's entry points | `src/fp/` (`fp_call.c`: the entry points of the F ops, one signature for every op, with the private header `src/include/uam/fp_call.h`; `fp_core.c`: reading a value, the NaN rules, the one rounder, the arithmetic; `fp_conv.c`: the conversions and the rest; `fp_arch.c`: the five sets; `fp_elem.c`: the elementary functions, with their tables in `fp_elem_tab.h`; `fp_xr.c`: the extended range; `fp_int.h`: the 128-bit integer helpers, with the compiler's wide integers or without) |

## 3. Dependency rules

Arrows point to what a module may include. Anything not listed is forbidden.

```
ir            ← nothing (pure data + algorithms over it)
isa/*         → ir, isa.h, state.h, fp.h  (x86 and PowerPC page-table walks also bus.h:
                                         physical reads and accessed/referenced/changed bits;
                                         x86 also its SMM save state and port and physical
                                         helper accesses;
                                         AVR interrupt entry: the return address it pushes;
                                         PIC: a named INDF reached through a banked operand;
                                         AVR32, 6502 and Z80 interrupt entry: the stack
                                         pushes; also clock.h for the hart's clock
                                         (cpu->clock): the timers of ARM, AVR32, MIPS,
                                         PowerPC, x86 and Xtensa; signal.h for the CPU
                                         output lines of MIPS, ARM and AVR32; wire.h and
                                         port.h for the hart's line and port ends its init
                                         publishes and declares)
exec/*        → ir, isa.h, cpu.h, bus.h, sched.h, state.h, exec.h, pass.h, cov.h, cmp.h,
                frames.h (it wires passes in and holds the state they report to), brick.h
                (the reset kinds), fp_call.h (the F ops' entry points)
analysis/*    → ir, pass.h, cov.h, cmp.h, frames.h (never an ISA or a device)
core (bus, sched, signal, chardev, netdev, link, state) → their own headers only
                                         (chardev, netdev: also backend.h, the brick they
                                         begin with and the world's sealing brick, which takes
                                         them; bus: also device.h, whose ops it calls; state.h: also
                                         sched.h and signal.h, whose objects it saves; link and
                                         its hub: also sched.h for its clock and timers and
                                         state.h for what it saves); no host call (no socket,
                                         no file, no clock of the host's)
machine       → public interfaces and the core's (it composes them; loader → loader.h, isa.h,
                                         space.h, hart.h and the core's machine_core.h; the
                                         world: link.h, whose nodes and hub it holds)
devices/*     → brick.h, device.h, signal.h, wire.h, port.h, clock.h, backend.h, chardev.h, netdev.h, link.h, blockdev.h, video.h, audio.h, input.h, state.h,
                other uam/dev/*.h, an ISA's port types (uam/isa/*_port.h: the
                types of the ports a device serves to a hart or calls on one),
                space.h (DMA, the backing store of a ROMD region it owns, a PCI bus's BAR windows),
                machine.h (its create function: uam_device_new, the machine's clock),
                access.h (who makes the access it serves: uam_device_access),
                regs.h (a register table), dma_map.h (addresses another brick translates)
                                         (never ir, never an ISA, never the host)
regs.h        → device.h, machine.h (its create macro passes the ABI layout), state.h
fp.h          → nothing (stdint, stdbool)
src/fp        → fp.h; fp_call.c also cpu.h and ir.h, for the hart's float context and
                the F ops' aux bits (no host call, no floating point of the host, no libm)
boards/*      → everything public except host.h, never src/include/uam; the only place concrete
                modules meet
host/, debug/ → public interfaces (chardev, netdev, link, blockdev, exec, machine, guard); never a concrete device
runner, fuzz/, tools/ → boards + public headers
```

The consequences are deliberate:

- A link knows no protocol: the hub routes by bus and arbitrates by a key it does not
  interpret, and what a message means is the business of the device models at its ends.
  A machine with no link port has no link code on any path and unchanged snapshots.
- A device never knows which CPU is driving it, nor which host backend is behind its chardev.
  For a log line it may ask `uam_origin_get` (`common.h`) which instruction is behind the
  current access: a processor number, a pc and an icount the executor publishes while it
  runs, never a processor object.
- An ISA never knows which devices exist.
- Byte order and access width are the bus's job: a device states its own and the bus adapts.
- A device that resets the chip raises a reset *line*; the board wires it to the machine.
- Analysis passes work for every ISA for free.
- Devices and ISAs never learn about coverage or fuzzing; core and exec code never mention a
  fuzzer's formats.
- The library registers no boards by itself: a program registers the boards it links
  (`uam_boards_register_stock` for the stock ones).

**Binary interface.** Out-of-tree boards and devices embed public structs (`uam_brick`,
`uam_device`, `uam_timer`, ...) and read others (`uam_cpu`), and are compiled separately from
`libuam`, so header/library skew would silently shift field offsets. `UAM_ABI_VERSION`
(`common.h`) is bumped on any change to a public struct layout, enum or function signature,
and `uam_world_new`, `uam_machine_new`, `uam_device_new` and `uam_board_register` are macros
that pass the caller's version and the sizes of the installed structs it embeds or reads
(`uam_abi_layout`: `uam_brick`, `uam_device`, `uam_cpu`, `uam_timer`, `uam_chardev`,
`uam_netdev`, `uam_board`, `uam_board_config`); when they do not match its own, the library
lists the differences and exits with status 2 (`UAM_ABI_EXIT_STATUS`), before touching any of
the caller's structs. A machine and its bus, scheduler and executors are not among them: a
caller never sees their layout (it gets a machine from `uam_machine_new` in a world or from its
caller).

## 4. Source layout

Implemented:

```
include/uam/      common.h access.h ir.h isa.h cpu.h brick.h device.h signal.h wire.h port.h dma_map.h calls.h clock.h space.h hart.h
                  loader.h machine.h world.h backend.h chardev.h netdev.h video.h audio.h input.h link.h host.h debug.h gdbstub.h monitor.h runner.h boards.h
                  state.h snapshot.h pass.h cov.h cmp.h blockdev.h media.h slot.h i2c.h spi.h record.h guard.h rules.h frames.h heap.h wait.h
                  name.h instrument.h coverage.h regs.h fp.h
                  uninit.h mmio_rule.h
                  fuzz.h fuzz_campaign.h fuzz_mutate.h fuzz_i2s.h
include/uam/dev/  clint.h plic.h gic.h uart16550.h test_finisher.h unknown_mmio.h unimp.h
                  virtio_net.h clock.h i8259.h i8254.h mc146818.h apic.h hpet.h
                  i8042.h acpi_pm.h pc_misc.h pci.h ahci.h nvme.h cfi_flash.h ipi.h
                  i8237.h ide.h fdc.h vga.h lpt.h gptimer.h avr32_intc.h mcs51_timer.h
                  mcs51_serial.h mcs51_port.h z80_ctc.h pic32_intc.h spu_mfc.h
include/uam/isa/  riscv.h mips32.h arm.h x86.h ppc.h avr.h avr32.h pic.h mcs51.h m6502.h z80.h
                  xtensa.h spu.h avr_port.h mips32_port.h pic_port.h spu_port.h x86_port.h (the
                  port types a device serves to a hart or calls on one)
src/include/uam/  bus.h sched.h exec.h machine_core.h hot.h (the core's; hot.h: UAM_HOT, the
                  run's hot path in one group of sections) fp_call.h (the F ops' entry
                  points, for the interpreter and the JITs) positions.h (the positions of a
                  peripheral bus)
src/ir/           builder.c verify.c print.c opt.c pass.c ir_eval.h
src/fp/           fp_core.c (reading a value, the NaN rules, the one rounder, the arithmetic)
                  fp_conv.c (conversions, make-integral, scale, remainders, compare, min/max,
                  class) fp_arch.c (the five architecture sets) fp_elem.c fp_elem_tab.h
                  (the x80 elementary functions and their tables) fp_int.h (128-bit integer
                  helpers, the unpacked form) fp_xr.c (the SPU's binary32 with an
                  extended range) fp_call.c (the F ops' entry points: one
                  signature, the hart's flags and reports; libuam-fp.a)
src/core/         bus.c sched.c common.c chardev.c netdev.c input.c (an input stream's
                  queue, the events' encoding, key names) state.c link.c (ports, nodes, timed
                  delivery, grants, a node's saved state) link_hub.c (the hub: routing, granting)
                  regs.c (register tables: the check, the index, access, reset, the save plan)
                  regs_names.c (register names, the listing, the regs op) regs_int.h
src/exec/         interp.c interp_cycles.c (the interpreter's cycle form) interp_bus.c
                  (its form for a bus-timed hart) bus_timing.c (due timers before a device
                  access, the sample point, stalls and steals, the JIT's bus bridges)
                  stepped.c (the stepped interpreter, a test executor) tcache.c run.c call.c (a call offered
                  to the instruments that answer calls)
                  run_cycles.c (the run loop's cycle form) run_loop.inc (the run loop's
                  body, in both forms) cpu.c jit.c jit_x86.c
                  jit_a64.c jit_vop.c (native V ops: slots in host vector registers)
                  jit_x86_vop.c jit_a64_vop.c (their instructions)
                  coverage.c cmp.c frames.c vop.c (the V profile's operations) spin.c jit.h
                  jit_impl.h execops.h vop.h spin.h
analysis/         cov.c (the edge-coverage pass) cmp.c (the compare pass) frames.c (the frame pass)
src/loader/       loader.c
src/machine/      machine.c world.c world_link.c (a node bound to its machine, the world's
                  hub) seal.c (joins recorded and
                  carried out, fit, sealing's phases) wire.c (line ends, the wire bricks, a
                  wire carried out) port.c (port ends, the port types ember ships, a join
                  carried out) slot.c (slots: what is in, the switching)
                  media.c (the media base: requests, drives) change.c (one request for a change
                  of a slot or a drive, by the run or from outside)
                  i2c.c spi.c (the I2C and the SPI bus) positions.c (a peripheral bus's positions)
                  turn_runner.c (the world's runner: the lookahead graph, grants, turns) remote.c (remote windows, the owner's catch-up) reset_domain.c (reset
                  domains) clock_node.c (clock nodes and cycle clocks) handles.c (harts, the space and the clock as handles) snapshot.c guard.c (guard sets, on bus fault watches) rules.c (rules, on PC
                  hooks) frames.c (call tracking
                  and the return guard, an instrument) heap.c (the guarded heap) uninit.c (the
                  written-page record and the fill for --fuzz-uninit) instrument.c
                  (the instruments' base) coverage.c mmio_rule.c hart_tools.c (compare
                  logging, history, executor traces and a board's altering hooks, on harts)
                  input_tool.c (what a tool enters into an input stream)
                  calls.c (the instruments that answer calls) dma_map.c (the translation port,
                  a hart's view behind it) wait.c wait_core.h (waits, a script's and a tool's)
                  backend.c (backends as bricks of the world: opening, the world's list,
                  taking, liveness, stores, closing; a video stream's frame and counts, an
                  audio stream's chunk and counts)
                  record.c (the recorder and the replayer of live input, the log)
                  name.c (the one resolver of the names tools take: bricks, ends,
                  hart= and space=)
src/host/         chardev_backends.c netdev_backends.c blockdev_file.c hostloop.c
                  video_backends.c (the video sinks: digest, file, pipe; the frame digest)
                  audio_backends.c (the audio sinks: digest, WAV, pipe; the chunk digest)
                  gfx_backends.c (the sinks of 3D calls: digest, file, pipe)
                  media_sink.c (what the video and audio sinks share: the pipe writer, the
                  fd:N spec; media_sink.h, internal)
                  link_wire.c (the wire protocol, the node's transport, the hub's server)
                  link_adapters.c (a port as a chardev or a netdev)
                  script_text.c (what the console script and the scripted input file share:
                  escapes, step lines, the pattern matcher; script_text.h, internal)
                  input_script.c (the scripted input file)
src/debug/        gdbstub.c debug.c (memory and registers as a debugger sees them)
src/monitor/      monitor.c (clients, ways in, the protocol, the run loop and run control)
                  monitor_inspect.c (registers, memory, map, history, bt) monitor_instr.c
                  (breakpoints, guards, watches, rules) monitor_state.c (snapshots, reset,
                  devices, heaps, line ends and held inputs) monitor_io.c (consoles, inputs, slots, drives, links)
                  monitor_int.h
src/runner/       runner.c trace.c trace.h (the --trace kinds, --history, the summaries)
                  plug.c plug.h (--plug, --medium: changes of a slot or a drive at ticks, an
                  altering instrument)
isa/riscv/        rv_lift.c rv_system.c rv.h (private)
isa/mips32/       mips_lift.c mips_system.c mips16.c (MIPS16e) mips_umips.c (microMIPS)
                  mips_fpu.c mips_dsp.c (the DSP ASE) umips_dsp.h mips.h (private)
isa/arm/          arm_lift.c (A32 and the shared emitters) arm_thumb.c (T16/T32) arm_system.c
                  arm.h (private)
isa/ppc32/        ppc_lift.c ppc_fpu.c ppc_vec.c ppc_vec_ops.c ppc_vec_fp.c ppc_mmu.c ppc64_mmu.c ppc_booke.c
                  ppc_system.c ppc.h ppc_vec.h (private)
isa/avr8/         avr_lift.c avr_system.c avr_des.c avr.h (private)
isa/avr32/        avr32_dec.c avr32_op.h avr32_lift.c avr32_dsp.c avr32_system.c avr32.h (private)
isa/pic8/         pic_lift.c pic_system.c pic.h (private)
isa/mcs51/        mcs51_lift.c mcs51_system.c mcs51.h (private)
isa/m6502/        m6502_lift.c m6502_system.c m6502.h (private)
isa/z80/          z80_lift.c z80_system.c z80.h (private)
isa/xtensa/       xtensa_decode.c xtensa_opc.h (generated) xtensa_lift.c xtensa_system.c
                  xtensa_fpu.c xtensa.h (private)
isa/spu/          spu_opc.h (the instruction table) spu_decode.c spu_lift.c
                  spu_chan.c spu_fp.c spu_system.c spu.h (private)
isa/x86/          x86_decode.c x86_decode.h x86_lift*.[ch] x86_string.c x86_sse*.c x86_x87.c
                  x86_helpers.c
                  x86_mmu.c x86_seg.c x86_task.c x86_msr.c x86_smm.c x86_gdb.c x86_system.c
                  x86.h (private)
devices/          clint.c plic.c gic.c uart16550.c test_finisher.c unknown_mmio.c unimp.c
                  virtio_net.c i8259.c i8254.c mc146818.c lapic.c ioapic.c hpet.c
                  i8042.c acpi_pm.c pc_misc.c pci.c ata_core.c ahci.c ide.c nvme.c cfi_flash.c
                  ipi.c i8237.c fdc.c vga.c vga_present.c (the VGA presenter)
                  scanout_present.c (a presenter of any surface in memory) gfx_capture.c (a 3D
                  device's calls to a stream) lpt.c gptimer.c
                  avr32_intc.c mcs51_timer.c
                  mcs51_serial.c mcs51_port.c z80_ctc.c pic32_intc.c spu_mfc.c ata_core.h (private)
boards/           rv32_ref.c mips_ref.c arm_ref.c x86_64_ref.c ppc_ref.c ppc64_ref.c avr_ref.c avr32_ref.c
                  pic_ref.c pic32_ref.c mcs51_ref.c m6502_ref.c z80_ref.c xtensa_ref.c spu_ref.c stock.c mmio_rules.c (uam_board_add_mmio_rules,
                  any board)
fuzz/             harness.c frontend_replay.c (the harness and the replay frontend),
                  stock_exts.c (the runner extensions uam_run_main uses), formats.h (the site
                  list, boundary file, coverage region and fuzz protocol; docs/fuzz-formats.md),
                  cov_scheme.c (the bucket formula) site_list.c (site-list and boundary readers,
                  site check) frontend_net.c (the fuzz protocol, --fuzz-net; it runs the
                  brain's HAVOC batches and stages) campaign.c (the campaign engine,
                  uam/fuzz_campaign.h: the record of seen coverage and crashes, judgements,
                  batches of mutations, the input-to-state and trim stages) mutate.c (the
                  mutator, uam/fuzz_mutate.h) i2s.c (input-to-state candidates from a compare
                  log, uam/fuzz_i2s.h) cov_region.c (the
                  coverage region, --cov-shm) cov_cli.c (the runner extension for all of them)
                  cov_formats.h
fuzz/tools/       gen_sites.py gen_boundaries.py image_resolve.py (site lists and boundary files
                  from rizin's analysis; opt-in, block coverage is the default) ghidra/ (the
                  same two from headless Ghidra, Jython; ExportCfg.java, a CFG for the frontier)
                  fuzz_frontier.py frontier_cfg.py (the coverage frontier: uncovered branch
                  targets of a corpus; the CFG from rizin, Ghidra or a CFG file -- any image)
                  fuzz_brain.py fuzz_dict.py (the coverage-guided brain and its dictionaries;
                  ember mutates: fuzz/mutate.c)
                  fuzz_queue.py (its campaign: queue, favored set, power schedules, sync)
                  fuzz_crashes.py (which saved crash the brain minimizes, and when)
                  fuzz_launch.py (a parallel campaign of brain + ember workers)
                  status_tui.py (its status screen) cov_region.py (reads a coverage region)
tools/            uam-run.c uam-link-hub.c (a link hub as a process) uam-mon.c (a monitor client)
                  uam-gfx-replay.c (draws a stream of 3D calls)
                  gfx-view/ (uam-gfx-view: draws one with the host's OpenGL, where there is one)
                  xbench.sh (timing; --os, --float) jitbench.sh jitprof.py (native-code profiles,
                  docs/jit-perf.md) identity.sh (the identity gate: runs of two commits compared)
                  tsan.sh (what runs on threads, under the thread sanitizer: docs/threads.md)
                  clang.sh (the second compiler: build, suite, sanitizers, results compared)
examples/         external-board/ (an out-of-tree board project in the prescribed layout, built
                  with ember as its meson subproject)
skills/           ember-dev-recon/ ember-dev-build/ ember-fuzz/ (agent skills: SKILL.md, scripts,
                  references, templates) install.sh tests/ (run-tests.sh: the skills' tooling
                  against an ember checkout; never part of the library)
tests/boards/     test_boards.c test_boards.h uam-test-run.c  (x86_64-test and rv32-test: reference boards plus
                  the components only the tests use; rv32-mips-test: harts of two ISAs;
                  rv32-domain-test: reset domains; pair-test, rv32-mips-pair-test: two machines;
                  build/tests/uam-test-run) heap_hooks.c (a board's
                  hooks from a firmware's allocator to a guarded heap) tone.c tone.h (a
                  sample-generating test device: rv32-test -o tone=1, for --audio; a VGA
                  presented with --video: x86_64-test and rv32-test -o vga=1, pair-test
                  -o M/vga=1) card.c card.h (cards for a slot and a slot's control: -o slot=1)
                  i2c_dev.c i2c_dev.h (an I2C controller and memory: -o i2c=1)
                  spi_dev.c spi_dev.h (an SPI controller and memory: -o spi=1)
                  disk.c disk.h (a disk on the media base, a drive of two media: -o disk=1)
                  gfx_test.c gfxtoy.c gfxtoy.h (rv32-gfx-test: a 3D device over uam/gfx.h, its
                  surface shown by the scan-out presenter) spu_mfc_test.c (spu-mfc-test: SPUs with
                  their memory flow controllers) ppc64_spu_test.c (ppc64-spu-test: a 64-bit
                  PowerPC hart beside them) calls8.c calls8.h (6502-test, z80-test: calls answered)
                  copier.c copier.h (a device that copies through a translation) iomap.c iomap.h (a
                  table of pages: spu-mfc-test -o map=1) view_test.c (arm-view-test, mips-view-test:
                  copiers behind a hart's own translation)
tests/unit/       test_ir.c test_core.c test_host.c test_snapshot.c test_jit.c test_jitdiff.c
                  test_spin.c test_codestore.c test_mmio.c test_cov.c test_fuzz.c test_cov_formats.c
                  test_mutate.c (the mutator) formats_header_check.c (fuzz/formats.h compiles alone)
                  test_oracles.c (call tracking, the return guard, the guarded heap)
                  test_link.c (links: ports, timed delivery, grants, the hub, two machines of a
                  world and a snapshot of both)
                  test_remote.c (remote windows: the catch-up, writes dropping the owner's
                  translations, the bulk calls, the refusals; the tools' calls on a world)
                  test_world_snapshot.c (a world's snapshot, format 6, partial restores)
                  test_world_fuzz.c (the fuzz harness on one machine of a world, crash-peer)
                  (with cov_golden.txt, its golden map hashes)
                  test_bricks.c test_world.c test_seal.c test_clock.c test_space.c
                  test_space_tools.c test_wire.c test_cross_wire.c test_port.c
                  test_instrument.c test_instruments.c test_backends.c test_name.c
                  test_record.c (record and replay of live input)
                  test_fdc.c (the floppy controller's disks: changes, snapshots, its bytes)
                  test_calls.c (calls answered, every ISA that has them) test_dma_map.c
                  test_dma_view.c (view/: a hart's view against its own accesses) test_small_pages.c
                  (mappings finer than a page) test_waits.c (waits against a guest stepped by the
                  instruction, cut everywhere) test_cov_group.c (coverage by group of harts)
                  test_fuzz_events.c (the events: route)
                  test_input.c (input streams: the encoding, the scripted input file, the
                  8042's glue, recording and replaying them, a world of two)
                  test_video.c (video streams: the frame digest, the sinks, a device presenting)
                  test_audio.c (audio streams: the chunk digest, the sinks, the test tone
                  device on a machine, a snapshot and a world of two; --bench)
                  test_domain.c test_rules.c test_xlate.c test_threads.c  (the model: bricks,
                  the world and sealing, clocks, address spaces, wires, cross wires between
                  machines, ports, instruments, backends, names, reset
                  domains, rules, translations against changes, threads)
                  test_machine.h  (tm_new: a world of one machine and one hart, for the tests)
                  test_smp.c test_f80.c test_xtensa_fpu.c
                  test_fp.c (the software floating-point core against tests/fp's exact
                  vectors, with the compiler's wide integers and without)
                  test_ppc_fpu.c (with ppc_fpu_golden.txt: the PowerPC FPU's results and
                  FPSCR, the same on every host), test_ppc_fpu_pin.c (with
                  ppc_fpu_pin_golden.txt: the same per instruction, rounding mode and FPSCR
                  environment), test_mips_fpu.c (the PIC32 self-test's FPU vectors through
                  the MIPS helper), test_mips_fpu_pin.c (with mips_fpu_pin_golden.txt: the
                  MIPS FPU per instruction, rounding mode and FCSR environment),
                  test_x86_sse_fp.c (with x86_sse_fp_golden.txt: the SSE/SSE2 floating point
                  per form, rounding mode and MXCSR environment), test_xtensa_fpu_pin.c
                  (with xtensa_fpu_golden.txt), test_x87.c (with x87_golden.txt: the x87 per
                  form, rounding control, precision control and environment, through its
                  helper); the MIPS, PowerPC, SSE and Xtensa pins also through lifted code
                  (--lifted interp|jit, lifted_pin.h: the lifter, the optimiser and each
                  backend against the same golden file)
                  test_fprofile.c (every F op of the core's vectors as an IR block on the
                  interpreter and the JIT, the hart's flags and reports, the folds)
                  test_vprofile.c (every V op against a model of its own on the interpreter and
                  the JIT, V ops among register reads and writes)
                  test_fp_host.c (the x86-64 JIT's host instructions for F ops against the
                  core: what they keep, what they send to it, the host's MXCSR)
                  and one per ISA:
                  test_riscv.c
                  test_mips.c test_arm.c test_x86.c test_ppc.c test_ppc_vec.c test_ppc64.c
                  test_ppc64_mmu.c test_avr.c test_avr32.c
                  test_pic.c test_mcs51.c test_m6502.c test_z80.c test_xtensa.c
                  test_spu_decode.c test_spu.c test_spu_fp.c test_spu_chan.c test_spu_mfc.c (with
                  spu_asm.h, their assembler, and spu_fp_model.h, exact arithmetic)
tests/cov/        cov-check.sh  (block-coverage maps across backends)
tests/fuzz/       fuzz-check.sh fuzztarget.h  (the harness on planted-bug firmware, all ISAs)
                  formats-check.sh mk_lists.py cov_region_check.py  (site lists, boundary files
                  and the coverage region through the runner) gen-check.sh  (lists from
                  fuzz/tools' generators; rizin and, when found, headless Ghidra)
                  fuzz-net-check.sh fake_brain.py  (the fuzz protocol against a scripted brain)
                  brain-check.sh  (sessions with fuzz_brain.py: every schedule, a dictionary,
                  compare logging, which crash is minimized when)
                  parallel-check.sh  (a parallel campaign through fuzz_launch.py)
                  brain_unit.py  (the brain's campaign logic on synthetic data)
                  cov_blocks_check.py  (block coverage: block-size and interrupt-timing
                  independence with tests/firmware/irqtarget.c, ranges, symbols)
                  oracle-check.sh  (the return guard, call stacks and the guarded heap, with
                  tests/firmware/heaptarget.c)
                  frontier_unit.py  (fuzz_frontier.py's analysis on synthetic data)
                  llm-check.sh  (the brain's LLM-assist route: a peer queue and a watched
                  dictionary)
                  uninit-check.sh  (--fuzz-uninit on a planted read of RAM nothing writes: every
                  backend, the pattern, exclusions, bad options, a shared boot) uninit-heap-check.sh
                  (the same with the guarded heap's allocation fill) uninit-net-check.sh (a brain
                  session: the UNINIT frame, uninit/ saved and replayed)
                  throughput.py throughput.ref  (executions per second against recorded
                  figures: the fuzz-throughput suite)
tests/link/       link-check.sh  (a hub and two or three emulations of tests/firmware/linktest.c:
                  free, loose and exact; exact runs identical in every run and on every backend;
                  bytes through a console link; refusals; hub loss; one snapshot of both, resumed;
                  fuzzing through a port)
                  throughput.py throughput.ref  (what a message costs in each mode against
                  recorded figures: the link-throughput suite)
tests/snapshot/   snapshot-check.sh  (split runs through --save-snapshot / --load-snapshot)
tests/runner/     runner-check.sh  (uam-run's debugging options: --log-pc, --dump-mem,
                  --trace-after, traces with --jit, --guard/--watch)
                  record-run.sh  (--record and --replay end to end, and their refusals)
                  store-run.py  (a guest that writes its disk: the file, a recording, the refusals)
                  record-tools.py  (the monitor's and gdb's writes while recording and
                  replaying)
                  audio-run.sh  (--audio end to end: the sinks, a recording, a snapshot cut)
                  video-run.sh  (--video end to end: the VGA presenter, the sinks, one hart
                  and two in rounds, snapshot cuts, threads)
                  input-run.sh  (--input end to end: kbdtest, a recording, snapshot cuts, a
                  fuzz replay)
                  trace-check.sh  (the traces: exc, blocks, mmio and its summary, sysreg, irq,
                  console, dma; --history, --trace-file, --log-pc registers, --unknown-mmio
                  stop, --log-stamp, pcs in the catch-all logs, traces in --fuzz-replay;
                  interpreter and JIT alike)
                  rules-check.sh  (--on / --on-file: pc and access rules, set, log, dump, if,
                  stop, count, delay and snapshots, with fuzzing; interpreter and JIT alike)
                  names-check.sh  (hart= and space= on the options, on rv32-mips-test)
                  slot-run.sh  (--plug and --trace slot end to end: snapshots, recordings, a
                  world on one thread and two, a fuzz run)
                  i2c-run.sh spi-run.sh  (an I2C and an SPI bus with a slot at a position, and
                  --trace i2c and spi, likewise)
                  disk-run.sh  (--medium and the media base, likewise)
                  store-run.py  (a disk and a flash volatile, written through and recorded)
                  floppy-run.py  (the floppy controller's disks changed under an x86 guest)
                  spu-tools-check.py  (channels in --trace sysreg, the monitor, the state dump and
                  the ELF's symbols on spu-ref, and what the board refuses)
tests/guide-check.sh  (builds and runs the examples of slots-buses-media.md, compares what they
                  print with the text)
tests/gdb/        gdb-check.py  (the gdb stub over the remote protocol, four processors)
                  ppc64-gdb-check.py  (gdb itself on ppc64-ref)
                  spu-gdb-check.py  (spu-ref at the protocol: no gdb knows the SPU)
                  mixed-gdb-check.py  (a stub per ISA on rv32-mips-test)
tests/monitor/    monitor-check.py  (the monitor over its ways in, uam-mon)
                  monitor-names-check.py  (hart= and space= in its commands, on rv32-mips-test)
                  monitor-domain-check.py  (bricks and reset DOMAIN on rv32-domain-test)
tests/fp/         gen_fp_vectors.py (the core's vectors by exact rational arithmetic)
                  gen_fp_elem_tab.py (the elementary functions' tables, fp_elem_tab.h)
                  pi_distance.py (how close an 80-bit number comes to a multiple of pi/2)
                  no-host-float.sh (no floating point of the host in the core: its sources,
                  the names libuam-fp.a needs, its instructions; and in the x87 model)
tests/headers/    header-check.sh board_side.c  (every installed header alone; a board-side
                  program that reaches inside a machine does not compile)
tests/mixed/      rv.c mips.c mixed.h rv-start.S mips-start.S rv.ld mips.ld  (an RV32 and a big-endian MIPS32 hart sharing RAM and a
                  mailbox, each with its own image and reset pc: rv32-mips-test)
tests/smp/        smp_test.h  (one multiprocessor self-test for RISC-V, MIPS, ARM, PowerPC)
tests/bench/      bench.c meson.build meson_options.txt x86-start.S x86.ld pic32.ld  (one C
                  benchmark for every guest ISA but the 8-bit PIC, a meson project of its own;
                  os.c os-{mips,ppc,ppc64,x86}.S os-{mips,ppc,ppc64,x86}.ld: an operating-system workload
                  and its variants, tools/xbench.sh --os (os-h4 and os-h4p, built from it in
                  tests/firmware-{x86,ppc,ppc64,mips}, are firmware tests); `meson test --suite bench`
                  checks it, tools/xbench.sh times it); recbench.c (what a recorder and a
                  replayer cost an entry; built with the tests, run by hand); fpbench.c (what an operation of
                  the software floating-point core costs; built with the tests, run by hand);
                  fbench.c (float kernels for x86 SSE, the x87, PowerPC and PIC32MZ: the
                  x86-fbench, x87-fbench, ppc-fbench, pic32-fbench, ppc64-fbench and (with
                  the vector facility) ppc64-fbench-vec rows, tools/xbench.sh --float)
tests/firmware/       start.S selftest.c nettest.c smpstart.S smptest.c fuzztarget.c irqtarget.c
                      heaptarget.c consoletest.c consoletest.script linktest.c domaintest.c
                      echotest.c kbdtest.c link.ld  (RISC-V; the console test: scripted input;
                      linktest: two of them exchange frames or UART bytes over a link;
                      domaintest: reset domains on rv32-domain-test; kbdtest: what an 8042
                      gives, on rv32-test -o kbd=1, for --input)
tests/net/            net-check.sh utun-launch.py  (nettest.elf against real tap and tun
                      interfaces; the tun case on macOS)
tests/firmware-mips/  start.S selftest.c smpstart.S smptest.c fuzztarget.c link.ld  (MIPS32)
tests/firmware-arm/   start.S selftest.c smpstart.S smptest.c fuzztarget.c link.ld  (ARMv7: ARM and
                      Thumb-2 builds)
tests/firmware-ppc/   start.S selftest.c smpstart.S smptest.c fuzztarget.c vectest.c link.ld start-booke.S
                      link-booke.ld  (32-bit PowerPC; Book E: the self-test for that model)
tests/firmware-ppc64/ start.S selftest.c mmutest.c mmu.h smpstart.S smptest.c link.ld
                      link-high.ld  (64-bit PowerPC; mmutest: translation; vectest.c and
                      fuzztarget.c of ../firmware-ppc are built here too, the second also above
                      4 GiB with link-high.ld)
tests/firmware-spu/   spuasm.c (an assembler for the machine that builds) selftest.s smptest.s
                      exits.s fuzztarget.s bench.s  (the SPU) mfctest.s mfcsmp.s  (its memory
                      flow controller)
tests/firmware-avr/   selftest.c gen_vectors.py fuzztarget.c  (8-bit AVR, one build per core
                      family, with avr-libc's start-up code)
tests/firmware-avr32/ start.S selftest.c fuzztarget.c link-a.ld link-b.ld  (AVR32A and AVR32B)
tests/firmware-pic/   selftest-{baseline,mid,enhanced,pic18,xinst}.asm gen_vectors.py
                      fuzztarget.asm hex2elf.py  (8-bit PIC, gpasm)
tests/firmware-mcs51/ selftest.asm model-*.asm gen_vectors.py bank.asm mkimage.py fuzztarget.c
                      (the 8051: as31 self-tests per core model, an SDCC fuzz target)
tests/firmware-6502/  selftest.s nmos.s model-*.s gen_vectors.py ihx2bin.py fuzztarget.c
                      (the 6502: sdas6500 self-tests per core model, an SDCC fuzz target)
tests/firmware-z80/   selftest.s model-*.s gen_vectors.py crt0.s fuzztarget.c  (the Z80:
                      sdasz80 self-tests per core model, SDCC start code and fuzz target)
tests/firmware-xtensa/ selftest.S model.h gen_vectors.py window.inc start.S link.ld selftest.ld
                      fuzztarget.c lx106-libgcc.c  (Xtensa: the self-test per model, built
                      with each core's GNU toolchain, and the C programs' start code)
tests/isa-xtensa/     opcodes.py gen-opcodes.py xt-dec.c xt-check.py le2be.py gen-fpu-vectors.py
                      (the opcode table, the decoder against the GNU disassemblers, the
                      big-endian layout of a little-endian build)
tests/firmware-pic32/ start.S probe.S selftest.c fptest.c dsptest.c gen_fpvectors.py
                      gen_dspvectors.py fuzztarget.c link.ld  (PIC32 MX/MM/MZ: MIPS16e,
                      microMIPS, the FPU and DSP against generated vectors)
tests/isa-mips/       mips16-dec.c mips16-check.py umips-dec.c umips-check.py dsp-dec.c
                      dsp-check.py gen-umips-dsp.py  (the MIPS16e, microMIPS and DSP decoders
                      against the GNU disassemblers)
tests/firmware-x86/   selftest.asm smp.asm legacy.asm smm-amd.asm biosrom.asm bios-check.py
                      (x86-64, built with nasm: flat images entered in real mode, and a BIOS ROM;
                      os-h4 and os-h4p built with GCC from tests/bench/os.c, as in
                      tests/firmware-ppc and tests/firmware-mips)
```

Planned: more passes in `analysis/` (taint), an Intel HEX loader, more boards and
devices.

## 5. Firmware specifics

- **Loader**: raw binary at a base address and ELF (PT_LOAD by physical address); Intel HEX is planned.
- **Unknown MMIO** has three layers, lowest priority first:
  - The global fallback (`devices/unknown_mmio.c`) for addresses no region covers. Unmapped
    accesses fault by default. With `--unknown-mmio zero|echo` this device answers them,
    reading zero or echoing the last value written, and logs the first access to each address
    (with the value written and the instruction: `pc=... icount=N`). With `--unknown-mmio stop` the runner
    puts its own fallback there instead, which refuses the first such access and stops the
    run at its instruction (`UAM_STOP_UNMAPPED`).
  - Per-block catch-alls (`devices/unimp.c`), mapped at `UAM_PRIO_BACKGROUND` under real
    devices. They are read-as-zero, write-ignored, and report offsets relative to the block
    (the first access to each with its instruction).
  - Per-register rules (`uam/mmio_rule.h`, `--mmio-rule`, the monitor's `mmio-rule`,
    `uam_board_add_mmio_rules`).
    Each rule is a range of `width`-byte registers with a policy: `zero`, `echo`,
    `fixed:VALUE`, `fault` (bus error), or `input`. An `input` register takes its next
    `width` bytes from an input stream (`--mmio-input`, `uam_mmio_input`), which is how fuzz
    input reaches firmware through MMIO reads. Every read can then be adjusted by `set` /
    `clear` masks.

    A rule is an instrument on the address space (`instrument.h`), not a device: its own
    small region at `UAM_PRIO_STUB + i`, added at once, before or after sealing, and
    removed again with the instrument. It beats catch-alls and holes, real devices beat it,
    and later rules beat earlier ones. It answers in the CPU's byte order, so a fixed value
    reads as written. Rules log the first access to each register (`-v`). A rule alters
    what the guest computes, so it is in a snapshot's brick list and its state (counts,
    registers, echo values) is the record `state/mmio:NAME`, and the input position is a state
    part too: a snapshot taken with a rule is refused by a machine without it, and the
    other way round, each with one line naming the rule.
- **Flash**: memory-mapped NOR with a command interface is a ROMD region: fetchable in ROM
  mode, writes go to the controller device, which updates the backing store and marks it
  dirty (translated code from it is dropped). Mirrors are aliases of one backing store.
- **Interrupt lines**: a device's interrupt request is an output line it publishes under a
  name (`uam/wire.h`, the name in its header: the 16550's `irq`), an interrupt controller's
  and a hart's inputs are input lines (an rv32 hart's `msi`, `mti`, `mei`; an x86 hart's
  `intr`, `nmi`, `smi`, `init`, `a20m`), and a board joins them with wires by path:

  ```c
  uam_wire_named(m, "uart0:irq", "plic:in10");
  uam_brick *irq = uam_wire_or(m, "int");        /* two requests onto one input */
  uam_wire_named(m, "uart0:irq", "int:in");
  uam_wire_named(m, "ctc:irq", "int:in");
  uam_wire_named(m, "int:out", "hart0:int");
  ```

  A wire from one output to one input is the signal connected to the input's sink at
  sealing: a direct call, nothing between. Where several requests share an input the
  board places a wired-OR, and where one line goes to several inputs a fan-out (drawn in
  the order the inputs are to see a change); neither holds state, so the board's state
  stream is what it was without them. What each hart publishes:

  | ISA | Inputs | Outputs |
  |---|---|---|
  | RISC-V | `msi`, `mti`, `mei` | |
  | MIPS32 | `hw0` .. `hw5` (Cause.IP2 .. IP7) | `timer`, `swint0`, `swint1` |
  | ARM | `irq`, `fiq` | `cntp`, `cntv` (the generic timers) |
  | x86-64 | `intr`, `nmi`, `smi`, `init`, `a20m` | |
  | PowerPC | `int0` .. `int7`, `sreset`, `mcp`, `cint` (32-bit) | |
  | AVR | `irq1` .. `irq63` (the vector numbers) | |
  | AVR32 | `int0` .. `int3`, `nmi` | `compare` |
  | 8-bit PIC | `periph`, `low` | |
  | 8051 | `irq0` .. `irq31` (the sources) | |
  | 6502 | `irq0` .. `irq29`, `nmi`, `so` | |
  | Z80 | `int`, `nmi` | |
  | Xtensa | `irq0` .. `irq31` (the interrupt numbers) | |

  Each input goes into `uam_cpu_irq_sink` with the hart and the ISA's line number, as
  `uam/isa/*.h` lists them. Every device publishes its ends, and the header of each names
  them: wires are the only way a board joins lines.
  The monitor lists every end with its level and wires (`lines`) and holds an input high
  by path (`irq hart0:mei 1`), and `--trace irq` prints each change a wire carries by its
  ends' paths (`irq-in: uart0:irq -> plic:in10 = 1`); both work through taps the machine
  puts on its wires only while a tool asks (`uam_machine_add_line_observer`,
  `uam_line_drive`), so a run without them calls the input's sink straight from the signal.
- **Ports**: what one brick asks of another beyond a level, with a reply where the type has
  one, is a port (`uam/port.h`). A brick declares the ends it calls through and the ends it
  serves under names its header gives; a board joins a needing end to an offering end by
  path:

  ```c
  uam_port_join_named(m, "hart0:inta", "ctc:inta");    /* irq-ack: the vector, IM 2 */
  uam_port_join_named(m, "hart0:reti", "ctc:reti");    /* notify: RETI ends a service */
  uam_port_join_named(m, "wdt:reset", "reset:system"); /* notify: a reset request */
  ```

  A type is a named struct of functions; ember ships `irq-ack` (`uint32_t ack(ctx,
  unsigned arg)`), `notify` (`void notify(ctx, uint64_t arg)`) and `value` (`uint64_t
  read(ctx)`), and a header declares a type of its own where none fits. Sealing checks
  the types (by address) and fills the needing end's `uam_port_ref` with the offer's
  functions and context, after the wires; the caller then makes one indirect call
  through it (`uam_port_call_ack(&s->inta, 0)`), what the function pointer it stands for
  cost. A needing end left open reads NULL (`uam_port_joined`), and the brick does what it
  does with nothing to call, unless it declared the end `UAM_PORT_REQUIRED`, which sealing
  refuses open. The machine offers what a board would otherwise hand a callback: its
  reset brick's `reset:system` and `reset:cpu`, and the stop brick's `stop:status`
  (`uam_machine_stops`). Every callback a board once installed is such an end; the
  harts' and devices' headers name theirs (`uam/isa/<arch>.h` with
  `uam/isa/<arch>_port.h` for the types a device serves or calls, `uam/dev/*.h`):

  | brick | needs | offers |
  |---|---|---|
  | Z80 hart | `inta` (irq-ack), `reti` (notify) | |
  | AVR hart | `ack1`..`ack63` (notify), `spm` (`avr-spm`) | |
  | 8051 hart | `ack0`..`ack31` (notify) | `code-bank` (notify) |
  | AVR32 hart | `autovector` (irq-ack) | |
  | PIC hart | `reset` (notify), `tblwt` (`pic-tblwt`) | |
  | PowerPC hart | `tlb` (`ppc-tlb`), `reset-core`, `reset-chip`, `reset-system` (notify) | |
  | MIPS hart | | `eic` (`mips-eic`) |
  | x86 hart | `inta` (irq-ack), `smm` (notify), `cpuid` (`x86-cpuid`) | `sipi` (notify), `tsc` (value) |
  | SPU hart | `mfc`, `channel` (`spu-channel`), `inbox-read`, `outbox-written`, `outbox-intr-written`, `stopped` (notify) | `events` (`spu-events`) |
  | SPU MFC | `events` (`spu-events`), `map` (`dma-map`), `error`, `proxy`, `start` (notify) | `mfc` (`spu-channel`) |
  | Z80 CTC | | `inta`, `reti` |
  | gptimer, 8051 timer | | `irq`; `ie0`, `tf0`, `ie1`, `tf1` (notify) |
  | AVR32 INTC | | `autovector` |
  | 8051 register | `value` (notify) | |
  | PIC32 INTC | `eic` | |
  | test finisher | `finish` (notify) | |
  | CFI flash | `write-gate` (`cfi-gate`) | |
  | i8237 | | `ch0`..`ch3`, `ch5`..`ch7` (`i8237-dma`) |
  | FDC | `dma` (`i8237-dma`, required) | |
  | i8259 | | `inta` |
  | local APIC | `extint` (irq-ack), `eoi`, `startup` (notify), `tsc` (value) | `inta`, `msg` (`apic-msg`), `msi` (`pci-msi`) |
  | I/O APIC | `msg` | `eoi` |
  | APIC bus | | `msg`, `msi` |
  | PCI bus | `msi`, `intx` (`pci-intx`) | |

  A hart offers `dma-map` under the names its board gives (`uam_hart_offer_dma_map`).
  The monitor lists every end with its type and what it is joined to (`ports`).
- **Resets**: a device asserts a reset line wired to the machine's `reset:system` (or
  `reset:cpu`), the inputs of the brick `uam_machine_resets` places, or calls a notify port
  joined to its offer of the same name; the executor
  resets the machine between instructions and keeps running (RAM preserved, board reset
  hook for re-loading images). Part of a machine resets by itself through a reset domain
  (`uam_reset_domain`): a line into its `reset` resets the devices and harts put under it
  (`uam_reset_domain_add`, nested domains included), the same way between instructions,
  and nothing else; a system reset still resets every brick.
- **HAL interception**: replace a firmware function with a native handler through a PC hook
  on a board's altering hook instrument (`uam_hook_create`, `uam_hook_add`, `hart.h`; type
  `hook`, so a snapshot names it): the hook reads arguments, writes results and sets the pc.
  A hook that only watches is a plain PC hook (`uam_hart_add_pc_hook`,
  `uam_machine_add_pc_hook`). Hooks are placed by address; `uam_elf_symbol` (`loader.h`)
  gives the address of an ELF symbol.
- **Stock boards**: reference boards, one per architecture, holding only what every board of
  that architecture has. They are examples and starting points, not models of any real
  board: a board emulator adds its own chipset and peripherals out of tree, on the generic
  components or on top of a reference board (run its build, then wire to the parts
  `uam_machine_find` finds by name). `rv32-ref`, an RV32IMAC M-mode reference board (CLINT,
  PLIC, NS16550A UART, test finisher, RAM at 0x80000000), and `mips-ref` / `mipsel-ref`
  (MIPS32 with a NS16550A UART and a test finisher), and `pic32-ref` (a little-endian MIPS
  microcontroller with the PIC32 memory map: `-o model=mx|mm|mz` picks a reference core
  (`-o bootisa=micromips` on mz resets into microMIPS),
  `devices/pic32_intc.c` presents requests to the processor's external interrupt controller
  interface, and the generic UART, timer and test finisher sit in the SFR region), and `arm-ref` / `armeb-ref` (ARMv7-A,
  little-endian and BE8, with a GICv2-style interrupt controller fed by the generic timer and
  the NS16550A UART, a test finisher, RAM at 0 under the vectors), and `ppc-ref` (32-bit
  PowerPC, classic or with `-o model=booke` Book E: RAM at 0 under the vectors, a boot ROM under
  the reset vector (0xfff00100; Book E 0xfffffffc, in the boot page it maps at reset), a NS16550A
  UART and a test finisher) and `ppc64-ref` (64-bit PowerPC: RAM at 0 and at 4 GiB, the same
  devices), both with `-o altivec=1` for the vector facility, and `x86_64-ref` (the PC/AT core devices, the APICs, HPET, PCI
  configuration, boot flash or a BIOS ROM; no chipset, storage or display; options in its file header
  and the README), and `avr-ref`
  (8-bit AVR, `-o model=` one of the five core families with the memory layout of a common part
  of it: program memory, SRAM, 32 general-purpose I/O registers, a NS16550A UART, the
  general-purpose timer and a test finisher), and `avr32-ref` (AVR32A or, with `-o model=b`,
  AVR32B: RAM, code memory at the reset address, an AVR32-style interrupt controller fed by
  COUNT/COMPARE and the UART, a NS16550A UART and a test finisher), and `pic-ref` (8-bit PIC,
  `-o model=` one of the four core families with the program memory and data space of a
  common part of it, `-o xinst=1` for PIC18's extended instructions: a data space of RAM, a
  NS16550A UART, the general-purpose timer (none on `baseline`, which has no interrupts) and a
  test finisher), and `mcs51-ref` (the
  8051, `-o model=8051|8052|cip51`: program memory (banked on `cip51`), external data RAM, the
  8051's own Timer 0/1, serial port and ports in the SFR space, on `cip51` across SFR pages,
  and a test finisher in external data), `6502-ref` (the 6502, `-o model=nmos|2a03|65c02`:
  RAM, ROM with the vectors, and in an I/O page a NS16550A UART, two general-purpose timers
  (one on IRQ, one on NMI) and a test finisher), and `z80-ref` (the Z80, `-o model=nmos|cmos`:
  64 KiB of RAM, and on I/O ports a NS16550A UART, a Z80 CTC and a test finisher), and
  `xtensa-ref` / `xtensaeb-ref` (Xtensa, `-o model=lx106|lx6|lx7`, `-o cpus=N`: RAM where
  VECBASE and the reset vectors point, a NS16550A UART, two general-purpose timers (one on an
  edge-triggered interrupt, one on the NMI) and a test finisher), and `spu-ref` (the SPU,
  `-o cpus=N`: a local store each and no device at an address; the mailboxes are the console,
  each one's outbound interrupt mailbox signals the next, and a stop ends the run with its
  code: [`spu.md`](spu.md)). Real devices are
  built out of tree on the library (`examples/external-board/`). Ember's own tests also use
  generic components no reference board wires (the 0xB2 SMI port, storage, VGA, printer,
  virtio-net): `tests/boards/` adds them on top of the reference boards as `x86_64-test` and
  `rv32-test`, registered only by the test runner `build/tests/uam-test-run`, which also has
  `rv32-mips-test`: an RV32 and a big-endian MIPS32 hart in one machine (`tests/mixed`), and
  `rv32-domain-test`: `rv32-ref` with two harts and reset domains (`tests/firmware/domaintest.c`),
  and the boards of two machines `pair-test` and `rv32-mips-pair-test` (docs/world.md). What
  goes in `boards/` and what in `tests/boards/`: the README, "What belongs where".
- **Multiprocessor machines** (`-o cpus=N` on `rv32-ref`, `mips-ref`/`mipsel-ref`,
  `arm-ref`/`armeb-ref`, `ppc-ref`, `ppc64-ref`, `x86_64-ref` and `xtensa-ref`/`xtensaeb-ref`): processors share the
  bus and the clock and run in deterministic instruction slices (`--quantum`). A reservation
  ends with its processor's slice, so with `--quantum 1` or `2` a load-reserved /
  store-conditional loop never succeeds and the guest livelocks (at 3 or 4 it still may,
  where the loop and the slices keep step). Every processor
  starts at the reset address (a board may give one its own, `uam_hart_set_reset_pc`) and
  firmware tells them apart by its architectural number (the hart's index unless the board
  sets another, `uam_hart_set_arch_id`):
  `mhartid`; EBase.CPUNum; MPIDR.Aff0; PIR on PowerPC; PRID on Xtensa; the x86 initial APIC ID, where the
  others wait for INIT/SIPI. Per-processor interrupts come from generic parts that know several CPUs: the
  CLINT (a msip and mtimecmp per hart) and PLIC contexts on RISC-V, IPI doorbells
  (`devices/ipi.c`) on MIPS, the GIC on ARM (banked SGIs/PPIs, SGI sources, ITARGETSR-routed
  SPIs, a CPU interface per processor), local APICs on an APIC bus on x86, the decrementer and
  IPI doorbells on the external interrupt input on PowerPC (whose `tlbie` reaches every
  processor of the machine), and on Xtensa each processor's own CCOMPARE timers (the board's
  devices interrupt the first processor; no multiprocessor test covers Xtensa yet).
  `tests/smp/smp_test.h` is one self-test for RISC-V, MIPS, ARM and PowerPC (32- and 64-bit)
  (x86: `tests/firmware-x86/smp.asm`): per-processor timer and IPI interrupts
  and a shared log written with atomics, whose hash depends on the interleaving. With
  `-o clock=unit` the processors keep time apart in rounds of time instead (below).
- **Time** (`clock.h`; the guide is [`clock.md`](clock.md)). By default a machine has one
  **instruction clock**: virtual time is the instructions issued plus the ticks skipped
  while every hart waits, the clock follows whichever hart runs, and every instruction is
  one tick. A board may opt in to more, brick by brick:
  - **a cycle clock per hart** (`uam_cycle_clock`, `uam_hart_set_clock`): the hart keeps
    time of its own, `cpu->cycles`, which each instruction advances by its cost, from the
    CPU model's table where the ISA has one (the 8051 and 8052, the CIP-51, the Z80, the
    AVR, 6502 and 8-bit PIC cores) or one cycle per instruction (`uam_hart_set_unit_cost`,
    any ISA). Its deadlines, timers and the devices the board joins to its clock count
    those cycles; `icount` still counts instructions, and `-n`, traces, gdb, the monitor's
    steps and the fuzz budgets stay in instructions. The machine's clock is then the
    timeline, in ticks of the root rate, which follows the running hart;
  - **clock nodes** (`uam_clock_node`): a clock derived from its parent by a multiplier and
    a divider behind a gate, on any machine, changed at run time with every timer below it
    rescaled exactly. No clock runs faster than the root;
  - **several harts on cycle clocks** take turns in **rounds** of `--quantum` root ticks:
    each runs from its own time to the round's end or the next timer, whichever first; a
    timer fires once every hart has reached it; a hart that waits catches up to the end of
    its turn at once. A shared device sees a timeline that never goes back, ahead of a
    hart's own time by at most a quantum.

  Every stock board takes `-o clock=insn|unit`; the 8-bit reference boards (`mcs51-ref`,
  `z80-ref`, `avr-ref`, `6502-ref`, `pic-ref`) also `-o clock=cycle` (the model's table, the
  board's timers on the hart's clock) and `-o osc=HZ` (the oscillator, the root's rate). A
  board that places nothing gets the instruction clock, with nothing of the cycle clocks on
  its path: the emitted code, the state stream and every default row are as they were.
- **Legacy PC** (for emulators of real boards that run their BIOS image): the x86 core has
  virtual-8086 mode (IOPL-sensitive instructions, interrupts out of it and IRET back), call
  gates (with the inner-stack switch and parameter copy), hardware task switches (TSS 16/32,
  task gates in the GDT and IDT, nested tasks and IRET, busy bits), the TSS I/O permission
  bitmap, A20M# (the A20 gate), and MMX. The generic devices a PC BIOS drives are there to
  compose: the 8237 DMA controllers, an 82077 floppy controller (its two drives are the media
  base's, so disks change under a guest), an IDE controller (PIO, CHS,
  48-bit, ATAPI, bus-master DMA; its drive side `ata_core.c` is shared with AHCI), a VGA
  (registers, planar memory and the read/write modes, text and graphics rendering for the
  host), a parallel port, and PCI expansion ROMs for option ROMs. `x86_64-test` (tests only)
  wires them as options; `x86_64-ref` boots a legacy BIOS image (`--image bios=`: at 4 GiB, its last 128 KiB below 1
  MiB). A board emulator adds its own chipset (shadow RAM, PAM, the board's I/O) out of tree.
- **ARM state** (`isa/arm`, `uam/isa/arm.h`): Thumb state is bit 0 of the pc, the ARM
  convention for code addresses, so the translation cache, interrupted blocks and ELF entry
  points need nothing ARM-specific, and interworking branches stay plain IR (`BX` compiles and
  chains like any computed exit). PC hooks, coverage sites and fuzz boundaries in Thumb code
  name the pc with bit 0 set; the gdb stub and the site-list importer (a list flags Thumb sites
  as ALT_STATE) translate. IT blocks are continuations (`UAM_IMARK_CONT`) so no
  interrupt splits one inside a block; only a block that has to end inside one (its length
  limit, a pc hook on a governed instruction) or an exception return into the middle of one
  leaves IT state for the next block, which `cpu->priv` then carries (`uam-isa.md` section
  10b). At such a boundary an interrupt may be taken, the IT state saved in SPSR, as the
  hardware allows. Byte order is
  BE8: code is always little-endian, data follows CPSR.E (also part of `cpu->priv`, so code
  lifted for one order never runs in the other; SETEND, exception entry from SCTLR.EE and
  return from SPSR switch it), and a hart set big-endian (`uam_hart_set_big_endian`) resets
  with SCTLR.EE and CPSR.E set. Not modelled: VFP/NEON,
  Jazelle, and the security and virtualization extensions (those instructions take Undefined
  Instruction).
- **RISC-V** (`isa/riscv`, `uam/isa/riscv.h`): RV32IMAC with Zicsr and Zifencei, M-mode only (PMP
  CSRs read as zero); the CPU's interrupt inputs are the mip bits.
- **MIPS32** (`isa/mips32`, `uam/isa/mips32.h`): release 2, big- or little-endian as the hart is
  (`uam_hart_set_big_endian`, which Config.BE reports), as `uam_mips_configure`'s Config
  registers select: a TLB or a fixed mapping, MIPS16e or microMIPS, the FPU, the DSP ASE, GPR
  shadow sets, vectored and external-controller interrupts (the hart's port `eic`, `uam/isa/mips32_port.h`).
- **x86-64** (`isa/x86`, `uam/isa/x86.h`): resets to real mode at 0xFFFFFFF0, and I/O ports are
  bus accesses at `UAM_X86_PIO_BASE`. Lines: INTR, NMI, SMI, INIT, A20M. SMM has the Intel 64 and
  AMD64 save-state maps per processor (`uam_x86_set_smm_map`), SMBASE relocation, auto-HALT and
  I/O restart; RSM checks the saved state and shuts down on one no processor could be in; an
  SMI is held in wait-for-SIPI, and SMI or NMI ends shutdown. A processor in SMM presents an
  access to an SMRAM window at `UAM_X86_SMM_VIEW` + address, where the board maps SMRAM, so each
  processor decodes by its own state and nothing switches on entry or exit. Fetches always use
  the view; data takes the normal decode where the window is closed
  (`UAM_X86_SMRAM_DATA_CLOSED`: D_CLS, AClose). Windows come from `uam_x86_set_smram_window` and,
  on AMD, the ASeg while AValid. The core enforces SMRR and AMD's SMM_ADDR/SMM_MASK (TSeg,
  TClose, HWCR.SMMLOCK; `uam_x86_preset_amd_smm`), sending outside accesses to
  `UAM_X86_SMRR_SINK`. Code-fetch checks: Intel's SMM_Code_Chk_En (`UAM_X86_FEAT_SMM_CODE_CHK`)
  and `uam_x86_set_smm_confine`, a machine check on an SMM fetch outside SMRAM.
  MSR_SMM_BLOCKED: `UAM_X86_FEAT_SMM_BLOCKED` with `uam_x86_set_package`.
- **PowerPC** (`isa/ppc32`, `uam/isa/ppc.h`): the user instruction set with the FPU, big-endian,
  at 32 bits (`uam_isa_ppc32`) and at 64 (`uam_isa_ppc64`: the 64-bit instructions, 64-bit
  addresses, and MSR[SF] to leave 64-bit mode). At 32 bits there are two privileged
  architectures, which the CPU model selects per hart; at 64 there is one, below. The classic one
  (6xx/7xx/74xx, e300/e600): MSR with IR/DR, vectors at 0 or 0xfff00000, the decrementer, BATs,
  segment registers and the hashed page table. Book E (Power ISA III-E: e500/e200/440 class):
  IVPR/IVORs, the base, critical, machine-check and debug save/restore pairs (MCSRR and DSRR as
  the model says), ESR and DEAR, TCR/TSR with the auto-reloading decrementer, the fixed-interval
  timer and the watchdog, DBCR0 debug events (instruction complete, branch taken, trap), and
  TLB arrays searched with the PIDs and address space, managed through the MAS registers. What
  differs between implementations stays outside ember: a board chooses the CPU model
  (`uam_ppc_configure`: PVR, FPU, isel, the cache block dcbz clears, the time base rate; classic:
  4 or 8 BAT pairs, the reset prefix; Book E: the TLB arrays' geometry and page sizes, PIDs, the
  MAS size encoding, the machine-check and debug pairs, the timer bits, the boot TLB entry) and
  models the implementation registers with a device in each hart's `spr` register space (an
  SPR nobody claims is plain storage); on Book E also the DCR bus (the `dcr` space), a TLB
  interface other than
  MAS (the hart's port `tlb`, of the type `ppc-tlb`, over `uam_ppc_tlb_read/write/find`, for a
  440-style tlbwe), and what the watchdog's reset does (its ports `reset-core`, `reset-chip`,
  `reset-system`, by WRC). The external interrupt pin has
  eight wired-OR inputs; an interrupt controller (OpenPIC, a SoC's own) is the board's.
  The vector facility (AltiVec) is a descriptor of its own at 32 bits, `uam_isa_ppc32v`
  (`ppc-ref -o altivec=1`), a classic processor, and an option of the model on `uam_isa_ppc64`
  (`ppc64-ref -o altivec=1`): the vector registers, the VSCR, VRSAVE, MSR[VEC]
  and the vector-unavailable interrupt, and all its instructions, floating point included
  ([`uam-isa.md`](uam-isa.md) 10c: NJ, NaNs, what the estimates give). The unaligned loads
  and stores some implementations add (`lvlx`, `lvrx`, `stvlx`, `stvrx` and their `l` forms)
  exist with `UAM_PPC_EXTRA_VLX` in the model's `extras`, which no reference identity has.
  `cpu->priv` carries MSR[PR], MSR[FP] and the trace (Book E: debug event) enables, so
  privileged and FP-unavailable checks are made when a block is lifted, and MSR[IR] and
  MSR[DR] (Book E: IS and DS), so that a change of them or of PR alone (every exception and
  `rfi`) keeps every translation. Like a hardware TLB, successful translations are kept until
  the guest invalidates them (tlbie/tlbivax reach every processor of the machine), each under
  the problem state (Book E: and address space) it was made in. On a classic hart whose
  caches are kept, a segment register written with a new value drops only that segment's
  translations, and one written with the value it holds drops nothing. MSR[POW] (Book E: MSR[WE]) sleeps until an interrupt the processor can
  take. A Book E timer has a scheduler event only while its interrupt or reset could happen.
  On `uam_isa_ppc64` (`isa/ppc32/ppc64_mmu.c`) an address goes through the segment lookaside
  buffer, 32 or 64 entries as the model says and the guest's to fill, and the 64-bit hashed page
  table, with 4 KiB pages and the model's `large_pages`. A miss of the SLB is a segment interrupt
  (0x380, 0x480), a miss of the table a storage interrupt. A page table entry says its page's size
  with the values of `large_pte_lp`; one that says another size than its segment's is no match.
  An SLB entry replaced or invalidated drops the hart's translations; `tlbie` drops its page's on
  every hart, in each segment that maps it. Its caches cannot be kept (`hart.h`). The level is
  Version 2.01 of the architecture, so `popcntb`, new in 2.02, is illegal. The hypervisor state
  is not modelled. The debugger's view has the vector registers whether the model has the facility
  or not, as a stub serves one description for harts whose models may differ; without it they are
  plain storage. In an ELF for the ELFv2 ABI a symbol names the function's local entry point,
  where every call arrives, and in one with descriptors (`.opd`) the code its descriptor names
  (`loader.h`).
  Not modelled: Book E little-endian pages (E), debug address compares, the 40x and 8xx
  privileged architectures, AltiVec with Book E, and SPE.
- **8-bit AVR** (`isa/avr8`, `uam/isa/avr.h`): one descriptor for every core family of the AVR
  Instruction Set Manual; the CPU model (`uam_avr_configure`) names the family (AVRe, AVRe+,
  AVRxm, AVRxt, AVRrc), the optional instructions, the program memory size (above 128 KiB
  the PC has 22 bits and return addresses three bytes), the SP at reset, the vector size and
  the boot section. The Harvard machine is laid out on the one bus as the GNU tools lay out
  ELF files: program memory at 0 (the pc is a byte address), the data space at 0x800000, which
  loads and stores reach through `isa->translate` and LPM/ELPM read past it (`PHYS`). The
  core's own I/O registers (SREG, SP, RAMPx, EIND, CCP, and on AVRxm/AVRxt the interrupt
  controller) belong to the hart, and on AVRe/AVRe+ so do data addresses 0-31, the registers:
  a constant address reaches them with GET/PUT or a system register, a pointer access splits
  at run time (uam-isa.md section 10d). Interrupt input n is vector n. AVRe/AVRe+/AVRrc take
  the lowest pending vector while SREG.I is set and clear it; AVRxm's PMIC and AVRxt's CPUINT
  are modelled in the core, because RETI ends their levels: levels and their enables,
  preemption, NMI, round robin, IVSEL, the compact vector table. A board sets each vector's
  level (`uam_avr_set_irq_level`) and may join the hart's port `ack<v>` (a notify called
  when vector v is taken) to the peripheral that raised it (many AVR peripherals clear their
  flag when the vector runs: the general-purpose timer's `irq`) and its port `spm`
  (`uam/isa/avr_port.h`) to a flash controller that takes SPM's writes. DES runs one DES round per instruction. An AVR has
  no exceptions: an undefined opcode stops into the debugger (TRAP DEBUG, which the fuzz
  harness counts as a crash at that pc), and an access nothing answers halts the core with
  a message. Not modelled: the instruction an AVRe core runs after RETI before the next
  interrupt (after SEI it does run one), configuration change protection, the watchdog,
  and fuses. Instruction timing is modelled on a cycle clock (`-o clock=cycle`, each core
  family's column of clocks, taken branches and skips charged); on the instruction clock
  every instruction is one tick.
- **AVR32** (`isa/avr32`, `uam/isa/avr32.h`): one big-endian descriptor for both
  microarchitectures of the AVR32 Architecture Manual, the CPU model (`uam_avr32_configure`)
  choosing which, the MPU regions or TLB sizes, the INT3 shadow registers and SIMD. The whole
  instruction set is lifted, 16- and 32-bit forms (a decoder generated from the opcode
  table, checked against the AVR32 binutils' disassembler), DSP and saturating arithmetic
  with Q through helpers, and on AVR32B the SIMD instructions. The system side: SR and the
  eight execution modes with their SP banking; events and interrupts as the manual has them
  for each class (AVR32A: SR and PC, and for interrupts R8-R12 and LR, on the system stack;
  AVR32B: RSR/RAR per context and the INT3 shadow), handlers at EVBA plus an offset, for
  interrupts the autovector the board's interrupt controller answers
  (the hart's port `autovector`, an irq-ack asked with the level); scall/rets/rete/retd, the breakpoint into debug mode, the
  system registers, CONFIG0/1, COUNT/COMPARE, whose request is an output end of the hart
  (`compare`) that the board wires to its interrupt controller; the AVR32A
  MPU (regions, subregions, access permissions) and the AVR32B segments P0-P4 with an ITLB
  and a DTLB (tlbr/tlbw/tlbs) through `isa->translate`. The interrupt controller
  (`uam/dev/avr32_intc.h`) is a generic one: groups of request lines with a level and an
  autovector each. Not modelled: caches (`cache` does nothing), the Java and secure states
  (their instructions raise the events), coprocessors (coprocessor-absent), the on-chip debug
  registers; TLB Accessed bits are set by tlbw, not by translation (which has no side effects).
- **SPU** (`isa/spu`, `uam/isa/spu.h`): every instruction of the Synergistic Processor Unit ISA,
  Version 1.2, big-endian, in a local store that is the whole of its address space; the
  channels, events, interrupt and run control of the Cell Broadband Engine Architecture, with
  ports for the channels a device serves and functions for the side another processor sees.
  [`spu.md`](spu.md) says how to put one in a machine, what the documents leave open and how
  it is here, and what is not modelled. The memory flow controller is a device
  (`uam/dev/spu_mfc.h`), between the local store and a second space.
- **8-bit PIC** (`isa/pic8`, `uam/isa/pic.h`): one descriptor for the baseline (12-bit),
  mid-range and enhanced mid-range (14-bit) and PIC18 (16-bit) instruction sets; the CPU
  model (`uam_pic_configure`) names the family, the program memory size, the baseline's banks
  and the configuration options XINST (PIC18's extended instruction set and indexed literal
  offset addressing) and STVREN. Program memory is at bus 0 as the PIC tools' hex files lay
  it out (two bytes per 12/14-bit word; the pc is that byte address), the data space at
  0x800000 through `isa->translate`. The core's registers at their fixed addresses belong to
  the hart (INDF, PCL, STATUS, FSR, PCLATH, INTCON; by family BSR, WREG, STKPTR, TOS, the
  enhanced shadow registers, TBLPTR, TABLAT, PROD, PCLATU, RCON), everything else is the
  board's; banked and indirect operands split at run time (uam-isa.md section 10f), and the
  enhanced core maps its FSRs over the linear view of the GPRs and over program memory. The
  hardware stack (2, 8 or 16 levels, PIC18 31 with STKFUL/STKUNF) is hart state, in the gdb
  view and snapshots; with STVREN its overflow and underflow, and the RESET instruction,
  reset the core and call its port `reset` (a notify with the cause), which `pic-ref` joins
  to the machine's `reset:system`. Interrupts: the core holds GIE/PEIE (PIC18 with IPEN GIEH/GIEL, two
  vectors, high preempting low) and INTCON's three enable/flag pairs (`uam_pic_intcon_set`);
  every other source is a peripheral whose flag and enable are the board's, which drives the
  peripheral line(s). Entry saves the enhanced core's context in its shadow registers and
  PIC18's W/STATUS/BSR in the fast register stack. TBLWT reaches the board's flash
  controller through the port `tblwt` (`uam/isa/pic_port.h`). A PIC has no exceptions: an undefined opcode stops into
  the debugger, an access nothing answers halts the core with a message. Not modelled: the
  watchdog (CLRWDT and SLEEP set TO and PD only), the priorities of INTCON's own sources on
  PIC18 (INTCON2's TMR0IP/RBIP: high here), the vectored interrupt controllers and 14-bit
  data addresses of the newest PIC18 parts, the enhanced baseline (PIC12F529-class), the
  debug-executive opcodes. Instruction timing is modelled on a cycle clock (`-o
  clock=cycle`: instruction cycles of four oscillator periods, the family's table, taken
  skips and branches and PCL writes charged); on the instruction clock every instruction is
  one tick.
- **8051** (`isa/mcs51`, `uam/isa/mcs51.h`): one descriptor for every core running the MCS-51
  instruction set. What derivatives share is the ISA module (the instruction set, the four
  address spaces, the register banks, the core SFRs ACC, B, PSW, SP, DPL/DPH, IE, IP, PCON);
  how cores differ is the CPU model (`uam_mcs51_configure`: internal RAM size, interrupt
  sources and their extended enable/priority registers, IPH for four levels, a second data
  pointer, the SFR that pages MOVX @Ri, SFR paging, code banking), with presets for the 8051,
  the 8052 and a CIP-51-style core; and every other SFR is a peripheral the board maps, so a
  part with two UARTs or a CAN controller is a board, not another ISA. Code is at bus 0,
  external data and the SFRs at their own bus bases, the internal RAM in the hart (direct
  addresses become GET/PUT, indirect ones helpers). Blocks are translated for one register
  bank and data pointer (`cpu->priv`), so R0-R7 and DPTR are fixed offsets; a PSW or DPS write
  ends the block (uam-isa.md section 10g). Interrupt input n is source n, vector 0x03 + 8n;
  levels in progress end with RETI, a higher level preempts, the lowest source wins a tie;
  with SFR paging and automatic paging on (`uam_mcs51_set_sfr_autopage`, off at reset) the core
  saves the page on entry and restores it on RETI. Code banking maps
  the window above `bank_from` onto flash blocks through `isa->translate` (fetch and MOVC
  banks apart). The 8051's own peripherals are generic devices (`uam/dev/mcs51_timer.h`: Timer
  0/1 in modes 0-3 with TCON's external interrupts; `mcs51_serial.h`: SCON/SBUF;
  `mcs51_port.h`: ports and plain SFR registers). An 8051 has no exceptions: 0xA5 (undefined)
  stops into the debugger, an access nothing answers halts the core. Not modelled: the
  instruction after RETI before the next interrupt (after an IE/IP write one runs), power-down
  (it idles like IDL) and Timer 2. Instruction timing is modelled on a cycle clock (`-o
  clock=cycle`: machine cycles of twelve oscillator periods on the 8051 and 8052, system
  clocks with taken branches charged on the CIP-51; Timer 0/1 count on the hart's clock, or a
  twelfth of the CIP-51's); on the instruction clock every instruction is one tick and the
  timers count instructions.
- **6502** (`isa/m6502`, `uam/isa/m6502.h`): one descriptor for the cores running the 6502
  instruction set. What they share is the ISA module (the registers, the one 64 KiB space with
  the zero page and the stack in page 1, the addressing modes, the vectors); how they differ
  is the CPU model (`uam_m6502_configure`): NMOS or CMOS (the 65C02's instructions and modes,
  its undefined opcodes as NOPs, the JMP (abs) fix, valid decimal N and Z, D cleared on
  interrupts, one store per read-modify-write), decimal mode (off on the 2A03), the Rockwell
  and WDC bit operations, WAI and STP, and the NMOS's XAA/LXA constant. The NMOS model has the
  undefined opcodes: the combined instructions, NOPs with operands, the JAMs and the unstable
  ones, and stores the byte it read before the result of a read-modify-write. Presets are the
  NMOS 6502, the 2A03, the WDC W65C02S and the Rockwell R65C02; everything else is the board's
  (a 6502 has no on-chip peripheral). Address a is bus address a. Blocks are translated for one
  value of D on models with decimal mode (`cpu->priv`), so ADC and SBC are binary or decimal
  at lift time (decimal through pure helpers); SED, CLD and PLP end the block (uam-isa.md
  section 10h). Input lines 0-29 are wired-OR into IRQ, line 30 is the edge-triggered NMI and
  31 set overflow; as on the chip, the interrupt poll after CLI, SEI and PLP sees I as it was
  (one more instruction runs after CLI; an IRQ pending at SEI is still taken). WAI waits for a
  request, STP and the NMOS JAMs stop the core until reset. A 6502 has no exceptions: an
  access nothing answers halts the core. Instruction timing is modelled on a cycle clock
  (`-o clock=cycle`: the model's timing column, page crossings and taken branches charged;
  on the instruction clock one tick per instruction). Not modelled: the dummy reads of
  indexed modes (their time is charged), an NMI hijacking BRK, and the branch that
  delays an interrupt by one instruction.
- **Z80** (`isa/z80`, `uam/isa/z80.h`): the whole Zilog Z80, documented and undocumented
  (IXH/IXL/IYH/IYL, SLL, the DDCB/FDCB forms that copy their result to a register, prefix
  chains, the ED no-ops, flag bits 3 and 5 everywhere, MEMPTR, Q for SCF/CCF, R). The CPU
  model (`uam_z80_configure`) is NMOS or CMOS, which differ in what OUT (C),0 writes; the
  struct leaves room for relatives (8080, Z180) as models. Memory is at bus 0 and the I/O
  ports at their own bus base, with the 16-bit port address the Z80 puts out (A or B on the
  high byte) masked by the board's decoding (`uam_z80_set_io_decode`). /INT is taken in IM 0
  (RST p or CALL nn from the hart's acknowledge port, `inta`), IM 1 or IM 2 (a vector from
  that port through I), never directly after EI; /NMI edges call 0x66; RETI is told through
  the hart's `reti` port, as Z80 peripherals watch for it. The registers are the pairs as little-endian words, F as
  the Z80 has it; every instruction queues its writes behind its accesses, adds its opcode
  fetches to R and records whether it set the flags (Q) (uam-isa.md section 10i). The Z80 CTC
  (`uam/dev/z80_ctc.h`) is the device that offers both: it answers the acknowledge with a
  vector and ends its interrupt at RETI. A Z80 has no exceptions: an access nothing answers halts the core.
  Instruction timing is modelled on a cycle clock (`-o clock=cycle`: T-states, taken
  branches and repeating block instructions charged, the CTC on the hart's clock); on the
  instruction clock one tick per instruction. Not modelled: R while HALT waits, IM 0 with an
  instruction other than RST or CALL on the bus, and the NMOS LD A,I/R IFF2 race.
- **Xtensa** (`isa/xtensa`, `uam/isa/xtensa.h`): a configurable core, one descriptor of either
  byte order, the hart's (`uam_hart_set_big_endian`; a big-endian core reverses the fields of
  each instruction format, which the decoder puts back first). The CPU model (`uam_xtensa_config`) lists the options, the
  interrupt table (type and level per interrupt), the levels, the vectors and the region
  attributes' rights; the models are the cores of the ESP8266 (LX106: CALL0 only, Extended
  L32R, alignment exceptions), the ESP32 (LX6) and the ESP32-S3 (LX7), from their published
  configuration headers. The decoder is generated from an opcode table checked against the GNU
  assemblers and disassemblers of those cores. Register windows keep the current window in
  the register file (rotations swap it), with the overflow check before each instruction that
  names a4-a15; zero-overhead loops are a lift-time loop end checked on block entry; the
  XEA2 exceptions, the Interrupt and High-Priority Interrupt options (levels, PS.EXCM, NMI,
  RFI), CCOUNT/CCOMPARE in virtual time, Region Protection as translation, MAC16, booleans,
  S32C1I, and the single-precision FPU (in software, with its divide and square-root step
  instructions) are modelled (uam-isa.md section 10j). Not modelled: designer-defined TIE
  instructions (the ESP32-S3's AI extension, the ESP32's double-precision helpers), the cache
  and OCD instructions, IBREAK/DBREAK/ICOUNT debug exceptions, and timing (one tick per
  instruction; on `-o clock=unit` one cycle per instruction of the hart's own clock).

## 6. Analysis and fuzzing

- **Deterministic by default**: the clock is instruction count (a cycle clock, where a
  board opts in, counts the costs of what its hart ran: a function of guest state too), all
  harts run on one host thread, and host time is never read unless real-time pacing is chosen. Every run is bounded
  in virtual time: an instruction budget, a virtual-time limit, and a stall count. After
  `max_stall` timer events with no instruction retired, a waiting hart stops skipping time and
  blocks on host input, or the run ends as a livelock if no input source exists. Each of these
  decisions is made in virtual time, and none depends on where a run is cut: an idle skip
  that a time limit (a world's turn, `--max-time`, a monitor's `run-for`) stops short of
  its timer counts no stall round; the run that reaches the timer counts it.
- **Threads**: a world is touched by one thread at a time, and a machine by one thread at a
  time; two worlds run on two threads at once. Under the turn runner a world's machines run
  on the thread that calls it; under the threaded runner (opt-in: a placed brick, or
  `uam-run --threads`) on several host threads, a worker per set of thread groups, at most
  one per processor, crossing events between groups through queues, with the turn runner's
  result at every pause point bounded in world time (the determinism tester checks it).
  What the process shares (the log, the board registry, the raw terminal), what may be
  called from another thread or a signal handler, what a brick's author must not do, the
  tester, the bench and the thread sanitizer over all that runs on threads (`tools/tsan.sh`):
  [`threads.md`](threads.md).
- **Hosts**: nothing a guest sees depends on the machine ember runs on. The interpreter is
  plain C11. The JIT is one host-independent core (`src/exec/jit.c`: the runtime context and C
  bridges, the deferred-write, cold-op, register-allocation and flag-fusion analyses, the code
  arena, linking, profiling) and a code generator per host instruction set, behind
  `src/exec/jit_impl.h`: `jit_x86.c` (x86-64) and `jit_a64.c` (little-endian AArch64), which emit
  the same block layout, frame discipline and chaining protocol; `test_jitdiff` holds each to
  the interpreter. `jit_x86_vop.c` and `jit_a64_vop.c` are their V ops, on what `jit_vop.c`
  knows of the slots. Elsewhere `--jit` falls back to the interpreter. The arena is mapped
  read-write-execute on Linux; on macOS it is a `MAP_JIT` mapping that the core opens for
  writing only while it places a block or links a slot, and AArch64 code never touches `x18`.
  The x87 model keeps its registers in the 80-bit format and computes on them with the
  software floating-point core (`isa/x86/x86_x87.c` on `uam/fp.h`, held to a real x87 by
  `test_f80` and `test_x87`), so x86 guests get the same answers on every host, the
  transcendentals included (the core's elementary functions; the library links no libm).
  Floating point on the F profile (x86 SSE, MIPS CP1, PowerPC, Xtensa) is a call of the
  same core on every backend; the x86-64 JIT executes some F ops as SSE2 or FMA3
  instructions where run-time checks prove the result and flags are the core's (round to
  nearest and the directed modes computed from it, no report, no subnormal operand, a
  result away from the format's edges, the flags already accumulated) and sends the rest to
  the core, never reading or writing the host's MXCSR (REDESIGN 20.4; held by
  `test_fp_host`; `UAM_JIT_FNATIVE=0` turns it off). The AArch64 JIT calls the core for
  every F op.
- **Compilers**: gcc and clang build the tree without a warning and pass the whole suite
  (`tools/clang.sh`), and nothing a guest, a snapshot, a record log or a digest shows depends
  on which. The code the JIT emits may be in another order: C leaves the order of a call's
  arguments to the compiler (gcc goes from the last, clang from the first), and a lifter's
  `add(L, get(L, a), get(L, b))` emits its two reads in that order. Keep to reads of
  registers, constants and arithmetic there. Two accesses to memory, two helpers, or one of
  them and a write of what the other reads go into locals first, in the order the guest's
  processor has (REDESIGN 27.2).
- **JIT block chaining** (`src/exec/jit.h`): a compiled block whose EXIT leads to another compiled
  block jumps straight into it instead of returning to the run loop, for as long as the run loop
  would have nothing to do in between: no exit request, deadline not reached, links current.
  Each EXIT owns a link slot after its code; a slot is linked when the run loop next runs the
  block the EXIT went to. An EXIT to a constant pc ends in a direct jump that linking patches to
  the next block's body; the JIT lists the jumps it has patched and unlinks them all when the
  epoch moves. A computed EXIT's slot holds its first target of the epoch, and its
  other targets (a switch, a return to many callers) go through a jump table shared by all
  blocks, indexed by a hash of the target pc and linked the same way. Links belong to an epoch that
  moves on whenever a linked block may be invalid (a block freed or a code page written, a
  change of translation); within it each privilege level and code key has a value of its
  own, so a system call or an interrupt unlinks nothing. On a hart whose caches are kept,
  a change of translation alone leaves the direct links between blocks it left in place.
  Interrupts are still taken only by the run loop, so an ISA
  must request an exit on anything that can make `irq_take` newly succeed (`isa.h`). Chained runs
  are bit-identical to unchained ones and to the interpreter; `--no-chain` turns it off. Native
  code counts instructions in a register against the point where it must stop, and rereads that
  point after every call it makes into C, so a stop or exit requested by a device, a helper or a
  hook takes effect at the next instruction, as on the interpreter. A stop requested from a
  signal handler (`uam_machine_stop`) is seen when native code next returns to the run loop: within
  the host poll interval, or 4096 blocks without one.
- **A hart's memory caches across an address-space switch** (`hart.h`,
  `uam_hart_set_caches`; the runner's `--caches kept|flushed`): by default (flushed) a
  switch (an x86 CR3 load, a PowerPC segment register write, a MIPS ASID change) empties
  the JIT's data TLB and the ISA's walk cache, unlinks every block and makes each block
  translate its pages again at its next lookup. A board may make a hart **kept** before
  sealing, on x86-64, classic PowerPC and MIPS (sealing refuses it on any other ISA and on
  Book E, naming the hart): a switch then drops only what its ISA cannot prove unchanged
  (x86: every non-global answer, and the global pages whose path under the new root
  differs; PowerPC: the written segment's answers; MIPS: the ASID entries' answers and the
  global pages an entry of the new ASID shadows), and keeps translated code found through
  what stays and the direct links between such blocks. A kept hart promises that every
  answer it keeps is what a translation made now would give, or what the processor's own
  TLB may still give after the guest's last invalidation. That is the visible difference:
  a guest that edits a mapping and relies on a switch instead of its architecture's
  invalidation (INVLPG, `tlbie`) to see the edit may see the old mapping, in its data and
  in the code it runs, as on the processor; a flushed hart shows the new one. A MIPS
  guest sees no difference (its TLB is registers), and a guest that invalidates as its
  architecture requires runs the same instructions either way. It pays on a guest whose
  processes switch often: on the operating-system workload with four processes and a
  switch every round, a kept hart takes 0.68 (x86-64), 0.77 (PowerPC) and 0.90 (MIPS) of
  a flushed one's time. It pays little where switches are rare (the two-process default
  variant: 0.94 and 0.96, MIPS 2 % slower), and nothing on x86-64 under a kernel that maps
  itself non-global (page-table isolation): every CR3 load is then a full change. It costs
  41 KiB a hart and is not in a snapshot. `--stats` shows what it keeps
  (`docs/jit-perf.md`, "Changes of translation").
- **Stores next to code** (JIT): the bus records which 64-byte lines of a page hold translated
  code, and only a write to such a line drops that code. The JIT's data-TLB keeps a page that
  holds code in its write set under a tag the inline probe cannot match; a store that misses
  there calls a shared stub that reads the page's line mask and stores inline if none of its
  bytes is in a code line, else takes the bus path (`uam_bus_page_host_code`). Firmware that
  keeps data on its code pages stores at full speed, and self-modifying code is still seen.
- **Code wherever it is mapped**: a translation keeps, for each bus page its bytes lie on,
  the generation `uam_bus_page_gen` gives that page, and is dropped at its next lookup
  once that differs. A page one region holds whole, on a page of its own, has that region
  page's generation, as before. Any other page with memory in it (RAM smaller than a page
  between devices or beside other memory, a region that does not start on a page, an
  alias at such an offset) has the highest generation of the region pages it shows and of
  the bus's map generation, marked apart from the first kind; generations come from one
  counter per machine (64 bits, never repeating), so a write to any byte the page shows,
  or a region added, enabled, disabled, moved or removed, gives a new one. The code bytes
  are marked in whichever regions hold them, each in its own pages; a JIT store to a page
  that shows two pages of its region is cached only where neither holds code (and both are
  written and filled, for snapshots and lazy pages). The price falls on such pages only: a
  change of the map retranslates their code, and a write to data beside the code in
  another region of the page makes the code's next check fail. A page of whole pages pays
  nothing new (`tests/unit/test_code_pages.c`).
- **Spin loops** (`src/exec/spin.h`): a block that jumps back to itself and does nothing but read
  memory, compute and write registers (a guest waiting for a flag) leaves the machine as it was
  once one pass has run, until a timer, an exit request or a host poll, which only the run loop
  delivers. Before running such a block the run loop evaluates one pass without effect, on a
  copy of the register file; if that pass would leave the register file unchanged, read only
  RAM or ROM and jump back to the block, it adds every whole pass before the deadline and the
  next host poll to icount (and the block counts) at once, and goes round again; on a cycle
  clock it adds the passes' cost, static and dynamic, to the hart's time too. Which blocks
  qualify is decided from the IR alone: no ISA, board or address is involved. A loop that
  counts, stores, reads a device or a system register, calls a helper, or is hooked, traced or
  watched runs pass by pass, and so does every Z80 loop (each instruction advances R). Both backends skip alike, and a run that skips ends in exactly the
  state, time, polls and interrupts of one that does not; `UAM_SPIN_SKIP=0` turns it off.
- **Snapshots** (`snapshot.h`): every hart's state and ISA state (with several processors, also
  where their interleaving stands: a run that stops mid-slice resumes there, so split and restored
  runs interleave exactly as one run), every RAM/ROM/ROMD backing store, virtual
  time and armed timers, each device's state (`save`/`restore` over `state.h`), and extra state
  a board, an instrument or a reset domain registers. The state stream holds one record per
  part: `cpu`, `isa`, `sched`, `exec` (and `cpu/N`, `isa/N`, `exec/N` and `smp` with several
  processors; on a machine with clock nodes or cycle clocks a `clock/NAME` per clock and each
  timer's clock, and with cycle clocks `timeline` and `rounds` in place of `sched` and
  `smp`), `dev/NAME` per device, `state/NAME` per extra state (`state/mmio:NAME`,
  `state/rules-NAME`, `state/frames`, ...), `backend/NAME` per stream with input on its
  way, a digest sink's chain (`backend/NAME` of class video or audio), and last, only when a
  run moved or enabled a region away from where sealing left it (`uam_space_region_move`,
  `_enable`), `places`: each such region's place and enable bit, which a restore puts back
  before memory and every record (every other region to its sealed place), so a device's
  restore op need not place its regions again (both of the last kinds are left out of the
  state digest). Taking or restoring a snapshot makes it the machine's baseline
  and turns on the bus's per-4 KiB dirty bitmap: `uam_bus_page_host` withholds write access to
  clean pages, so an executor's first store to a page (JIT fast path included) goes through
  `uam_bus_write` and marks it. Restoring the baseline copies back only dirty pages; any other
  snapshot is compared page by page. Pages that end up unchanged keep their translated code.
  `uam_snapshot_forget` drops the baseline when it will not be restored again (the one-shot
  file helpers, the runner's `--load-snapshot`, the fuzz harness's teardown and the monitor's
  `snap drop` call it); the tracking then stops (`uam_bus_dirty_stop`) unless the
  uninitialised-read check still needs it.
  Timers are saved by their owners with their position among equal deadlines, and re-armed in
  that order, so restored runs are bit-identical. A restore drives no line: while the
  components are restored the machine's published outputs have no sink (`uam_machine_lines_mute`,
  `src/machine/wire.c`), so a device that sets its output again there raises no interrupt, latches no
  edge and sends nothing over a cross wire, and a reset asked for then is not made; each receiver
  has its inputs' levels and what it latched from its own state (`state.h`).
  A device without `save`/`restore` (and not
  `UAM_BRICK_STATELESS`), or an armed timer nobody saved, makes taking a snapshot fail.
  A snapshot is of one sealed machine and carries its brick list as sealing made it (each
  brick's kind, type and name in the order placed: the harts, whose type is their ISA, the
  spaces, the clock, the devices, the wire bricks and the machine's own `reset`, `stop` and
  reset domains; `uam_snapshot_brick_at`), followed by the altering
  instruments placed when it was taken (`instrument.h`; their type and name in the order
  placed; observing instruments are never listed); restore checks the board name, the
  sealed bricks (refusing at the first brick that differs, naming it on both sides: `brick 4
  is test,tick "extra", the machine has test,tock "extra"`), the altering instruments (one
  the machine lacks or one it has that the snapshot was taken without is refused by name),
  the memory map and the component records before changing anything. Memory is the backed regions of every address space, in
  the order the spaces were placed and then of each map; a region is checked by its space and
  name, and a store mapped into two spaces (`uam_space_map_shared`) is saved once, with the
  first region over it, the later one recording which region it shares. Snapshot files
  (format version 6, one format for every snapshot: magic, version, board, the machine count,
  the world's time and the world's state stream (the runner's turns, one record `turn/NAME`
  per machine of a world of several; none in a world of one), then per machine in the order
  created its name, the brick list in its two parts, pc, icount, time, the state stream and
  memory, each region naming its space after its own name; a machine's snapshot saved alone
  is the file of a world of that one machine) are
  host-independent and checksummed; a file from an older ember (another version), a truncated
  one, or one whose counts and lengths exceed what it holds is refused with one line
  (`uam_snapshot_error` gives the line to a program that shows it elsewhere: the monitor). The
  state stream and `uam_snapshot_digest` do not see the list.
- **IR passes** (`pass.h`): registered passes see each new block after the optimizer and the
  verifier and before PC-hook marking and the JIT, in registration order; the block is
  verified again after each. A pass may only insert ops, so guest semantics are untouched.
  Adding or removing one flushes translated code; passes are not snapshot state. A pass
  declares the IR profiles it knows (`uam_pass.profiles`); one that does not know F is
  refused, with a `fit:` line, on a hart whose ISA emits F ops (coverage, compare logging
  and the call tracker know it; compare logging does not log `FCMP`).
- **Edge coverage** (`cov.h`; on a machine the instrument of `coverage.h`): the coverage pass inserts
  `UAM_OP_COV A, B` directly after the IMARK of each instrumented instruction
  (`uam-isa.md` §7.5): `idx = (A ^ prev) & mask; saturating map[idx]++; prev = B` at depth 1 without rotation, the
  classic edge (`uam_cov_state` folds up to seven earlier values for N-grams). The site
  table (guest virtual pc, A, B) is the caller's coverage scheme; block mode puts a site at
  every block start. Coverage has its own opcode rather than a `HELPER` call so that the JIT
  emits it inline (about ten host instructions, no call, chained blocks count too) and so that
  it provably touches nothing but the map: guest state, `icount` and timing are the same with
  coverage on, and the interpreter and the JIT produce byte-identical maps. With coverage off
  no block contains COV. The map is never part of a snapshot. A site on an instruction that
  continues the one before it (a delay slot, inside a Thumb IT block) cannot be instrumented
  (translation fails, naming the pc). Optionally a site counts only when another
  counted since (`skip_repeat`; `--cov-mode leapfrog`): a loop on one site counts once per
  entry, and no self-edge appears.
- **Exception observer** (`uam_hart_add_exc_hook`, on every hart `uam_machine_add_exc_hook`): sees each synchronous exception before
  the ISA takes it, with precise state, and may stop the run (`UAM_STOP_EXC_HOOK`) instead of
  delivering it. Interrupts and resets are not reported.
- **Subscriber lists** (`common.h`): every instrument slot (device and DMA observers,
  processor observers, exception and interrupt observers, guard observers, a chardev's and a
  netdev's taps, the host loop's ticks, the machine's reset hooks) takes any number of subscribers,
  `add` returning an id and `remove` taking it, called in the order added; each user (the
  fuzz harness, the traces, a board) removes only its own. Exception and interrupt
  observers all see the event, and a stop from any of them stops the run.
- **Diagnostics** (`src/runner/trace.c`, `--trace`, `--history`, `--log-pc`,
  `--unknown-mmio stop`; the user's guide is the build skill's `references/diagnostics.md`):
  all off by default, built on the observers above (device accesses, DMA, the processors'
  system registers, the harts' interrupt inputs, exceptions and interrupt entries, the
  console tap; the wires through a line observer, which taps them only while `irq` is on) and
  `uam_origin`, so every line carries the icount (and `hart=NAME` off the machine's first
  hart) and lines from different traces form one timeline. Each is an observing instrument,
  placed only when asked for: the executors' `trace` (`-t blocks,ir,exc`) and `history` on
  every hart (on one with `hart=NAME`), the
  runner's own `run-trace` (type `uam-run,trace`: devices, DMA, system registers, wires,
  console) on the machine; the monitor's `trace on|off` places them again. The device and DMA traces observe every address space
  of the machine, its harts' register spaces included, and name the space (`space=NAME`)
  when there is more than one. The runner keeps the summaries printed at the stop
  (device registers, system registers, exceptions and handlers, wired and hart inputs by
  path) and, in
  `--fuzz-replay`, one section per input. `--history` is the executor's ring of the last
  events per processor (blocks entered, exceptions, interrupt entries; native code is not
  chained while it is on). `--unknown-mmio stop` installs a fallback in every space of memory that refuses the
  access and stops the run at it (`UAM_STOP_UNMAPPED`, exit 131). None of it is snapshot
  state, and a run without it pays one test per block.
- **Guards** (`guard.h`, `--guard`/`--watch`): byte ranges of guest memory, virtual or
  physical, whose data accesses (read, write or both) are refused and stop the run at the
  faulting instruction (`UAM_STOP_GUARD`, resumable: the instruction runs again), refused as a
  bus fault the guest takes, or allowed and logged. A guard sits on one address space (the
  spec's `space`, the machine's first by default) and so sees the accesses of the harts that
  execute there; it is one watch of that space per physically contiguous piece
  (`UAM_WATCH_FAULT` for the refusing actions); a virtual range is translated as the first
  hart of the space maps its data accesses when the guard is added (the AVR and PIC data
  space, not their program memory). The precise stop comes from the executor: the
  watch callback requests it (`uam_exec_request_fault_stop`), the access faults, and the run
  loop returns at the fault's pc instead of delivering the exception, the same on the
  interpreter and the JIT and on any processor. Instruction fetches, debug accesses and DMA are
  exempt; a guarded page leaves the JIT's direct memory access. Guards are configuration, not
  snapshot state. Every hit is recorded and goes to the guard observers (a subscriber list,
  `uam_machine_add_guard_observer`); the fuzz harness's redzones
  are STOP guards.
- **Rules** (`rules.h`, `--on`/`--on-file`): a pc rule is one PC hook on every processor
  (with `hart=NAME` only that hart's arrivals count). An
  access rule is one plain watch per physically contiguous piece of its range, in its space
  (`space=NAME`; else the one its hart, `hart=NAME`, executes in; else the machine's first;
  names resolved through `name.h` when the rule is added; a virtual range is
  translated when the rule is armed, like a guard's): the watch notes the access
  (address, size, value, the accessing instruction) and calls `uam_exec_request_call`, which
  ends the block at the next instruction boundary and calls back from the run loop, so the
  rule runs with precise state right after the accessing instruction, the same on the
  interpreter and the JIT, without the access being refused or repeated. A rule's text is
  parsed once into postfix expressions over numbers, the ISA's debugger registers, symbols (a
  resolver the caller supplies), memory operands and an access rule's `addr` and `value`, and
  evaluated against the processor: virtual addresses through its `translate`
  (`UAM_XLATE_DEBUG`), bytes through debug bus accesses in the ISA's byte order. So a rule
  reads what a debugger reads and stores to RAM only; no device is accessed and no watch or
  guard fires. Conditions that hold run the actions in order: `set` (a register through the
  debugger view, the pc, or memory), `log`, `dump`, `stop` (`UAM_HOOK_STOP`). With `delay=N`
  each `set` is worked out when the rule fires (the value, the physical address of every
  byte) and carried out from a scheduler timer N ticks later; the rule does not fire again
  in between. An operand that cannot be read fails that condition or action and is counted,
  not reported (one `info` line for a rule's first). Rules are configuration; the exception
  is what decides the machine's future, the fire count of `count=N` rules and the pending
  stores (and timer) of `delay=N` rules: a set with such a rule keeps the record
  `state/rules-NAME` (its instrument's, `uam_instrument_save_as`), so a restore brings them back (every fuzz iteration meets the rule as the
  first did) and a snapshot fits only a machine with the same such rules, told apart by a
  hash of their text. A set alters the guest once a rule of it stores: from that rule on it
  is in a snapshot's brick list, a snapshot taken before it (or without it) is refused by
  name, and the restore cache is dropped so the next restore checks. The runner's single-purpose options (`--break`, `--log-pc`,
  `--snapshot-at`) are hooks of their own.
- **Fuzz harness** (`fuzz.h`, [`fuzzing.md`](fuzzing.md)): boot to a begin pc, snapshot,
  and run each input from the snapshot through a named route (guest memory, MMIO `input`
  rules, events of an input stream, or an input a board published such as a UART FIFO), with paired or begin-only
  iteration boundaries. Verdicts come from crash pcs, the exception observer filtered by
  exception class, interrupts from chosen lines, resets, guards (the route's redzones around
  its buffer and any others), and the executor's stop reasons (hangs, the per-input budget);
  an internal error stops the campaign instead. Coverage sites at the boundaries are
  counted by the boundary hooks, in the map they close. Frontends sit behind
  `uam_fuzz_frontend`; the replay frontend runs saved inputs. Observers
  (`uam_fuzz_set_observer`) see every published map, for side channels.
- **Coverage, site lists, boundary files and the fuzz brain** (`fuzz/`, formats in
  [`fuzz-formats.md`](fuzz-formats.md)): ember's own block coverage by default (N-gram block
  edges, splits and resumes not counted, interrupt contexts, pc ranges; `--cov-blocks`),
  each group of harts, by default those of one ISA, in buckets of its own (`--cov-by`),
  opt-in site lists and boundary files in (made by
  `fuzz/tools/gen_sites.py` and `gen_boundaries.py`), the fuzz protocol (`--fuzz-net`, driven
  by `fuzz/tools/fuzz_brain.py`) and the coverage region (`--cov-shm`, an observer) out. It
  reaches the runner through the generic runner-extension interface (`runner.h`): only
  `fuzz/stock_exts.c` adds its extension.
- **Planned** (phase 3, on top of snapshots):
  - More passes: memory hooks, taint (`HELPER` calls, which such passes would
    insert, compile in the JIT like every other IR op). Compare logging is done (its own
    op, `CMPLOG`, and `analysis/cmp.c`).
  - More crash checks: execution outside code regions, an icount watchdog per function.

  PC hooks, watchpoints, guards (`guard.h`) and `uam_machine_stop` are already available to
  build oracles by hand.
- **GDB stub** against the abstract state (`--gdb PORT`): breakpoints are PC hooks, watchpoints
  are bus watches, registers come from `isa->gdb` (per-register widths for mixed files: the
  x86 view is gdb's whole amd64 core set, x87 included). Every processor is a thread in
  all-stop mode; a stop names the processor that hit the breakpoint or watchpoint, and
  registers and steps follow the selected thread. A guard's stop is reported as SIGSEGV on
  the processor that made the access. A stub serves the processors of one ISA in one byte
  order (gdb takes one target description and one register order per connection): on a
  machine of several ISAs or orders, the runner opens one per ISA and order on PORT, PORT+1,
  ... in the order they first appear among the harts and names each (the ISA, and the order
  where the ISA has either: "mips32 big-endian"); the machine runs while every connected client lets
  it, a breakpoint, watchpoint or guard stop goes to the client of the processor concerned,
  any other stop to all.
- **Host I/O** is outside the machine: devices use `chardev.h` / `netdev.h` / `blockdev.h`;
  backends (stdio, pty, sockets, tap, tun, UDP, in-process pairs, disk image files; pcap capture
  is a netdev's observer) and the host loop live in `src/host`. A backend is a brick of the
  world, not of a machine (`backend.h`): the runner opens its console as `/console` and each
  `--nic PORT=` as `/PORT`, a board's disks are `/KEY`, and the world frees them after its
  machines; a snapshot does not depend on which backends a run opened. A store keeps what is
  written to it in host memory unless the board opens it to write through; between it and a
  device may stand the media base (`media.h`: a change of medium, requests that take time). Input enters a stream
  only through `uam_stream_input`, stamped with the virtual time it enters at (the poll that
  read a host descriptor, the guest write that matched a script's prompt, the delivery of a
  link message, a monitor `send`); stamping moves nothing. What a stream holds undelivered
  (a chardev's ring, a netdev's queue, an input stream's events) and the place of a script
  mid-way are the machine's state: saved with the machine whose device took the stream
  (`backend/NAME`), only when there is any, so a machine whose streams are empty saves what
  it saved before.
  Virtual-time pacing (the default) keeps runs deterministic; an idle hart skips straight to its
  next timer, and host input is looked at every 64 skips. Real-time pacing is opt-in, and
  implied by the runner when a port is attached to a host network interface. The runner holds
  console input until the run starts, so fixed input (`string:`, `in=FILE`) is not lost to the
  board's power-on reset or to a snapshot restore. Fixed input can also wait for the guest's
  output (`,after=PATTERN`, `script:FILE` expect/send steps): the backend watches what the guest
  writes and queues the next input when it matches, so a boot that polls the console or clears
  its FIFO cannot eat input meant for a prompt. Devices take no part; it works on any frontend.
  Beside it, keys, pointer buttons and motion come from the scripted input file (`input.h`,
  `uam-run --input FILE`): the same line grammar and escapes, its steps `expect TEXT` (the
  watched console printed it), `wait TIME`, `at TIME` (ticks, or N ns/us/ms/s), `down`/`up`/
  `press KEY...`, `type TEXT`, `button N down|up`, `click N...`, `move DX DY`, `wheel D`,
  `axis N VALUE`, `device N`, event lines in a row being one entry, and the waits `frame N`,
  `wait N frames`, `on WHERE` and `poll TIME COND`, which a program (`wait.h`) and the monitor's
  `until` take too. It enters typed events into
  an input stream, `/input`, which a board's input controller takes (an 8042 turns keys into
  scan codes and the pointer into mouse reports, `uam_i8042_take_input`; ember's test board
  `rv32-test -o kbd=1` has one, no reference board does); a board with none is refused. Its
  waits are timers and hooks of the taking machine and its place is that machine's state, so a run cut
  by a snapshot enters every event at the uncut run's time.
- **Recording and replaying live input** (`record.h`, `uam-run --record FILE`, `--replay
  FILE`; opt-in). Live input is the one part of a run the machine's state does not decide.
  Under a recorder, what a host poll reads from a live stream (stdio, a pty, a socket, a
  host network interface) does not enter at that poll: the recorder keeps it and enters it
  from a timer at the poll's time plus one tick, after every other timer of that tick, as
  much as the stream has room for, and writes each entry (time, stream, bytes) to its log;
  while it keeps anything the host loop reads no more from that stream. At the end the log
  gets a closing record with every machine's state digest. A replay enters the logged
  bytes at the logged times by the same path, reads no live input on those streams, stops
  where the recording ended (as `--max-time` does) and says whether the digests agree
  (`uam-run` exits 133 when they do not). Scripted input (`string:`, `script:FILE`, `--input
  FILE`) is not recorded, being deterministic already: the log names it by its spec and digest, and a
  replay with another script is refused, as is one on another board, image, start or
  snapshot. While recording, a monitor or gdb write is refused (it would not be in the
  log); during a replay it ends the replay as diverged; reads are free. A change from outside of
  what is in a slot or a drive (`uam_slot_change`, `uam_media_change`) is input too, an entry of
  the log, and what a hub outside the process sends is recorded at the machine's link node, so
  a replay needs no hub. Without a recorder
  a stream enters its input as before and a run pays nothing. Any board records: several
  harts, several machines (on the turn runner; recording on threads is refused, live input
  being host-timed), and replays on either runner. A snapshot keeps the replay's place, so
  a replay can be cut, saved and replayed on from the snapshot; a restore while recording
  ends the log and begins the next (`FILE.1`, ...) from the restored state; SIGINT while
  recording stops the input, runs on to the next tick and closes the log there. The guide,
  with the media streams below, is [`record.md`](record.md).
- **Video** leaves a machine as frames (`video.h`): a device, or a board's code presenting a
  device's display, gives a video stream a frame and its virtual time, and nothing comes back,
  so no guest can tell one sink from another or from none. A video stream is never live, and
  a machine presenting to a sink digests exactly what it does presenting to none. A digest
  sink's chain (its frame count and running digest) is state of the machine whose presenter
  took it: saved as `backend/NAME` once a frame was presented, left out of the state digest,
  put back by a restore, so a run cut and run on ends with the uncut run's digest; any other
  sink keeps what it wrote (later frames follow, as a console's output does). The sinks: `digest` (each
  frame's time and digest, a running digest of all, for tests and comparing runs), `file:PREFIX`
  (one binary PPM a frame) and `pipe:PATH` / `fd:N` (raw frames, a fixed header each, for any
  program on the host to show; a reader that is slow or gone loses whole frames and never
  blocks the run). No window and no host display library in the library (REDESIGN 23.16,
  decision 10). A board presents a display at its own frame rate with the VGA presenter
  (`dev/vga.h`, `uam_vga_presenter_create`), an observing instrument on a passive timer
  (`clock.h`, `uam_clock_arm_passive`: a timer the guest's run never sees, so the guest
  runs exactly as without it and the frames are a function of the run; on several harts on
  cycle clocks a frame is the state at the first point between turns past its tick, up to a
  round late); a display that is a surface in guest memory, with the scan-out presenter
  (`dev/scanout.h`, `uam_scanout_presenter_create`), by the same rules. `uam-run --video SINK` opens the world's stream `/video` before the board is
  built; a board's presenter takes it, and a board with none is refused (the test boards'
  `-o vga=1`; no reference board).
- **Audio** leaves a machine as chunks of samples (`audio.h`): a device that makes sound gives
  an audio stream a chunk of frames, their rate, channel count and format, and the virtual
  time of the first, and nothing comes back. As video: never live, a machine's state digest
  the same with any sink or none, a digest sink's chain state of the machine whose device
  took it (put back by a restore), any other sink keeping what it wrote. The sinks: `digest` (each chunk's time, digest and frame count, a running digest of
  all), `wav:PATH` (16-bit PCM whatever the device's format; the header is rewritten after
  every chunk, so a killed run leaves a right file; a new rate or channel count begins the
  next file, `PATH.1`, ...) and `pipe:PATH` / `fd:N` (raw chunks with a fixed header, the
  video pipe's rules). The stream is the device's samples at the device's rate: resampling
  and pacing to a host's audio clock are a player's, outside the library (decision 10).
  `uam-run --audio SINK` opens the world's stream `/audio` before the board is built; a
  board's device that makes sound takes it, and a board with none is refused (ember's test
  board `rv32-test -o tone=1` has one; no reference board does).
- **Networking** follows the console's path. A board names its ports and looks them up in its
  config (`uam_board_config_netdev`); a missing port is an unplugged cable. The NIC model
  (any MAC, switch or radio) is a netdev frontend and moves frames with bus DMA. The netdev
  carries Ethernet frames; a tun backend adapts them to IP packets. The host loop stops
  reading a backend while the guest's queue is full, so the host kernel applies backpressure.

## 7. Phasing

1. IR (builder, verifier, printer), interpreter, bus with RAM/ROM/MMIO, RV32I lifter. *Done.*
2. RV32IMAC, M-mode CSRs and traps, CLINT/PLIC/UART board. Milestone: boot a FreeRTOS demo printing over UART. *Implemented* (the FreeRTOS milestone itself is not part of the test suite).
3. Snapshots (*done*), coverage (*done*: IR passes, `UAM_OP_COV`, the coverage pass) and
   compare logging (*done*: `UAM_OP_CMPLOG`, the compare pass, the brain's input-to-state stage), unknown-MMIO fuzz policy (*done*: per-register rules with an `input`
   policy), a persistent-mode fuzz harness (*done*, with a replay frontend).
4. Board description format (*not started*), more peripherals (*ongoing*), ARMv7-M (*planned*), JIT (*done*: x86-64 and AArch64 hosts, with block chaining; every IR op compiles, so no block falls back to the interpreter).

Done outside the plan: MIPS32 (CP0, TLB, both byte orders), ARMv7-A (ARM and Thumb-2, CP15,
short-descriptor MMU, generic timer, a GIC, little-endian and BE8), x86-64, 32-bit PowerPC (FPU,
OEA MMU, decrementer; and Book E), 64-bit PowerPC, PowerPC's vector facility, 8-bit AVR, AVR32, 8-bit PIC, PIC32, the 8051, the 6502,
the Z80, Xtensa, host networking, links between emulations (a hub, three ways of keeping
time, in one process or several), a gdb stub, the library build with
an ABI handshake. ARMv7-M (the M-profile NVIC exception model) is still planned.

## 8. Verification

Implemented (`meson test -C build`):

- Unit tests: IR semantics, verifier and printer (`test_ir`); bus, resets, hooks, time and
  livelock bounds, the ABI handshake (`test_core`); host backends, the host loop and console
  holding (`test_host`); state streams and snapshots under both backends (`test_snapshot`).
- The model, one unit test per part: bricks, their names and kinds (`test_bricks`); the
  world, its machines and backends (`test_world`); sealing, fit and every refusal after it
  (`test_seal`); a clock's rate, `sync` and stall (`test_clock`); further address spaces,
  shared stores and the record of an access (`test_space`); wires (`test_wire`) and ports
  (`test_port`), each refusal naming both ends; instruments placed and removed before and
  after sealing (`test_instrument`) and every slot a subscriber list (`test_instruments`);
  stream input, stamped and saved (`test_backends`); reset domains (`test_domain`); translated
  code against changes made while it runs (`test_xlate`); and two worlds on two threads at
  once (`test_threads`, [`threads.md`](threads.md)).
- Reset domains end to end (`--suite domains`): `rv32-domain-test` runs
  `tests/firmware/domaintest.c` on two harts, the interpreter and the JIT, and split by
  snapshots; `tests/monitor/monitor-domain-check.py` checks the monitor's `bricks` and
  `reset DOMAIN`. The monitor's own checks are `--suite monitor` (`docs/monitor.md`).
- The IR verifier runs on every translated block (on by default; `--no-verify` skips it), before
  and after the optimizer.
- Also in `meson test -C build`: the x86 self-tests (`selftest.asm`, `smm-amd.asm`), the 6502 self-test,
  PIC32 with its FPU and DSP vectors, `test_xtensa_fpu`, the console-script test and the MIPS
  decoder checks. `meson compile -C build net-check` is separate.
- Firmware self-tests: bare-metal RV32, MIPS32 (both byte orders), ARMv7 (built as ARM and
  as Thumb-2 code, little-endian and BE8) and PowerPC, 32-bit and 64-bit (integer, CR, branches, every
  load/store form, exceptions, problem state, decrementer, the MMU, the FPU and its FPSCR,
  trace) programs that check themselves and report through the test finisher, run
  on the interpreter and on the JIT; the 8-bit AVR self-test on each core family (every flag
  the ALU instructions define against vectors from the manual's equations, the multiplies,
  every pointer addressing mode, LPM/ELPM, skips over two-word instructions, the core's
  registers through the data space, the timer interrupt with SLEEP, XCH/LAS/LAC/LAT and DES
  against the FIPS 46 example on AVRxm); the AVR32 self-test on AVR32A and AVR32B (the ALU and
  wide arithmetic, every load/store form, bit operations, multiply/divide, atomics, conditional
  execution, DSP, SIMD on B, breakpoint, scall, user mode, exceptions, CONFIG, the COMPARE
  interrupt and priorities, the MPU or MMU), built when an AVR32 toolchain is found; the 8-bit
  PIC self-tests on each core family (every flag the ALU instructions define against vectors
  from the data sheets' definitions, banks, every indirect mode, the stack, computed gotos,
  table reads, interrupts and their context saves, RESET and stack resets) and on PIC18's
  extended instructions, built when gputils is found; the 8051
  self-test on each core model (ADD/ADDC/SUBB/DA/MUL/DIV/RLC/RRC/CJNE flags against vectors
  worked bit by bit from the instruction set's definitions, register banks, the stack and
  calls, every bit instruction, MOVC/MOVX, Timer 0/1 modes, interrupts with priorities and
  idle, and per model the upper RAM, dual DPTR and four levels, or SFR pages and code banks;
  every opcode's length checked against as31); the Z80 self-test on each core model (every
  ALU, INC/DEC, DAA, rotate, CB and 16-bit arithmetic flag, bits 3 and 5 included, and the
  block instructions' flags against vectors from a model of the instruction set, the index
  registers and prefix chains, R, IFF2, Q, MEMPTR, I/O, interrupts in IM 1 and IM 2 from the
  CTC, the instruction after EI, HALT); the Xtensa self-test on each model, little- and
  big-endian (the computational instructions against vectors from a model of their
  definitions, loads and stores, branches, register windows with overflow and underflow
  through the manual's handlers, loops including a loop end in code translated before the
  loop, booleans, MAC16, the FPU, S32C1I, every exception and interrupt level, the NMI,
  Region Protection), and its decoder against the GNU disassemblers; and a multiprocessor self-test on four processors of
  RISC-V, MIPS, ARM, PowerPC and x86 (`tests/smp/`, `tests/firmware-x86/smp.asm`), also split by snapshots;
  `tests/firmware-x86/legacy.asm` (task switches, gates, the I/O bitmap, virtual-8086 mode,
  A20, MMX) and `biosrom.asm`, a BIOS-style ROM from the reset vector through VGA, floppy (DMA),
  IDE and the printer into a boot sector (`bios-check.py`), and into one that waits for its
  floppy to be changed (`floppy.asm`, `tests/runner/floppy-run.py`).
- Multiprocessor observers (`test_smp`): machine-wide hooks and the exception observer see every
  processor, per-processor coverage history gives the same map whatever the slicing, and the
  fuzz harness reports the processor that ended an iteration (`cov-by-check.py`, `who-check.py`: its
  group and name on the wire; `test_cov_group`: the buckets of each group). `tests/gdb/gdb-check.py` drives
  the gdb stub over the remote protocol on four processors.
- Harts of unlike ISAs (`tests/mixed`, `--suite mixed`): an RV32 and a big-endian MIPS32 hart
  exchange words through shared RAM, each from its own image and reset pc, on the
  interpreter, the JIT and split by a snapshot; `tests/gdb/mixed-gdb-check.py` serves them
  through a stub each.
- Guards: `test_core` parses the text form and runs MIPS guests under the interpreter and the
  JIT: a stop at the exact store with the store refused, debug and DMA accesses let through,
  removal, a virtual range in front of an address, reads passing a write-only guard, an access
  that starts before a guard, the fault action through the exception observer, logging with
  the value (one bus watch for a contiguous range), and the errors (an unmapped virtual range,
  an empty range or direction). `test_fuzz` checks the `mem:` route's redzones (in front, past
  the input and past the buffer, read and write, length fields of either byte order) on every
  fuzz target and backend; `tests/runner/runner-check.sh` checks `--guard`/`--watch` on the x86
  self-test, with the interpreter and the JIT stopping at the same instruction.
- Names: `test_name` resolves bricks, line ends and port ends by `[MACHINE/]BRICK[:END]` in a
  world of one machine and of two (found, not found with what there is listed, a bare name
  ambiguous among machines, an end that is both a line and a port, the machine prefix
  checked), takes `hart=` and `space=` off comma lists, and resolves them with their
  defaults on a machine whose two harts execute in two spaces.
- Rules: `test_rules` runs hand-encoded RV32 and big-endian MIPS guests on the interpreter and
  the JIT: a rule supplies the value a wait loop polls for (through the guest's own frame, at a
  physical address, by moving the pc, or in answer to the guest's own store with an access
  rule), conditions and `stop`, `count=N` and its snapshot state, `log` output with C's
  operators and precedence (also at a pc inside a block), operands that cannot be read,
  `hart=NAME` with two processors (the retired `cpu=N` refused naming `hart=`), byte order
  and virtual addresses, and malformed rules. Access
  rules must run after the accessing instruction with its address and value, on ranges an
  access only overlaps, once per instruction, and only when armed; a delay must end at the
  same instruction on both backends, use the values of when the rule fired, not fire again
  in between, and survive a snapshot while its stores are on their way; dumps must show the
  bytes and say where reading stopped. `tests/runner/rules-check.sh` checks `--on` and
  `--on-file` on the RISC-V self-test: identical log lines on every backend for pc and
  access rules, `--trace-file`, `--stats`, counts and delayed stores across
  `--save-snapshot`/`--load-snapshot`, access rules armed after a snapshot is loaded, and a
  counted rule under `--fuzz-replay`.
- Option selectors: `tests/runner/names-check.sh` (`meson test -C build --suite mixed`)
  checks `hart=` and `space=` on uam-run's options on `rv32-mips-test`: a breakpoint,
  `--log-pc` registers, `--snapshot-at`, `--history`, `--backtrace` and a trace on one hart
  of two unlike ones, `--dump-mem` translated through the MIPS hart, the space options on
  `bus`, and each error (an unknown hart, space or machine, a selector an option does not
  take, `cpu=N` in a rule) with the names there are. `test_space_tools` checks access rules
  and the selectors on a machine of two spaces.
- Runner options: `tests/runner/runner-check.sh` (`meson test -C build --suite runner`) checks `--log-pc`,
  `--break`, `--dump-mem`, `--trace-after` (absolute and `+N`, across a snapshot) and block
  traces with `--jit`; `tests/runner/trace-check.sh` (part of `meson test -C build --suite runner`) checks the
  traces on the RISC-V self-test and on a small polling image: every `exc`, `mmio`,
  `sysreg`, `irq` and `console` line, the summaries and a `--history` identical under the
  interpreter, the JIT and the JIT without chaining; the exc lines' kind names and icounts
  and `--trace-after` holding them back; sysreg's window; an unknown trace name refused;
  block lines marked `hart=hart1` on a two-processor run and each hart's history;
  `--trace-file`; `--log-pc` registers (and an unknown register refused);
  `--unknown-mmio stop` stopping at the instruction (exit 131) on both backends and refused
  with fuzzing; `--fuzz-replay` sections and the history of a crashing input; the `dma`
  trace on `rv32-test`'s virtio-net; the instruction named by the `unknown-mmio`
  first-access line; `--log-stamp`; nothing extra printed without `--trace`. `test_core`
  checks the history ring (order, bound, clear) and register lookup by name.
- Identity across commits: `tools/identity.sh base REF` builds REF's runners and compares
  them with the tree's on every row of the snapshot table, interpreter and JIT: console
  output, hart state at exit and `--state-digest` (one number for the component state and
  memory a snapshot would hold). The `identity` test checks that each row repeats and that
  both backends give one digest. The rows include the operating-system images os-h4 and
  os-h4p on x86_64-ref, ppc-ref, ppc64-ref and mips-ref (self-checking: the host build's results are
  compiled in). `tools/identity.sh code REF` compares the native code the JIT emits
  (`--jit-code`) on every row and every operating-system variant of tests/bench.
- Snapshot determinism: `tests/snapshot/snapshot-check.sh` splits a run with `--save-snapshot`
  / `--load-snapshot` at several points and requires the same console output, pc and icount as
  the uninterrupted run, with the interpreter and the JIT on either side.
- Calls answered: `test_calls` runs each call instruction of every ISA that has one, answered, declined and
  not offered, in delay slots, awake and cut, on both backends; `calls-run.py` the board's (`rv32-test -o calls=1`)
  through `uam-run`, its trace and the refusals.
- Device address translation: `test_dma_map` (the port, answers in pieces, misses, refused answers),
  `test_dma_view` (random tables and TLBs: each view against the hart's own accesses, page by page),
  `test_spu_mfc` (the controller behind a table).
- Waits: `test_waits` holds every wait to the tick worked out from a guest stepped an instruction at a time, the script
  cut at each of its ticks; `input-run` and `monitor` do so through the tools.
- MMIO rules: `test_mmio` covers parsing, every policy, masks, narrow accesses on a big-endian
  CPU, priorities against real devices, catch-alls and holes, the input stream, snapshots, and a
  guest reading a rule through the interpreter and the JIT.
- Spin loops: `test_spin` runs RV32 and MIPS guests that wait on a word a device timer changes
  (on MIPS with a timer interrupt that logs the waiting registers), count down, poll a device
  register and store while waiting, under both backends with and without skipping, with and
  without host polling and over many short runs, and requires identical state, polls,
  interrupts, device reads and block counts.
- Stores next to code: `test_codestore` runs an RV32 guest that stores to data lines of its
  own code page and rewrites a function in another line of it (alternately by a misaligned word
  that ends in the function's line and a byte store into it), across a snapshot restore, under
  the interpreter and the JIT, and requires identical state and inline stores.
- Chaining: `test_jit` runs one guest (calls, returns, an eight-way computed call whose targets
  it rewrites, branches, self-modifying code, DI/EI with a timer, MMIO) through the interpreter and the JIT with and without chaining, with host
  code patches, PC hooks and snapshot restores in between, and requires identical state (also
  with a two-entry jump table, `UAM_JIT_JTAB_BITS=1`, so its links collide); and
  code rewritten on a page that has just become a code page again must run as rewritten. A stop
  requested from a signal handler must end a loop that never calls out of native code. With a
  small code arena (`UAM_JIT_ARENA=bytes`, default 64 MiB) recycled some 70 times while blocks are
  linked, a run must end as on the interpreter; the JIT stops the process rather than patch a
  jump that is not one of the arena's current code.
- Coverage: `test_cov` covers `UAM_OP_COV` (verifier, printer, optimizer, saturation, prev
  chaining), passes (no-op and counting passes change nothing; failing or invalid ones stop
  the run), expected hit counts and edge buckets for a known loop on RV32, MIPS32 BE/LE and
  ARMv7 (ARM and Thumb-2), 32-bit PowerPC, 64-bit PowerPC above 4 GiB, 8-bit AVR, AVR32, PIC18, the 8051, the 6502, the
  Z80 and Xtensa under the interpreter and the JIT with and without chaining, block mode, rejected sites,
  coverage off, and the exception observer on an illegal instruction on each ISA that has
  exceptions.
  `tests/cov/cov-check.sh` runs the self-tests with block coverage on every backend and
  requires identical maps and an outcome identical to the run without coverage.
- AVR (`test_avr`): interrupt entry on each core family (the vector, the return address on
  the stack, SREG.I, the vector size, the acknowledge), the AVRxm PMIC (level enables,
  preemption, NMI, round robin, IVSEL, RETI ending the highest level) and the AVRxt CPUINT
  (LVL1VEC, the compact vector table), the wake rule, the CPU models, and the
  general-purpose timer. The decoder was checked against `avr-objdump` on all 65536 first
  words for every model (the same instructions, the same lengths).
- One unit test per ISA (`tests/unit/test_<arch>.c`) for what the self-test firmware cannot
  reach on its reference board, on a bare machine: `test_riscv` (reset state, which CSRs exist and their WARL
  bits, trap entry and mtval per fault, vectored interrupts and priority, WFI, the CLINT and
  PLIC through their registers, two harts on `rv32-ref`), `test_mips` (the models and reset
  state, CP0 writable bits, every vector including BEV, EBase and the refill vector under EXL,
  BD in delay slots, compatibility, vectored and EIC interrupts with shadow sets, Count/Compare,
  the TLB and fixed mapping, MIPS16e and microMIPS modes, both byte orders), `test_arm` (the
  banked registers of every mode, exception entry in ARM and Thumb state, VBAR/SCTLR.V/TE/EE,
  IRQ and FIQ, WFI, the generic timer, translation-table formats the self-test does not build,
  BE8, the GIC on `arm-ref`), `test_x86` (reset and INIT/SIPI, the interrupt shadow, HLT, real,
  32- and 64-bit delivery with error codes and double faults, #PF and CR2, ring 3, SMM on the
  Intel and AMD save maps, AMD's TSeg/TClose and SMMLOCK, the SMM code-fetch check and
  confinement (machine check, MCIP), RSM's saved-state checks, the SMI held in wait-for-SIPI
  and MSR_SMM_BLOCKED, SMI and NMI ending shutdown, CR4 bits from CPUID and CR4.DE, the SMM
  view - SMRAM windows, D_CLS/AClose, the AMD ASeg, two processors decoding differently at
  once -, MSRs and the `msr` register space, the access state a device sees in SMM and ring 3,
  CPUID, A20M#), `test_avr32` (the models, interrupt levels,
  NMI and their masks, what A stacks and B saves in RSR/RAR, the INT3 shadow bank, rete, SLEEP,
  COUNT/COMPARE, the MPU and the MMU, the interrupt controller on `avr32-ref`), `test_pic`,
  `test_mcs51`, `test_m6502`, `test_z80` and `test_xtensa` (special registers per model, one
  privilege ring, interrupt lines and levels, CCOMPARE, window exceptions, faults, BREAK, the
  ERI, big-endian layout, and the `xtensa-ref` and `xtensaeb-ref` boards themselves: the
  hart's order, devices in the core's order, a snapshot of one refused on the other). Those of RISC-V, MIPS, ARM, x86, AVR32 and Xtensa run their
  programs interpreted and under the JIT and also check the debugger view and a snapshot of
  the ISA state.
- PowerPC board interface (`test_ppc`): the soft-reset and machine-check pins and checkstop,
  the wired-OR external inputs, the decrementer while MSR[EE] is clear, the implementation SPRs
  (a device in the hart's `spr` space; the space's refusals), the access state a device sees
  (problem state is `UAM_ACC_USER`), and every CPU model option; on Book E the watchdog's reset
  sink and TSR[WRS], the extended period select, the critical input, machine checks through
  either pair, the DCRs (the `dcr` space), the TLB handlers and the TLB entry API. The self-test is also built for Book E
  (`-o model=booke`: the boot page, IVORs, ESR/DEAR, the timers and watchdog, TLB0/TLB1 through
  MAS with a software TLB reload, PIDs and address spaces, IPROT, debug events).
- 64-bit PowerPC translation (`test_ppc64_mmu`, on the interpreter and the JIT): the SLB
  instructions, both hashes at several table sizes, protection by PP and key in both privilege
  states, no-execute, referenced and changed bits, large pages, what each invalidation drops, on
  the hart and on another one, and a snapshot with translation on. The firmware `mmutest` pages
  segments in on demand, runs problem-state code and switches between two processes;
  `smptest-mmu` is the multiprocessor self-test with every hart translated through one table;
  `switch` (built, not run by the suite) is the process switches alone, for timing.
- gdb on `ppc64-ref` (`tests/gdb/ppc64-gdb-check.py`, where a gdb that knows the architecture is
  installed): the target description, breakpoints, a watchpoint, registers and memory, single
  steps into 32-bit mode and back, the vector registers.
- PowerPC vector facility (`test_ppc_vec`, on the interpreter and the JIT, on `uam_isa_ppc32v`
  and on `uam_isa_ppc64` in both computation modes): availability,
  every form at every offset of a quadword, faults, the integer arithmetic over every pair
  of bytes and the edges of wider elements with SAT and CR6, the permutes, packs, multiplies
  and sums across likewise, the floating point with NJ 0 and 1 over every pair (triple) of
  edge values and against the manual's tables, with a digest that is the same on every host,
  the unaligned loads and stores, random programs against a model that works on bytes and
  numbers, snapshots, the debugger view and what `uam_ppc_configure` refuses; the firmware
  `vectest` does the same with a compiler's code on `ppc-ref` and `ppc64-ref`, `-o altivec=1`.
- SPU (`test_spu_decode`, `test_spu`, `test_spu_fp`, `test_spu_chan`, on the interpreter and the JIT): the instruction table
  against a second transcription of the document's; every instruction on written-out values
  and against a model that works on bytes, elements and single bits, with every shift count,
  shuffle control byte, pair of bytes and mask; addresses and the pc over both ends of the
  local store, stops and run control, random programs that store into their own code,
  snapshots, the debugger view; single precision against exact arithmetic on wide integers,
  with the flags of every slice, and the estimates through the document's own sequences
  against the bounds and values it states (`test_spu_fp --all`: for every operand). Channels:
  every number in both directions, a device behind the ports, waits and what ends them to
  the tick, mailboxes, signals, events and the decrementer, interrupts at every instruction of
  a program, single steps, snapshots cut inside a wait. On `spu-ref` (`--suite spu`): a
  self-test of every instruction, channel and event, four SPUs that pass a token, every way to
  stop with its exit status, and the kernels that time the module; its images are assembled
  by `tests/firmware-spu/spuasm.c`. The memory flow controller (`test_spu_mfc`): every
  opcode, size, modifier and error, tag status, lists with stalls, reservations and what
  loses them, a delay to the tick, proxy commands, a RISC-V hart's `lr`/`sc` against a put,
  snapshots cut at every instruction and tick; on the test board `spu-mfc-test` a program of
  every command, and four SPUs that count in one line of main storage at several quanta.
- Fuzzing: `test_fuzz` runs a hand-assembled planted-bug target on RV32, MIPS32 BE/LE, ARMv7, PowerPC (32- and 64-bit)
  under every backend: each verdict and its detail, identical maps and results across
  backends and across restores, paired and begin-only modes, the exception-class policy,
  routes, resets, the frontend protocol, abort, and the replay frontend.
  `tests/fuzz/fuzz-check.sh` does the same through `uam-run --fuzz-replay` on C firmware
  (`fuzztarget.h`) on every stock board but `x86_64-ref` and `xtensaeb-ref` (Thumb-2 code on
  `arm-ref`), including replaying a
  crash file on its own; on `ppc64-ref` also with code, data and stacks above 4 GiB. `test_fuzz` targets RV32, MIPS, ARMv7 and PowerPC. `fuzz-check.sh`
  covers the rest but `x86_64-ref` and `xtensaeb-ref`: the cores without exceptions (8-bit AVR
  and PIC, 8051, 6502, Z80) skip the exception-policy step (`FUZZ_CHECK_NO_TRAPS`), and AVR32A
  needs an AVR32 toolchain.
- Fuzz formats: `test_cov_formats` runs fixed emit sequences through every coverage scheme
  (site and pc, N=1..4 and 8, rotation off and on, three map sizes, one bucket saturated) on
  every backend, which must agree byte for byte and match the golden map hashes in
  `tests/unit/cov_golden.txt`; it checks the mixer, the pc hash, the rotation amounts and
  the scheme flags against values worked out by hand, and the map-size rule, and covers the site-list and boundary readers (every rejection of
  their checklists), base resolution, the alternate-state flag, boundaries, site naming, the
  site-byte check and the coverage region's ownership rules. `fuzz/formats.h` compiles on its
  own with ember's strict flags, `test_mutate` checks the mutator (operators, dictionary,
  splice, growth toward max_size), and `fuzz_dict.py --selftest` and `status_tui.py --selftest`
  run. `tests/fuzz/formats-check.sh`
  runs `--cov-sites`/`--cov-boundary` end to end on RV32, MIPS32 BE/LE, ARM (Thumb-2, LE and
  BE8) and PowerPC (32- and 64-bit), including N=3 and N=8 with rotation, and the coverage region read back by
  `cov_region.py` and an independent reader; `gen-check.sh` does it with `fuzz/tools`'
  generators (rizin, and the Ghidra route when it finds headless Ghidra: `GHIDRA_HEADLESS`,
  `GHIDRA_HOME`, `PATH`, `~/ghidra*`, `/opt/ghidra*`);
  `fuzz-net-check.sh` checks the fuzz protocol frame by frame (SPARSE replies against the
  whole maps, the big-endian HELLO flag, CMPS records of the magic-value compare),
  `brain-check.sh` sessions with `fuzz_brain.py`
  (whose saved crash directory replays without its `.info` notes; one per power schedule; the
  planted crash found from a dictionary alone; the 32-bit magic value found by compare logging
  from an unrelated seed and not without it; the first crash minimized at once, a later one
  within the brain's share of runs or after a restart), and `parallel-check.sh` a two-worker campaign
  through `fuzz_launch.py` (imports, both planted crashes, a killed ember restarted).
  `tests/fuzz/brain_unit.py` checks the brain's campaign logic on synthetic data (hit-count
  classes, path ids, the favored set and skip rule, every schedule, operator weights, queue
  files, sync bookkeeping), `test_mutate` the mutator and the input-to-state candidates,
  `tests/fuzz/throughput.py` (`meson test -C build --suite fuzz-throughput`) what a fuzz execution
  costs against recorded figures,
  `test_fuzz` the campaign engine's batches and stages, what a snapshot restore keeps of
  translations (and drops when page tables are in guest memory), the harness's hit lists (`uam_fuzz_map_hits`) and the selective map clear they
  enable, against whole-map clears, and compare logging (only armed iterations log, the same
  maps and verdicts, the same logs on every backend), and `test_cov` the compare pass on
  hand-built IR (flags ISAs' compares, constant offsets, swapped constants, what is left out)
  and `CMPLOG` on every ISA's loop under the interpreter, the JIT and the JIT without
  chaining (identical logs, runs unchanged). `fuzz-check.sh` adds a planted bug behind a
  32-bit magic value to every board's fuzz target.
- Links: `test_link` checks ports and queues, delivery at a message's time and its order
  among timers, waiting for grants running and idle, a node's saved state, the hub's
  routing over each medium, its grants in the exact and loose modes, arbitration, and two
  machines in one process whose exact runs are identical on the interpreter and the JIT
  and however the run is cut. `tests/link/link-check.sh` (`--suite link`) does the same
  between processes through `uam-link-hub`, with one snapshot of both emulations resumed
  on a new hub; `tests/link/throughput.py` (`--suite link-throughput`) holds what a message
  costs in each mode to recorded figures.
- Boards of several machines ([`world.md`](world.md)): `test_world` (grants from the
  lookahead graph, turns, how a run ends, a machine after sealing refused),
  `test_cross_wire`, `test_remote`, `test_world_snapshot` and `test_world_fuzz` in the unit
  suite, `world-smoke` (16 machines); the `world` suite runs the test boards `pair-test` and
  `rv32-mips-pair-test` under `uam-run`: `world-run` (names, refusals, the first stop,
  world snapshots), `world-hub` (one process against two on an exact `uam-link-hub`, the
  same record), `world-input`, `world-monitor`, `world-gdb`, `world-fuzz`,
  `world-fuzz-run` and `world-threads` (`uam-run --threads` against the turn runner).
- The threaded runner ([`threads.md`](threads.md)): `test_threaded`, the world tests built
  again on it (`-threaded`, `-threaded-seeded`) and on the turn runner's queued path
  (`-queued`), `test_xq` (the crossing queue), `stop-wait` and `stop-wait-run` (a stop
  asked while the harts wait), the determinism tester's short mode (`tester-reference`,
  `tester-threaded`, `tester-planted`, `tester-draws`, `tester-cycle-costs`) in the unit
  suite and its long mode in `--suite threads-long`.
- The external-board example is built and run against the library.
- Cross-ISA benchmark: `meson test -C build --suite bench` builds `tests/bench/bench.c` for every reference
  board but `pic-ref` (RV32, MIPS32 BE/LE, ARM, Thumb-2 LE and BE8, PowerPC, 64-bit PowerPC, x86-64, AVR, AVR32A
  and AVR32B with an AVR32 toolchain, PIC32 MX/MM/MZ, Xtensa LX106/LX6/LX7 with their
  toolchains, the 8051, the 6502 and 65C02, and the Z80) and natively, and
  requires each guest's checksums, under the interpreter and the JIT, to equal the host
  build's (docs/jit-perf.md, "Parity across ISAs").
- `test_jitdiff` checks the JIT against the interpreter block by block: every pure op at
  every width with temp and immediate operands, then random verified blocks (guards,
  CONT/BREAK imarks, faulting, page-crossing, MMIO and exclusive accesses, helpers,
  sysregs, traps) under every deadline and exit request, and fixed shapes the optimizer
  rewrites (overwritten register writes, flags read back, common subexpressions). Each run must agree on the result,
  registers, memory, icount and on the register file seen at every device, sysreg and helper
  access. `meson compile -C build jitdiff-soak` runs it at length; docs/jit-perf.md has the performance side.
  It holds whichever code generator the host has: `meson test -C build` passes on x86-64 and on
  AArch64.
- `test_f80` checks the 80-bit operations the x87 model takes from the software
  floating-point core: on an x86-64 host bit for bit against the host's x87 (arithmetic, square root, compares, conversions, FRNDINT and FISTP under
  every rounding control, FSCALE, FPREM and FPREM1) over special values and random operands
  of every class; on every host, a digest of its results must equal the one recorded on
  x86-64. `test_x87` runs every x87 form through the helper (the interpreter's and the JIT's
  way in) in each rounding control, precision control and environment (flags clear or
  sticky, exceptions unmasked, the stack empty or full) over the 80-bit format's edges and
  random operands, and checks each group's hash against `tests/unit/x87_golden.txt`, the
  same on every host, the transcendentals' groups included. The x86 self-test's x87 group
  (110-118) checks the instructions end to end.
- The software floating-point core (`uam/fp.h`): `fp` runs `test_fp` against vectors
  `tests/fp/gen_fp_vectors.py` writes at build time from exact rational arithmetic (every
  operation, format, rounding mode and architecture set: specials, boundaries of the
  subnormal range and of overflow, halfway cases, tininess before and after rounding,
  flush-to-zero, the exponent-wrapped results, the x87 precision, the NaN rules, the
  remainders, plus random operands; the elementary functions over their domains, dense
  where they are hard, against references narrowed until they round, either neighbour of
  the exact value accepted and their exact results pinned in a digest of their own), with
  its helpers and spot cases written from the manuals; `fp-portable` runs the same test on the core built without the compiler's wide
  integers (`UAM_FP_PORTABLE`). Both print a digest of every result and flag word, and the
  digest is the same in both builds and on every host (x86-64 and AArch64 alike).
  `no-host-float` checks that the core's sources name no floating-point type or header, that
  `libuam-fp.a` needs no floating-point name and that its code has no floating-point
  instruction, after showing on a planted one that the check catches it; the x87 model's
  `x86_x87.c` gets the same checks (its object in `libuam-x86.a` needs only the core's and
  its module's names). `fp-elem-tab` checks that `src/fp/fp_elem_tab.h` is what
  `tests/fp/gen_fp_elem_tab.py` computes.
- The F profile (`uam-isa.md` 7.8): `fprofile` (and `fprofile-portable`) runs every vector
  of the core whose operation is an F op as an IR block, plain and with each kind of
  report, on the interpreter as lifted and as optimised and on the JIT, checking the result
  and the hart's three float words, and prints digests of its own; it also checks the
  verifier's, printer's and optimiser's rules for F ops, the `fit:` refusal and every fold
  point. `fp_host` (and `fp_host-baseline`, FMA left on the call) holds the x86-64 JIT's
  host instructions to the core over operands aimed at each result edge, predicting which
  ops are kept and which sent to the core and checking the JIT's count against it; without
  the native path every op takes the call and the same comparisons hold. The FPU pins of
  MIPS, PowerPC, SSE and Xtensa run again through lifted code on each backend
  (`*-lifted-interp`, `*-lifted-jit`) against the same golden files, and `test_jitdiff`'s
  levels F and TF put F ops in its random blocks.
- The V profile (`uam-isa.md` 7.9): `vprofile` runs every operation at every lane width and
  with every immediate, over edge and random lanes and with slots that coincide, against a
  model that works on bytes and numbers, on the interpreter and the JIT, as built and
  optimised, comparing the whole register file; then programs of V ops, `PUT`s and `GET`s on
  shared slots, stopped after every instruction, which fail if the optimiser or the JIT takes
  a V op for one that leaves the register file alone; and the verifier's, printer's and
  sealing's rules. `test_jitdiff`'s level V puts V ops in its random blocks. Both run again at
  each level of host instructions below the host's best (`vprofile-level*`, `jitdiff-vlevel*`,
  `-baseline`), `vprofile` also checking which operations were compiled natively;
  `vop-enc-x86` and `vop-enc-a64` read every encoding of the native code's tables back with
  `objdump`, on any host.

Planned: riscv-tests / riscv-arch-test, golden text-form tests for the lifters.
