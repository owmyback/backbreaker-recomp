#pragma once
// Guest paths stay inside the host folder their mount stands for (#112).
//
// A guest path is a device prefix ("\Device\Cdrom0", or a name such as "game:" that stands for one)
// and the rest, and the rest is walked from the mount's host folder one component at a time. Left
// to the host's own rules, a component can lead out of that folder: ".." on every system, and on
// Windows a drive name ("D:"), a data stream ("file:stream"), a device ("NUL", "COM1") or a name
// Windows quietly changes ("save." is "save"). The game never does any of this. A hijacked guest
// would, to create or overwrite files anywhere the player can, through the writable mounts.
//
// So the rest of a path is split here by rules of its own, the same on every system:
// - "." and empty components are dropped; ".." steps back and stops at the mount's root, as "/.."
//   does on a real file system. Xenia does the same before it looks a guest path up:
//   VirtualFileSystem::ResolvePath (src/xenia/vfs/virtual_file_system.cc, xenia-canary) first
//   canonicalizes the path, and canonicalize_path (src/xenia/base/utf8.cc) erases each "." and
//   each ".." together with the component before it, keeps a device name ("game:") in front of a
//   "..", and drops a ".." that has nothing before it without an error;
// - any other component has to be a name the console's own file system could hold and that means
//   one file or folder to every host (validComponent), or the whole path is refused.
// And once walked, the host path has to lie inside the mount's folder with links followed
// (inside): a link in a mount that leads out of it is not followed.
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace kernel::guest_path
{
    // A name for one file or folder directly under a host folder, on any host:
    // - not empty, not "." or "..", at most 255 bytes;
    // - no separator, no control character, none of < > : " | ? * (the colon is what makes a drive
    //   name or a data stream on Windows; FATX, the console's file system, allows none of these);
    // - no dot or space at its end (Windows drops them, so two names would be one file);
    // - not a Windows device name: CON, PRN, AUX, NUL, COM1-COM9, LPT1-LPT9, alone or before a dot.
    inline bool validComponent(std::string_view name)
    {
        if (name.empty() || name.size() > 255 || name == "." || name == "..")
            return false;
        for (unsigned char c : name)
            if (c < 0x20 || c == 0x7F || c == '/' || c == '\\' || c == '<' || c == '>' || c == ':' || c == '"' || c == '|' || c == '?' || c == '*')
                return false;
        if (name.back() == '.' || name.back() == ' ')
            return false;
        // The part before the first dot, without trailing spaces, as Windows compares it
        std::string_view stem = name.substr(0, name.find('.'));
        while (!stem.empty() && stem.back() == ' ') stem.remove_suffix(1);
        auto is = [&](std::string_view word) {
            if (stem.size() != word.size()) return false;
            for (size_t i = 0; i < word.size(); i++)
                if ((stem[i] | 0x20) != word[i]) return false; // word is lower case letters and digits
            return true;
        };
        if (is("con") || is("prn") || is("aux") || is("nul"))
            return false;
        if (stem.size() == 4 && stem[3] >= '1' && stem[3] <= '9' && (is(std::string("com") + stem[3]) || is(std::string("lpt") + stem[3])))
            return false;
        return true;
    }

    // The components of the rest of a guest path (what follows its mount's prefix), separated by
    // "\" or "/". False if one of them can't be used (validComponent); `out` is then not a path.
    inline bool components(std::string_view rest, std::vector<std::string>& out)
    {
        out.clear();
        size_t i = 0;
        while (i <= rest.size())
        {
            size_t j = rest.find_first_of("\\/", i);
            if (j == std::string_view::npos) j = rest.size();
            std::string_view comp = rest.substr(i, j - i);
            i = j + 1;
            if (comp.empty() || comp == ".")
                continue;
            if (comp == "..")
            {
                if (!out.empty()) out.pop_back(); // at the root it stays at the root
                continue;
            }
            if (!validComponent(comp))
                return false;
            out.emplace_back(comp);
        }
        return true;
    }

    // Whether `path` is `root` or lies inside it once both are made canonical: links followed as
    // far as the path exists, the rest taken as written. False as well when either can't be
    // resolved. A check before the file is opened, not a lock: it guards against links that are
    // there, and a guest has no call that makes one.
    inline bool inside(const std::filesystem::path& root, const std::filesystem::path& path)
    {
        namespace fs = std::filesystem;
        std::error_code ec;
        const fs::path r = fs::weakly_canonical(root, ec);
        if (ec) return false;
        const fs::path p = fs::weakly_canonical(path, ec);
        if (ec) return false;
        auto ri = r.begin(), pi = p.begin();
        for (; ri != r.end(); ++ri, ++pi)
        {
            if (ri->empty()) break; // a trailing separator on the root
            if (pi == p.end() || *pi != *ri) return false;
        }
        return true;
    }
}
