/*
 * NV2A render back-end interface.
 *
 * The pushbuffer executor (nv2a_pb_exec.c) decodes what a title asks the GPU
 * to do. By default it carries that out itself, on the CPU, into guest memory.
 * A game project can instead register a back end -- a D3D11 renderer, say --
 * and the executor hands it the work in already-decoded form:
 *
 *   surface state + clears, triangles (transformed to surface pixels, with
 *   per-vertex colour and texel-space UVs), the texture each batch samples,
 *   and the flip that ends a frame.
 *
 * Everything is called on the NV2A poll thread, one call at a time, so a back
 * end may create its window and device lazily on the first call and pump its
 * window messages from flip().
 *
 * Fixed-function, pre-transformed and vertex-program batches all arrive the
 * same way: the executor transforms fixed-function vertices itself, runs
 * vertex programs on the CPU (nv2a_vsh_interp.c) and clips at the near plane,
 * so a back end only ever sees surface pixels. Blend, depth, alpha, cull and
 * stencil state arrive in Nv2aRenderState.
 *
 * ponytail: register-combiner state and texture stages 1-3 are not passed on:
 * a back end sees stage 0 and the diffuse colour. Extend Nv2aBatch when that
 * matters rather than adding callbacks.
 */
#ifndef NV2A_BACKEND_H
#define NV2A_BACKEND_H

#include <stdint.h>
#include "nv2a_combiner.h"

/* The colour surface being drawn into, in real (anti-aliased) pixels.
 * aa_sx/aa_sy give the anti-aliasing factor, so width/aa_sx is the logical
 * size the title thinks it renders at (e.g. 640x480). */
typedef struct {
    uint32_t color_va;          /* guest address of pixel (0,0) */
    uint32_t width, height;     /* clip rectangle size, real pixels */
    uint32_t pitch;             /* bytes per row */
    uint32_t bytes_per_pixel;   /* 2 or 4 */
    uint32_t aa_sx, aa_sy;      /* 1 or 2 each */
    /* Origin of the clip rectangle, real pixels. width/height above are the
     * clip's size, NOT the buffer's: a title narrows the clip to draw one HUD
     * element into its back buffer, and vertices stay in whole-buffer pixels.
     * A back end that sizes its target from width/height alone sees a new,
     * tiny surface per HUD element and draws it off its edge. The buffer spans
     * at least clip_x + width by clip_y + height; scissor to the clip. */
    uint32_t clip_x, clip_y;
} Nv2aSurface;

/* A texture as the title programmed it. uv in Nv2aVertex are in texels. */
typedef struct {
    uint32_t offset;            /* guest address of texel (0,0) */
    uint32_t width, height;
    uint32_t pitch;             /* linear formats only */
    uint32_t color;             /* NV097 colour-format code */
    uint32_t addr_u, addr_v;    /* NV097 wrap mode per axis (1 wrap, 3 clamp) */
    /* Mip levels stored after level 0 (the format word's MIPMAP_LEVELS; 1 for
     * a linear texture) and the raw SET_TEXTURE_FILTER word (MIN in bits
     * 16-23). A back end that ignores them samples level 0. */
    uint32_t levels, filter;
} Nv2aTexture;

typedef struct {
    float    x, y, z;           /* surface pixels; z as the title produced it */
    float    rhw;               /* 1/w, 1 for pre-transformed batches */
    uint32_t diffuse;           /* 0xAARRGGBB */
    /* NV2A carries a second vertex colour all the way to the combiners, where it
     * is register v1: the final combiner's default sum is v1 + r0, so v1 is
     * where a title's specular lands. A back end that only has `diffuse` has to
     * fake v1 with a constant or with v0, and every program that reads it is
     * then wrong -- on DAH that is the sun's specular on the station, which
     * simply never appears. Zero when the title supplied no specular channel. */
    uint32_t specular;          /* 0xAARRGGBB, combiner register v1 */
    /* Combiner register fog: rgb the SET_FOG_COLOR constant, alpha the fog
     * factor from the title's fog mode and parameters (1 = unfogged, also when
     * fog is off). Interpolate it like a colour. */
    uint32_t fog;               /* 0xAARRGGBB */
    float    u, v;              /* texels */
    /* Per-stage texture coordinates (s, t, r, q) as the vertex stage produced
     * them, s and t NORMALISED to 0..1 for every stage (linear textures, whose
     * coordinates arrive in texels, are divided by their size here). Sample at
     * (s/q, t/q) for PROJECT2D. u,v above are stage 0 only, in texels, and
     * cannot serve stages 1-3: each stage has its own coordinates and its own
     * texture size. Stages with no coordinates read (0, 0, 0, 1). */
    float    tc[4][4];
} Nv2aVertex;

/* Render state as the title set it, in NV2A's own (OpenGL) enum values:
 * blend factors GL_ZERO/GL_ONE/0x300..0x308/0x8001..0x8004, equations
 * GL_FUNC_ADD 0x8006 etc., compare functions GL_NEVER 0x200 .. GL_ALWAYS 0x207.
 * color_mask uses NV2A's bytes: A 0x01000000, R 0x00010000, G 0x100, B 0x1. */
typedef struct {
    uint32_t blend_enable, blend_src, blend_dst, blend_eq, blend_color;
    uint32_t alpha_test_enable, alpha_func, alpha_ref;   /* ref 0..255 */
    uint32_t depth_test_enable, depth_func, depth_write;
    uint32_t color_mask;
    uint32_t cull_enable, cull_face, front_face;
    uint32_t zeta_va;                                    /* 0: no depth surface */
    float    depth_min, depth_max;                       /* SET_CLIP_MIN/MAX */
    /* SET_STENCIL_*: compare function as above; ops GL_KEEP 0x1E00, GL_ZERO 0,
     * GL_REPLACE 0x1E01, GL_INCR 0x1E02, GL_DECR 0x1E03, GL_INVERT 0x150A,
     * GL_INCR_WRAP 0x8507, GL_DECR_WRAP 0x8508. Reset values GL_ALWAYS, masks
     * 0xFF, GL_KEEP. A title can confine a pass to the pixels an earlier pass
     * marked (a full-screen quad that only marked pixels pass); a back end
     * that ignores these draws that pass over the whole surface. */
    uint32_t stencil_enable, stencil_func, stencil_ref, stencil_func_mask;
    uint32_t stencil_write_mask, stencil_fail, stencil_zfail, stencil_zpass;
} Nv2aRenderState;

typedef struct {
    const Nv2aVertex  *vertices;    /* triangle list: count is a multiple of 3 */
    uint32_t           count;
    const Nv2aTexture *texture;     /* NULL: untextured */
    /* Texture stages 1-3 as the title programmed them, NULL where a stage is
     * unused. NV2A lets a pass read up to four textures and combine them; a
     * back end that only samples stage 0 loses the passes that modulate one
     * map with another (detail and lightmaps are the usual ones). Stage 0 is
     * `texture` above, so a back end can ignore these and still be correct
     * for single-texture passes. */
    const Nv2aTexture *texture1, *texture2, *texture3;
    /* The register combiner in force for the batch.
     *
     * Stages 1-3 above are useless on their own: NV2A does not combine texture
     * stages with a fixed rule, it runs the program the title wrote into the
     * ICW/OCW registers, and a back end that guesses (modulate, max) gets a
     * wrong picture -- measured on DAH's title screen, product gives black and
     * max gives static, while stage 0 alone gives a recognisable scene. This is
     * the missing half the header comment asked for: extend the batch rather
     * than add callbacks. NULL when the backend has no combiner to offer. */
    const Nv2aCombiner *rc;
    const Nv2aRenderState *state;
} Nv2aBatch;

/* A vertex-program batch handed over BEFORE transformation, for a back end
 * that runs the title's vertex program on the host GPU (nv2a_vsh_glsl.h).
 * The executor has fetched each referenced vertex's sixteen inputs as float4
 * with the same attribute conversion the CPU interpreter uses, and expanded the
 * primitive into a triangle list with the CPU path's winding. Everything the
 * CPU path does after the program -- the oPos.w fix-up, the anti-aliasing
 * scale, the w > NV_CLIP_W and near-z clip planes, the fog factor and the
 * texture-coordinate normalisation -- is described by the fields below for the
 * back end to repeat per vertex. `base` is the batch exactly as draw() would
 * get it, minus the vertices. */
typedef struct {
    Nv2aBatch base;                 /* vertices NULL, count = index_count */
    const float (*inputs)[16][4];   /* one entry per distinct vertex */
    uint32_t input_count;
    const uint32_t *indices;        /* triangle list into inputs */
    uint32_t index_count;
    const uint32_t (*program)[4];   /* NV2A_VSH_SLOTS slots */
    uint32_t program_start;
    uint64_t program_hash;          /* nv2a_vsh_program_hash; never 0 here */
    const float (*constants)[4];    /* 192, as the interpreter would read them */
    float aa_sx, aa_sy;             /* pos.xy scale after the program */
    float clip_w;                   /* drop where w < clip_w (NV_CLIP_W) */
    float clip_z;                   /* drop where z*w - clip_z*w < 0 ... */
    int   clip_near_z;              /* ... when this is set */
    float uv_scale[2];              /* Nv2aVertex.u,v = t0.xy * uv_scale (texels) */
    float tc_scale[4][2];           /* Nv2aVertex.tc[st].xy = t[st].xy * tc_scale */
    uint32_t fog_enable, fog_mode;  /* fog factor, as the CPU path computes it */
    float fog_param[2];
    float fog_rgb[3];               /* SET_FOG_COLOR, 0..1 */
} Nv2aProgramBatch;

typedef struct {
    /* flags: CLEAR_SURFACE bits (Z 0x1, stencil 0x2, colour 0xF0).
     * zstencil: SET_ZSTENCIL_CLEAR_VALUE (depth in the top 24 bits for Z24S8). */
    void (*clear)(const Nv2aSurface *s, const Nv2aRenderState *rs,
                  uint32_t flags, uint32_t argb, uint32_t zstencil);
    /* Whether this back end will take the batch now being built. The executor
     * asks once per batch and, on a zero, rasterises it on the CPU exactly as
     * it would with no back end at all.
     *
     * A query rather than a return value from draw(), because the CPU path here
     * rasterises per triangle: by the time a batch is assembled the data the
     * CPU rasteriser needs is gone, so refusing after the fact cannot be
     * undone. Deciding up front keeps the fallback free.
     *
     * NULL means "always", which is how a back end behaves if it wants
     * everything. This is what lets a GPU back end be built up a state
     * combination at a time without ever losing the picture. */
    int (*accepts)(const Nv2aSurface *s, const Nv2aRenderState *rs,
                   const Nv2aTexture *tex);
    void (*draw)(const Nv2aSurface *s, const Nv2aBatch *b);
    void (*flip)(void);
    /* Optional. Draw a vertex-program batch on the GPU (Nv2aProgramBatch).
     * Asked only for batches accepts() already took. Return 1 if drawn, 0 to
     * have the executor transform and draw it on the CPU as before. */
    int (*draw_program)(const Nv2aSurface *s, const Nv2aProgramBatch *b);
} Nv2aBackend;

/* Register (or, with NULL, remove) the back end. Call before the title starts
 * submitting work; the executor must also be enabled (RECOMP_PB_EXEC). */
void nv2a_backend_register(const Nv2aBackend *backend);

/* Register a back end that must synchronize a surface into guest memory
 * before the flip's window snapshot or framebuffer dump. present_sync runs
 * synchronously on the executor thread and must complete pending GPU work and
 * readback before returning; it must not present a window. flip still runs
 * after the snapshot and dump. A NULL present_sync disables synchronization;
 * a NULL backend removes both registrations. A later nv2a_backend_register
 * call replaces both registrations. */
void nv2a_backend_register_with_present_sync(const Nv2aBackend *backend,
                                             void (*present_sync)(void));

/* Decode a whole texture to 0xAARRGGBB, row-major, width*height entries.
 * Handles every format the executor can sample (swizzled, linear, DXT).
 * Returns 0 if the format is not supported. */
int nv2a_backend_decode_texture(const Nv2aTexture *tex, uint32_t *argb_out);

/* Where BACK_END_WRITE_SEMAPHORE_RELEASE (0x1D70) values land: the guest VA
 * of the semaphore the title reads GPU progress from (for XDK D3D, the
 * pointer at device+0x30). The executor writes each release there once it
 * has executed everything before it -- which is
 * what lets D3D's fence waits and ring-space checks see real progress.
 *
 * ponytail: the title supplies the address instead of the executor resolving
 * the semaphore context DMA object through RAMIN. */
void nv2a_pb_set_semaphore_target(uint32_t guest_va);

/* D3D's software methods: a NV097_NO_OPERATION with a non-zero parameter.
 *
 * On the console PGRAPH traps such a NOP, raises its notify interrupt, and
 * D3D's ServiceGrInterrupt runs software method (param & 0x1F) with data
 * (param >> 5), all before PFIFO pulls the next command. Method 5 is the one
 * that matters for progress: D3D_BlockOnTime, finding the GPU more than 8 KB
 * behind its fence, patches a NOP(5) into the pushbuffer at the fence and
 * sleeps on an event (device+0x1DCC in XDK 5849) that the method-5 handler
 * sets. Nothing raised it here, so that sleep never ended.
 *
 * The hook is called on the executor's thread when it reaches the NOP, i.e.
 * once everything before it has executed and its semaphore releases have
 * landed -- the same point the console's trap fires. It is the project's to
 * do what the handler would (for method 5: set the event), because the
 * event's address is title data. NULL (the default) leaves the NOP inert.
 *
 * ponytail: models the handler's effect, not the interrupt. Raising the real
 * PGRAPH interrupt needs guest stores to PGRAPH_INTR/PGRAPH_FIFO to land in
 * the backing store, which the POSIX register trap does not do. */
typedef void (*nv2a_swmethod_hook_fn)(uint32_t subch, uint32_t param);
void nv2a_pb_set_swmethod_hook(nv2a_swmethod_hook_fn fn);

#endif /* NV2A_BACKEND_H */
