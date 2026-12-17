/*
 * The guest address space in a wasm build (__EMSCRIPTEN__).
 *
 * wasm has one linear memory, no page protection and no way to map one page at
 * two addresses, so the native layout's three host mechanisms are replaced:
 *
 *   native (xbox_memory_layout.c)              wasm
 *   ---------------------------------------    ---------------------------------
 *   RAM mapped at a host base, guest VA +      guest VA == wasm address: RAM at
 *   g_xbox_mem_offset                          0, the contiguous window at
 *                                              0x80000000, the device apertures
 *                                              at their own VAs (the module is
 *                                              built with 4 GB - 64 KB of memory
 *                                              and its own data at 0x84000000)
 *   28 RAM mirrors, views of the same pages    folded: VA & 0x03FFFFFF
 *   the tiled aperture, a view of the          folded: VA - 0x70000000
 *   contiguous window
 *   device registers answered by a page        the lifted code's loads and stores
 *   trap and an x86 decoder (NV2A writes;      are rewritten to call the same
 *   APU reads and writes; AC'97 writes;        device handlers directly with
 *   OHCI reads and writes)                     (offset, value, size)
 *
 * An address the native layout leaves unmapped (it would fault there) stops the
 * run here too: xbox_wasm_fault does not return. That includes the module's own
 * memory above 0x84000000, which no guest pointer may reach.
 */
#ifndef XBOX_WASM_H
#define XBOX_WASM_H

#include <stdint.h>

#define XBOX_WASM_RAM_SIZE    0x04000000u   /* 64 MB, retail */
#define XBOX_WASM_MIRROR_TOP  0x74000000u   /* base + 28 mirrors */
#define XBOX_WASM_CONTIG      0x80000000u
#define XBOX_WASM_CONTIG_SIZE 0x04000000u
#define XBOX_WASM_TILED       0xF0000000u
#define XBOX_WASM_DEVICES     0xFD000000u   /* NV2A, MCPX, flash: device handling */
#define XBOX_WASM_NV2A_END    0xFE000000u
#define XBOX_WASM_MCPX        0xFE800000u
#define XBOX_WASM_FLASH_END   0xFF100000u

#ifdef __cplusplus
extern "C" {
#endif

/* Report an address the native layout does not map, and stop. */
__attribute__((noreturn)) void xbox_wasm_fault(uint32_t va);
/* Mirrors, the tiled aperture, the device apertures; faults otherwise. */
uintptr_t xbox_wasm_va_slow(uint32_t va);
/* The device apertures, from the rewritten loads and stores (va >= 0xFD000000).
 * Each decides as the native trap does: a trapped register goes to its model,
 * everything else is plain memory at its VA. */
uint64_t xbox_wasm_mmio_read(uint32_t va, int size);
void xbox_wasm_mmio_write(uint32_t va, uint64_t value, int size);

static inline uintptr_t xbox_wasm_va(uint32_t va)
{
    if (__builtin_expect(va < XBOX_WASM_RAM_SIZE
                         || va - XBOX_WASM_CONTIG < XBOX_WASM_CONTIG_SIZE, 1))
        return va;
    return xbox_wasm_va_slow(va);
}

#ifdef __cplusplus
}
#endif
#endif
