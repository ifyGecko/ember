/*
 * vop_enc_a64.c - Every instruction the AArch64 code generator makes V ops of
 * (src/exec/jit_a64_vop.c), encoded by its own encoder, for vop_enc.py to compare with what a
 * disassembler reads: a line per encoding, its bytes in hex, a tab, and the instruction as the
 * tables there name it. Runs on any little-endian host.
 */
#define UAM_VOP_ENC_TEST 1
#include "../../src/exec/jit_a64_vop.c"

static uam_jit *J;
static char T[256];

static void line(void)
{
    for (size_t k = 0; k < J->n; k++)
        printf("%02x", J->cb[k]);
    printf("\t%s\n", T);
    J->n = 0;
}
#define LINE(...) do { snprintf(T, sizeof(T), __VA_ARGS__); line(); } while (0)

int main(void)
{
    static const uint8_t r[][3] = { { 0, 1, 2 }, { 31, 16, 7 }, { 5, 31, 24 }, { 18, 4, 31 } };
    static const char *const whole[4] = { "16b", "8h", "4s", "2d" }, *const low[4] = { "8b", "4h", "2s", "1d" };
    static const char lane[4] = { 'b', 'h', 's', 'd' };
    J = calloc(1, sizeof(*J));
    if (!J)
        return 1;
#define EACH for (unsigned k = 0; k < UAM_ARRAY_LEN(r); k++)
#define WIDTHS(widths) for (unsigned l = 0; l < 4; l++) if ((widths) >> l & 1) EACH
#define R r[k][0], r[k][1], r[k][2]
#define D r[k][0]
#define N r[k][1]
#define M r[k][2]
#define X(name, mn, opc, widths) WIDTHS(widths) {                                           \
        op3(J, V_##name, 8u << l, R);                                                       \
        LINE(mn " v%d.%s,v%d.%s,v%d.%s", D, whole[l], N, whole[l], M, whole[l]); }
    A64V_SAME(X)
#undef X
#define X(name, mn, opc) EACH { logic(J, V_##name, R); LINE(mn " v%d.16b,v%d.16b,v%d.16b", R); }
    A64V_LOGIC(X)
#undef X
#define X(name, mn, opc, widths) WIDTHS(widths) {                                           \
        op2(J, V_##name, 8u << l, D, N); LINE(mn " v%d.%s,v%d.%s", D, whole[l], N, whole[l]); }
    A64V_TWO(X)
#undef X
#define X(name, mn, opc, widths) WIDTHS(widths) {                                           \
        op3(J, V_##name, 8u << l, R);                                                       \
        LINE(mn " v%d.%s,v%d.%s,v%d.%s", D, whole[l + 1], N, low[l], M, low[l]);            \
        op3(J, V_##name | UPPER, 8u << l, R);                                               \
        LINE(mn "2 v%d.%s,v%d.%s,v%d.%s", D, whole[l + 1], N, whole[l], M, whole[l]); }
    A64V_LONG(X)
#undef X
#define X(name, mn, opc, widths) WIDTHS(widths) {                                           \
        op2(J, V_##name, 8u << l, D, N); LINE(mn " v%d.%s,v%d.%s", D, whole[l + 1], N, whole[l]); }
    A64V_PAIRS(X)
#undef X
#define X(name, mn, opc, widths) WIDTHS(widths) {                                           \
        op2(J, V_##name, 8u << l, D, N); LINE(mn " v%d.%s,v%d.%s", D, low[l], N, whole[l + 1]); \
        op2(J, V_##name | UPPER, 8u << l, D, N);                                            \
        LINE(mn "2 v%d.%s,v%d.%s", D, whole[l], N, whole[l + 1]); }
    A64V_NARROW(X)
#undef X
#define X(name, mn, opc, widths) WIDTHS(widths) {                                           \
        extend(J, V_##name, 8u << l, D, N); LINE(mn " v%d.%s,v%d.%s", D, whole[l + 1], N, low[l]); \
        extend(J, V_##name | UPPER, 8u << l, D, N);                                         \
        LINE(mn "2 v%d.%s,v%d.%s", D, whole[l + 1], N, whole[l]); }
    A64V_EXTEND(X)
#undef X
#define X(name, mn, opc, to_right)                                                          \
    for (unsigned l = 0; l < 4; l++)                                                        \
        for (unsigned n = to_right; n < (8u << l) + to_right; n++) {                        \
            const unsigned k = n % UAM_ARRAY_LEN(r);                                        \
            if (to_right)                                                                   \
                right(J, V_##name, 8u << l, D, N, n);                                       \
            else                                                                            \
                left(J, V_##name, 8u << l, D, N, n);                                        \
            LINE(mn " v%d.%s,v%d.%s,#%u", D, whole[l], N, whole[l], n);                     \
        }
    A64V_SHIFTS(X)
#undef X
    for (unsigned l = 0; l < 4; l++)
        for (unsigned n = 0; n < 16u >> l; n++) {
            const unsigned k = n % UAM_ARRAY_LEN(r);
            dup(J, 8u << l, D, N, n);
            LINE("dup v%d.%s,v%d.%c[%u]", D, whole[l], N, lane[l], n);
        }
    for (unsigned n = 0; n < 16; n++) {
        const unsigned k = n % UAM_ARRAY_LEN(r);
        ext(J, D, N, M, n);
        LINE("ext v%d.16b,v%d.16b,v%d.16b,#%u", R, n);
    }
    EACH {
        tbl(J, false, R);
        LINE("tbl v%d.16b,{v%d.16b},v%d.16b", R);
        tbl(J, true, D, k + 1, M);
        LINE("tbl v%d.16b,{v%u.16b-v%u.16b},v%d.16b", D, k + 1, k + 2, M);
        ins_high(J, D, N);
        LINE("mov v%d.d[1],v%d.d[0]", D, N);
        dup_x(J, D, (int)k);
        LINE("dup v%d.2d,x%u", D, k);
        fmov_x(J, (int)k, N);
        LINE("fmov x%u,d%d", k, N);
        cmp_0(J, (int)k);
        LINE("cmp x%u,#0x0", k);
        cmn_1(J, (int)k);
        LINE("cmn x%u,#0x1", k);
        cset(J, (int)k + 9, true);
        LINE("cset w%u,eq", k + 9);
        cset(J, (int)k + 24, false);
        LINE("cset w%u,ne", k + 24);
        add_twice(J, (int)k + 24, 1, (int)k);
        LINE("add w%u,w1,w%u,lsl #1", k + 24, k);
        mov_w(J, (int)k + 9, 64 * k);
        LINE("mov w%u,#0x%x", k + 9, 64 * k);
    }
    for (unsigned l = 0; l < 3; l++)
        for (unsigned v = 0; v < 256; v += 17) {
            movi(J, 8u << l, (int)v % 32, v);
            LINE("movi v%u.%s,#0x%x", v % 32, whole[l], v);
        }
    for (uint32_t off = 0; off < 4096; off = off * 4 + 16) {
        mem(J, LOAD_WHOLE, 17, off);
        if (off) LINE("ldr q17,[x22,#%u]", off); else LINE("ldr q17,[x22]");
        mem(J, STORE_WHOLE, 31, off);
        if (off) LINE("str q31,[x22,#%u]", off); else LINE("str q31,[x22]");
        mem(J, LOAD_LOW, 5, off + 8);
        LINE("ldr d5,[x22,#%u]", off + 8);
    }
    free(J);
    return 0;
}
