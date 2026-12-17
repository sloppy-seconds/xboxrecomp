/*
 * NV2A MMIO Hook - VEH instruction decoder for GPU register access
 *
 * Decodes x86-64 MOV instructions that access NV2A MMIO registers,
 * routes them through the NV2A register handlers, and advances RIP.
 */

#include "nv2a_mmio_hook.h"
#include "nv2a_state.h"
#include <stdio.h>

/* NV2A MMIO base in Xbox VA space */
#define NV2A_MMIO_BASE  0xFD000000u
#define NV2A_MMIO_SIZE  0x01000000u  /* 16MB */
#define NV2A_VRAM_BASE  0xF0000000u
#define NV2A_VRAM_SIZE  (64 * 1024 * 1024)  /* 64MB Xbox VRAM */
#define NV2A_RAMIN_SIZE (1 * 1024 * 1024)   /* 1MB RAMIN */
#define NV2A_PVIDEO_MMIO 0x8000u            /* PVIDEO's 4 KB register block */

static ptrdiff_t g_mem_offset = 0;
static uint8_t *g_nv2a_vram = NULL;

/* Statistics */
static int g_mmio_read_count = 0;
static int g_mmio_write_count = 0;
static int g_mmio_decode_fail = 0;

/* Global APU state pointer is declared in apu.h and referenced from main.c
 * (regardless of whether the MMIO hook is active). Keep its definition
 * outside the Win32 guard. */

/* The model and the x86-64 access decoder are platform-neutral; only the trap
 * mechanism differs. Linux/x86-64 has one (nv2a_posix_veh below), so the body
 * below compiles for both. Other platforms keep the inert fallback. */
#if defined(_WIN32) || (defined(__linux__) && defined(__x86_64__)) \
        || defined(__EMSCRIPTEN__)

#if !defined(_WIN32)
#include <sys/mman.h>
#endif

/* PVIDEO's registers are written by the title's thread through the MMIO
 * hook and read by the window thread for scanout. */
static SRWLOCK g_pvideo_lock = SRWLOCK_INIT;

bool nv2a_hook_pvideo_snapshot(uint32_t regs[0x1000 / 4])
{
    NV2AState *state = nv2a_get_state();
    unsigned i;
    if (!state) return false;
    AcquireSRWLockShared(&g_pvideo_lock);
    for (i = 0; i < 0x1000 / 4; ++i)
        regs[i] = state->pvideo.regs[i * 4];
    ReleaseSRWLockShared(&g_pvideo_lock);
    return true;
}

/* The scanout has taken the bank: clear its pending bit in BUFFER, which is
 * what the title polls before it reuses the memory. */
void nv2a_hook_pvideo_consume(unsigned bank)
{
    NV2AState *state = nv2a_get_state();
    uint64_t buffer;
    if (!state || bank > 1) return;
    AcquireSRWLockExclusive(&g_pvideo_lock);
    buffer = nv2a_mmio_read(state, NV2A_PVIDEO_MMIO + NV_PVIDEO_BUFFER, 4);
    nv2a_mmio_write(state, NV2A_PVIDEO_MMIO + NV_PVIDEO_BUFFER,
                    buffer & ~(uint64_t)(1u << (bank * 4)), 4);
    ReleaseSRWLockExclusive(&g_pvideo_lock);
}

#if !defined(__EMSCRIPTEN__)   /* the decoder: wasm hands over (offset, value, size) */
/* ============================================================
 * x86-64 register access helpers
 * ============================================================ */

/* Map ModRM reg field (+ REX.R) to CONTEXT register pointer */
static uint64_t *ctx_reg64(PCONTEXT ctx, int reg)
{
    switch (reg & 0xF) {
    case 0:  return (uint64_t*)&ctx->Rax;
    case 1:  return (uint64_t*)&ctx->Rcx;
    case 2:  return (uint64_t*)&ctx->Rdx;
    case 3:  return (uint64_t*)&ctx->Rbx;
    case 4:  return (uint64_t*)&ctx->Rsp;
    case 5:  return (uint64_t*)&ctx->Rbp;
    case 6:  return (uint64_t*)&ctx->Rsi;
    case 7:  return (uint64_t*)&ctx->Rdi;
    case 8:  return (uint64_t*)&ctx->R8;
    case 9:  return (uint64_t*)&ctx->R9;
    case 10: return (uint64_t*)&ctx->R10;
    case 11: return (uint64_t*)&ctx->R11;
    case 12: return (uint64_t*)&ctx->R12;
    case 13: return (uint64_t*)&ctx->R13;
    case 14: return (uint64_t*)&ctx->R14;
    case 15: return (uint64_t*)&ctx->R15;
    default: return NULL;
    }
}

/* ============================================================
 * x86-64 instruction decoder (focused on MOV patterns)
 *
 * We only need to handle the patterns MSVC generates for
 * volatile memory access (MEM8/MEM16/MEM32 macros):
 *
 * Writes:
 *   89 /r      MOV r/m32, r32       (32-bit reg → memory)
 *   88 /r      MOV r/m8, r8         (8-bit reg → memory)
 *   66 89 /r   MOV r/m16, r16       (16-bit reg → memory)
 *   C7 /0 id   MOV r/m32, imm32     (32-bit immediate → memory)
 *   C6 /0 ib   MOV r/m8, imm8       (8-bit immediate → memory)
 *
 * Reads:
 *   8B /r      MOV r32, r/m32       (memory → 32-bit reg)
 *   8A /r      MOV r8, r/m8         (memory → 8-bit reg)
 *   66 8B /r   MOV r16, r/m16       (memory → 16-bit reg)
 *   0F B6 /r   MOVZX r32, r/m8      (zero-extend byte → 32-bit)
 *   0F B7 /r   MOVZX r32, r/m16     (zero-extend word → 32-bit)
 *
 * With REX prefixes for 64-bit register extension.
 * ============================================================ */

/* Decode ModRM + optional SIB + displacement, return instruction length */
static int decode_modrm_len(const uint8_t *ip, int has_rex_b)
{
    uint8_t modrm = *ip;
    int mod = (modrm >> 6) & 3;
    int rm = (modrm & 7) | (has_rex_b ? 8 : 0);
    int len = 1; /* modrm byte */

    if (mod == 3) {
        /* Register-direct, no memory access - shouldn't happen for MMIO */
        return len;
    }

    /* Check for SIB byte */
    if ((rm & 7) == 4) {
        len++; /* SIB byte */
    }

    /* Displacement */
    if (mod == 0) {
        if ((rm & 7) == 5) len += 4; /* disp32 (RIP-relative or [disp32]) */
    } else if (mod == 1) {
        len += 1; /* disp8 */
    } else if (mod == 2) {
        len += 4; /* disp32 */
    }

    return len;
}

/*
 * Try to decode and handle the faulting instruction.
 * Returns true if successfully handled, false if unrecognized.
 */
static bool decode_and_handle(PCONTEXT ctx, uint32_t mmio_offset, int is_write)
{
    const uint8_t *ip = (const uint8_t *)ctx->Rip;
    NV2AState *nv2a = nv2a_get_state();
    if (!nv2a) return false;

    int prefix_len = 0;
    int has_66 = 0;     /* operand size override */
    int rex = 0;        /* REX prefix byte */
    int has_rex = 0;

    /* Parse prefixes */
    while (1) {
        uint8_t b = ip[prefix_len];
        if (b == 0x66) {
            has_66 = 1;
            prefix_len++;
        } else if (b == 0xF2 || b == 0xF3) {
            /* REP/REPNE prefix - skip */
            prefix_len++;
        } else if (b >= 0x40 && b <= 0x4F) {
            /* REX prefix */
            rex = b;
            has_rex = 1;
            prefix_len++;
        } else {
            break;
        }
    }

    int rex_w = has_rex && (rex & 0x08); /* 64-bit operand */
    int rex_r = has_rex && (rex & 0x04); /* extends ModRM reg */
    int rex_b = has_rex && (rex & 0x01); /* extends ModRM r/m */

    const uint8_t *opcode = ip + prefix_len;
    int access_size = 4; /* default 32-bit */
    if (has_66) access_size = 2;
    if (rex_w) access_size = 8;

    /* ── MOV r/m, r (write: 88/89) ── */
    if (opcode[0] == 0x89 || opcode[0] == 0x88) {
        if (opcode[0] == 0x88) access_size = 1;
        int modrm_len = decode_modrm_len(opcode + 1, rex_b);
        int reg = ((opcode[1] >> 3) & 7) | (rex_r ? 8 : 0);
        uint64_t val = *ctx_reg64(ctx, reg);

        /* Mask to access size */
        if (access_size == 1) val &= 0xFF;
        else if (access_size == 2) val &= 0xFFFF;
        else if (access_size == 4) val &= 0xFFFFFFFF;

        nv2a_mmio_write(nv2a, mmio_offset, val, access_size);
        ctx->Rip += prefix_len + 1 + modrm_len;
        g_mmio_write_count++;
        return true;
    }

    /* ── MOV r, r/m (read: 8A/8B) ── */
    if (opcode[0] == 0x8B || opcode[0] == 0x8A) {
        if (opcode[0] == 0x8A) access_size = 1;
        int modrm_len = decode_modrm_len(opcode + 1, rex_b);
        int reg = ((opcode[1] >> 3) & 7) | (rex_r ? 8 : 0);
        uint64_t val = nv2a_mmio_read(nv2a, mmio_offset, access_size);

        uint64_t *dest = ctx_reg64(ctx, reg);
        if (access_size == 1) {
            *dest = (*dest & ~0xFFULL) | (val & 0xFF);
        } else if (access_size == 2) {
            *dest = (*dest & ~0xFFFFULL) | (val & 0xFFFF);
        } else if (access_size == 4) {
            *dest = val & 0xFFFFFFFF; /* 32-bit write zero-extends */
        } else {
            *dest = val;
        }

        ctx->Rip += prefix_len + 1 + modrm_len;
        g_mmio_read_count++;
        return true;
    }

    /* ── MOV r/m32, imm32 (C7 /0) ── */
    if (opcode[0] == 0xC7) {
        int modrm_len = decode_modrm_len(opcode + 1, rex_b);
        /* immediate follows modrm+sib+disp */
        const uint8_t *imm_ptr = opcode + 1 + modrm_len;
        uint32_t imm = *(const uint32_t *)imm_ptr;
        int imm_len = (rex_w ? 4 : 4); /* still 32-bit imm even with REX.W */

        nv2a_mmio_write(nv2a, mmio_offset, imm, access_size);
        ctx->Rip += prefix_len + 1 + modrm_len + imm_len;
        g_mmio_write_count++;
        return true;
    }

    /* ── MOV r/m8, imm8 (C6 /0) ── */
    if (opcode[0] == 0xC6) {
        access_size = 1;
        int modrm_len = decode_modrm_len(opcode + 1, rex_b);
        uint8_t imm = *(opcode + 1 + modrm_len);

        nv2a_mmio_write(nv2a, mmio_offset, imm, 1);
        ctx->Rip += prefix_len + 1 + modrm_len + 1;
        g_mmio_write_count++;
        return true;
    }

    /* ── MOVZX r32, r/m8 (0F B6) ── */
    if (opcode[0] == 0x0F && opcode[1] == 0xB6) {
        int modrm_len = decode_modrm_len(opcode + 2, rex_b);
        int reg = ((opcode[2] >> 3) & 7) | (rex_r ? 8 : 0);
        uint64_t val = nv2a_mmio_read(nv2a, mmio_offset, 1) & 0xFF;

        uint64_t *dest = ctx_reg64(ctx, reg);
        *dest = val; /* zero-extend to 64-bit */

        ctx->Rip += prefix_len + 2 + modrm_len;
        g_mmio_read_count++;
        return true;
    }

    /* ── MOVZX r32, r/m16 (0F B7) ── */
    if (opcode[0] == 0x0F && opcode[1] == 0xB7) {
        int modrm_len = decode_modrm_len(opcode + 2, rex_b);
        int reg = ((opcode[2] >> 3) & 7) | (rex_r ? 8 : 0);
        uint64_t val = nv2a_mmio_read(nv2a, mmio_offset, 2) & 0xFFFF;

        uint64_t *dest = ctx_reg64(ctx, reg);
        *dest = val;

        ctx->Rip += prefix_len + 2 + modrm_len;
        g_mmio_read_count++;
        return true;
    }

    /* ── TEST r/m, r (84/85) - reads memory for flag comparison ── */
    if (opcode[0] == 0x85 || opcode[0] == 0x84) {
        if (opcode[0] == 0x84) access_size = 1;
        int modrm_len = decode_modrm_len(opcode + 1, rex_b);
        int reg = ((opcode[1] >> 3) & 7) | (rex_r ? 8 : 0);
        uint64_t mem_val = nv2a_mmio_read(nv2a, mmio_offset, access_size);
        uint64_t reg_val = *ctx_reg64(ctx, reg);

        if (access_size == 1) { mem_val &= 0xFF; reg_val &= 0xFF; }
        else if (access_size == 2) { mem_val &= 0xFFFF; reg_val &= 0xFFFF; }
        else if (access_size == 4) { mem_val &= 0xFFFFFFFF; reg_val &= 0xFFFFFFFF; }

        uint64_t result = mem_val & reg_val;

        /* Update flags: ZF, SF, PF; clear OF, CF */
        ctx->EFlags &= ~(0x0001 | 0x0040 | 0x0080 | 0x0800); /* CF, ZF, SF, OF */
        if (result == 0) ctx->EFlags |= 0x0040; /* ZF */
        if (result & (1ULL << (access_size * 8 - 1))) ctx->EFlags |= 0x0080; /* SF */

        ctx->Rip += prefix_len + 1 + modrm_len;
        g_mmio_read_count++;
        return true;
    }

    /* ── CMP r/m, r (38/39) or CMP r, r/m (3A/3B) ── */
    if (opcode[0] == 0x39 || opcode[0] == 0x38) {
        if (opcode[0] == 0x38) access_size = 1;
        int modrm_len = decode_modrm_len(opcode + 1, rex_b);
        int reg = ((opcode[1] >> 3) & 7) | (rex_r ? 8 : 0);
        uint64_t mem_val = nv2a_mmio_read(nv2a, mmio_offset, access_size);
        uint64_t reg_val = *ctx_reg64(ctx, reg);

        if (access_size <= 4) {
            mem_val &= (1ULL << (access_size * 8)) - 1;
            reg_val &= (1ULL << (access_size * 8)) - 1;
        }

        /* CMP r/m, r: compute r/m - r */
        uint64_t result = mem_val - reg_val;
        ctx->EFlags &= ~(0x0001 | 0x0040 | 0x0080 | 0x0800); /* CF, ZF, SF, OF */
        if (result == 0) ctx->EFlags |= 0x0040; /* ZF */
        if (mem_val < reg_val) ctx->EFlags |= 0x0001; /* CF */
        if (result & (1ULL << (access_size * 8 - 1))) ctx->EFlags |= 0x0080; /* SF */

        ctx->Rip += prefix_len + 1 + modrm_len;
        g_mmio_read_count++;
        return true;
    }

    if (opcode[0] == 0x3B || opcode[0] == 0x3A) {
        if (opcode[0] == 0x3A) access_size = 1;
        int modrm_len = decode_modrm_len(opcode + 1, rex_b);
        int reg = ((opcode[1] >> 3) & 7) | (rex_r ? 8 : 0);
        uint64_t mem_val = nv2a_mmio_read(nv2a, mmio_offset, access_size);
        uint64_t reg_val = *ctx_reg64(ctx, reg);

        if (access_size <= 4) {
            mem_val &= (1ULL << (access_size * 8)) - 1;
            reg_val &= (1ULL << (access_size * 8)) - 1;
        }

        /* CMP r, r/m: compute r - r/m */
        uint64_t result = reg_val - mem_val;
        ctx->EFlags &= ~(0x0001 | 0x0040 | 0x0080 | 0x0800);
        if (result == 0) ctx->EFlags |= 0x0040;
        if (reg_val < mem_val) ctx->EFlags |= 0x0001;
        if (result & (1ULL << (access_size * 8 - 1))) ctx->EFlags |= 0x0080;

        ctx->Rip += prefix_len + 1 + modrm_len;
        g_mmio_read_count++;
        return true;
    }

    /* ── OR r/m, r (08/09) - read-modify-write ── */
    if (opcode[0] == 0x09 || opcode[0] == 0x08) {
        if (opcode[0] == 0x08) access_size = 1;
        int modrm_len = decode_modrm_len(opcode + 1, rex_b);
        int reg = ((opcode[1] >> 3) & 7) | (rex_r ? 8 : 0);
        uint64_t mem_val = nv2a_mmio_read(nv2a, mmio_offset, access_size);
        uint64_t reg_val = *ctx_reg64(ctx, reg);
        uint64_t result = mem_val | reg_val;

        nv2a_mmio_write(nv2a, mmio_offset, result, access_size);
        ctx->Rip += prefix_len + 1 + modrm_len;
        g_mmio_write_count++;
        return true;
    }

    /* ── group 1: OP r/m, imm (80/81/83) ──
     * The compiler emits these for a guest read-modify-write with a small
     * constant, e.g. `or dword [NV2A+0x1804], 4` lifts to `orl $0x4,(%rax,%rdx)`. r/m
     * is always the destination, so this is a store. adc/sbb/cmp are left
     * unmodelled rather than guessed at.
     */
    if (opcode[0] == 0x83 || opcode[0] == 0x81 || opcode[0] == 0x80) {
        if (opcode[0] == 0x80) access_size = 1;
        int modrm_len = decode_modrm_len(opcode + 1, rex_b);
        unsigned digit = (opcode[1] >> 3) & 7;
        int imm_len = (opcode[0] == 0x83 || opcode[0] == 0x80) ? 1 : 4;
        const uint8_t *imm = opcode + 1 + modrm_len;
        int64_t iv;
        uint64_t mem_val = nv2a_mmio_read(nv2a, mmio_offset, access_size);
        uint64_t result;

        if (imm_len == 1)
            iv = (int8_t)imm[0];
        else
            iv = (int32_t)((uint32_t)imm[0] | ((uint32_t)imm[1] << 8) |
                           ((uint32_t)imm[2] << 16) | ((uint32_t)imm[3] << 24));

        switch (digit) {
        case 0: result = mem_val + (uint64_t)iv; break;   /* add */
        case 1: result = mem_val | (uint64_t)iv; break;   /* or  */
        case 4: result = mem_val & (uint64_t)iv; break;   /* and */
        case 5: result = mem_val - (uint64_t)iv; break;   /* sub */
        case 6: result = mem_val ^ (uint64_t)iv; break;   /* xor */
        default: return false;                            /* adc/sbb/cmp */
        }

        nv2a_mmio_write(nv2a, mmio_offset, result, access_size);
        ctx->Rip += prefix_len + 1 + modrm_len + imm_len;
        g_mmio_write_count++;
        return true;
    }

    /* ── AND r/m, r (20/21) ── */
    if (opcode[0] == 0x21 || opcode[0] == 0x20) {
        if (opcode[0] == 0x20) access_size = 1;
        int modrm_len = decode_modrm_len(opcode + 1, rex_b);
        int reg = ((opcode[1] >> 3) & 7) | (rex_r ? 8 : 0);
        uint64_t mem_val = nv2a_mmio_read(nv2a, mmio_offset, access_size);
        uint64_t reg_val = *ctx_reg64(ctx, reg);
        uint64_t result = mem_val & reg_val;

        nv2a_mmio_write(nv2a, mmio_offset, result, access_size);
        ctx->Rip += prefix_len + 1 + modrm_len;
        g_mmio_write_count++;
        return true;
    }

    /* Unrecognized instruction */
    g_mmio_decode_fail++;
    if (g_mmio_decode_fail <= 20) {
        fprintf(stderr, "[NV2A] MMIO decode fail at RIP=%p: %02X %02X %02X %02X %02X %02X\n",
                (void*)ctx->Rip, ip[0], ip[1], ip[2], ip[3], ip[4], ip[5]);
        fflush(stderr);
    }
    return false;
}
#endif /* !__EMSCRIPTEN__ */

/* ============================================================
 * Public API
 * ============================================================ */

#if defined(__EMSCRIPTEN__)
static int g_nv2a_wasm_armed;
static int g_nv2a_trace;
/* Pages made plain memory by xbox_Nv2aRegCommitWrite (its POSIX branch maps the
 * page read-write, which ends the trap on it). */
static volatile uint8_t g_nv2a_wasm_open[0x01000000u >> 12];

void nv2a_hook_wasm_open_page(uint32_t mmio_offset)
{
    if (mmio_offset < 0x01000000u)
        g_nv2a_wasm_open[mmio_offset >> 12] = 1;
}

/* wasm: one register store from the lifted code (offset within the aperture,
 * the stored value, its size). Returns 0 when the store is plain memory: before
 * nv2a_hook_init, and on the PFIFO DMA_PUT/GET page, which the POSIX hook
 * leaves writable because the ack thread reads the pair from RAM. */
int nv2a_hook_wasm_write(uint32_t mmio_offset, uint64_t val, int size)
{
    NV2AState *nv2a = nv2a_get_state();
    bool pvideo;

    if (!g_nv2a_wasm_armed || !nv2a || mmio_offset >= 0x01000000u
            || mmio_offset - 0x800000u < 0x1000u
            || g_nv2a_wasm_open[mmio_offset >> 12])
        return 0;
    if (g_nv2a_trace)
        fprintf(stderr, "[NV2A] write 0x%08X (offset 0x%06X) value 0x%08X\n",
                NV2A_MMIO_BASE + mmio_offset, mmio_offset, (unsigned)val);
    pvideo = mmio_offset >= NV2A_PVIDEO_MMIO
             && mmio_offset < NV2A_PVIDEO_MMIO + 0x1000u;
    if (pvideo) AcquireSRWLockExclusive(&g_pvideo_lock);
    nv2a_mmio_write(nv2a, mmio_offset, val, size);
    if (pvideo) ReleaseSRWLockExclusive(&g_pvideo_lock);
    g_mmio_write_count++;
    return 1;
}
#elif !defined(_WIN32)
/* Routes a trapped register write into the model.
 *
 * Registered by nv2a_hook_init() below, so it has to be declared before it.
 */
static int g_nv2a_unhandled;
static int g_nv2a_trace;

static LONG nv2a_posix_veh(PEXCEPTION_POINTERS ep)
{
    uintptr_t addr = (uintptr_t)ep->ExceptionRecord->ExceptionAddress;
    uint32_t va = (uint32_t)(addr - (uintptr_t)g_mem_offset);

    /* Unsigned wrap handles the below-range case for free. */
    if (va - NV2A_MMIO_BASE >= 0x01000000u)
        return EXCEPTION_CONTINUE_SEARCH;

    /* ExceptionInformation[0]: 1 = store, 0 = load, -1 = undecided.
     * Under PROT_READ only stores fault, so anything else is not ours. */
    if (ep->ExceptionRecord->ExceptionInformation[0] != 1)
        return EXCEPTION_CONTINUE_SEARCH;

    /* Which registers does the title actually poke? Worth knowing before
     * modelling anything, and cheap enough to leave in behind a flag. */
    if (g_nv2a_trace && g_nv2a_unhandled < 4096) {
        uint32_t v = 0;
        /* The page is read-only, but the previous value is still readable. */
        fprintf(stderr, "[NV2A] write 0x%08X (offset 0x%06X) prev=0x%08X\n",
                va, va - NV2A_MMIO_BASE, *(const volatile uint32_t *)addr);
        (void)v;
    }

    if (nv2a_hook_handle_mmio(ep->ContextRecord, addr, va, 1))
        return EXCEPTION_CONTINUE_EXECUTION;

    /* Undecoded or unmodelled. Let the store land rather than kill the title,
     * but say so: a silently dropped GPU register write is the bug that takes a
     * week to find, and "it crashed" would hide it. */
    if (g_nv2a_unhandled < 5) {
        g_nv2a_unhandled++;
        fprintf(stderr, "[NV2A] unhandled write 0x%08X (offset 0x%06X)\n",
                va, va - NV2A_MMIO_BASE);
    }
    if (mprotect((void *)(addr & ~(uintptr_t)0xFFF), 0x1000,
                 PROT_READ | PROT_WRITE) != 0)
        return EXCEPTION_CONTINUE_SEARCH;
    return EXCEPTION_CONTINUE_EXECUTION;
}
#endif /* !_WIN32 */

#if defined(_WIN32)
/* Windows counterpart of nv2a_posix_veh: the same write trap over the same
 * read-only aperture, with Windows' own exception record (the data address is
 * ExceptionInformation[1]; [0] is 1 for a store). */
static int g_nv2a_win_unhandled;
static int g_nv2a_win_trace;

static LONG CALLBACK nv2a_win_veh(PEXCEPTION_POINTERS ep)
{
    uintptr_t addr;
    uint32_t va;

    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION)
        return EXCEPTION_CONTINUE_SEARCH;
    addr = (uintptr_t)ep->ExceptionRecord->ExceptionInformation[1];
    va = (uint32_t)(addr - (uintptr_t)g_mem_offset);
    if (va - NV2A_MMIO_BASE >= 0x01000000u)
        return EXCEPTION_CONTINUE_SEARCH;
    /* Read-only pages fault only on stores; anything else is not ours. */
    if (ep->ExceptionRecord->ExceptionInformation[0] != 1)
        return EXCEPTION_CONTINUE_SEARCH;
    if (g_nv2a_win_trace && g_nv2a_win_unhandled < 4096)
        fprintf(stderr, "[NV2A] write 0x%08X (offset 0x%06X) prev=0x%08X\n",
                va, va - NV2A_MMIO_BASE, *(const volatile uint32_t *)addr);
    if (nv2a_hook_handle_mmio(ep->ContextRecord, addr, va, 1))
        return EXCEPTION_CONTINUE_EXECUTION;
    /* Undecoded or unmodelled: let the store land, and say so. */
    if (g_nv2a_win_unhandled < 5) {
        g_nv2a_win_unhandled++;
        fprintf(stderr, "[NV2A] unhandled write 0x%08X (offset 0x%06X)\n",
                va, va - NV2A_MMIO_BASE);
    }
    {
        DWORD old;
        if (!VirtualProtect((void *)(addr & ~(uintptr_t)0xFFF), 0x1000,
                            PAGE_READWRITE, &old))
            return EXCEPTION_CONTINUE_SEARCH;
    }
    return EXCEPTION_CONTINUE_EXECUTION;
}
#endif

void nv2a_hook_init(ptrdiff_t xbox_mem_offset)
{
    g_mem_offset = xbox_mem_offset;

    /* Allocate NV2A VRAM (64MB) */
    g_nv2a_vram = (uint8_t *)VirtualAlloc(NULL, NV2A_VRAM_SIZE + NV2A_RAMIN_SIZE,
                                            MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!g_nv2a_vram) {
        fprintf(stderr, "[NV2A] Failed to allocate %u MB for VRAM!\n",
                (NV2A_VRAM_SIZE + NV2A_RAMIN_SIZE) / (1024*1024));
        return;
    }

    uint8_t *ramin_ptr = g_nv2a_vram + NV2A_VRAM_SIZE;

    /* Initialize NV2A state machine */
    nv2a_init_standalone(g_nv2a_vram, NV2A_VRAM_SIZE,
                         ramin_ptr, NV2A_RAMIN_SIZE);

    fprintf(stderr, "[NV2A] MMIO hook initialized: VRAM=%p RAMIN=%p\n",
            (void*)g_nv2a_vram, (void*)ramin_ptr);

    /* The register aperture is plain memory (xbox_memory_layout.c), so a
     * title's PVIDEO writes would never reach the model: STOP would not clear
     * BUFFER, and the scanout would never see a frame. Fault that one page so
     * its accesses come here; the title's handler routes them, which is why
     * this is done only once it has installed the hook. */
#if defined(_WIN32)
    /* The POSIX scheme below, on Windows: the whole aperture read-only so
     * every register store reaches nv2a_win_veh, the PFIFO DMA_PUT/GET page
     * writable (the ack thread reads the pair from RAM). Reads keep working,
     * for the host-side readers. It used to trap only the PVIDEO page, with
     * PAGE_NOACCESS: every other register write landed in RAM unseen, and a
     * read of PVIDEO from generated code (no decoder for loads) killed it. */
    {
        DWORD old_protect;
        void *ap = (void *)((uintptr_t)NV2A_MMIO_BASE + g_mem_offset);
        void *pfifo_user = (void *)((uintptr_t)NV2A_MMIO_BASE + 0x800000u + g_mem_offset);
        if (!VirtualProtect(ap, 0x01000000, PAGE_READONLY, &old_protect))
            fprintf(stderr, "[NV2A] could not write-trap the register aperture "
                    "(error %lu); GPU writes stay inert\n", GetLastError());
        else
            fprintf(stderr, "[NV2A] register aperture write-trapped: %p (16 MB)\n", ap);
        if (!VirtualProtect(pfifo_user, 0x1000, PAGE_READWRITE, &old_protect))
            fprintf(stderr, "[NV2A] PFIFO DMA page still trapped (error %lu); "
                    "the ack thread will read DMA_PUT as 0\n", GetLastError());
        else
            fprintf(stderr, "[NV2A] PFIFO DMA_PUT/GET page left writable "
                    "(ack thread reads it from RAM)\n");
        AddVectoredExceptionHandler(1, nv2a_win_veh);
        {
            const char *t = getenv("RECOMP_NV2A_TRACE");
            g_nv2a_win_trace = (t && *t && *t != '0');
        }
    }
#elif defined(__EMSCRIPTEN__)
    /* wasm has no page protection. The lifted code's stores are rewritten to
     * call xbox_wasm_mmio_write, which hands this aperture's to
     * nv2a_hook_wasm_write below: the same pages as the POSIX trap (all 16 MB,
     * the PFIFO DMA_PUT/GET page excepted), the same model call. */
    g_nv2a_wasm_armed = 1;
    {
        const char *t = getenv("RECOMP_NV2A_TRACE");
        g_nv2a_trace = (t && *t && *t != '0');
    }
    fprintf(stderr, "[NV2A] register aperture: writes routed to the model"
                    " (wasm; PFIFO DMA_PUT/GET page left plain)\n");
#else
    /* PROT_READ, not PROT_NONE, and that choice is load-bearing.
     *
     * A title commands the GPU by *writing* registers, so trapping writes is
     * what routes the GPU. Reads must keep working untouched, because the DMA
     * ack thread and the hang watchdog read NV2A USER registers from host code
     * (xbox_memory_layout.c reads regs+0x600800 and the PUT/GET pair).
     * PROT_NONE would fault our own readers and take the process down inside
     * its own signal handler.
     *
     * Consequence to remember: a register READ returns whatever the backing
     * store holds, not a value the model computed. A title that sets a bit and
     * polls until the GPU clears it only completes if the write handler also
     * lands the cleared value in that store.
     */
    {
        void *ap = (void *)((uintptr_t)NV2A_MMIO_BASE + g_mem_offset);
        if (mprotect(ap, 0x01000000, PROT_READ) != 0)
            fprintf(stderr, "[NV2A] could not write-trap the register aperture; "
                    "GPU writes stay inert\n");
        else
            fprintf(stderr, "[NV2A] register aperture write-trapped: %p (16 MB)\n", ap);

        /* The PFIFO DMA_PUT/GET pair at aperture offset 0x800040/0x800044 has
         * to stay writable, and this is easy to get wrong.
         *
         * The toolkit's DMA ack thread and pushbuffer scanner read those two
         * registers straight out of the backing store (xbox_memory_layout.c
         * reads g_nv2a_memory + NV2A_USER_DMA_PUT). Trapping the write feeds
         * the model but leaves the value out of RAM, so the ack thread reads 0,
         * never scans a pushbuffer, and the title spins waiting for a GPU that
         * was never told the work existed. Trapping this page made the boot log
         * go from "PUT=0x80D280" to "PUT=0" -- strictly worse.
         *
         * Letting the store land in RAM is the toolkit's designed path for this
         * pair; the scanner then drives the executor from the real value. */
        {
            void *pfifo_user =
                (void *)((uintptr_t)NV2A_MMIO_BASE + 0x800000u + g_mem_offset);
            if (mprotect(pfifo_user, 0x1000, PROT_READ | PROT_WRITE) != 0)
                fprintf(stderr, "[NV2A] PFIFO DMA page still trapped; "
                        "the ack thread will read DMA_PUT as 0\n");
            else
                fprintf(stderr, "[NV2A] PFIFO DMA_PUT/GET page left writable "
                        "(ack thread reads it from RAM)\n");
        }
        /* Destroy All Humans: the PGRAPH page comes up writable, so tile-register
         * writes land in the backing store unseen and the driver's poll for a cleared
         * tile register can never complete. Re-assert read-only so those writes trap
         * and reach the handler like every other NV2A register. */
        {
            void *pgraph =
                (void *)((uintptr_t)NV2A_MMIO_BASE + 0x400000u + g_mem_offset);
            if (mprotect(pgraph, 0x1000, PROT_READ) != 0)
                fprintf(stderr, "[NV2A] PGRAPH page still writable; tile polls "
                        "will never complete\n");
            else
                fprintf(stderr, "[NV2A] PGRAPH page write-trapped\n");
        }
        AddVectoredExceptionHandler(1, nv2a_posix_veh);
        {
            const char *t = getenv("RECOMP_NV2A_TRACE");
            g_nv2a_trace = (t && *t && *t != '0');
        }
    }
#endif
}

#if defined(__EMSCRIPTEN__)
bool nv2a_hook_handle_mmio(PCONTEXT ctx, uintptr_t fault_addr,
                           uint32_t fault_xbox_va, int is_write)
{ (void)ctx; (void)fault_addr; (void)fault_xbox_va; (void)is_write; return false; }
#else
bool nv2a_hook_handle_mmio(PCONTEXT ctx, uintptr_t fault_addr,
                           uint32_t fault_xbox_va, int is_write)
{
    /* Compute MMIO offset within NV2A register space */
    uint32_t mmio_offset = fault_xbox_va - NV2A_MMIO_BASE;
    bool pvideo = mmio_offset >= NV2A_PVIDEO_MMIO &&
                  mmio_offset < NV2A_PVIDEO_MMIO + 0x1000u;
    bool handled;

    if (pvideo) AcquireSRWLockExclusive(&g_pvideo_lock);
    handled = decode_and_handle(ctx, mmio_offset, is_write);
    if (pvideo) ReleaseSRWLockExclusive(&g_pvideo_lock);
    return handled;
}
#endif

bool nv2a_hook_handle_vram(uintptr_t fault_addr, uint32_t fault_xbox_va)
{
    /* For VRAM range (0xF0000000-0xF3FFFFFF), allocate pages as before.
     * In the future, we can map these to NV2A VRAM for push buffer DMA.
     * For now, just allocate writable pages. */
    uintptr_t alloc_base = fault_addr & ~(uintptr_t)0xFFFF;
    LPVOID result = VirtualAlloc((LPVOID)alloc_base, 0x10000,
                                 MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!result) {
        result = VirtualAlloc((LPVOID)alloc_base, 0x10000,
                              MEM_COMMIT, PAGE_READWRITE);
    }
    if (result) {
        memset(result, 0, 0x10000);
        return true;
    }
    return false;
}

/* !_WIN32 && !x86_64: no trap implemented on this platform */
#else

bool nv2a_hook_pvideo_snapshot(uint32_t regs[0x1000 / 4])
{ (void)regs; return false; }
void nv2a_hook_pvideo_consume(unsigned bank) { (void)bank; }

void nv2a_hook_init(ptrdiff_t xbox_mem_offset)
{ (void)xbox_mem_offset; }

bool nv2a_hook_handle_mmio(PCONTEXT ctx, uintptr_t fault_addr,
                           uint32_t fault_xbox_va, int is_write)
{ (void)ctx; (void)fault_addr; (void)fault_xbox_va; (void)is_write; return false; }

bool nv2a_hook_handle_vram(uintptr_t fault_addr, uint32_t fault_xbox_va)
{ (void)fault_addr; (void)fault_xbox_va; return false; }

#endif /* _WIN32 */
