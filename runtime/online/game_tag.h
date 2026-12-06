#pragma once
// Which game this is, for online play (docs/multiplayer.md, "Compatibility check"): two games
// whose executables or update archives differ would not read each other's packets or call the
// same plays, so the session service never shows one the other's sessions.
//
// 16 bytes: 8 from the executable as it is loaded, 8 from the update's archive. The two halves
// are kept apart so that a refusal can say which part differs. It is a check between honest
// games, not a proof: a changed game can send any tag it likes, and what a game does with
// another's packets is guarded elsewhere.
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace online
{
    constexpr size_t kGameTagSize = 16;

    // False when a file can't be read. `archive` is the update archive's files, in a fixed order.
    bool gameTag(uint8_t out[kGameTagSize], const std::string& executable, const std::vector<std::string>& archive);
    // What differs between two tags, as words for a message; null when they are the same
    const char* gameTagDifference(const uint8_t mine[kGameTagSize], const uint8_t theirs[kGameTagSize]);
}
