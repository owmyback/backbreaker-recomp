#pragma once
// What the game holds of a machine in a session: an XNADDR, made from the machine's virtual
// address and nothing else (online.h). Shared by the session calls (kernel/xsession.cpp) and the
// address calls (kernel/xnet.cpp).
#include "online.h"
#include "../memory.h"

namespace online
{
    constexpr uint16_t kGamePort = 1000; // the port of the game's one socket, on every machine
    constexpr uint32_t kXnAddrSize = 36;

    // A virtual address is 10.x.y.z with x.y.z not all zero: nothing else is ever a peer
    inline bool isVirtual(uint32_t address) { return (address >> 24) == 10 && (address & 0xFFFFFF) != 0; }

    inline uint64_t machineId(uint32_t address) { return 0xFA00000000000000ull | address; }

    // XNADDR { in_addr ina; in_addr inaOnline; u16 wPortOnline; u8 abEnet[6]; u8 abOnline[20] },
    // abOnline being { in_addr gateway; u32 spi; u64 machine id; u8 platform; u8 reserved[3] } (the
    // netplay fork of Xenia's xnet.h). False when the structure isn't guest memory.
    inline bool writeXnAddr(uint32_t guest, uint32_t address)
    {
        uint8_t x[kXnAddrSize] = {};
        const auto be32 = [&](size_t at, uint32_t v) { x[at] = uint8_t(v >> 24); x[at + 1] = uint8_t(v >> 16); x[at + 2] = uint8_t(v >> 8); x[at + 3] = uint8_t(v); };
        be32(0, address);
        be32(4, address);
        x[8] = uint8_t(kGamePort >> 8);
        x[9] = uint8_t(kGamePort);
        x[10] = 0x02; // a locally administered MAC address, from the virtual address
        x[11] = 0xBB;
        be32(12, address);
        be32(24, uint32_t(machineId(address) >> 32));
        be32(28, uint32_t(machineId(address)));
        return mem::copyIn(guest, x, sizeof x);
    }

    // The virtual address in an XNADDR the game passes, or 0 when it isn't one
    inline uint32_t xnAddrPeer(uint32_t guest)
    {
        uint8_t x[kXnAddrSize];
        if (!mem::copyOut(x, guest, sizeof x)) return 0;
        const uint32_t address = get32(x + 4);
        return isVirtual(address) ? address : 0;
    }
}
