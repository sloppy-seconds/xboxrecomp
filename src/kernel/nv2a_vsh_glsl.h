/**
 * NV2A vertex program -> GLSL, so a back end can run the title's programs on
 * the host GPU instead of through nv2a_vsh_interp.c one vertex at a time.
 *
 * The generated code is a straight translation of the interpreter's decoded
 * execution (vsh_run_decoded): the same source reads before any write, write
 * masks, the ILU-to-R1 rule when paired with a MAC op, a0 = floor(x + 0.001),
 * out-of-range constant reads landing on c[0], the RCC clamps, the EXP / LOG /
 * LIT definitions, and the 0..1 clamp of the two colour outputs. Every
 * intermediate is `precise`, so the GPU compiler may not fuse a multiply and
 * an add into an FMA the CPU did not do.
 *
 * What is NOT exact: RCP, RCC, RSQ, EXP, LOG and LIT use the GPU's division,
 * inversesqrt, exp2, log2 and pow, which Vulkan allows a few ULP of error.
 * Everything else (MOV MUL ADD MAD DP3 DPH DP4 DST MIN MAX SLT SGE ARL) is
 * IEEE single-precision arithmetic in the same order as the interpreter.
 *
 * The emitted text defines one function:
 *
 *   void nv2a_vsh(in vec4 v[16], out vec4 o_pos, out vec4 o_d0, out vec4 o_d1,
 *                 out vec4 o_fog, out vec4 o_t0, out vec4 o_t1, out vec4 o_t2,
 *                 out vec4 o_t3);
 *
 * and reads constants through a macro the includer defines before it:
 *
 *   #define NV2A_C(i) <expression giving vec4 constant i, 0 <= i < 192>
 *
 * (a uniform block in a vertex shader, a storage buffer in the self-test).
 *
 * Programs that write c[] (CXT_WRITE_EN) cannot be translated: their results
 * depend on vertex order. The caller must not ask for them; constant writes in
 * the program are dropped here exactly as the interpreter drops them with
 * CXT_WRITE_EN off.
 *
 * Portable C; no graphics API.
 */
#ifndef XBOXRECOMP_NV2A_VSH_GLSL_H
#define XBOXRECOMP_NV2A_VSH_GLSL_H

#include <stddef.h>
#include <stdint.h>

/* Translate the program in `program` (NV2A_VSH_SLOTS slots of four words),
 * from `start` to its FINAL instruction. Writes NUL-terminated GLSL to `buf`.
 * Returns the length written, 0 if there is no FINAL instruction (the
 * interpreter refuses such a program too), or -1 if `cap` is too small. */
int nv2a_vsh_glsl(const uint32_t (*program)[4], uint32_t start,
                  char *buf, size_t cap);

/* FNV-1a over the instruction words from `start` to FINAL: two uploads of the
 * same program at different slots hash alike, which is the cache key a back
 * end wants. 0 if there is no FINAL instruction. *count receives the number of
 * instructions (may be NULL). Also reports whether any instruction uses an ILU
 * op or a non-exact MAC path, for the self-test's tolerance (may be NULL). */
uint64_t nv2a_vsh_program_hash(const uint32_t (*program)[4], uint32_t start,
                               uint32_t *count, int *inexact);

/* The interpreter's program memory and start slot, so a back end can translate
 * exactly what the interpreter would run. Valid until the next upload. */
const uint32_t (*nv2a_vsh_program_memory(void))[4];
uint32_t nv2a_vsh_start_slot(void);
/* Bumped by every program word or start-slot change: a cheap "same program as
 * last batch?" test before hashing. */
uint32_t nv2a_vsh_program_revision(void);
/* All 192 constants, as the interpreter would read them for the next vertex. */
const float (*nv2a_vsh_constants(void))[4];

#endif
