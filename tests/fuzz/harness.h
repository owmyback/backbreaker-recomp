#pragma once
// A harness that calls the game's recompiled functions directly, with made-up input (#214).
// No window, audio, GPU or guest threads: guest memory, the game's image, the indirect call table
// and a guest stack, and nothing else. A run's input goes into a buffer that ends where an
// inaccessible page begins, so reading or writing past it stops the run there.
#include <ppc_context.h>

#include <cstddef>
#include <cstdint>

namespace fuzz
{
    // Once per process: guest memory, the image (BB_FUZZ_IMAGE, or the extracted Title Update 2
    // default.pe under BB_FUZZ_DATA / game/), the call table, the stack. Exits with a message if
    // the image is missing: the harness runs only where the game's files are.
    void setUp();

    // Before each run: the image's writable sections as they were after setUp, the stack and the
    // buffers cleared, a fresh context with r1 on the stack.
    PPCContext& reset();

    // A fresh context (registers cleared, r1 at the top of the stack) for a second call in the same
    // run: memory stays as the first call left it
    PPCContext& context();

    // A guest buffer of `size` bytes that ends at a page boundary with an inaccessible page after
    // it (and one before the page it starts in). `slot` picks one of a few fixed places, so two
    // buffers of one run don't overlap. Its bytes are zero.
    uint32_t guardedBuffer(int slot, size_t size);

    // The heap the harness gives the game (game_heap.cpp puts it in place of the game's own and
    // zlib's allocators). A block is 16-byte aligned and the last bytes of its own run of pages, with
    // an inaccessible page after it; the few bytes between its end and the page's (the alignment's)
    // hold a pattern that is checked when it is freed and at the next reset. A freed block's pages
    // become inaccessible. Freeing what no allocation returned, or freeing twice, is a finding. Blocks
    // made during setUp are kept and their bytes restored before each run; the others go at reset.
    // 0 when out of room (or asked for nothing).
    uint32_t heapAlloc(uint64_t size);
    void heapFree(uint32_t block);

    // Guest memory, big-endian, as the game sees it
    void put(uint32_t guest, const void* data, size_t size);
    void put8(uint32_t guest, uint8_t value);
    void put16(uint32_t guest, uint16_t value);
    void put32(uint32_t guest, uint32_t value);
    uint32_t get32(uint32_t guest);
    void get(uint32_t guest, void* out, size_t size);

    // Calls the game. False when it stopped itself the way it does on input it won't take: a store
    // to guest address 0 (li r11,-1; stw r11,0(0)). For the fuzzer that is an answer, not a fault;
    // any other fault is left to crash.
    bool call(PPCFunc* fn, PPCContext& ctx);

    // A finding: what went wrong, then abort() (the fuzzer keeps the input)
    [[noreturn]] void finding(const char* what, ...);
}
