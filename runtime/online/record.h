#pragma once
// online_record=1, or --online-record: every match datagram from the other player, as the
// runtime received it, written to a file in the logs folder, whether the game was handed it or
// the checks dropped it (packet_check.h), and which side of the match the game was. A test match
// between two people then comes back as data: the checks as they are now are run over all of it
// afterwards (tests/fuzz/datagram_check_test.cpp), and it can seed the fuzzing (#214). The format
// is in docs/testing.md ("A match's datagrams"). The file holds the match as the game saw it,
// both players' names among it: it is the player's, and stays on their computer unless they
// send it. On Linux the file is readable by its owner only; on Windows the logs folder is in the
// player's own profile (%LOCALAPPDATA%), which other users can't read. Linux and Windows alike.
#include <cstddef>
#include <cstdint>
#include <string>

#include "packet_check.h"

namespace online::record
{
    // Starts a recording in `folder` (the working folder if empty): a new file named by the
    // time (UTC). False, with a warning, if it can't be made.
    bool start(const std::string& folder, const uint8_t game[16]);
    // WSARecvFrom: a datagram from `peer` (its virtual address) as it came, whether the game was
    // handed it (false: the checks dropped it, packet_check.h) and which side of the match the
    // game was
    void datagram(uint32_t peer, const uint8_t* data, size_t size, bool given, Side side);
    // Writes out what is buffered and closes the file. Every way the process ends calls it, a
    // crash's too, so it never waits: if a record is being written right then, it does nothing.
    void stop();
}
