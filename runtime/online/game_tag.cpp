#include "game_tag.h"
#include "crypto.h"

#include <cstring>
#include <fstream>
#include <iterator>

namespace online
{
namespace
{
    constexpr char kExecutableLabel[] = "bb-online game executable";
    constexpr char kArchiveLabel[] = "bb-online game update archive";

    bool readFile(const std::string& path, std::vector<uint8_t>& out)
    {
        std::ifstream f(path, std::ios::binary);
        if (!f) return false;
        out.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
        return !f.bad();
    }
}

bool gameTag(uint8_t out[kGameTagSize], const std::string& executable, const std::vector<std::string>& archive)
{
    // Each file is hashed by itself first, so that where one file ends and the next begins can't
    // be moved without changing the tag
    std::vector<uint8_t> file, labelled(kExecutableLabel, kExecutableLabel + sizeof kExecutableLabel - 1);
    uint8_t h[64];
    if (!readFile(executable, file)) return false;
    crypto::hash(h, file.data(), file.size());
    labelled.insert(labelled.end(), h, h + sizeof h);
    crypto::hashShort(out, 8, labelled.data(), labelled.size());

    labelled.assign(kArchiveLabel, kArchiveLabel + sizeof kArchiveLabel - 1);
    for (const std::string& path : archive)
    {
        if (!readFile(path, file)) return false;
        crypto::hash(h, file.data(), file.size());
        labelled.insert(labelled.end(), h, h + sizeof h);
    }
    crypto::hashShort(out + 8, 8, labelled.data(), labelled.size());
    return true;
}

const char* gameTagDifference(const uint8_t mine[kGameTagSize], const uint8_t theirs[kGameTagSize])
{
    const bool executable = std::memcmp(mine, theirs, 8) != 0, archive = std::memcmp(mine + 8, theirs + 8, 8) != 0;
    return executable && archive ? "the game's executable and the update's archive"
           : executable ? "the game's executable" : archive ? "the update's archive" : nullptr;
}
}
