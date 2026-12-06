#pragma once
// --fuzz-capture: a copy of the running game for fuzzing the code online play reaches (#214;
// capture_format.h, tests/fuzz, docs/testing.md). Only in an online test build of Title Update 2
// on Linux (BB_ONLINE): a release has none, and elsewhere arm() says so and does nothing.
#include <cstddef>
#include <cstdint>
#include <string>

struct PPCContext;

namespace online::capture
{
    // "FILE" or "FILE@SECONDS": FILE is written at the game's first online update SECONDS (default
    // 0) after this, once a datagram has come from the other player; the datagrams the game is
    // given after that go to FILE.seeds/, the fuzzer's first inputs. A capture holds the game's
    // memory, both players' names among it: it stays on this machine.
    bool arm(const std::string& spec);
    // WSARecvFrom: a datagram the game is given, from `peer` (its virtual address)
    void received(uint32_t peer, const uint8_t* data, size_t size);
    // The game's online update (sub_822FDBA8) is about to run, with these registers: the capture
    // is written now if it is due (peer_guards.cpp hooks that function and calls this first)
    void beforeUpdate(PPCContext& ctx);
}
