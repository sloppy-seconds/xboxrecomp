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

#define PB_BAD_FLOW(at, put) do {                                            \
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
static unsigned s_rs_flowbound;

static int pb_flow_allowed(uint32_t at, uint32_t target, uint32_t put)
{
    uint32_t rs = s_ring_size, base, end;

    if (!pb_modput_on() || !s_ring_n || put == 0 || !rs)
        return 1;
    base = s_ring[0].base; end = s_ring[0].end;
    if (at < base || at >= end || target < base || target >= end
            || put < base || put >= end)
        return 1;           /* inside a call to a buffer outside the ring */
    /* Legitimate iff the target lies between the flow word and PUT, going
     * forward round the ring: that is the span the producer has committed and
     * the walk has not yet run. A target past PUT is last lap's bytes.
     *
     * This replaces a test on the target's distance to PUT alone, with the
     * half-lap rule ("more than half a ring to run means stale"). Both halves of
     * that were wrong for D3D's own wrap JUMP to the ring start, and either one
     * parked the walk one word past the JUMP for good -- the fence stopped, and
     * the title spun in D3DDevice_GetVisibilityTestResult (Destroy All Humans,
     * live gdb 2026-12-05, frozen twice at the objectives menu):
     *   - PUT exactly at the ring start: distance 0, read as "nothing there";
     *   - PUT 1.28 MB past it in the 2 MB ring: over half a lap, read as stale.
     * The progress test dropped the half-lap rule for the same reason (see
     * pb_halflap_progress); the flow test had kept it. */
    return (target - at) % rs <= (put - at) % rs;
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

/* Which recovery path the walk took, counted separately.
 *
 * Runs are bimodal: a clean run takes a burst of ~20 bad targets at the same
 * deterministic point a dirty one does, and then stops, while a dirty run keeps
 * accumulating for the rest of the session. So what separates them is not
 * whether phase is lost -- it always is -- but whether the walk re-converges.
 * These say which of the four ways out of a lost phase each run actually used.
 */
static unsigned s_rs_moved, s_rs_escape, s_rs_oob, s_rs_runaway, s_rs_nested;

/* ---- DAH_PB_DROPLOG: what each resync threw away ----
 *
 * Every resync sets s_get = put and so discards whatever lies between the walk's
 * position and PUT. If that span holds a GET_REPORT (0x17D0), the report slot it
 * would have written stays at 0xFFFFFFFF and D3D's GetVisibilityTestResult polls
 * it forever -- the sun-query freeze. This prints one line per resync: the
 * reason, the span, and how many GET_REPORT headers (any subchannel, count 1)
 * sit in it, scanned through the ring with wrap. `from` is where execution would
 * have continued: the call's return address when the walk died inside a call. */
static unsigned s_drop_n, s_drop_reports;

static void pb_drop_note(const char *why, uint32_t from, uint32_t put)
{
    static int on = -1;
    const uint8_t *mem;
    uint32_t a, n = 0, hits = 0, base, end;

    if (on < 0)
        on = getenv("DAH_PB_DROPLOG") ? 1 : 0;
    if (!on)
        return;
    s_drop_n++;
    if (!s_ring_n) {
        fprintf(stderr, "  [DROP] #%u %s from %08X put %08X (no ring yet)\n",
                s_drop_n, why, from, put);
        return;
    }
    base = s_ring[0].base; end = s_ring[0].end;
    if (from < base || from >= end || put < base || put >= end) {
        fprintf(stderr, "  [DROP] #%u %s from %08X put %08X (outside ring %08X..%08X)\n",
                s_drop_n, why, from, put, base, end);
        return;
    }
    mem = (const uint8_t *)xbox_GetMemoryOffset();
    for (a = from & ~3u; a != put && n < (end - base) / 4u; n++) {
        uint32_t w = *(const uint32_t *)(mem + (0x80000000u | a));
        if ((w & 0xFFFC1FFFu) == ((1u << 18) | 0x17D0u))
            hits++;
        a += 4;
        if (a >= end)
            a = base;
    }
    s_drop_reports += hits;
    fprintf(stderr, "  [DROP] #%u %s from %08X put %08X: %u words skipped, "
                    "%u GET_REPORT (total %u)\n",
            s_drop_n, why, from, put, n, hits, s_drop_reports);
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


    if (!pb_walk_enabled())
        return;
    if (s_get == 0xFFFFFFFFu) {               /* never resynced: start at PUT */
        s_get = put, s_pend_left = 0;
        return;
    }
    walk_start = s_get;
    pb_ring_note(put);
    if (s_exec_enabled) {
        extern void nv2a_pb_exec_walk_begin(void);
        get_reg = xbox_Nv2aRegPtr(NV2A_USER_DMA_GET);
        /* The flip hold's vblank, as nv2a_pb_scan_segment takes it. Without
         * it every flip was measured from vblank 0: never late, so a late
         * flip never restarted the schedule from the count, and after any
         * stall the title ran unheld until the targets (+interval a flip)
         * caught the clock up -- a slowdown, then a burst. */
        nv2a_pb_exec_walk_begin();
    }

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
            pb_drop_note("escape", s_in_call ? s_ret : at, put);
            s_get = put, s_pend_left = 0;
            s_rs_escape++;
            break;
        }

        /* Keep answering kickoffs while executing; see xbox_Nv2aAckBusyBits. */
        if (s_exec_enabled && (++s_ack_tick & 0xFFu) == 0)
            xbox_Nv2aAckBusyBits();

        if (s_get >= PB_RAM_BYTES) {
            pb_drop_note("oob", s_in_call ? s_ret : at, put);
            s_get = put, s_pend_left = 0;
            s_rs_oob++;
            break;
        }
        w = *(const uint32_t *)(mem + (0x80000000u | s_get));
        s_hist[s_hist_n % PB_HIST].at = at;
        s_hist[s_hist_n % PB_HIST].w = w;
        s_hist_n++;

        if (++words > 0x400000u || unknown > 64) {
            pb_drop_note("runaway", at, put);
            s_get = put, s_pend_left = 0;                      /* lost sync, or runaway */
            s_rs_runaway++;
            break;
        }
        s_get = (s_get + 4) & PB_PHYS_MASK;

        if ((w & 0xE0000003u) == 0x20000000u) {  /* old-style jump */
            target = w & 0x1FFFFFFCu;
            if (pb_bad_target(w, at, target, put)) { PB_BAD_FLOW(at, put); }
            if (!pb_flow_allowed(at, target, put)) { pb_drop_note("flowbound(no skip; walk parks after flow word)", s_get, put); s_rs_flowbound++; break; }
            pb_flow(at, w, target);
            s_get = target;
            jumps++;
            continue;
        }
        if ((w & 3u) == 1u) {                   /* jump */
            target = w & 0xFFFFFFFCu;
            if (pb_bad_target(w, at, target, put)) { PB_BAD_FLOW(at, put); }
            if (!pb_flow_allowed(at, target, put)) { pb_drop_note("flowbound(no skip; walk parks after flow word)", s_get, put); s_rs_flowbound++; break; }
            pb_flow(at, w, target);
            s_get = target;
            jumps++;
            continue;
        }
        if ((w & 3u) == 2u) {                  /* call */
            target = w & 0xFFFFFFFCu;
            if (pb_bad_target(w, at, target, put)) { PB_BAD_FLOW(at, put); }
            if (!pb_flow_allowed(at, target, put)) { pb_drop_note("flowbound(no skip; walk parks after flow word)", s_get, put); s_rs_flowbound++; break; }
            if (s_in_call) {
                /* One level only: the hardware raises a CALL error and stops
                 * the pusher. Taking it would overwrite the return address
                 * and send the first RETURN to the wrong place. */
                pb_drop_note("nested-call", s_ret, put);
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
            s_pend_left = count;
            s_pend_i = 0;
            s_pend_method = method;
            s_pend_subch = subch;
            s_pend_noninc = noninc;
            pb_consume(mem, put, walk_start, &words);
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

static uint32_t pb_walk_segment(uint32_t va, uint32_t end_va, int in_call,
                                uint32_t *jumps, uint32_t *unknown)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    uint32_t words = 0;

    while (va < end_va && words < 0x100000u) {
        uint32_t w = *(const uint32_t *)(mem + va);
        va += 4;
        words++;

        if (((w & 3u) == 1u || (w & 0xE0000003u) == 0x20000000u)) {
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
        if ((w & 3u) == 2u) {  /* CALL */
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
