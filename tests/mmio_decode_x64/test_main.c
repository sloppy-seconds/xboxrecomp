/* Tests for the POSIX x86-64 trapped-MMIO decoder.
 *
 * The sibling test in ../mmio_decode covers the Windows decoder and returns 77
 * on Linux, so until now mmio_decode_x86_64.h had no coverage at all. That is
 * how a MOV-only decoder shipped: DirectSound's `testl $0x18,(%edx,%eax,1)' on
 * NV_PAPU_SECTL was not decoded, the fault handler made the page read-write to
 * keep the title alive, and the APU silently stopped seeing every register on
 * that page -- which stalled a level load a minute later, far from the cause.
 *
 * No real fault is needed: the decoder takes the ucontext and the device
 * offset (the handler derives the offset from si_addr), so a fabricated
 * context is enough and the cases stay exact.
 */
#include <stdio.h>
#include <string.h>
#include "mmio_decode_x86_64.h"

static int failures;
static uint64_t dev_val;          /* what rd() returns */
static uint64_t last_write;       /* what wr() received */
static int      write_count;
static int      read_count;
static int      last_size;

#define CHECK(desc, got, want)                                              \
    do {                                                                    \
        unsigned long long g_ = (unsigned long long)(got);                  \
        unsigned long long w_ = (unsigned long long)(want);                 \
        if (g_ != w_) {                                                     \
            printf("FAIL %-46s got 0x%llx want 0x%llx\n", (desc), g_, w_);  \
            failures++;                                                     \
        }                                                                   \
    } while (0)

/* How far the decoder advanced RIP past the instruction under test. */
#define ADV(code) ((unsigned)(c.uc_mcontext.gregs[REG_RIP] - (uintptr_t)(code)))

#define ZF (0x0040u)
#define SF (0x0080u)
#define CF (0x0001u)
#define OF (0x0800u)

static uint64_t rd(void *dev, uint32_t off, int size)
{
    (void)dev; (void)off;
    read_count++;
    last_size = size;
    return dev_val;
}

static void wr(void *dev, uint32_t off, uint64_t val, int size)
{
    (void)dev; (void)off;
    write_count++;
    last_size = size;
    last_write = val;
}

/* Run one instruction against a fabricated context. Returns the decoder's
 * verdict; ctx carries the resulting registers and flags. rax is loaded before
 * the decode, since the memset has to happen first. */
static int run(ucontext_t *ctx, const uint8_t *code, uint64_t rip_base,
               uint64_t rax)
{
    memset(ctx, 0, sizeof *ctx);
    ctx->uc_mcontext.gregs[REG_RIP] = (greg_t)(uintptr_t)code;
    ctx->uc_mcontext.gregs[REG_RAX] = (greg_t)rax;
    write_count = 0;
    read_count  = 0;
    last_write  = 0;
    return mmio_emulate_x86_64(ctx, 0x2000, NULL, rd, wr);
}

static greg_t eflags(ucontext_t *c) { return c->uc_mcontext.gregs[REG_EFL]; }

int main(void)
{
    ucontext_t c;
    uintptr_t base = 0x10000;

    if (!(__WORDSIZE == 64)) { printf("x86-64 only\n"); return 77; }

    /* ---- the instruction that disarmed the APU page ------------------ */
    /* testl $0x18,(%edx,%eax,1) : SIB base=edx index=eax scale=1, mod=00.
     * 7 bytes: opcode, modrm, SIB, imm32. */
    { const uint8_t code[] = { 0xF7, 0x04, 0x02, 0x18, 0x00, 0x00, 0x00 };
      dev_val = 0x00000018;
      CHECK("SIB TEST: decoded", run(&c, code, base, 0), 1);
      CHECK("SIB TEST: length", ADV(code), 7);
      CHECK("SIB TEST: read width", last_size, 4);
      CHECK("SIB TEST: no write", write_count, 0);
      CHECK("SIB TEST: ZF clear when bits set", eflags(&c) & ZF, 0u);

      dev_val = 0x00000004;                 /* XCNTMODE bits not set */
      run(&c, code, base, 0);
      CHECK("SIB TEST: ZF set when bits clear", eflags(&c) & ZF, ZF);
      CHECK("SIB TEST: logical clears CF", eflags(&c) & CF, 0u);
      CHECK("SIB TEST: logical clears OF", eflags(&c) & OF, 0u); }

    /* ---- read-modify-write forms a poll loop compiles to ------------- */
    /* orl %eax,(%edx,%eax,1) : device gets reg|val */
    { const uint8_t code[] = { 0x09, 0x04, 0x02 };
      dev_val = 0xF0F0F0F0u;
      run(&c, code, base, 0x0000000FULL);
      CHECK("OR r/m,reg writes back", last_write, 0xF0F0F0FFULL);
      CHECK("OR: length", ADV(code), 3); }

    /* andl $0x100,(%edx,%eax,1) : read-modify-write with an immediate */
    { const uint8_t code[] = { 0x81, 0x24, 0x02, 0x00, 0x01, 0x00, 0x00 };
      dev_val = 0x000001FFu;
      CHECK("AND imm r/m: decoded", run(&c, code, base, 0), 1);
      CHECK("AND imm r/m writes back", last_write, 0x100u);
      CHECK("AND imm r/m: length", ADV(code), 7); }

    /* cmpl (%edx,%eax,1),%eax : flags only, never a write */
    { const uint8_t code[] = { 0x3B, 0x04, 0x02 };
      dev_val = 0x00000010u;
      CHECK("CMP reg,r/m: decoded", run(&c, code, base, 0x00000010u), 1);
      CHECK("CMP: ZF on equal", eflags(&c) & ZF, ZF);
      CHECK("CMP: no write", write_count, 0);

      run(&c, code, base, 0x00000005u);   /* 5 - 10 borrows */
      CHECK("CMP: CF when below", eflags(&c) & CF, CF);
      CHECK("CMP: ZF when unequal", eflags(&c) & ZF, 0u); }

    /* addl $1,(mem) at word size: 66 81 00 01 00 -> imm16, not imm32 */
    { const uint8_t code[] = { 0x66, 0x81, 0x00, 0x01, 0x00 };
      dev_val = 0xFFFFu;
      CHECK("word ADD: decoded", run(&c, code, base, 0), 1);
      CHECK("word ADD: read width", last_size, 2);
      CHECK("word ADD wraps at 16 bits", last_write, 0x0000u);
      CHECK("word ADD: length", ADV(code), 5); }

    /* testw $0x8000,(%rax) : the imm16 form of TEST */
    { const uint8_t code[] = { 0x66, 0xF7, 0x00, 0x00, 0x80 };
      dev_val = 0x8000u;
      run(&c, code, base, 0);
      CHECK("word TEST: ZF clear", eflags(&c) & ZF, 0u);
      CHECK("word TEST: SF set", eflags(&c) & SF, SF);
      CHECK("word TEST: length", ADV(code), 5); }

    /* ---- forms that must be refused, not guessed --------------------- */
    /* A register operand means the fault did not come from this instruction. */
    { const uint8_t code[] = { 0xF7, 0xC0, 0x01, 0x00, 0x00, 0x00 };
      CHECK("TEST reg,imm refused (mod=3)", run(&c, code, base, 0), 0); }

    { const uint8_t code[] = { 0x13, 0x04, 0x02 };              /* ADC */
      CHECK("ADC refused", run(&c, code, base, 0), 0); }

    { const uint8_t code[] = { 0xF7, 0x14, 0x02 };              /* NOT r/m */
      CHECK("F7 /2 NOT refused", run(&c, code, base, 0), 0); }

    { const uint8_t code[] = { 0xFF, 0x20 };                    /* JMP *r/m */
      CHECK("indirect JMP refused", run(&c, code, base, 0), 0); }

    printf(failures ? "mmio_decode_x64: %d FAILED\n"
                    : "mmio_decode_x64: ok\n", failures);
    return failures != 0;
}
