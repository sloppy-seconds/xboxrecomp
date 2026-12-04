/*
 * Read-only survey of the pushbuffer a title submits.
 *
 * The title builds NV2A commands in guest RAM and advances DMA_PUT; nothing
 * here executes them, so the framebuffer stays black however far the game
 * gets. Before any of that can be made to draw, the question is what it
 * actually asks for -- which methods, on which object classes, how many of
 * them -- because that is the difference between "the existing PGRAPH
 * translator nearly covers this" and "this needs a real one".
 *
 * Purely a reader: it walks the buffer and counts, and never writes to guest
 * memory or to the GPU state. Enabled with RECOMP_PB_SCAN.
 *
 * Pushbuffer encoding (NV20/NV2A), one dword per command header:
 *   (w & 0xE0030003) == 0x00000000  increasing methods
 *   (w & 0xE0030003) == 0x40000000  non-increasing (same method, count params)
 *   (w & 0x00000003) == 0x00000001  jump
 *   (w & 0x00000003) == 0x00000002  call
 *   (w & 0xFFFF0003) == 0x00020000  return
 * For a method header: count = (w >> 18) & 0x7FF, subchannel = (w >> 13) & 7,
 * method = w & 0x1FFC.
 */
#include <stdio.h>
#include <stdint.h>
#include <stddef.h>   /* ptrdiff_t */
#include <stdlib.h>
#include <string.h>

extern ptrdiff_t xbox_GetMemoryOffset(void);

#define PB_MAX_METHODS 4096

static struct { uint32_t method, subch, count; } s_seen[PB_MAX_METHODS];
static int s_seen_count;

/* Parse health. An inventory is only worth reading if the walk stayed in step
 * with the command stream: a decoder that desynchronises produces plausible
 * looking method numbers out of parameter data, and the counts then describe
 * nothing. Unrecognised words are the tell. */
static uint32_t s_tot_words, s_tot_unknown, s_tot_jumps, s_tot_segments;
static uint32_t s_tot_calls;

/* Executing is opt-in separately from surveying: a survey is read-only, while
 * the executor writes to guest memory. */
extern void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param);
extern int nv2a_pb_exec_constant_word(uint32_t method, uint32_t param);
extern void nv2a_pb_exec_report(void);

/* One word to the executor. SET_TRANSFORM_CONSTANT words, the bulk of a
 * skinning title's stream, take the executor's short path (see
 * nv2a_pb_exec_constant_word). */
static void exec_word(uint32_t subch, uint32_t method, uint32_t param)
{
    if (subch == 0 && method >= 0x0B80u && method < 0x0C00u
            && nv2a_pb_exec_constant_word(method, param))
        return;
    nv2a_pb_exec_method(subch, method, param);
}
static int s_exec_enabled = -1;
static int s_scan_enabled = -1;

/* Clears the NV2A request bits (xbox_memory_layout.c); called every 256
 * words while executing, so kickoffs are answered mid-walk. */
extern void xbox_Nv2aAckBusyBits(void);
static uint32_t s_ack_tick;

/* Either switch, read once. The answer "not set" has to be cached as well as
 * "set": this runs on every pass of the NV2A poll loop, and on the default
 * path -- neither switch set -- a cache that only remembered "set" called
 * getenv on every pass, which walks the whole environment. */
static int pb_walk_enabled(void)
{
    if (s_exec_enabled < 0)
        s_exec_enabled = getenv("RECOMP_PB_EXEC") != NULL;
    if (s_scan_enabled < 0)
        s_scan_enabled = getenv("RECOMP_PB_SCAN") != NULL;
    return s_exec_enabled || s_scan_enabled;
}

/* Slot + 1 of each (subchannel, method) in s_seen. note() runs for every
 * pushbuffer word, so a linear search here was the executor's largest cost
 * (about 40% of its thread in X-Men Legends' levels). */
static uint16_t s_seen_slot[8][0x2000 / 4];

static void note(uint32_t subch, uint32_t method)
{
    uint16_t *slot = &s_seen_slot[subch & 7][(method & 0x1FFC) / 4];

    if (*slot) {
        s_seen[*slot - 1].count++;
        return;
    }
    if (s_seen_count >= PB_MAX_METHODS) {
        /* Silently dropping past the cap is how a truncated inventory reads as
         * "the title never does that" -- exactly the wrong conclusion when the
         * inventory is being used to decide what to implement. */
        static int warned;
        if (!warned) {
            warned = 1;
            fprintf(stderr, "[PB] method table full at %d -- inventory is"
                            " truncated\n", PB_MAX_METHODS);
        }
    }
    if (s_seen_count < PB_MAX_METHODS) {
        s_seen[s_seen_count].method = method;
        s_seen[s_seen_count].subch  = subch;
        s_seen[s_seen_count].count  = 1;
        s_seen_count++;
        *slot = (uint16_t)s_seen_count;
    }
}

/* NV097 (Kelvin 3D class) methods worth naming. The point of the survey is to
 * decide what a translator has to implement, and a bare method number does not
 * answer that -- "0x1818 x412" only means something once it reads
 * INLINE_ARRAY. Unnamed ones still get counted. */
static const struct { uint32_t m; const char *name; } NV097_NAMES[] = {
    { 0x0000, "SET_OBJECT" },
    { 0x0100, "NO_OPERATION" },
    { 0x0104, "SET_WARNING_ENABLE" },
    { 0x0130, "SET_FLIP_READ" },
    { 0x0200, "SET_SURFACE_CLIP_HORIZONTAL" },
    { 0x0204, "SET_SURFACE_CLIP_VERTICAL" },
    { 0x0208, "SET_SURFACE_FORMAT" },
    { 0x020C, "SET_SURFACE_PITCH" },
    { 0x0210, "SET_SURFACE_COLOR_OFFSET" },
    { 0x0214, "SET_SURFACE_ZETA_OFFSET" },
    { 0x0300, "SET_ALPHA_TEST_ENABLE" },
    { 0x0304, "SET_BLEND_ENABLE" },
    { 0x030C, "SET_DEPTH_TEST_ENABLE" },
    { 0x0310, "SET_DITHER_ENABLE" },
    { 0x0314, "SET_LIGHTING_ENABLE" },
    { 0x033C, "SET_CULL_FACE_ENABLE" },
    { 0x0340, "SET_DEPTH_MASK" },
    { 0x0350, "SET_CLEAR_DEPTH_VALUE" },
    { 0x1D8C, "SET_CLEAR_DEPTH" },
    { 0x1D90, "SET_COLOR_CLEAR_VALUE" },
    { 0x1D94, "CLEAR_SURFACE" },
    { 0x1D6C, "SET_ZSTENCIL_CLEAR" },
    { 0x0B80, "SET_TRANSFORM_PROGRAM" },
    { 0x0B00, "SET_TRANSFORM_CONSTANT" },
    { 0x1720, "SET_VERTEX_DATA_ARRAY_OFFSET" },
    { 0x1760, "SET_VERTEX_DATA_ARRAY_FORMAT" },
    { 0x17FC, "SET_BEGIN_END" },
    { 0x1800, "ARRAY_ELEMENT16" },
    { 0x1808, "ARRAY_ELEMENT32" },
    { 0x1810, "DRAW_ARRAYS" },
    { 0x1818, "INLINE_ARRAY" },
    { 0x1B00, "SET_TEXTURE_OFFSET" },
    { 0x1B04, "SET_TEXTURE_FORMAT" },
    { 0x1B08, "SET_TEXTURE_ADDRESS" },
    { 0x1B0C, "SET_TEXTURE_CONTROL0" },
    { 0x1B14, "SET_TEXTURE_IMAGE_RECT" },
    { 0x0FD8, "SET_COMBINER_*" },
    { 0x0000, NULL },
};

static const char *nv097_name(uint32_t m)
{
    int i;
    for (i = 0; NV097_NAMES[i].name; i++)
        if (NV097_NAMES[i].m == m)
            return NV097_NAMES[i].name;
    return "";
}

void nv2a_pb_scan_report(void)
{
    int i;

    if (s_exec_enabled > 0) {
        nv2a_pb_exec_report();
        fprintf(stderr, "[PB] %u pushbuffer calls followed\n", s_tot_calls);
    }
    if (!s_seen_count || !getenv("RECOMP_PB_SCAN"))
        return;
    fprintf(stderr, "[PB] %u segments, %u words, %u jumps, %u calls,"
                    " %u unrecognised -- %d distinct (subchannel, method)"
                    " pairs\n",
            s_tot_segments, s_tot_words, s_tot_jumps, s_tot_calls,
            s_tot_unknown, s_seen_count);
    for (i = 0; i < s_seen_count; i++)
        fprintf(stderr, "  [PB]   subch %u  method 0x%04X  x%-6u %s\n",
                s_seen[i].subch, s_seen[i].method, s_seen[i].count,
                nv097_name(s_seen[i].method));
    fflush(stderr);
}

/* Walk the pushbuffer the way the GPU's DMA engine does, from our own read
 * position up to the title's DMA_PUT.
 *
 * This used to scan only the bytes between the previous PUT and this one,
 * stop at the first jump, skip subroutine calls, and skip the whole segment
 * whenever PUT wrapped back to the start of the ring. Each of those drops
 * commands: XDK D3D sends state and vertex-program uploads through CALLs into
 * pre-built pushbuffers, and every wrap lost a segment. What survived drew
 * with stale state -- untransformed meshes run through the pre-transformed
 * pass-through program, garbled text.
 *
 * So: keep a GET of our own (physical, like the register), follow JUMP and
 * CALL/RETURN (NV2A has one level of subroutine), and stop when GET reaches
 * PUT. Addresses are physical; the contiguous window at XBOX_CONTIG_BASE is
 * the physical view.
 *
 * ponytail: if the walk desynchronises (a run of words that decode as
 * nothing), GET snaps to PUT rather than wandering through guest RAM. */
#define PB_PHYS_MASK 0x0FFFFFFCu
#define PB_RAM_BYTES (64u * 1024u * 1024u)   /* XBOX_CONTIG_SIZE */

/* A jump or call outside RAM means the walk is reading data as commands. */
/* The last command headers decoded, so a desync can be traced back to the
 * command that caused it. */
#define PB_HIST 8
static struct { uint32_t at, w; } s_hist[PB_HIST];
static unsigned s_hist_n;
/* The last jumps/calls/returns taken, and resyncs (w = 0xFFFFFFFF). */
static struct { uint32_t at, w, to; } s_flow[PB_HIST];
static unsigned s_flow_n;
static void pb_flow(uint32_t at, uint32_t w, uint32_t to)
{
    s_flow[s_flow_n % PB_HIST].at = at;
    s_flow[s_flow_n % PB_HIST].w = w;
    s_flow[s_flow_n % PB_HIST].to = to;
    s_flow_n++;
}

extern uint32_t g_xbox_stack_base, g_xbox_stack_size;

/* Whether the executor recognised a method.
 *
 * This is the phase ground truth the stream itself cannot give. A word decoded
 * as a header out of phase names a method almost at random, and a random 13-bit
 * method is not one of the ones the executor implements, so it lands in
 * note_unhandled(). A header that decodes to a recognised method was almost
 * certainly a real header. That makes the last recognised header a far better
 * anchor than any parse-reach heuristic: those were defeated by 0x3F800000,
 * whose count field decodes to 2016 and so "parses" further than any real
 * header by construction. */
extern uint32_t nv2a_pb_exec_unhandled_total(void);

static uint32_t s_last_rec_at, s_last_rec_w;
static int      s_last_rec_valid;

/* Is a CALL/JUMP target somewhere a command stream can never live?
 *
 * Two ways this used to be missed. A target outside guest RAM was caught.
 * A target inside a thread stack was not, and that is the one that bites:
 * the walk follows a word that happens to decode as a call into a stack, and
 * then reads stack contents as methods. Stack contents are return addresses
 * and floats -- `from word 0x3F800000` is IEEE-754 1.0f -- and decoding them
 * as surface state is what produced `va=0xFF040404 65289x65287 pitch=1542`
 * and, downstream, an ARGB fill painted over the title's own objects.
 *
 * Measured: the bad scan addresses cluster at 0x00AFA400, 0x00B70FF0..
 * 0x00B71354 and 0x00BA8FE4..0x00BA9000, walked word by word. The XBE image
 * ends at 0x0029FC20, so this is not the image; XBOX_STACK_BASE 0x00780000
 * to XBOX_HEAP_BASE 0x00F80000 is exactly where they all fall.
 *
 * Deliberately the stack region and nothing else. An image-region rule would
 * be a plausible next step but is not safe in general: a title is entitled to
 * keep a static pushbuffer in a data section. No title keeps one on a stack. */
/* Does this word decode as a method header the DMA engine could have sent?
 * Low bits must be 0 (else it is jump/call/return) and the count field must be
 * non-zero -- a header with count 0 uploads nothing and no driver emits one,
 * which is what makes it a usable phase marker: data words that happen to have
 * low bits 0 usually carry a garbage count, and addresses like 0x00041808 have
 * count 0. */
/* Is this word a method header, and of which kind?
 *
 * The mask is the hardware's. xemu's PFIFO pusher (references/xemu-src
 * /hw/xbox/nv2a/pfifo.c) accepts a header only when
 *
 *     (word & 0xE0030003) == 0x00000000      increasing
 *     (word & 0xE0030003) == 0x40000000     non-increasing
 *
 * The old test here was `(w & 0x00030003) == 0`, which drops bits 31:29 from the
 * mask. That is not a detail: any 4-byte-aligned word with bits 17,16 clear and
 * bits 31:29 set to anything else is a header to us and a plain data word to the
 * hardware. Guest pointers are exactly that shape -- 0x800417FC, 0x80123456 --
 * and pushbuffers are full of them (DMA object addresses, vertex buffer bases,
 * texture offsets). Each one read as a header eats `count` words as its
 * parameters and leaves the walk out of phase, which is the failure this whole
 * investigation has been chasing.
 *
 * Returns 0 for not-a-header, 1 for increasing, 2 for non-increasing. */
static int pb_hdr_kind(uint32_t w)
{
    uint32_t m = w & 0xE0030003u;

    if (m == 0x00000000u)
        return 1;
    if (m == 0x40000000u)
        return 2;
    return 0;
}

/* ---- Learned method arity -------------------------------------------------
 *
 * The residual clobbers are blocks that no producer could have emitted: a header
 * opening at 0x0194 (SET_CONTEXT_DMA_COLOR) with count 109, at 0x0210
 * (SET_SURFACE_COLOR_OFFSET) with count 120, at 0x0324 (SET_POLY_SMOOTH_ENABLE)
 * with count 201. All three are single-word methods, so the block is proof the
 * walk reached `at` out of phase and read a data word as a header.
 *
 * A range test for "single-word methods" was tried in the first session and
 * flagged 620,344 blocks, because the range is not uniform: 0x01C0-0x01FC is
 * texture shader space and 0x0200+ is NV20 vertex attributes, and both take
 * multi-word blocks legitimately. xemu does not carry an arity table either -- it
 * accumulates multi-word methods inside their handlers -- so there is nothing to
 * copy.
 *
 * The title itself knows which methods take blocks. Two bitmaps over the 2048
 * method slots record what this title actually emits: methods seen with count 1,
 * and methods seen with count > 1. A block opening on a method in the first set
 * and not the second is a phase error. The rule is conservative in the right
 * direction and self-healing: a method never seen is never flagged, and a method
 * seen as a block once is never flagged again.
 */
#define PB_MIDX(m) ((((m) & 0x1FFCu) >> 2) & 0x7FFu)
static uint64_t s_arity_one[32], s_arity_blk[32];
static int s_rs_arity_trunc;
static int s_arity_mode_unknown;
static unsigned s_arity_parses;

static int pb_arity_on(void)
{
    static int v = -1;

    if (v < 0) {
        const char *e = getenv("DAH_PB_ARITY");

        v = e ? 1 : 0;
        s_rs_arity_trunc = e && strcmp(e, "trunc") == 0;
        s_arity_mode_unknown = e && strcmp(e, "unknown") == 0;
    }
    return v;
}

static void pb_arity_note(uint32_t method, uint32_t count)
{
    uint32_t i = PB_MIDX(method) >> 6;
    uint64_t bit = 1ull << (PB_MIDX(method) & 63u);

    if (count > 1)
        s_arity_blk[i] |= bit;
    else if (count == 1)
        s_arity_one[i] |= bit;
}

/* Records the observation, and says whether this header contradicts one. */
static int pb_arity_check(uint32_t method, uint32_t count)
{
    uint32_t i = PB_MIDX(method) >> 6;
    uint64_t bit = 1ull << (PB_MIDX(method) & 63u);
    int bad = 0;

    if (!pb_arity_on())
        return 0;
    if (s_arity_mode_unknown) {
        /* The stronger rule, and the one the evidence actually supports.
         *
         * The sequential parse covers the whole committed ring every 16 kicks, so
         * the set of methods it has ever seen as headers is, for this title, the
         * set of methods. The methods that produce clobbers -- 0x0198, 0x01D4,
         * 0x01E8, 0x0204, 0x0244 -- appear in none of that: not as a block, not as
         * a single word, never. A block opening on a method the title never emits
         * is not a rare shape, it is not a method at all.
         *
         * The single/block split failed precisely because it needed positive
         * evidence of single-word-ness, and these methods have none: unknown was
         * treated as innocent. Here unknown is the finding.
         *
         * Warmup only: the first parse has seen nothing, so enforcing before it
         * has run a few times would flag every block in the title.
         */
        if (count > 1 && s_arity_parses > 32u)
            bad = !(s_arity_one[i] & bit) && !(s_arity_blk[i] & bit);
        pb_arity_note(method, count);
        return bad;
    }
    if (count > 1)
        bad = (s_arity_one[i] & bit) && !(s_arity_blk[i] & bit);
    pb_arity_note(method, count);
    return bad;
}

/* Whether a word could be a header, for the desync diagnostics.
 *
 * A declared count of zero is legal: the hardware's pusher does
 * `if (method_count) { data } else { new command }`, so a zero-count header
 * consumes no parameters and the next word is another command. The old test
 * rejected count 0 as proof of misalignment, which made every check built on it
 * wrong wherever the title legitimately sends a parameterless method. */
static int pb_hdr_plausible(uint32_t v)
{
    return pb_hdr_kind(v) != 0;
}

/* Diagnostic (DAH_PB_DUMP): find where the walk left phase.
 *
 * A fixed window before the bad target was useless: the words there were a ramp
 * of incrementing 16-bit pairs, i.e. the walk had already been inside data for
 * hundreds of words. So search a wide span for the start that parses the
 * furthest before breaking -- that start is the last in-phase header, and the
 * header where the parse breaks is the one whose declared count does not match
 * what follows.
 *
 * Throwaway. Prints a handful of lines, not a dump. */
static void pb_ring_dump(uint32_t at)
{
    static int want = -1;
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    uint32_t p;
    int steps = 0;

    if (want < 0)
        want = getenv("DAH_PB_DUMP") != NULL;
    if (!want || !s_last_rec_valid)
        return;

    /* Anchor at the last header the executor recognised -- ground truth that
     * the scan was in phase there -- and walk forward to the failure. The
     * first header in this run whose method the executor did NOT recognise is
     * where phase was lost, and the one before it is the method whose declared
     * length was wrong. */
    fprintf(stderr, "  [PB] from last recognised header %08X (%08X) to fail %08X\n",
            s_last_rec_at, s_last_rec_w, at);
    for (p = s_last_rec_at; p <= at && steps++ < 64; ) {
        uint32_t v = *(const uint32_t *)(mem + (0x80000000u | (p & PB_PHYS_MASK)));
        uint32_t cnt, nxt;

        if (v & 3u) {
            fprintf(stderr, "  [PB]   %08X  %08X  flow\n", p, v);
            p += 4;
            continue;
        }
        cnt = (v >> 18) & 0x7FFu;
        nxt = p + (cnt + 1u) * 4u;
        fprintf(stderr, "  [PB]   %08X  %08X  subch=%u cnt=%u m=0x%04X -> %08X%s\n",
                p, v, (v >> 13) & 7u, cnt, v & 0x1FFCu, nxt,
                pb_hdr_plausible(*(const uint32_t *)(mem +
                    (0x80000000u | (nxt & PB_PHYS_MASK)))) ? "" : "  <-- handoff breaks");
        if (cnt == 0u)
            break;
        p = nxt;
    }
    fflush(stderr);
}

/* See pb_no_contain() in nv2a_pb_exec.c: same ablation, scan side. Split per
 * guard so the combined result can be attributed to one of them. */
static int pb_no_stackcheck(void)
{
    static int v = -1;

    if (v < 0)
        v = getenv("DAH_PB_NO_CONTAIN") || getenv("DAH_NC_STACK");
    return v;
}

static int pb_no_ringbound(void)
{
    static int v = -1;

    if (v < 0)
        v = getenv("DAH_PB_NO_CONTAIN") || getenv("DAH_NC_RING");
    return v;
}

static unsigned s_bad_targets;

/* The per-event log is capped, so "how many lines matched" saturates at 17 and
 * an A/B built on it cannot tell two arms apart. This is the real total. */
unsigned nv2a_pb_scan_bad_targets(void);
unsigned nv2a_pb_scan_bad_targets(void) { return s_bad_targets; }

unsigned nv2a_pb_scan_flow_follows(void);
unsigned nv2a_pb_scan_flow_follows(void) { return s_tot_jumps + s_tot_calls; }

/* Defined below with the other diagnostics; called from the walk loop. */
static void pb_trace_header(uint32_t at, uint32_t method, uint32_t count);
static void pb_hdrlog(uint32_t at, uint32_t method, uint32_t count);

/* An implausible flow target is treated as data, not as a transfer of control.
 *
 * An independent framer over a phase-clean snapshot finds **no CALL, JUMP or
 * RETURN anywhere** between the ring base and the jump that closes the lap: the
 * title's command stream is one linear buffer that loops. So a word that decodes
 * as a flow but whose target is not credible is far more likely to be data the
 * walk has stepped into than a real branch -- and resyncing to PUT in that case
 * throws away the linear position, which is what turns one bad word into a lost
 * phase for the rest of the lap.
 *
 * Gated so it can be A/B'd rather than assumed. */
static int pb_linear_on(void)
{
    static int v = -1;

    if (v < 0)
        v = getenv("DAH_PB_LINEAR") != NULL;
    return v;
}

/* The stronger form: treat every flow-shaped word as data, not just the ones
 * whose target fails the plausibility test.
 *
 * Measured: this scanner follows ~530 transfers of control per run, while an
 * independent framer over a phase-clean snapshot finds **no CALL, JUMP or RETURN
 * anywhere in the lap** -- the title's stream is one linear buffer closed by a
 * single jump. So those ~530 are all spurious, and the earlier linear-recovery
 * change was neutral precisely because it only rescued flows that were already
 * rejected; the damaging ones passed the plausibility test and were still
 * followed. */
static int pb_noflow_on(void)
{
    static int v = -1;

    if (v < 0)
        v = getenv("DAH_PB_NOFLOW") != NULL;
    return v;
}

#define PB_BAD_FLOW(at, put) do {                                            \
        if (pb_linear_on()) {                                                \
            s_get = ((at) + 4u) & PB_PHYS_MASK;                              \
            s_pend_left = 0;                                                 \
            continue;                                                        \
        }                                                                    \
        s_get = (put);                                                       \
        s_pend_left = 0;                                                     \
        break;                                                               \
    } while (0)

static int pb_bad_target(uint32_t w, uint32_t at, uint32_t target, uint32_t put)
{
    const char *why = 0;
    unsigned k;

    if (target >= PB_RAM_BYTES)
        why = "outside guest RAM";
    else if (!pb_no_stackcheck() && g_xbox_stack_size
             && target >= g_xbox_stack_base
             && target < g_xbox_stack_base + g_xbox_stack_size)
        why = "inside a thread stack";
    if (!why)
        return 0;
    if (++s_bad_targets <= 16 || s_bad_targets % 100 == 0) {
        fprintf(stderr, "  [PB] bad target #%u 0x%08X (%s) from word 0x%08X "
                        "at 0x%08X (PUT 0x%08X); resync\n",
                s_bad_targets, target, why, w, at, put);
        if (s_bad_targets <= 4)
            for (k = 0; k < PB_HIST && k < s_hist_n; k++) {
                unsigned i = (s_hist_n - 1 - k) % PB_HIST;
                fprintf(stderr, "  [PB]   earlier header 0x%08X at 0x%08X\n",
                        s_hist[i].w, s_hist[i].at);
            }
        if (s_bad_targets <= 4)
            for (k = 0; k < PB_HIST && k < s_flow_n; k++) {
                unsigned i = (s_flow_n - 1 - k) % PB_HIST;
                fprintf(stderr, "  [PB]   earlier flow 0x%08X at 0x%08X -> 0x%08X\n",
                        s_flow[i].w, s_flow[i].at, s_flow[i].to);
            }
        pb_ring_dump(at);
    }
    return 1;
}
static uint32_t s_get = 0xFFFFFFFFu, s_ret;
static int      s_in_call;

/* A method whose parameters the walk has not all reached: the header said
 * `count` words and PUT came first. The DMA engine stalls at PUT and carries
 * on with the same method when PUT moves; reading the next word as a new
 * header instead would decode vertex data as commands. (D3D streams large
 * inline arrays across several kicks, so this is routine, not a desync.) */
static uint32_t s_pend_left, s_pend_i, s_pend_method, s_pend_subch;
/* Diagnostics only: the header currently being fed, and where the walk stands
 * against the producer. The executor sees (method, param) and cannot tell a
 * lone register write from the 97th word of a block whose count ran long; only
 * the scanner knows the header's address, length, and the current GET/PUT. */
static uint32_t s_pend_at, s_pend_count, s_cur_put;

void nv2a_pb_scan_header(uint32_t *at, uint32_t *method, uint32_t *count,
                         uint32_t *index)
{
    *at = s_pend_at;
    *method = s_pend_method;
    *count = s_pend_count;
    *index = s_pend_i;
}

void nv2a_pb_scan_pos(uint32_t *get, uint32_t *put)
{
    *get = s_get;
    *put = s_cur_put;
}
static int      s_pend_noninc;

/* DMA_GET is the GPU's fetch pointer: nothing at or past it has been read, and
 * XDK D3D relies on exactly that. Its fence wait reads GET and, when the fence
 * is far enough on, patches a "wake me" software method into the pushbuffer at
 * the fence and sleeps on an event. If GET lagged the executor -- it used to
 * move only when the walk reached PUT -- D3D patched commands the executor had
 * already passed and slept for good. So under RECOMP_PB_EXEC the walk publishes
 * its position before every command (s_pub is the last value it wrote); a GET
 * that is not what it last wrote means the title moved it, and the walk
 * follows. */
extern volatile uint32_t *xbox_Nv2aRegPtr(uint32_t offset);
#define NV2A_USER_DMA_GET 0x800044u
static uint32_t s_pub = 0xFFFFFFFFu;

/* The title moved GET itself: XDK D3D resets the ring by writing DMA_PUT and
 * DMA_GET together (CDevice::KickOff's restart path). Walking on from the old
 * position would read whatever lies between as commands. */
void nv2a_pb_resync(uint32_t get_phys)
{
    if (!pb_walk_enabled())
        return;
    pb_flow(s_get, 0xFFFFFFFFu, get_phys & PB_PHYS_MASK);
    s_get = get_phys & PB_PHYS_MASK;
    s_in_call = 0;
    s_pend_left = 0;
    s_pub = s_get;
}

/* The observed PUT span. Now the *fallback* bound, used only when the ring's
 * allocation is not known yet or the ring bound is being ablated away.
 *
 * The toolkit models no NV2A DMA memory object -- no SET_OBJECT, no
 * DMA_CONTEXT -- so for a long time this looked like the only bound available.
 * But the title states the ring's edges by using them: every PUT it writes is
 * inside the ring, so the span of observed PUTs is a lower bound on it.
 *
 * This is the distinction the four stream-internal checks got wrong. Those tried
 * to tell a header from a float by looking at the word, which cannot work -- a
 * pushbuffer has no phase marker. This asks a question the answer to which does
 * not depend on phase: is this address inside the buffer the title demonstrably
 * uses? Measured bad scan addresses were 0x00AFA400, 0x00B70FF0 and
 * 0x00BA8FE4, all thread stacks, against a PUT span of 0x012F561C..0x014D7D94.
 *
 * Slack is one 64 KB block each way: a tight bound would resync on a PUT that
 * had not yet reached the far end early in a run. It is still a *learned* bound
 * though, and measured as such it let the walk run 0x30000 bytes past the ring's
 * real top. The allocation below is exact. */
static uint32_t s_ring_lo = 0xFFFFFFFFu, s_ring_hi;
static unsigned s_put_seen;

/* The ring's real edges, from the allocator rather than from traffic.
 *
 * Every bound tried here before this was inferred from observed PUTs, and every
 * one failed for the structural reason the sections above settled: a pushbuffer
 * carries no phase marker, so a statistic about the traffic being checked
 * cannot certify the traffic. The allocator states the ring instead of
 * inferring it. The pushbuffer is a contiguous allocation, and `contig_take()`
 * records every block's extent, so `xbox_ContiguousBlockFor(PUT)` names the
 * buffer's base and top as a fact about the channel -- which is what AGENTS.md
 * rule 10 asks for and what xemu gets for free from `dma_len`.
 *
 * Measured on a live run (`tools/contig_map.gdb`): the allocation holding every
 * observed PUT is one 2 MB block at physical 0x012ED000, i.e. exactly the
 * boundary the independent framer had derived from the title's end-of-lap JUMP
 * to 0x012ED000. Two independent routes to the same edge.
 *
 * The obvious candidate was the channel's DMA object, which is where xemu reads
 * `dma_len` from. Measured dead for this title: `tools/ramht_probe.gdb` finds
 * the PRAMIN aperture (BAR0+0x700000, the region xemu allocates as RAMIN)
 * entirely empty, and NV_PFIFO_RAMIN, NV_PFIFO_RAMHT and CACHE1_DMA_INSTANCE
 * all read 0 in the register aperture -- the XDK never programs them, so there
 * is no DMA object to load and no `dma_len` to copy. The USER area at
 * BAR0+0x800040 is programmed and live, which is what proves the aperture is
 * the right place to have looked.
 *
 * Plural because a title may submit from more than one command buffer; each
 * entry is an allocation a PUT has actually been observed inside, which is the
 * check that it is a real ring and not a block that happened to contain a
 * value. */
#define PB_RING_MAX 4
#define PB_RING_MIN 0x10000u          /* a pushbuffer is not a page-sized block */
static struct { uint32_t base, end; } s_ring[PB_RING_MAX];
static unsigned s_ring_n;
/* The ring's size when it is exactly one contiguous block, else 0. The
 * modular PUT test below needs a single wrap-around space to do arithmetic
 * in; two blocks is not one ring however the allocator numbered them. */
static uint32_t s_ring_size;
/* How often the walk was actually outside the ring. The per-event line prints
 * once, so without this the bound looks inert: an A/B on the log count reads 1
 * however much work it is doing -- the same capped-log trap that made an earlier
 * A/B compare `grep -c 'bad target'` and see nothing. */
static unsigned s_ring_escapes;

unsigned nv2a_pb_scan_ring_escapes(void);
unsigned nv2a_pb_scan_ring_escapes(void) { return s_ring_escapes; }

int xbox_ContiguousBlockFor(uint32_t va, uint32_t *base, uint32_t *size);

static void pb_ring_note(uint32_t put)
{
    uint32_t base = 0, size = 0;
    unsigned k;

    if (put < s_ring_lo)
        s_ring_lo = put;
    if (put > s_ring_hi)
        s_ring_hi = put;
    if (s_put_seen < 8u)
        s_put_seen++;

    if (pb_no_ringbound())
        return;                       /* ablation arm: learned span only */
    for (k = 0; k < s_ring_n; k++)
        if (put >= s_ring[k].base && put < s_ring[k].end)
            return;
    if (s_ring_n >= PB_RING_MAX)
        return;
    if (!xbox_ContiguousBlockFor(0x80000000u | put, &base, &size)
            || size < PB_RING_MIN)
        return;
    base &= 0x0FFFFFFFu;              /* physical, as the walk numbers addresses */
    s_ring[s_ring_n].base = base;
    s_ring[s_ring_n].end = base + size;
    /* Only a single block is a ring. A second one means the walk is being
     * handed submissions across allocations, and modular distance across two
     * disjoint ranges is meaningless, so the wrap-safe PUT test turns itself
     * off rather than guess. */
    s_ring_size = (s_ring_n == 0u) ? size : 0u;
    fprintf(stderr, "  [PB] ring #%u = 0x%08X..0x%08X (%u bytes: the contiguous "
                    "allocation holding PUT 0x%08X)\n",
            s_ring_n + 1, base, base + size, size, put);
    s_ring_n++;
}

static int pb_in_ring(uint32_t a)
{
    unsigned k;

    if (!pb_no_ringbound() && s_ring_n) {
        for (k = 0; k < s_ring_n; k++)
            if (a >= s_ring[k].base && a < s_ring[k].end)
                return 1;
        return 0;
    }
    if (s_put_seen < 8u)                  /* not enough of the ring seen yet */
        return 1;
    return a >= (s_ring_lo & ~0xFFFFu) && a <= (s_ring_hi | 0xFFFFu);
}

/* ---- DAH_PB_PUTBOUND: is PUT a command boundary? --------------------
 *
 * Every recovery the walk makes lands on PUT, and that assumes the producer
 * stops at a command boundary. Nothing has ever checked it, and it is the one
 * standing assumption in the walk that would produce exactly the observed fault
 * if it were false: a resync onto a word inside a method's parameters leaves the
 * walk one field off, and it then reads vertex and index data as headers for the
 * rest of the lap -- which is the shape of every bad target ever logged.
 *
 * Seven in-band detectors failed because they graded this scanner's own parse.
 * This one does not. It re-parses from the ring base, a boundary established from
 * outside the stream -- the title's own end-of-lap JUMP names it and the
 * contiguous allocation confirms it -- and asks a question whose answer does not
 * depend on where the walk thinks it is.
 *
 * Sampled, because one pass is the whole ring: a 64th of the kicks. */
static int pb_putprobe_on(void)
{
    static int v = -1;

    if (v < 0)
        v = getenv("DAH_PB_PUTBOUND") != NULL;
    return v;
}

static unsigned s_put_yes, s_put_no, s_put_unreach, s_put_checked;

static void pb_putprobe(uint32_t put)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    uint32_t a, end;
    unsigned steps = 0, ret_valid = 0, ret = 0, lost = 0;

    if ((!pb_putprobe_on() && !pb_arity_on()) || !s_ring_n)
        return;
    a = s_ring[0].base;
    end = s_ring[0].end;
    if (put < a || put >= end)
        return;
    if ((++s_put_checked % 16u) != 1u)
        return;
    s_arity_parses++;

    while (a < put && a < end && steps++ < 2000000u) {
        uint32_t w = *(const uint32_t *)(mem + (0x80000000u | a));

        if ((w & 0xE0000003u) == 0x20000000u) {   /* old-style jump */
            a = w & 0x1FFFFFFCu;
            continue;
        }
        if ((w & 3u) == 1u) {                     /* jump */
            a = w & 0xFFFFFFFCu;
            continue;
        }
        if ((w & 3u) == 2u) {                     /* call */
            if (ret_valid) { lost = 1; break; }   /* nested: hardware errors too */
            ret = a + 4u;
            ret_valid = 1;
            a = w & 0xFFFFFFFCu;
            continue;
        }
        if (w == 0x00020000u) {                   /* return */
            if (!ret_valid) { lost = 1; break; }
            a = ret;
            ret_valid = 0;
            continue;
        }
        if (pb_hdr_kind(w)) {
            uint32_t cnt = (w >> 18) & 0x7FFu;

            /* This parse is the authoritative one -- it starts from a boundary
             * established outside the walk and PUTBOUND showed it lands on PUT --
             * so it is where arity should be learned from. */
            if (pb_arity_on())
                pb_arity_note(w & 0x1FFCu, cnt);
            a += 4u + cnt * 4u;
            continue;
        }
        a += 4u;      /* reserved command: hardware errors, we keep scanning */
    }

    if (lost)
        s_put_unreach++;
    else if (a == put)
        s_put_yes++;
    else if (a > put)
        s_put_no++;               /* stepped over it: PUT is inside a payload */
    else
        s_put_unreach++;

    if (pb_putprobe_on()
        && (s_put_yes + s_put_no + s_put_unreach) % 8u == 0u)
        fprintf(stderr, "  [PB] PUT is a command boundary: %u yes, %u no, "
                        "%u unreachable\n", s_put_yes, s_put_no, s_put_unreach);
    fflush(stderr);
}

/* Has the walk reached PUT?
 *
 * Exact equality used to be the only test, and that is the hole. A CALL, a JUMP
 * or a parameter skip can land GET past PUT without ever equaling it, and the
 * walk then reads whatever stale bytes sit after the producer pointer as if
 * they were commands. Measured in one run: 6 of 17 desyncs had GET past PUT,
 * the worst by 0x3530F0 bytes -- 3.5 MB of stale ring decoded as a command
 * stream. That is where the garbage surface state, and so the ARGB fill painted
 * over the title's own objects, comes from.
 *
 * Only the non-wrapped case gets the >= test. When GET started above PUT the
 * ring legitimately wrapped and the walk is meant to run all the way round. */
/* ---- DAH_PB_MODPUT: xemu's stop-at-PUT, made wrap-safe -----------------
 *
 * The old test below cannot answer the one question that matters when get has
 * passed put: is the producer still to wrap round to us, or have we run ahead
 * into ring the producer has not written yet? It returns "keep going" for the
 * first and, because the two look identical, for the second as well. That is
 * the measured 8% of samples with get ahead of put, and running ahead of put is
 * what lets stale ring bytes be decoded as commands -- the phantom block, the
 * SET_ALPHA_FUNC clobber, the DSOUND list.
 *
 * xemu never has to ask, because it computes `put - get` over a region of known
 * length and simply has nothing to do when that is empty. The rule was tried
 * verbatim and stalled at flip 203, but that was without a ring size: `get >=
 * put` mis-fires on every legitimate wrap. With the extent known from the
 * contiguous allocation, the forward distance is just modular subtraction, and
 * the two cases separate the way any ring buffer separates full from empty.
 *
 * Gated so it can be ablated without a rebuild. It was first rejected on the
 * wrong evidence: bad-target counts, which measure how confused the walk is
 * rather than what damage it does, and one freeze in four runs. Measured against
 * the damage itself -- the alpha_func audit, which counts writes that are not
 * comparison values at all -- it takes 23-30 per run to 1-4, and 6 runs of 200 s
 * came back 6 OK with no freeze. On by default. */
static int pb_modput_on(void)
{
    static int v = -1;

    if (v < 0) {
        /* On by default. The walk running past the producer's PUT is what lets it
         * decode last lap's bytes as commands, and the damage is measurable: the
         * alpha_func audit counts 23-30 writes per run that are not comparison
         * values at all, against 1-4 with this on. Set DAH_PB_MODPUT=0 to get the
         * old linear-overshoot heuristic back. */
        const char *e = getenv("DAH_PB_MODPUT");
        v = !(e && strcmp(e, "0") == 0);
    }
    return v;
}

/* Words still to run from get forward to put, or 0 when there is nothing to do.
 * *ok is 0 when the ring is not known as one block and the caller must fall back
 * to the old heuristic. */
static uint32_t pb_mod_avail_ex(uint32_t get, uint32_t put, int *ok, int halflap);

static uint32_t pb_mod_avail(uint32_t get, uint32_t put, int *ok)
{
    return pb_mod_avail_ex(get, put, ok, 1);
}

/* The half-lap rule is wrong for the walk's own progress once the title has real
 * back-pressure. It reads "more than half a ring to run" as "the walk is ahead of
 * the producer". That was a fair bet while D3D_BlockOnTime was overridden and the
 * title lapped the GPU at will. With an honest BlockOnTime the producer may
 * legitimately be up to a whole ring ahead of a slow walk: D3D's MakeSpace only
 * refuses to overwrite space the GPU has not consumed. The rule then answered
 * "nothing to do" forever, and since DMA_GET is published as PUT after every
 * pass, the title was told it had all been consumed. Measured on Destroy All
 * Humans: walk 1.1 MB behind PUT in a 2 MB ring, zero escapes or runaways, the
 * title polling a visibility report whose GET_REPORT the walk never ran
 * (docs/session-log-2026-12-04.md, entries 21-22).
 *
 * The console's GPU just walks GET to PUT; full and empty are told apart by the
 * producer never filling the ring. So the walk's progress test drops the
 * half-lap clause. Flow targets keep it: a JUMP/CALL target far ahead of PUT
 * really is stale. DAH_PB_HALFLAP=1 restores the old progress test for A/B. */
static int pb_halflap_progress(void)
{
    static int v = -1;

    if (v < 0) {
        const char *e = getenv("DAH_PB_HALFLAP");
        v = e && *e == '1';
    }
    return v;
}

static uint32_t pb_mod_avail_ex(uint32_t get, uint32_t put, int *ok, int halflap)
{
    uint32_t rs = s_ring_size, avail;

    if (!rs || get < s_ring[0].base || get >= s_ring[0].end
            || put < s_ring[0].base || put >= s_ring[0].end) {
        *ok = 0;
        return 0;
    }
    avail = (put - get) % rs;
    /* More than half the ring ahead means we are not behind the producer at
     * all, we are in front of it: it has not reached get yet, so everything
     * between here and put is last lap's bytes. A ring buffer distinguishes
     * full from empty the same way -- one slot is sacrificed to ambiguity. */
    *ok = 1;
    return (halflap && avail > rs / 2u) ? 0u : avail;
}

/* Is a JUMP/CALL target inside what the producer has actually committed?
 *
 * Stopping linear flow at PUT is only half the bound. A flow target is assigned
 * to get and then re-tested by the loop condition, so a target past PUT puts the
 * walk in last lap's ring -- and once it is there, the modular rule reads a walk
 * 1.4 MB ahead as a walk 0.6 MB behind, because that is the half of the ring a
 * ring buffer cannot distinguish. Every clobber left over after the linear bound
 * arrives this way: the probe shows get with 396-657 KB apparently still to run,
 * which is not a walk behind the producer, it is a walk the producer lapped.
 *
 * The contract makes this safe to forbid rather than merely cautious: the producer
 * advances PUT only over commands it has written, so a legitimate target cannot
 * live past it. A target that does is either a mis-decode or a stale word.
 */
static unsigned s_rs_flowbound, s_rs_arity;

static int pb_flow_allowed(uint32_t target, uint32_t put)
{
    int ok;
    uint32_t avail;

    if (!pb_modput_on() || !s_ring_n || put == 0)
        return 1;
    avail = pb_mod_avail(target, put, &ok);
    if (!ok)
        return 1;
    if (avail == 0u)
        s_rs_flowbound++;
    return avail != 0u;
}

static int pb_at_put(uint32_t get, uint32_t put, uint32_t start)
{
    if (pb_modput_on()) {
        int ok;
        uint32_t avail = pb_mod_avail_ex(get, put, &ok, pb_halflap_progress());

        if (ok)
            return avail == 0u;
    }
    if (get == put)
        return 1;
    if (start <= put && get > put)
        return 1;                       /* overshot: stale ring ahead */
    return 0;
}

/* ---- DAH_PB_LAG: how often is the walk ahead of the producer? ----------
 *
 * The mechanism the change above targets, measured directly instead of through
 * a downstream symptom: samples where get has passed put. The original
 * measurement was 1,302 of 16,257 samples, 8%. If the modular rule works this
 * goes to zero, and it says so in seconds rather than in crash rates at 400 s.
 * Diagnostic; the numbers are also what would justify keeping the gate on. */
static int pb_lag_on(void)
{
    static int v = -1;

    if (v < 0)
        v = getenv("DAH_PB_LAG") != NULL;
    return v;
}

static unsigned s_lag_n, s_lag_ahead, s_lag_words, s_lag_worst;

/* Which recovery path the walk took, counted separately.
 *
 * Runs are bimodal: a clean run takes a burst of ~20 bad targets at the same
 * deterministic point a dirty one does, and then stops, while a dirty run keeps
 * accumulating for the rest of the session. So what separates them is not
 * whether phase is lost -- it always is -- but whether the walk re-converges.
 * These say which of the four ways out of a lost phase each run actually used.
 */
static unsigned s_rs_moved, s_rs_escape, s_rs_oob, s_rs_runaway, s_rs_nested;

/* Are the "impossible" block headers actually impossible?
 *
 * The whole residual argument rests on 0x0194, 0x0210 and friends being
 * single-word methods, so no producer could open a 109-word block on them. That
 * has never been checked against the one thing that would settle it: whether the
 * authoritative sequential parse ever sees those methods opened as blocks. If it
 * does, the title emits them, the walk is reading them correctly, and the
 * alpha_func oracle -- whose rule is "only 0x207 and 0x204 are legal" -- is
 * measuring a legitimate write rather than a clobber.
 */
static void pb_arity_dump(void)
{
    static const uint32_t suspect[] = {
        0x0194u, 0x0198u, 0x019Cu, 0x01A4u, 0x01B4u, 0x01D0u,
        0x01D4u, 0x01E0u, 0x01E8u, 0x0204u, 0x0244u, 0x0324u
    };
    char buf[256];
    size_t n = 0;
    size_t i;

    if (!pb_arity_on())
        return;
    for (i = 0; i < sizeof suspect / sizeof suspect[0]; i++) {
        uint32_t ix = PB_MIDX(suspect[i]);
        uint64_t bit = 1ull << (ix & 63u);
        unsigned w = ix >> 6;

        n += (size_t)snprintf(buf + n, sizeof buf - n, " %04X:%s%s",
                              suspect[i],
                              (s_arity_blk[w] & bit) ? "BLK" : "-",
                              (s_arity_one[w] & bit) ? "one" : "");
        if (n >= sizeof buf)
            break;
    }
    fprintf(stderr, "  [ARITY] sequential parse says:%s\n", buf);
}

static void pb_lag_sample(uint32_t get, uint32_t put)
{
    int ok;
    uint32_t avail;

    if (!pb_lag_on())
        return;
    avail = pb_mod_avail(get, put, &ok);
    if (!ok)
        return;
    s_lag_n++;
    if (avail == 0u && get != put) {
        s_lag_ahead++;
    } else {
        s_lag_words += avail;
        if (avail > s_lag_worst)
            s_lag_worst = avail;
    }
    if ((s_lag_n % 512u) == 0u) {
        fprintf(stderr, "  [LAG] %u kicks, %u ahead of PUT (%u%%), mean lag "
                        "%u bytes, worst %u | resync moved=%u escape=%u oob=%u "
                        "runaway=%u nested=%u flowbound=%u arity=%u\n",
                s_lag_n, s_lag_ahead,
                s_lag_n ? s_lag_ahead * 100u / s_lag_n : 0u,
                s_lag_n ? s_lag_words / s_lag_n : 0u, s_lag_worst,
                s_rs_moved, s_rs_escape, s_rs_oob, s_rs_runaway, s_rs_nested,
                s_rs_flowbound, s_rs_arity);
        pb_arity_dump();
    }
}

/* ---- DAH_PB_MARKGUARD: do not release D3D from a stale kick marker -----
 *
 * D3D's KickOff ends every submission with method 0x0310 on subchannel 5, and
 * waits on the latch the GPU puts in PGRAPH 0x400B10 to learn how far the GPU
 * has got. Releasing that wait is therefore a promise: everything up to that
 * marker has been consumed, and the ring behind it is free for the producer to
 * reuse.
 *
 * The walk keeps that promise when it should not. It finishes past PUT on the
 * large majority of kicks, because it follows JUMP/CALL wherever the ring's flow
 * goes rather than stopping at a producer-marked endpoint -- so it can reach a
 * 0x0310 left over from last lap's ring and latch a fence for it. D3D wakes with
 * no GPU work behind the latch, treats the ring up to that point as free, and
 * overwrites commands the walk has not executed yet. The walk then decodes bytes
 * the producer has already recycled, which is the shape of every bad target ever
 * logged and of the doc's observation that header words read as zeros mid-block.
 *
 * xemu has the same fault and names it (issue #3170): a late NO_OPERATION trap
 * wakes D3D's fence wait early, "pushbuffer gets overwritten", and the pusher
 * dies on a reserved-command assert minutes to hours into GTA: Vice City. Their
 * fix serialises guest access to DMA_GET/DMA_PUT against in-flight traps. This
 * is the narrower version: keep the promise, but only make it for a marker that
 * is actually inside the submission the producer has written.
 *
 * A marker at address A is inside the current submission when the forward
 * distance from A to PUT is the short way round the ring. Past halfway means the
 * producer has not wrapped to A yet, so A is last lap's and its fence is stale.
 * Unlike the modular PUT bound this does not stall the walk, so it cannot starve
 * rendering the way that one did. */
static int pb_markguard_on(void)
{
    static int v = -1;

    if (v < 0)
        v = getenv("DAH_PB_MARKGUARD") != NULL;
    return v;
}

static unsigned s_mark_latched, s_mark_stale;

int nv2a_pb_marker_fresh(void);
int nv2a_pb_marker_fresh(void)
{
    uint32_t rs = s_ring_size, a, dist;

    if (!pb_markguard_on() || !rs)
        return 1;
    a = s_pend_at;
    if (a < s_ring[0].base || a >= s_ring[0].end)
        return 1;
    if (a == s_cur_put)
        return 1;                       /* the marker is the last word: fresh */
    dist = (s_cur_put - a) % rs;
    if (dist > rs / 2u) {
        s_mark_stale++;
        if ((s_mark_stale % 256u) == 1u)
            fprintf(stderr, "  [PB] marker 0x%08X is behind PUT 0x%08X by the "
                            "short way round; fence not latched (%u stale, %u "
                            "latched)\n", a, s_cur_put, s_mark_stale, s_mark_latched);
        return 0;
    }
    s_mark_latched++;
    return 1;
}

/* Feed the parameters of the method in progress to the survey and the
 * executor, up to PUT. */
static void pb_consume(const uint8_t *mem, uint32_t put, uint32_t start,
                       uint32_t *words)
{
    while (s_pend_left && s_get < PB_RAM_BYTES && !pb_at_put(s_get, put, start)) {
        uint32_t m = s_pend_noninc ? s_pend_method : s_pend_method + s_pend_i * 4;
        uint32_t param = *(const uint32_t *)(mem + (0x80000000u | s_get));

        note(s_pend_subch, m);
        /* Same walk, two consumers: the survey counts, the executor
         * acts. Keeping them on one decode means they can never
         * disagree about what the stream said. */
        if (s_exec_enabled)
            exec_word(s_pend_subch, m, param);
        s_get = (s_get + 4) & PB_PHYS_MASK;
        s_pend_i++;
        s_pend_left--;
        (*words)++;
    }
}

/* ---- DAH_PB_STALL: a detector that measures progress, not plausibility ----
 *
 * Every instrument built so far grades whether the walk decoded nonsense. The two
 * post-bound crashes had the opposite signature: the walk had barely moved
 * (moved=0, escape=1) before the title died in the DirectSound list. Nothing in
 * the toolkit measures the walk stopping.
 *
 * The mechanism worth catching is the modular bound's blind spot. avail is 0 both
 * when the ring is genuinely empty and when the walk sits more than half a lap
 * ahead, and from inside the ring the two are indistinguishable. If GET and PUT
 * ever settle into the second state the walk concludes there is nothing to do,
 * forever, the GPU stops advancing, and D3D's fence code takes its "GPU far
 * behind" path -- a route to the title corrupting its own audio list that does not
 * involve the walk mis-decoding anything at all.
 *
 * So: count consecutive kicks that consumed zero words, and when a streak gets
 * long, report what the walk believed at the time.
 */
static unsigned s_stall_streak, s_stall_worst, s_stall_events;

static int pb_stall_on(void)
{
    static int v = -1;

    if (v < 0)
        v = getenv("DAH_PB_STALL") ? 1 : 0;
    return v;
}

void nv2a_pb_scan(uint32_t put_phys)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    uint32_t put = put_phys & PB_PHYS_MASK;
    volatile uint32_t *get_reg = NULL;
    uint32_t words = 0, jumps = 0, unknown = 0;
    uint32_t walk_start;

    s_cur_put = put;
    pb_lag_sample(s_get == 0xFFFFFFFFu ? put : s_get, put);

    if (!pb_walk_enabled())
        return;
    if (s_get == 0xFFFFFFFFu) {               /* never resynced: start at PUT */
        s_get = put, s_pend_left = 0;
        return;
    }
    walk_start = s_get;
    pb_ring_note(put);
    pb_putprobe(put);
    if (s_exec_enabled)
        get_reg = xbox_Nv2aRegPtr(NV2A_USER_DMA_GET);

    pb_consume(mem, put, s_get, &words);      /* the method PUT stalled inside */

    while (!pb_at_put(s_get, put, walk_start)) {
        uint32_t at, target;
        uint32_t w;

        if (get_reg) {
            uint32_t g = *get_reg;

            if (g != s_pub) {                 /* the title moved GET mid-walk */
                pb_flow(s_get, 0xFFFFFFFFu, g & PB_PHYS_MASK);
                s_get = g & PB_PHYS_MASK;
                s_in_call = 0;
                s_pend_left = 0;
                s_rs_moved++;
                s_pub = s_get;
                walk_start = s_get;           /* new baseline for the PUT test */
                continue;
            }
            *get_reg = s_get;
            s_pub = s_get;
        }
        at = s_get;
        if (!pb_no_ringbound() && !pb_in_ring(at)) {
            static int said;
            s_ring_escapes++;
            if (!said) {
                said = 1;
                if (s_ring_n)
                    fprintf(stderr, "  [PB] walk left the ring at 0x%08X (ring "
                                    "0x%08X..0x%08X); resync\n",
                            at, s_ring[0].base, s_ring[0].end);
                else
                    fprintf(stderr, "  [PB] walk left the ring at 0x%08X (PUT span "
                                    "0x%08X..0x%08X); resync\n",
                            at, s_ring_lo, s_ring_hi);
            }
            s_get = put, s_pend_left = 0;
            s_rs_escape++;
            break;
        }

        /* Keep answering kickoffs while executing; see xbox_Nv2aAckBusyBits. */
        if (s_exec_enabled && (++s_ack_tick & 0xFFu) == 0)
            xbox_Nv2aAckBusyBits();

        if (s_get >= PB_RAM_BYTES) {
            s_get = put, s_pend_left = 0;
            s_rs_oob++;
            break;
        }
        w = *(const uint32_t *)(mem + (0x80000000u | s_get));
        s_hist[s_hist_n % PB_HIST].at = at;
        s_hist[s_hist_n % PB_HIST].w = w;
        s_hist_n++;

        if (++words > 0x400000u || unknown > 64) {
            s_get = put, s_pend_left = 0;                      /* lost sync, or runaway */
            s_rs_runaway++;
            break;
        }
        s_get = (s_get + 4) & PB_PHYS_MASK;

        if (!pb_noflow_on() && (w & 0xE0000003u) == 0x20000000u) {  /* old-style jump */
            target = w & 0x1FFFFFFCu;
            if (pb_bad_target(w, at, target, put)) { PB_BAD_FLOW(at, put); }
            if (!pb_flow_allowed(target, put)) { s_rs_flowbound++; break; }
            pb_flow(at, w, target);
            s_get = target;
            jumps++;
            continue;
        }
        if (!pb_noflow_on() && (w & 3u) == 1u) {                   /* jump */
            target = w & 0xFFFFFFFCu;
            if (pb_bad_target(w, at, target, put)) { PB_BAD_FLOW(at, put); }
            if (!pb_flow_allowed(target, put)) { s_rs_flowbound++; break; }
            pb_flow(at, w, target);
            s_get = target;
            jumps++;
            continue;
        }
        if (!pb_noflow_on() && (w & 3u) == 2u) {                  /* call */
            target = w & 0xFFFFFFFCu;
            if (pb_bad_target(w, at, target, put)) { PB_BAD_FLOW(at, put); }
            if (!pb_flow_allowed(target, put)) { s_rs_flowbound++; break; }
            if (s_in_call) {
                /* One level only: the hardware raises a CALL error and stops
                 * the pusher. Taking it would overwrite the return address
                 * and send the first RETURN to the wrong place. */
                s_in_call = 0;
                s_get = put, s_pend_left = 0;
                s_rs_nested++;
                break;
            }
            s_ret = s_get;
            s_in_call = 1;
            s_tot_calls++;
            pb_flow(at, w, target);
            s_get = target;
            continue;
        }
        /* Hardware tests RETURN as an exact word, not a masked one: xemu's
         * pusher uses `word == 0x00020000`. The old mask 0xFFFF0003 accepted
         * anything with bits 31:16 == 0x0002 and low bits clear -- 0x00024000
         * for instance -- which the hardware reads as an increasing header
         * (method 0, count 0). Treating it as a RETURN sent the walk to the
         * saved return address from a word that was never a RETURN. */
        if (w == 0x00020000u) {                          /* return */
            if (s_in_call) {
                pb_flow(at, w, s_ret);
                s_get = s_ret;
                s_in_call = 0;
            }
            continue;
        }
        if (pb_hdr_kind(w)) {
            uint32_t count  = (w >> 18) & 0x7FFu;
            uint32_t subch  = (w >> 13) & 7u;
            uint32_t method =  w & 0x1FFCu;
            int noninc = pb_hdr_kind(w) == 2;
            uint32_t un0 = s_exec_enabled ? nv2a_pb_exec_unhandled_total() : 0;

            /* PUT bounds the parameters too. A count that runs past it must
             * not carry s_get beyond PUT (the outer loop would then replay a
             * lap of stale ring contents), nor be forgotten (the leftover
             * parameters would be read as headers): the method stays pending
             * and the next walk finishes it. */
            /* A block on a method this title only ever emits as a single word
             * means we are not in phase here. Executing it is exactly the damage:
             * its parameters land on 109 consecutive methods, one of which is
             * SET_ALPHA_FUNC. Stop, resync, and let the next kick start again. */
            if (pb_arity_check(method, count)) {
                s_rs_arity++;
                if (s_rs_arity_trunc || s_arity_mode_unknown) {
                    /* Same detection, different action: trust the method, refuse
                     * the span. The clobber lives at word 75 of a 109-word block,
                     * so truncating to one parameter never reaches it, and the
                     * walk keeps going instead of starving on a false positive. */
                    count = 1;
                } else {
                    s_get = put, s_pend_left = 0;
                    break;
                }
            }
            s_pend_left = count;
            s_pend_i = 0;
            s_pend_method = method;
            s_pend_at = at;
            s_pend_count = count;
            s_pend_subch = subch;
            s_pend_noninc = noninc;
            pb_consume(mem, put, walk_start, &words);
            pb_trace_header(at, method, count);
            pb_hdrlog(at, method, count);
            /* Recognised => we were in phase at `at`. Remember it as the
             * anchor for the desync dump. */
            if (s_exec_enabled && count
                && nv2a_pb_exec_unhandled_total() == un0) {
                s_last_rec_at = at;
                s_last_rec_w = w;
                s_last_rec_valid = 1;
            }
            unknown = 0;
            continue;
        }
        unknown++;
    }

    if (get_reg) {                            /* what the poll thread writes too */
        *get_reg = s_get;
        s_pub = s_get;
    }
    s_tot_words += words;
    s_tot_unknown += unknown;
    s_tot_jumps += jumps;
    s_tot_segments++;

    if (pb_stall_on()) {
        if (words == 0u) {
            s_stall_streak++;
            if (s_stall_streak == 64u || (s_stall_streak > 64u &&
                                          (s_stall_streak % 512u) == 0u)) {
                int ok = 0;
                uint32_t avail = pb_mod_avail(s_get, put, &ok);
                uint32_t raw = s_ring_size ? (put - s_get) % s_ring_size : 0u;

                s_stall_events++;
                fprintf(stderr, "  [STALL] %u kicks, 0 words | get=%08X put=%08X"
                                " raw_to_put=%u avail=%u known=%d pend=%u\n",
                        s_stall_streak, s_get, put, raw, avail, ok, s_pend_left);
            }
        } else {
            s_stall_streak = 0;
        }
        if (s_stall_streak > s_stall_worst)
            s_stall_worst = s_stall_streak;
    }
}

/* RECOMP_PB_WALK=dma selects the DMA-engine walk above. The default is the
 * segment scan below, which is what the executor did before the walk existed.
 *
 * The walk is the more faithful of the two: it follows JUMPs and ring wraps,
 * keeps its own GET, publishes it before every command, and answers kickoffs
 * mid-walk. That fidelity changes what XDK D3D does. Told exactly how far the
 * GPU has got, D3D's fence code takes its "GPU far behind" path: it patches a
 * software method (NO_OPERATION with a value) into the pushbuffer and sleeps
 * on an event that the GPU's interrupt for that method signals. A runtime that
 * does not deliver that interrupt leaves the title asleep for good -- a title
 * that ran under the segment scan froze on the first screen whose pushbuffer
 * made the walk long enough. So the walk is opt-in, for projects that deliver
 * the GPU's software-method interrupt. */
int nv2a_pb_dma_walk(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_PB_WALK");
        on = e && !strcmp(e, "dma");
    }
    return on;
}

/* The segment scan: walk commands from va to end_va. Returns the words
 * consumed.
 *
 * A CALL runs a subroutine -- a pushbuffer somewhere else in memory -- up to
 * its RETURN, then carries on after the CALL. RenderWare on the Xbox compiles
 * static geometry into pushbuffers and draws it with a CALL, so skipping CALLs
 * loses whole meshes. The NV2A has one level of subroutine, so a CALL inside a
 * call is not followed. A JUMP outside a call ends the segment: the ring's
 * wrap is handled by the caller, which scans the two pieces separately.
 * Addresses are physical, like PUT's, and reach guest memory through the
 * contiguous window. */
/* Whether the walk is inside a pushbuffer CALL, for the executor: a flip
 * hold is only armed at the top level (nv2a_pb_exec.c). */
static int s_in_call;
int nv2a_pb_scan_in_call(void) { return s_in_call; }

/* Diagnostic (DAH_PB_TRACE): account for one BEGIN -> END pair, word for word.
 *
 * Every remaining phase break sits eight bytes after NV097_SET_BEGIN_END
 * (0x17FC), i.e. at the start of a primitive's vertex data -- so pick one pair
 * and account for every word between its halves. SET_BEGIN_END is used for both
 * halves and the parameter tells them apart (0 == END, otherwise the primitive
 * type), and the parameter is simply the word after the header, so it can be
 * read straight from the ring without threading pb_consume.
 *
 * If the counts add up, the pair is fine and the error is elsewhere. If they do
 * not, the last header printed before the mismatch is the one whose declared
 * count disagrees with what follows -- which is the thing this whole
 * investigation has been asking for. Tracing stops after the first complete
 * pair so the output stays readable. */
/* Diagnostic (DAH_PB_HDRLOG / DAH_PB_RAW): feed an independent decoder.
 *
 * Seven in-band hypotheses have failed for the same structural reason -- every
 * one of them graded this decoder's own parse, so none could show that the parse
 * itself is wrong. The only thing that can is a second, independent decoder over
 * the same bytes. These two hooks supply it:
 *
 *   DAH_PB_RAW=<file>     the ring bytes, verbatim, s_ring_lo..s_ring_hi
 *   DAH_PB_HDRLOG=<file>  every header this scan accepted: "at method count"
 *
 * tools/pb_decode.c implements xemu's framing from references/xemu-src and emits
 * the same triple. Diffing the two lists shows the first address where the two
 * disagree about a method boundary, which is the desync origin -- located by
 * something other than the thing under investigation. */
static FILE *s_hdrlog;
static unsigned s_hdrlog_n;
static char s_rawpath[4096];

/* 256k bits = one bit per 4-byte word over the whole 1 MB PUT span, so
 * "have I already logged this address" is a bitmap test, not a set lookup. */
#define PB_SEEN_BITS (256u * 1024u)
#define PB_SEEN_MAX  PB_SEEN_BITS
static uint64_t s_pbseen[PB_SEEN_BITS / 64];

static int pb_seen_test(uint32_t at)
{
    uint32_t i = (at >> 2) & (PB_SEEN_BITS - 1);
    uint64_t bit = 1ull << (i & 63);

    if (s_pbseen[i >> 6] & bit)
        return 1;
    s_pbseen[i >> 6] |= bit;
    return 0;
}

static void pb_raw_dump(void)
{
    FILE *f = fopen(s_rawpath, "wb");
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    uint32_t lo, hi;

    if (!f)
        return;
    lo = s_ring_lo & ~0xFFFFu;
    hi = (s_ring_hi | 0xFFFFu);
    if (hi <= lo || hi - lo > PB_RAM_BYTES) {
        fclose(f);
        return;
    }
    fwrite(&lo, 4, 1, f);
    fwrite(&hi, 4, 1, f);
    fwrite(mem + (0x80000000u | (lo & PB_PHYS_MASK)), 1, hi - lo, f);
    fclose(f);
}

static void pb_hdrlog(uint32_t at, uint32_t method, uint32_t count)
{
    const char *p;

    if (s_hdrlog)
        goto log;
    p = getenv("DAH_PB_HDRLOG");
    if (!p || !*p)
        return;
    s_hdrlog = fopen(p, "w");
    if (!s_hdrlog)
        return;
    p = getenv("DAH_PB_RAW");
    if (p && *p) {
        snprintf(s_rawpath, sizeof s_rawpath, "%s", p);
        atexit(pb_raw_dump);
    }

log:
    /* One pass only. The ring is a live buffer the title overwrites every lap,
     * so a log accumulated across the run cannot be compared against a single
     * snapshot of the bytes -- the same address legitimately held different
     * words at different times, and that confound produced a convincing but
     * meaningless "count disagrees" result. Log each address once, then dump
     * the ring right after the last of them, so log and bytes are the same
     * moment and any remaining disagreement is a real framing or policy
     * difference. */
    if (!pb_seen_test(at))
        fprintf(s_hdrlog, "%08X %04X %u\n", at, method, count);
    if (s_rawpath[0] && (at & 0xFFFFu) >= 0xC000u)
        pb_raw_dump();
}

static int s_pbtrace = -1, s_pbtrace_done, s_pbtrace_open, s_pbtrace_tail;
static uint32_t s_pbtrace_at;

static int pb_trace_enabled(void)
{
    if (s_pbtrace < 0)
        s_pbtrace = getenv("DAH_PB_TRACE") != NULL;
    /* Only trace once the walk has already desynced at least once: a pair from
     * the first frames is expected to be well formed and tells us nothing, and
     * the output would be buried long before the interesting one. */
    return s_pbtrace && !s_pbtrace_done && s_bad_targets > 0u;
}

static void pb_trace_header(uint32_t at, uint32_t method, uint32_t count)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();

    if (!pb_trace_enabled())
        return;

    if (method == 0x17FCu) {
        uint32_t param = *(const uint32_t *)(mem +
            (0x80000000u | ((at + 4u) & PB_PHYS_MASK)));

        if (param == 0u) {
            uint32_t q;

            fprintf(stderr, "  [PBT] END   at 0x%08X: pair 0x%08X..0x%08X = "
                            "%u bytes\n", at, s_pbtrace_at, at,
                            at > s_pbtrace_at ? at - s_pbtrace_at : 0u);
            s_pbtrace_open = 0;
            /* The pair itself accounted for exactly in every run so far -- the
             * walk leaves the ring on the word right AFTER END. The walk
             * resyncs before it ever gets there, so read the next few words
             * straight from the ring instead of waiting to be shown them. */
            for (q = at + 8u; q < at + 40u; q += 4u) {
                uint32_t v = *(const uint32_t *)(mem +
                    (0x80000000u | (q & PB_PHYS_MASK)));
                int kind = pb_hdr_kind(v);

                fprintf(stderr, "  [PBT]   after END 0x%08X = %08X  %s\n", q, v,
                        kind == 1 ? "INC header" : kind == 2 ? "NONINC header"
                              : (v & 3u) == 1u ? "JUMP"
                              : (v & 3u) == 2u ? "CALL"
                              : v == 0x00020000u ? "RETURN"
                              : "data / no match");
            }
            s_pbtrace_done = 1;
        } else {
            fprintf(stderr, "  [PBT] BEGIN at 0x%08X type=0x%X\n", at, param);
            s_pbtrace_at = at;
            s_pbtrace_open = 1;
        }
        return;
    }
    if (s_pbtrace_open)
        fprintf(stderr, "  [PBT]   hdr 0x%08X m=0x%04X cnt=%u eats %u bytes\n",
                at, method, count, (count + 1u) * 4u);
    else if (s_pbtrace_tail > 0) {
        fprintf(stderr, "  [PBT]   after END: 0x%08X m=0x%04X cnt=%u\n",
                at, method, count);
        if (--s_pbtrace_tail == 0)
            s_pbtrace_done = 1;
    }
}

static uint32_t pb_walk_segment(uint32_t va, uint32_t end_va, int in_call,
                                uint32_t *jumps, uint32_t *unknown)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    uint32_t words = 0;

    while (va < end_va && words < 0x100000u) {
        uint32_t w = *(const uint32_t *)(mem + va);
        va += 4;
        words++;

        if (!pb_noflow_on() && ((w & 3u) == 1u || (w & 0xE0000003u) == 0x20000000u)) {
            uint32_t target = (w & 3u) == 1u ? (w & 0xFFFFFFFCu)
                                             : (w & 0x1FFFFFFCu);
            (*jumps)++;
            if (!in_call)
                break;                        /* the ring: a jump ends it */
            va = 0x80000000u | (target & 0x0FFFFFFFu);
            end_va = va + 0x400000u;
            continue;
        }
        if (w == 0x00020000u) {  /* RETURN -- exact word, as the hardware tests it */
            if (in_call)
                break;
            continue;
        }
        if (!pb_noflow_on() && (w & 3u) == 2u) {  /* CALL */
            if (!in_call) {
                uint32_t sub = 0x80000000u | ((w & 0xFFFFFFFCu) & 0x0FFFFFFFu);
                s_tot_calls++;
                s_in_call = 1;
                words += pb_walk_segment(sub, sub + 0x400000u, 1, jumps, unknown);
                s_in_call = 0;
            }
            continue;
        }
        if (pb_hdr_kind(w)) {
            uint32_t count  = (w >> 18) & 0x7FFu;
            uint32_t subch  = (w >> 13) & 7u;
            uint32_t method =  w & 0x1FFCu;
            int noninc = pb_hdr_kind(w) == 2;

            for (uint32_t i = 0; i < count && va < end_va; i++) {
                uint32_t m = noninc ? method : method + i * 4;
                note(subch, m);
                if (s_exec_enabled)
                    exec_word(subch, m, *(const uint32_t *)(mem + va));
                va += 4;
                words++;
            }
            continue;
        }
        (*unknown)++;
    }
    return words;
}

void nv2a_pb_scan_segment(uint32_t start_va, uint32_t end_va)
{
    uint32_t words, jumps = 0, unknown = 0;

    if (!pb_walk_enabled() || end_va <= start_va)
        return;
    if (end_va - start_va > 0x400000u)        /* a sane single-frame bound */
        end_va = start_va + 0x400000u;

    if (s_exec_enabled) {
        extern void nv2a_pb_exec_walk_begin(void);
        nv2a_pb_exec_walk_begin();      /* the flip hold's vblank */
    }
    words = pb_walk_segment(start_va, end_va, 0, &jumps, &unknown);

    s_tot_words += words;
    s_tot_unknown += unknown;
    s_tot_jumps += jumps;
    s_tot_segments++;
}
