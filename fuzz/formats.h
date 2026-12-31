/*
 * formats.h - The files and the wire protocol of ember's fuzz layer, header-only.
 *
 *   site list        (UAMS)  the coverage sites: one record per site, its id is its index
 *   boundary file    (UAMB)  where an iteration begins and ends
 *   coverage region  (UAMC)  the harness's maps in shared memory, for readers outside ember
 *   fuzz protocol    (UAMF)  inputs from a fuzz brain over TCP, verdicts and maps back
 *
 * The prose specification is docs/fuzz-formats.md. The writers are ember's own tools
 * (fuzz/tools/: gen_sites.py, gen_boundaries.py, fuzz_brain.py) and fuzz/cov_region.c,
 * fuzz/frontend_net.c; the readers are fuzz/site_list.c, fuzz/tools/cov_region.py and the
 * brain. Every format starts at version 1.
 *
 * Byte order: the site list and boundary file are little-endian on disk; the coverage
 * region is in the byte order of the ember process that created it; the fuzz protocol is
 * big-endian (network order). The structs describe layout only, and the C readers decode
 * each field explicitly, so they work on any host.
 *
 * Only <stdint.h>; C11; builds with ember's strict warning flags on its own.
 */
#ifndef UAM_FUZZ_FORMATS_H
#define UAM_FUZZ_FORMATS_H

#include <stdint.h>

#define UAM_FMT_PACKED __attribute__((packed))

/* ===================================================================== *
 * Site list                                                              *
 * ===================================================================== *
 *
 *   [struct uam_sites_header]                          24 bytes
 *   [count x struct uam_sites_record]                  16 bytes each
 *   [module name table]  at modules_offset, modules_size bytes: module_count
 *                        NUL-terminated names, back to back
 *   [module base table]  only with UAM_SITES_FLAG_BASES: module_count x u64 link
 *                        bases, at UAM_SITES_BASES_OFFSET(modules_offset, modules_size)
 *
 * record.offset is the site's address minus its module's link base, without any
 * instruction-set state bits; UAM_SITE_ALT_STATE says the site is in the ISA's alternate
 * state (ARM: Thumb; MIPS: MIPS16e or microMIPS), so ember sets the state bits in its pc.
 * orig[] holds the first `len` bytes of the instruction as they sit in memory (0..4; 0:
 * nothing to check), which --cov-strict compares with the guest's memory to catch a stale
 * list. */

#define UAM_SITES_MAGIC   "UAMS"
#define UAM_SITES_VERSION 1u

#define UAM_SITES_FLAG_BASES (1u << 0)        /* a module base table follows the names */
#define UAM_SITES_BASES_OFFSET(modules_offset, modules_size) \
    ((((uint64_t)(modules_offset) + (uint64_t)(modules_size)) + 7u) & ~(uint64_t)7u)

#define UAM_SITE_ALT_STATE   (1u << 0)        /* record.flags, marker.flags */

#define UAM_SITES_ORIG_MAX     4u
#define UAM_SITES_MAX_MODULES  255u
#define UAM_SITES_NAMES_MAX    4096u          /* bytes in the module name table */

struct uam_sites_header {
    char     magic[4];        /* "UAMS" */
    uint32_t version;         /* 1 */
    uint32_t count;           /* records following the header */
    uint8_t  flags;           /* UAM_SITES_FLAG_*; other bits must be 0 */
    uint8_t  module_count;    /* 1..255 names in the name table */
    uint16_t reserved;        /* 0 */
    uint32_t modules_offset;  /* file offset of the name table */
    uint32_t modules_size;    /* bytes in the name table, last byte NUL */
} UAM_FMT_PACKED;

struct uam_sites_record {
    uint64_t offset;          /* address - link base of module[module] */
    uint8_t  module;          /* index into the name table */
    uint8_t  len;             /* bytes of orig[] to check, 0..4 */
    uint8_t  flags;           /* UAM_SITE_ALT_STATE; other bits must be 0 */
    uint8_t  reserved;        /* 0 */
    uint8_t  orig[UAM_SITES_ORIG_MAX];   /* first `len` bytes meaningful, the rest 0 */
} UAM_FMT_PACKED;

_Static_assert(sizeof(struct uam_sites_header) == 24, "site list header is 24 bytes");
_Static_assert(sizeof(struct uam_sites_record) == 16, "site list record is 16 bytes");

/* ===================================================================== *
 * Boundary file                                                          *
 * ===================================================================== *
 *
 * [struct uam_bounds_header][count x struct uam_bounds_record], little-endian.
 * record.offset is relative to module 0's link base (the base the site list's module-0
 * offsets use). A file with an END marker brackets each iteration BEGIN..END; one with
 * only BEGIN markers runs each iteration from a BEGIN to the next. Every marker of a file
 * has the same depth filter: DEPTH_ZERO keeps nested arrivals (recursion) inside one
 * iteration. */

#define UAM_BOUNDS_MAGIC   "UAMB"
#define UAM_BOUNDS_VERSION 1u

#define UAM_BOUNDS_BEGIN 0u            /* record.kind */
#define UAM_BOUNDS_END   1u

#define UAM_BOUNDS_DEPTH_ANY  0u       /* record.depth */
#define UAM_BOUNDS_DEPTH_ZERO 1u

struct uam_bounds_header {
    char     magic[4];        /* "UAMB" */
    uint32_t version;         /* 1 */
    uint32_t count;
    uint32_t reserved;        /* 0 */
} UAM_FMT_PACKED;

struct uam_bounds_record {
    uint64_t offset;          /* from module 0's link base, without state bits */
    uint8_t  kind;            /* UAM_BOUNDS_BEGIN / _END */
    uint8_t  depth;           /* UAM_BOUNDS_DEPTH_* */
    uint8_t  flags;           /* UAM_SITE_ALT_STATE; other bits must be 0 */
    uint8_t  reserved[5];     /* 0 */
} UAM_FMT_PACKED;

_Static_assert(sizeof(struct uam_bounds_header) == 16, "boundary header is 16 bytes");
_Static_assert(sizeof(struct uam_bounds_record) == 16, "boundary record is 16 bytes");

/* ===================================================================== *
 * Coverage region (shared memory or a file)                              *
 * ===================================================================== *
 *
 *   offset 0         struct uam_cov_region_header (64 bytes)
 *   bitmap_offset    the union of every published map (saturating), map_size bytes
 *   ring_offset      ring_size slots of slot_stride bytes: struct uam_cov_slot + map
 *
 * Host byte order of the writer (a reader tells it from `version`). The magic is written
 * last. A reader takes gen_current (acquire), reads slot (gen % ring_size), and accepts it
 * only if slot_gen == gen both before and after copying the map (a seqlock). */

#define UAM_COV_REGION_MAGIC   "UAMC"
#define UAM_COV_REGION_VERSION 1u

/* header.flags: the coverage scheme the bucket indices follow. SCHEME says the other
 * bits are valid (clear: plain block coverage, no scheme); MODEL_PC = hashed-pc model,
 * MODEL_BLOCK = ember's blocks, no site list (neither: site ids); ROTATE = N-gram
 * rotation; bits 8..11 = N. The fuzz protocol's HELLO flags are the same bits. */
#define UAM_COV_SCHEME          (1u << 0)
#define UAM_COV_SCHEME_PC       (1u << 1)
#define UAM_COV_SCHEME_ROTATE   (1u << 2)
#define UAM_COV_SCHEME_BLOCK    (1u << 3)
#define UAM_COV_NGRAM_SHIFT     8
#define UAM_COV_NGRAM_MASK      (0xfu << UAM_COV_NGRAM_SHIFT)

struct uam_cov_region_header {
    char     magic[4];        /* "UAMC" */
    uint16_t version;         /* 1 */
    uint16_t ring_size;       /* slots in the ring, 2..65535 */
    uint32_t map_size;        /* map bytes; a power of two */
    uint32_t slot_stride;     /* bytes per slot (slot header + map) */
    uint32_t flags;           /* UAM_COV_SCHEME* */
    uint32_t reserved0;       /* 0 */
    uint64_t gen_current;     /* atomic: highest generation assigned */
    uint64_t gen_init;        /* generation of the INIT snapshot (0: none yet) */
    uint64_t bitmap_offset;   /* from the region's start */
    uint64_t ring_offset;     /* from the region's start */
    uint32_t owner_pid;       /* the writer's pid ... */
    uint32_t owner_start;     /* ... and start time (clock ticks since boot, low 32 bits) */
};

_Static_assert(sizeof(struct uam_cov_region_header) == 64, "region header is 64 bytes");

/* Snapshot kinds: the region's slot.kind and the fuzz protocol's COVERAGE kind. */
#define UAM_COV_KIND_INIT 1u   /* boot up to the first begin */
#define UAM_COV_KIND_ITER 2u   /* one iteration (one input) */

struct uam_cov_slot {
    uint64_t slot_gen;        /* atomic: 0 while being written; else its generation */
    uint64_t ns;              /* CLOCK_MONOTONIC when published */
    uint32_t kind;            /* UAM_COV_KIND_* */
    uint32_t reserved;        /* 0 */
};                            /* followed by map_size bytes */

_Static_assert(sizeof(struct uam_cov_slot) == 24, "slot header is 24 bytes");

/* ===================================================================== *
 * Fuzz protocol                                                          *
 * ===================================================================== *
 *
 * One TCP connection: ember (runs inputs) dials the brain (chooses them), sends the
 * 4-byte magic once, then both sides exchange frames
 *
 *     [u32 length][u8 type][payload...]        length counts type + payload
 *
 * big-endian throughout, maps as raw u8 counters. Lockstep: each INPUT gets exactly one
 * COVERAGE (or SPARSE) or CRASH reply carrying its id; ember sends one unsolicited COVERAGE
 * (id 0, kind INIT) first. A brain that sends OPTIONS with UAM_NET_OPT_SPARSE (after HELLO,
 * before its first INPUT) gets SPARSE replies in place of COVERAGE from then on; an ember
 * that predates OPTIONS ignores it, as every peer ignores unknown frame types.
 *
 * Compare logging: an ember whose HELLO has UAM_NET_HELLO_CMP accepts OPTIONS with
 * UAM_NET_OPT_CMP_LOG (which instruments the target's compares) and then CMP_INPUT, an
 * INPUT whose run also logs the values its compares saw: ember sends them as one CMPS
 * frame (with the input's id) right before the input's usual reply. A brain sends
 * CMP_INPUT only to an ember that announced it.
 *
 * Mutation in ember: an ember whose HELLO has UAM_NET_HELLO_HAVOC mutates inputs itself.
 * The brain configures its mutator (uam/fuzz_mutate.h) with MUTATOR, which ember answers
 * with MUTATOR_INFO; mirrors its queue into ember with CORPUS; and asks for a batch with
 * HAVOC: n mutations of one corpus entry, run back to back with no frame in between.
 * ember reports the inputs worth keeping as FIND frames while the batch runs (an input
 * with a bucket/count class it has not seen, a novel crash, a hang or timeout up to
 * MUTATOR's cap), sends PROGRESS when a batch has been silent for a second, and closes the
 * batch with one HAVOC_DONE. ember is the one owner of what has been seen: with
 * UAM_NET_OPT_JUDGE it tells the brain, in a JUDGE frame before each INPUT's reply, what
 * that run added. Plain INPUTs keep working alongside (seeds), and PROBE_INPUTs
 * (minimizing).
 *
 * Stages in ember: an ember whose HELLO has UAM_NET_HELLO_STAGES also derives inputs
 * itself. STAGE asks for one stage on one corpus entry: input-to-state (the entry's run
 * with its compares logged, then every candidate uam/fuzz_i2s.h derives from the log; it
 * needs OPTIONS CMP_LOG) or trimming (cuts of the entry that keep its path). A stage is a
 * batch like HAVOC's: FIND and PROGRESS frames while it runs, then, when it ran, one
 * STAGE_RESULT with what the stage itself found (dictionary tokens; the entry as
 * trimmed), and HAVOC_DONE with the totals. Its inputs take the ids first_id .. first_id
 * + limit (the entry's own run first).
 *
 * Uninitialised reads: an ember started with --fuzz-uninit (uam/uninit.h) runs some inputs a
 * second time with the RAM nothing wrote filled, and compares the runs. When an input's two
 * runs differ and no earlier one differed the same way, ember sends an UNINIT frame (with
 * the input, so that it is saved whole) right before that input's usual reply or FIND. It
 * is opt-in on ember's command line and needs no negotiation: a brain that does not know
 * the frame ignores it, as every peer ignores unknown frame types.
 *
 * Which hart: with UAM_NET_OPT_WHO an ember whose machine has several harts sends a WHO frame
 * right before each CRASH, and each FIND of a crash, that one hart's doing ended: the hart and
 * its group. Harts of one ISA are a group, the fuzz target's 0 (or, with --cov-by, each hart,
 * at most 256, or all); a pc means something in one group's code alone, so the group is part of
 * the crash's identity. No WHO: group 0, and no
 * hart to name (a hang, a timeout, a refused input, another machine's stop, or a machine of one
 * hart, which sends none ever). */

#define UAM_FUZZ_NET_MAGIC     "UAMF"
#define UAM_FUZZ_NET_VERSION   2u     /* 2: 64-bit crash status, PROBE_INPUT */
#define UAM_FUZZ_NET_FRAME_MAX (64u << 20)     /* bytes in one frame, type included */

enum uam_fuzz_net_frame {
    UAM_NET_HELLO    = 1,   /* ember -> brain, once after the magic */
    UAM_NET_INPUT    = 2,   /* brain -> ember: one input */
    UAM_NET_COVERAGE = 3,   /* ember -> brain: one map */
    UAM_NET_CRASH    = 4,   /* ember -> brain: the input did not end normally */
    UAM_NET_BYE      = 5,   /* either way: clean shutdown */
    UAM_NET_OPTIONS  = 6,   /* brain -> ember, optional, once after HELLO: what it wants */
    UAM_NET_SPARSE   = 7,   /* ember -> brain: one map as its set buckets (OPTIONS asked) */
    UAM_NET_CMP_INPUT = 8,  /* brain -> ember: an input whose compares are logged too */
    UAM_NET_CMPS     = 9,   /* ember -> brain: a CMP_INPUT's compares, before its reply */
    UAM_NET_MUTATOR  = 10,  /* brain -> ember: the mutator's settings and dictionary */
    UAM_NET_MUTATOR_INFO = 11, /* ember -> brain: MUTATOR's reply, with the operator table */
    UAM_NET_CORPUS   = 12,  /* brain -> ember: add or replace a corpus entry */
    UAM_NET_HAVOC    = 13,  /* brain -> ember: run a batch of mutations of one entry */
    UAM_NET_FIND     = 14,  /* ember -> brain: an input of the batch worth keeping */
    UAM_NET_HAVOC_DONE = 15, /* ember -> brain: the batch ended; its totals */
    UAM_NET_JUDGE    = 16,  /* ember -> brain: the campaign's judgement of an INPUT's run,
                             * before its reply (OPTIONS asked) */
    UAM_NET_PROGRESS = 17,  /* ember -> brain: a batch is running (no other frame for 1 s) */
    UAM_NET_STAGE    = 18,  /* brain -> ember: run a stage on one corpus entry */
    UAM_NET_STAGE_RESULT = 19, /* ember -> brain: what the stage found, before its HAVOC_DONE */
    UAM_NET_UNINIT   = 20,  /* ember -> brain: an input whose run depended on memory nothing wrote */
    UAM_NET_PROBE_INPUT = 21, /* brain -> ember: an input judged without adding to the record */
    UAM_NET_WHO      = 22,  /* ember -> brain: the hart that crashed, before the CRASH or FIND
                             * (OPTIONS asked, a machine of several harts) */
};

/* HELLO flags beyond the UAM_COV_SCHEME* bits */
#define UAM_NET_HELLO_BIG_ENDIAN  (1u << 15)  /* the target's data byte order is big-endian */
#define UAM_NET_HELLO_CMP         (1u << 14)  /* OPTIONS CMP_LOG and CMP_INPUT are understood */
#define UAM_NET_HELLO_HAVOC       (1u << 13)  /* MUTATOR, CORPUS and HAVOC are understood */
#define UAM_NET_HELLO_STAGES      (1u << 12)  /* STAGE is understood */

/* OPTIONS flags */
#define UAM_NET_OPT_SPARSE        (1u << 0)   /* reply with SPARSE instead of COVERAGE */
#define UAM_NET_OPT_CMP_LOG       (1u << 1)   /* instrument compares for CMP_INPUT (HELLO_CMP) */
#define UAM_NET_OPT_JUDGE         (1u << 2)   /* a JUDGE frame before each INPUT's reply (HELLO_HAVOC) */
#define UAM_NET_OPT_WHO           (1u << 3)   /* a WHO frame before a crash's CRASH or FIND */

/* HELLO:    u16 version, u16 flags (UAM_COV_SCHEME* bits), u32 map_size,
 *           u16 arch_len (<= UAM_NET_ARCH_MAX), u8 arch[arch_len] (the ISA's name)
 * INPUT:    u64 id (non-zero), u32 len, u8 data[len]
 * COVERAGE: u64 id (0: the INIT map), u8 kind (UAM_COV_KIND_*), u32 map_size, u8 map[]
 * CRASH:    u64 id, u8 reason (enum uam_fuzz_net_reason), u64 status
 * OPTIONS:  u32 flags (UAM_NET_OPT_*), then optionally u64 iter_insns (the per-input
 *           instruction budget from now on; 0 or absent: unchanged); more fields may
 *           follow, to be ignored
 * SPARSE:   u64 id (0: the INIT map), u8 kind, u64 insns (instructions the iteration ran),
 *           u32 map_size, u32 n, then n x (u32 index, u8 count), indices ascending. A map
 *           with too many set buckets for the list to be smaller goes as COVERAGE instead.
 * CMP_INPUT: as INPUT
 * PROBE_INPUT: as INPUT. Its run is judged (JUDGE, reply) as an INPUT's would be, but adds
 *           nothing to the record: what it ran stays new to later runs. For inputs the
 *           brain will not keep as they are (a minimizer's cuts); one it keeps after all
 *           it sends again as an INPUT.
 * CMPS:     u64 id, u32 n, u32 dropped (records left out: the log or a site was full),
 *           then n x (u32 site, u8 width (bits), u8 kind (UAM_NET_CMP_*), u64 a, u64 b),
 *           in the order first seen; each distinct (site, a, b) once, at most 8 per site.
 *           A difference tested for zero counts as EQ; with IMM, b is a constant of the
 *           code. n = 0 when compare logging is off (no OPTIONS CMP_LOG).
 * MUTATOR:  u32 max_size, u16 stack_lo, u16 stack_hi, u16 splice (per mille),
 *           u32 max_hang_finds (hangs and timeouts reported as FIND in the session),
 *           u16 n_weights, then n x (u8 op, u16 weight) (operators not listed: their
 *           defaults), u32 n_tokens, then n tokens, each u8 kind: 0 (bytes) u16 len,
 *           u8 bytes[len]; 1 (integer) u8 width (1, 2, 4, 8), u8 big_endian, u64 value.
 *           Replaces every earlier setting and the whole dictionary.
 * MUTATOR_INFO: u8 status (0 accepted, 1 refused: the mutator is unusable until a good
 *           MUTATOR), u16 msg_len, u8 msg[msg_len] (why, when refused), u16 n_ops, then
 *           n x (u8 op, u16 default_weight, u16 weight, u8 name_len, u8 name[name_len])
 * CORPUS:   u32 entry, u32 len, u8 data[len]
 * HAVOC:    u64 first_id (the batch's inputs are first_id .. first_id + n - 1), u32 entry,
 *           u32 n, u64 seed, u32 flags (UAM_NET_HAVOC_*)
 * FIND:     u64 id, u8 reason (0: new coverage; else enum uam_fuzz_net_reason), u64 status,
 *           u64 insns, u64 ops (bit k: operator k was applied), u32 new_buckets,
 *           u32 new_classes, u64 path (0 unless reason 0; new_buckets of a crash: the
 *           buckets no earlier crash had hit), u32 len, u8 data[len],
 *           u32 n, then n x (u32 index, u8 count), indices ascending (n = 0 for a crash)
 * JUDGE:    u64 id, u32 new_buckets, u32 new_classes, u64 path (a run that ended normally:
 *           buckets and (bucket, class) pairs never seen before, the path's name; a crash:
 *           new_buckets is the buckets no earlier crash had hit, the others 0),
 *           u8 novel_crash (a crash with a new (reason, status, group), or one that hit a
 *           bucket no earlier crash with its (reason, status, group) hit)
 * PROGRESS: u64 first_id (the batch), u32 execs (runs so far)
 * HAVOC_DONE: u64 first_id, u8 status (UAM_NET_HAVOC_*), u32 execs,
 *           u32 by_reason[7] (index 0: ended normally, else the CRASH reason), u32 finds,
 *           u16 n_ops, then n x (u8 op, u32 used, u32 found (in a coverage FIND)),
 *           u32 n_paths, then n x (u64 path, u32 execs), u32 n_edges, then n x (u32 index,
 *           u32 execs) (only with UAM_NET_HAVOC_EDGES).
 * STAGE:    u64 first_id, u32 entry, u8 kind (UAM_NET_STAGE_*), u32 limit (candidates or
 *           cuts run at most: 1 .. UAM_NET_STAGE_I2S_MAX / UAM_NET_STAGE_TRIM_MAX),
 *           u32 flags (UAM_NET_HAVOC_*)
 * STAGE_RESULT: u64 first_id, u8 kind, then for input-to-state: u32 compares (records the
 *           entry's run logged), u32 dropped, u32 candidates, u16 n_tokens, then n x
 *           (u8 width (bytes: 2, 4, 8), u64 value): constants of the code the entry does
 *           not hold; for trimming: u8 ran (0: the entry's own run did not end normally,
 *           nothing was cut), u64 insns, u64 path (of the entry as trimmed), u32 len,
 *           u8 data[len] (the entry as trimmed: the entry itself when nothing went).
 *
 * UNINIT:  u64 id, u32 kinds (UAM_FUZZ_UNINIT_*: what differed between the two runs), u64 detail
 *           (the pc of the first read of a page nothing had written when there was one; else
 *           kinds in the top byte and the pc the filled run ended at), u8 verdict (how the
 *           filled run ended: 0 ok, 1 fault, 2 oracle, 3 hang, 4 timeout, 5 rejected,
 *           6 guard: uam_fuzz_verdict), u64 insns (the filled run's), u16 n_touch, then
 *           n_touch x (u64 pc, u64 paddr) (its first reads of pages nothing had written),
 *           u32 len, u8 data[len] (the input).
 * WHO:      u64 id (of the CRASH or FIND that follows), u8 group, u8 hart (its index in the
 *           machine; 255: 255 or more), u8 name_len, u8 name[name_len] (the hart's),
 *           u8 isa_len, u8 isa[isa_len] (its ISA's name, as HELLO's arch); names are cut at
 *           255 bytes, and more fields may follow, to be ignored
 *
 * A path is named by its set of (index, class) pairs, whatever order they were hit in:
 * mix(sum of mix((index << 8 | class) + 1)) in 64-bit arithmetic, with the coverage
 * formula's mix (docs/fuzz-formats.md). A count's class is 1, 2, 4 (counts 1, 2, 3), 8
 * (4-7), 16 (8-15), 32 (16-31), 64 (32-127) or 128 (128-255). */
#define UAM_NET_HELLO_FIXED_LEN    10u
#define UAM_NET_ARCH_MAX           64u
#define UAM_NET_INPUT_HDR_LEN      12u
#define UAM_NET_COVERAGE_HDR_LEN   13u
#define UAM_NET_CRASH_LEN          17u
#define UAM_NET_OPTIONS_MIN_LEN    4u
#define UAM_NET_SPARSE_HDR_LEN     25u
#define UAM_NET_SPARSE_ENTRY_LEN   5u
#define UAM_NET_CMPS_HDR_LEN       16u
#define UAM_NET_CMPS_ENTRY_LEN     22u
#define UAM_NET_MUTATOR_MIN_LEN    20u
#define UAM_NET_CORPUS_HDR_LEN     8u
#define UAM_NET_HAVOC_LEN          28u
#define UAM_NET_FIND_HDR_LEN       53u
#define UAM_NET_JUDGE_LEN          25u
#define UAM_NET_UNINIT_HDR_LEN     31u   /* up to the touch list */
#define UAM_NET_UNINIT_TOUCH_LEN   16u
#define UAM_NET_PROGRESS_LEN       12u
#define UAM_NET_WHO_FIXED_LEN      12u   /* without the two names */
#define UAM_NET_WHO_NAME_MAX       255u
#define UAM_NET_STAGE_LEN          21u
#define UAM_NET_STAGE_RESULT_HDR_LEN 9u
#define UAM_NET_STAGE_I2S_FIXED_LEN  14u   /* after the header, before the tokens */
#define UAM_NET_STAGE_TOKEN_LEN    9u
#define UAM_NET_STAGE_TRIM_FIXED_LEN 21u   /* after the header, before the data */
#define UAM_NET_PROGRESS_NS        1000000000u   /* a batch's longest silence */
#define UAM_NET_HAVOC_BY_REASON    7u

/* HAVOC flags */
#define UAM_NET_HAVOC_EDGES        (1u << 0)  /* HAVOC_DONE lists executions per bucket */
#define UAM_NET_HAVOC_MAX          (1u << 20) /* most mutations in one batch */

/* HAVOC_DONE status */
enum uam_fuzz_net_havoc_status {
    UAM_NET_HAVOC_OK        = 0,
    UAM_NET_HAVOC_NO_MUTATOR = 1,   /* no accepted MUTATOR yet; nothing ran */
    UAM_NET_HAVOC_NO_ENTRY  = 2,    /* no CORPUS entry with that number; nothing ran */
    UAM_NET_HAVOC_BAD       = 3,    /* n (a stage: its limit) is 0 or over the maximum, or
                                     * the stage's kind is unknown; nothing ran */
    UAM_NET_HAVOC_NO_CMP    = 4,    /* input-to-state without OPTIONS CMP_LOG; nothing ran */
};

/* STAGE kinds and limits */
enum uam_fuzz_net_stage {
    UAM_NET_STAGE_I2S  = 1,   /* input-to-state */
    UAM_NET_STAGE_TRIM = 2,   /* trimming */
};
#define UAM_NET_STAGE_I2S_MAX      4096u
#define UAM_NET_STAGE_TRIM_MAX     65536u

/* CMPS kinds (the same bits as the IR's UAM_CMP_*) */
#define UAM_NET_CMP_EQ     0x1u   /* equality */
#define UAM_NET_CMP_ORDER  0x2u   /* ordering */
#define UAM_NET_CMP_SIGNED 0x4u   /* signed ordering */
#define UAM_NET_CMP_IMM    0x8u   /* b is a constant */

/* (reason, status, the group WHO gives or 0) is a crash's identity for deduplication; status is
 * 64 bits, all kept. */
enum uam_fuzz_net_reason {
    UAM_NET_FAULT     = 1,  /* a guest exception;        status = faulting pc */
    UAM_NET_GUARD     = 2,  /* a redzone or --guard hit; status = pc of the access */
    UAM_NET_ORACLE    = 3,  /* a crash pc, halt status or interrupt fired; status = detail */
    UAM_NET_HANG      = 4,  /* no forward progress;      status = the stop reason */
    UAM_NET_TIMEOUT   = 5,  /* the per-input budget ran out; status 0 */
    UAM_NET_REJECTED  = 6,  /* the input route refused the input; status 0 */
    UAM_NET_MALFORMED = 7,  /* a malformed INPUT frame, nothing ran; status 0; id 0 if the
                             * payload was shorter than 8 bytes */
};

#endif /* UAM_FUZZ_FORMATS_H */
