/**
 * NV2A vertex program -> GLSL. See nv2a_vsh_glsl.h.
 *
 * The decode below follows dec_program()/dec_src() in nv2a_vsh_interp.c field
 * for field (the field table is at the top of that file). It is a second copy
 * on purpose: the interpreter's decoded structs hold pointers into its own
 * constant array and are private. The self-test (tools/vsh_gpu_check) runs the
 * generated code against the interpreter on captured programs, which is what
 * keeps the two copies honest.
 */
#include "nv2a_vsh_glsl.h"
#include "nv2a_vsh_interp.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static uint32_t field(const uint32_t *ins, int dw, int lo, int width)
{
    return (ins[dw] >> lo) & ((1u << width) - 1u);
}

typedef struct {
    char  *p;
    size_t cap, len;
    int    overflow;
} Out;

static void emit(Out *o, const char *fmt, ...)
{
    va_list ap;
    int n;

    if (o->overflow)
        return;
    va_start(ap, fmt);
    n = vsnprintf(o->p + o->len, o->cap - o->len, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= o->cap - o->len) {
        o->overflow = 1;
        return;
    }
    o->len += (size_t)n;
}

static uint32_t find_final(const uint32_t (*prog)[4], uint32_t start)
{
    uint32_t s;

    for (s = start; s < NV2A_VSH_SLOTS; s++)
        if (field(prog[s], 3, 0, 1))
            return s;
    return NV2A_VSH_SLOTS;
}

uint64_t nv2a_vsh_program_hash(const uint32_t (*prog)[4], uint32_t start,
                               uint32_t *count, int *inexact)
{
    uint32_t last = find_final(prog, start), s;
    uint64_t h = 1469598103934665603ull;
    int inx = 0;
    int k;

    if (count)
        *count = 0;
    if (last >= NV2A_VSH_SLOTS)
        return 0;
    for (s = start; s <= last; s++) {
        for (k = 1; k < 4; k++) {       /* dword 0 is unused */
            uint32_t w = prog[s][k];
            int b;
            for (b = 0; b < 4; b++) {
                h ^= (w >> (8 * b)) & 0xFFu;
                h *= 1099511628211ull;
            }
        }
        if (field(prog[s], 1, 25, 3) >= 2)       /* ILU other than MOV */
            inx = 1;
    }
    if (count)
        *count = last - start + 1;
    if (inexact)
        *inexact = inx;
    return h ? h : 1;
}

/* One source operand, as dec_src() reads it. */
static void emit_src(Out *o, const uint32_t *ins, int which)
{
    static const char sw[4] = { 'x', 'y', 'z', 'w' };
    uint32_t neg, swz, mux, reg;

    if (which == 0) {
        neg = field(ins, 1, 8, 1); swz = field(ins, 1, 0, 8);
        mux = field(ins, 2, 26, 2); reg = field(ins, 2, 28, 4);
    } else if (which == 1) {
        neg = field(ins, 2, 25, 1); swz = field(ins, 2, 17, 8);
        mux = field(ins, 2, 11, 2); reg = field(ins, 2, 13, 4);
    } else {
        neg = field(ins, 2, 10, 1); swz = field(ins, 2, 2, 8);
        mux = field(ins, 3, 28, 2);
        reg = (field(ins, 2, 0, 2) << 2) | field(ins, 3, 30, 2);
    }
    if (neg)
        emit(o, "-");
    if (mux == 1) {
        emit(o, "R[%u]", reg <= 12 ? reg : 0u);   /* 12 is oPos; 13..15 read R0 */
    } else if (mux == 2) {
        emit(o, "v[%u]", field(ins, 1, 9, 4));
    } else {                                      /* mux 0 reads c[] too */
        uint32_t c = field(ins, 1, 13, 8);
        if (field(ins, 3, 1, 1))
            emit(o, "NV2A_C(nv2a_ci(%u + a0))", c);
        else
            emit(o, "NV2A_C(%u)", c < NV2A_VSH_CONSTANTS ? c : 0u);
    }
    if (swz != 0x1B)
        emit(o, ".%c%c%c%c", sw[(swz >> 6) & 3], sw[(swz >> 4) & 3],
             sw[(swz >> 2) & 3], sw[swz & 3]);
}

static void emit_masked(Out *o, const char *dst, const char *src, uint32_t mask)
{
    if (mask & 8) emit(o, "  %s.x = %s.x;", dst, src);
    if (mask & 4) emit(o, "  %s.y = %s.y;", dst, src);
    if (mask & 2) emit(o, "  %s.z = %s.z;", dst, src);
    if (mask & 1) emit(o, "  %s.w = %s.w;", dst, src);
    emit(o, "\n");
}

/* The same source set dec_reads() settles: unused operands are not read. */
static uint32_t reads_of(uint32_t mac, uint32_t ilu)
{
    uint32_t r = 0;

    if (mac)
        r |= 1;
    if (mac == 2 || (mac >= 4 && mac <= 12))
        r |= 2;
    if (mac == 3 || mac == 4 || ilu)
        r |= 4;
    return r;
}

static const char k_prelude[] =
    "int nv2a_ci(int i) { return (i < 0 || i >= 192) ? 0 : i; }\n"
    "float nv2a_sat(float f) { return f > 1.0 ? 1.0 : (f >= 0.0 ? f : 0.0); }\n"
    "vec4 nv2a_sat4(vec4 c) {\n"
    "  return vec4(nv2a_sat(c.x), nv2a_sat(c.y), nv2a_sat(c.z), nv2a_sat(c.w)); }\n"
    "float nv2a_rcc(float x) {\n"
    "  precise float f = 1.0 / x;\n"
    "  if (abs(f) < 5.42101e-20) f = f < 0.0 ? -5.42101e-20 : 5.42101e-20;\n"
    "  if (abs(f) > 1.884467e19) f = f < 0.0 ? -1.884467e19 : 1.884467e19;\n"
    "  return f; }\n"
    "vec4 nv2a_exp(float x) {\n"
    "  precise float fl = floor(x);\n"
    "  return vec4(exp2(fl), x - fl, exp2(x), 1.0); }\n"
    "vec4 nv2a_log(float x) {\n"
    "  float ax = abs(x);\n"
    "  if (ax == 0.0) return vec4(-uintBitsToFloat(0x7F800000u), 1.0,\n"
    "                             -uintBitsToFloat(0x7F800000u), 1.0);\n"
    "  float e = floor(log2(ax));\n"
    "  return vec4(e, ax / exp2(e), log2(ax), 1.0); }\n"
    "vec4 nv2a_lit(vec4 c) {\n"
    "  float nl = c.x > 0.0 ? c.x : 0.0;\n"
    "  float nh = c.y > 0.0 ? c.y : 0.0;\n"
    "  float p = c.w < -127.9961 ? -127.9961 : (c.w > 127.9961 ? 127.9961 : c.w);\n"
    "  return vec4(1.0, nl, c.x > 0.0 ? pow(nh, p) : 0.0, 1.0); }\n";

int nv2a_vsh_glsl(const uint32_t (*prog)[4], uint32_t start, char *buf, size_t cap)
{
    Out o = { buf, cap, 0, 0 };
    uint32_t last = find_final(prog, start), s;

    if (last >= NV2A_VSH_SLOTS)
        return 0;
    if (cap)
        buf[0] = 0;
    emit(&o, "%s", k_prelude);
    emit(&o,
         "void nv2a_vsh(in vec4 v[16], out vec4 o_pos, out vec4 o_d0, out vec4 o_d1,\n"
         "              out vec4 o_fog, out vec4 o_t0, out vec4 o_t1, out vec4 o_t2,\n"
         "              out vec4 o_t3) {\n"
         "  precise vec4 R[13];\n"
         "  precise vec4 O[13];\n"
         "  int a0 = 0;\n"
         "  for (int k = 0; k < 13; k++) { R[k] = vec4(0.0); O[k] = vec4(0.0); }\n"
         "  O[3].w = 1.0; O[4].w = 1.0;\n"
         "  O[9].w = 1.0; O[10].w = 1.0; O[11].w = 1.0; O[12].w = 1.0;\n");

    for (s = start; s <= last; s++) {
        const uint32_t *ins = prog[s];
        uint32_t mac = field(ins, 1, 21, 4), ilu = field(ins, 1, 25, 3);
        uint32_t mac_mask = field(ins, 3, 24, 4), ilu_mask = field(ins, 3, 16, 4);
        uint32_t tdst = field(ins, 3, 20, 4), it = mac ? 1u : tdst;
        uint32_t omask = field(ins, 3, 12, 4), oaddr = field(ins, 3, 3, 8);
        uint32_t to_o = field(ins, 3, 11, 1), from_ilu = field(ins, 3, 2, 1);
        uint32_t rd = reads_of(mac, ilu);

        if (!mac || mac == 13)
            mac_mask = 0;
        if (!ilu)
            ilu_mask = 0;
        emit(&o, "  { // slot %u: mac %u ilu %u\n", s, mac, ilu);
        emit(&o, "  precise vec4 A = ");
        if (rd & 1) emit_src(&o, ins, 0); else emit(&o, "vec4(0.0)");
        emit(&o, ";\n  precise vec4 B = ");
        if (rd & 2) emit_src(&o, ins, 1); else emit(&o, "vec4(0.0)");
        emit(&o, ";\n  precise vec4 C = ");
        if (rd & 4) emit_src(&o, ins, 2); else emit(&o, "vec4(0.0)");
        emit(&o, ";\n  precise vec4 m = ");
        switch (mac) {
        case 0:  emit(&o, "vec4(0.0)"); break;
        case 2:  emit(&o, "A * B"); break;
        case 3:  emit(&o, "A + C"); break;
        case 4:  emit(&o, "A * B + C"); break;
        case 5:  emit(&o, "vec4(A.x * B.x + A.y * B.y + A.z * B.z)"); break;
        case 6:  emit(&o, "vec4(A.x * B.x + A.y * B.y + A.z * B.z + B.w)"); break;
        case 7:  emit(&o, "vec4(A.x * B.x + A.y * B.y + A.z * B.z + A.w * B.w)"); break;
        case 8:  emit(&o, "vec4(1.0, A.y * B.y, A.z, B.w)"); break;
        case 9:  emit(&o, "vec4(A.x < B.x ? A.x : B.x, A.y < B.y ? A.y : B.y,"
                          " A.z < B.z ? A.z : B.z, A.w < B.w ? A.w : B.w)"); break;
        case 10: emit(&o, "vec4(A.x >= B.x ? A.x : B.x, A.y >= B.y ? A.y : B.y,"
                          " A.z >= B.z ? A.z : B.z, A.w >= B.w ? A.w : B.w)"); break;
        case 11: emit(&o, "vec4(lessThan(A, B))"); break;
        case 12: emit(&o, "vec4(greaterThanEqual(A, B))"); break;
        default: emit(&o, "A"); break;           /* mov, arl, 14, 15 */
        }
        emit(&o, ";\n");
        if (mac == 13)
            emit(&o, "  a0 = int(floor(A.x + 0.001));\n");
        emit(&o, "  precise vec4 i = ");
        switch (ilu) {
        case 0:  emit(&o, "vec4(0.0)"); break;
        case 2:  emit(&o, "vec4(C.x == 0.0 ? uintBitsToFloat(0x7F800000u) : 1.0 / C.x)"); break;
        case 3:  emit(&o, "vec4(nv2a_rcc(C.x))"); break;
        case 4:  emit(&o, "vec4(1.0 / sqrt(abs(C.x)))"); break;
        case 5:  emit(&o, "nv2a_exp(C.x)"); break;
        case 6:  emit(&o, "nv2a_log(C.x)"); break;
        case 7:  emit(&o, "nv2a_lit(C)"); break;
        default: emit(&o, "C"); break;           /* mov */
        }
        emit(&o, ";\n");
        if (mac_mask && tdst <= 12) {
            char d[8];
            snprintf(d, sizeof d, "R[%u]", tdst);
            emit_masked(&o, d, "m", mac_mask);
        }
        if (ilu_mask && it <= 12) {
            char d[8];
            snprintf(d, sizeof d, "R[%u]", it);
            emit_masked(&o, d, "i", ilu_mask);
        }
        if (omask && to_o) {        /* !to_o is a c[] write: dropped, see header */
            const char *src = from_ilu ? "i" : "m";
            if (oaddr == 0)
                emit_masked(&o, "R[12]", src, omask);
            else if (oaddr < 13) {
                char d[8];
                snprintf(d, sizeof d, "O[%u]", oaddr);
                emit_masked(&o, d, src, omask);
            }
        }
        emit(&o, "  }\n");
    }
    emit(&o,
         "  o_pos = R[12];\n"
         "  o_d0 = nv2a_sat4(O[3]); o_d1 = nv2a_sat4(O[4]);\n"
         "  o_fog = O[5];\n"
         "  o_t0 = O[9]; o_t1 = O[10]; o_t2 = O[11]; o_t3 = O[12];\n"
         "}\n");
    if (o.overflow)
        return -1;
    return (int)o.len;
}
