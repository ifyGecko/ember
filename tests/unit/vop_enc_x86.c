/*
 * vop_enc_x86.c - Every instruction the x86-64 code generator makes V ops of
 * (src/exec/jit_x86_vop.c), encoded by its own encoder, for vop_enc.py to compare with what
 * a disassembler reads: a line per encoding, its bytes in hex, a tab, and the instruction as
 * the tables there name it (Intel syntax; several separated by "; ").
 */
#define UAM_VOP_ENC_TEST 1
#include "../../src/exec/jit_x86_vop.c"

static uam_jit *J;

static void line(const char *text)
{
    for (size_t k = 0; k < J->n; k++)
        printf("%02x", J->cb[k]);
    printf("\t%s\n", text);
    J->n = 0;
}

int main(void)
{
    static const int8_t rr[][2] = { { 1, 2 }, { 0, 0 }, { 9, 2 }, { 1, 10 }, { 15, 8 }, { 7, 15 } };
    static const uint8_t rn[] = { 0, 3, 8, 12, 15 };
    static const char *const gpr[16] = { "eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi", "r8d", "r9d",
                                         "r10d", "r11d", "r12d", "r13d", "r14d", "r15d" };
    char t[256];
    J = calloc(1, sizeof(*J));
    if (!J)
        return 1;
#define X(name, mn, ...)                                                                    \
    for (unsigned k = 0; k < UAM_ARRAY_LEN(rr); k++) {                                      \
        op(J, name, rr[k][0], rr[k][1]);                                                    \
        snprintf(t, sizeof(t), mn " xmm%d,xmm%d", rr[k][0], rr[k][1]);                      \
        line(t);                                                                            \
    }                                                                                       \
    for (int k = 0; k < K__COUNT; k += 7) {                                                 \
        op_k(J, name, k % 16, (enum vconst)k);                                              \
        snprintf(t, sizeof(t), mn " xmm%d,XMMWORD PTR [rbx+0x%zx]", k % 16,                 \
                 offsetof(uam_jit_ctx, vconst) + 16 * (size_t)k);                           \
        line(t);                                                                            \
    }
    X86V_OPS(X)
#undef X
#define X(name, mn, ...)                                                                    \
    for (unsigned k = 0; k < UAM_ARRAY_LEN(rr); k++) {                                      \
        op_i(J, name, rr[k][0], rr[k][1], 0x1B * k);                                        \
        snprintf(t, sizeof(t), mn " xmm%d,xmm%d,0x%x", rr[k][0], rr[k][1], 0x1B * k);       \
        line(t);                                                                            \
    }
    X86V_IMM_OPS(X)
#undef X
#define X(name, mn, ...)                                                                    \
    for (unsigned k = 0; k < UAM_ARRAY_LEN(rn); k++) {                                      \
        sh(J, name, rn[k], k + 7);                                                          \
        snprintf(t, sizeof(t), mn " xmm%d,0x%x", rn[k], k + 7);                             \
        line(t);                                                                            \
    }
    X86V_SHIFTS(X)
#undef X
#define X(name, mn, ...)                                                                    \
    for (int d = 1; d < 16; d += 7)                                                         \
        for (int v = 0; v < 16; v += 5)                                                     \
            for (int s = 2; s < 16; s += 6) {                                               \
                vex(J, name, d, v, s);                                                      \
                snprintf(t, sizeof(t), mn " xmm%d,xmm%d,xmm%d", d, v, s);                   \
                line(t);                                                                    \
            }
    X86V_VEX_OPS(X)
#undef X
    static const struct { uint32_t opc; const char *fmt; } acc[] = {
        { LOAD_WHOLE, "movups xmm%d,XMMWORD PTR [r15+0x%x]" },
        { STORE_WHOLE, "movups XMMWORD PTR [r15+0x%2$x],xmm%1$d" },
        { LOAD_LOW, "movq xmm%d,QWORD PTR [r15+0x%x]" },
        { LOAD_HIGH, "movhps xmm%d,QWORD PTR [r15+0x%x]" },
    };
    for (unsigned k = 0; k < UAM_ARRAY_LEN(acc); k++)
        for (unsigned x = 0; x < 16; x += 5)
            for (uint32_t off = 0; off < 4096; off = off * 4 + 24) {
                mem(J, acc[k].opc, (int)x, R_RF, off);
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-nonliteral"
                snprintf(t, sizeof(t), acc[k].fmt, (int)x, off);
#pragma GCC diagnostic pop
                line(t);
            }
    for (unsigned k = 0; k < UAM_ARRAY_LEN(rn); k++) {
        const int x = rn[k], rd = (int)(5 * k + 1) % 16;
        any(J, rd, x, true);
        snprintf(t, sizeof(t), "pmovmskb eax,xmm%d; cmp eax,0xffff; setne al; movzx %s,al", x, gpr[rd]);
        line(t);
        any(J, rd, x, false);
        snprintf(t, sizeof(t), "pmovmskb eax,xmm%d; test eax,eax; setne al; movzx %s,al", x, gpr[rd]);
        line(t);
        all_none(J, rd, x);
        snprintf(t, sizeof(t), "pmovmskb eax,xmm%d; xor ecx,ecx; test eax,eax; sete cl; cmp eax,0xffff; "
                 "sete al; movzx eax,al; lea %s,[rax+rcx*2]", x, gpr[rd]);
        line(t);
    }
    splat32(J, 5, 0x12345678);
    line("mov eax,0x12345678; movd xmm5,eax; pshufd xmm5,xmm5,0x0");
    free(J);
    return 0;
}
