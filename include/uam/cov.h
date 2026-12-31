/*
 * uam/cov.h - The edge-coverage pass: UAM_OP_COV at chosen guest pcs.
 *
 * The pass takes a plain table of sites - a guest virtual pc and the two COV
 * immediates (docs/uam-isa.md section 7.5) - and inserts COV right after the IMARK of
 * every instruction at one of those pcs. It knows nothing about where the table came
 * from (a site list file, a block hash, a test): choosing A and B is the caller's
 * coverage scheme. All the work is done when a block is translated: the table is
 * sorted once and each instruction costs one binary search.
 *
 * Most users enable coverage through the coverage instrument (uam_coverage_create and
 * uam_coverage_create_blocks, coverage.h), which puts a pass made here on each hart it
 * covers and points the hart at the coverage state. The pass itself only edits IR, so it
 * works unchanged for every ISA.
 *
 * Dependencies: pass.h.
 */
#ifndef UAM_COV_H
#define UAM_COV_H

#include "uam/pass.h"

typedef struct uam_cov_site {
    uint64_t pc;     /* guest virtual pc of the instruction */
    uint32_t a, b;   /* COV operands */
} uam_cov_site;

typedef struct uam_cov_pass uam_cov_pass;

/*
 * A pass for `n` sites (copied). Two sites at one pc are UAM_ERR_INVALID, with the pc
 * in err. A site that turns out to be a continuation instruction (a branch delay
 * slot) cannot be instrumented: translating it fails the pass, naming the pc.
 */
uam_status uam_cov_pass_create(const uam_cov_site *sites, size_t n, uam_cov_pass **out,
                               char *err, size_t errlen);

/*
 * Block mode, for use without any site list: a site at the start of every translated
 * block, A = uam_cov_block_hash(pc), B = A >> 1. The edge from the block before counts
 * in bucket A xor that block's B: a hashed edge, kept without any list of edges, the
 * shift telling A->B from B->A and a block's loop to itself from no edge. Approximate:
 * an ember block is not a basic block (it may end early - size limit, hooks, page ends -
 * or start mid-way when an interrupted block resumes), so which edges exist depends
 * on how the code was split, though never on the execution backend.
 */
uam_status uam_cov_pass_create_blocks(uam_cov_pass **out);

/* A guest pc range [lo, hi). */
typedef struct uam_cov_range {
    uint64_t lo, hi;
} uam_cov_range;

/*
 * Block mode with options. mask (the map's size - 1; 0: the plain block mode above):
 * A = uam_cov_block_hash(pc) & mask, B = A >> 1. ranges (copied; none: everywhere): only
 * blocks that start inside one get a COV, so code outside them (other tasks, a C
 * library, the scheduler) neither counts nor enters the history. splits: a block that
 * ends only because of a limit (its length, a page end, an unfetchable next
 * instruction) ends with a COV marked UAM_COV_SPLIT, which makes the COV of the block
 * at its next instruction not count: an ember block then stands for the whole basic
 * block, wherever ember had to cut it. contexts: every EXIT of kind EXC_RETURN is
 * preceded by a COV marked UAM_COV_ERET; see uam_cov_irq_ctx (cpu.h) and
 * uam_coverage_create_blocks (coverage.h). no_history: B = 0, so that a block counts by
 * its pc alone, whatever ran before it (N = 1; the state's history shape is then the
 * plain one).
 */
typedef struct uam_cov_block_opts {
    uint32_t             mask;
    const uam_cov_range *ranges;
    size_t               n_ranges;
    bool                 splits;
    bool                 contexts;
    bool                 no_history;
} uam_cov_block_opts;

uam_status uam_cov_pass_create_blocks_ex(const uam_cov_block_opts *o, uam_cov_pass **out);

/* Whether a block starting at pc gets a COV (always, with sites or without ranges). */
bool       uam_cov_pass_covers(const uam_cov_pass *cp, uint64_t pc);

/* Optional: describes a site in error messages (e.g. "record 12 of module fw"), so a
 * site that cannot be instrumented is reported in its source's terms. */
typedef void (*uam_cov_namer_fn)(void *ctx, uint64_t pc, char *buf, size_t len);
void            uam_cov_pass_set_namer(uam_cov_pass *cp, uam_cov_namer_fn fn, void *ctx);

/*
 * Groups: harts whose pcs mean different code (two ISAs, or two programs in stores of their
 * own) may count in one map without falling on each other's buckets. A group is a number;
 * group 0 changes nothing. Of any other, the group's constant
 *     k = group * 0xD6E8FEB86659FD93 (mod 2^64)
 * goes into what a bucket is made from:
 *     a block at pc:      uam_cov_block_hash(uam_cov_group_pc(pc, group)), i.e. of pc ^ k;
 *     a site's A and B:   uam_cov_group_ab, for a map of mask + 1 bytes:
 *                         turn(v) = (((v ^ lo32(k)) * (hi32(k) | 1)) mod 2^32) & mask
 *                         A = turn(A);  B = B ? turn(B) : 0 (a scheme without a history has
 *                         B = 0 and keeps it). turn is one-to-one on the map's indices, so
 *                         sites with buckets of their own keep them;
 *     a compare's site:   uam_cmp_site of the block's mixed pc (cmp.h).
 * It is done when code is translated: the counting costs what it cost. Everything that
 * compares pcs (ranges, resumes, repeats, interrupt contexts) goes on with the real ones.
 */
uint64_t uam_cov_group_pc(uint64_t pc, unsigned group);
void     uam_cov_group_ab(unsigned group, uint32_t mask, uint32_t *a, uint32_t *b);
/* Put the pass in a group (0 at first), its sites for a map of mask + 1 bytes. For blocks
 * translated from now on: whoever runs the pass discards the others (uam_coverage_set_groups,
 * coverage.h, does both). */
void     uam_cov_pass_set_group(uam_cov_pass *cp, unsigned group, uint32_t mask);
unsigned uam_cov_pass_group(const uam_cov_pass *cp);

/* A pass that instruments exactly as cp does (sites or block options, group and namer), for
 * another processor. */
uam_status      uam_cov_pass_clone(const uam_cov_pass *cp, uam_cov_pass **out);

const uam_pass *uam_cov_pass_get(const uam_cov_pass *cp);
void            uam_cov_pass_destroy(uam_cov_pass *cp);

/* Number of sites (0 in block mode). */
size_t          uam_cov_pass_sites(const uam_cov_pass *cp);

/* The block-mode hash of a pc (in group 0; of uam_cov_group_pc in another). */
uint32_t        uam_cov_block_hash(uint64_t pc);

#endif /* UAM_COV_H */
