#pragma once
// The achievements list the player sees (the overlay and --achievements) and RecompLauncher gets
// (#178): all 29 of the title's, at the title's own gamerscore (1000 G), since online play is in
// the game (roadmap phase 12; the maintainer's decision of 2026-12-05). The game itself was never
// changed: XAM's enumerator and the unlocks it reports use the title's list, as on the console.
// Header-only so tests/achievement_list_test.cpp can check it without game files.
//
// From 2026-11-19 to 2026-12-05 the list left out the three online ones, which couldn't be earned
// then: Online, On form (31, 80 G), Head to Head (32, 20 G) and Create and Dominate (33, 20 G), and
// showed the other 26 (880 G) rescaled to 1000 G. The game awards the three in its own match code
// (TU2: sub_821620D8 at the end of an Exhibition won online gives 32 and counts toward 31's 20 wins,
// a counter the game keeps in its save; sub_82161E78 gives 33 for a custom team online).
//
// The table is checked against the title's list when it loads: for another title, or a list that
// isn't the one it was made for, the title's own list is shown all the same, and the log says so.
// RecompLauncher turns gamerscore into its own points (launcherPoints below): the 29 come to 515.
// The maintainer had set a game's total at no more than 500 on 2026-11-30 (445 without the online
// ones); with them it is 515, which they accepted on 2026-12-05.
#include "spa.h"

#include <cstdint>
#include <iterator>
#include <vector>

namespace kernel::achievement_list
{
    constexpr uint32_t kTitleId = 0x464F07DA;

    struct Entry
    {
        uint16_t id;
        uint16_t title; // its gamerscore in the title's list
        uint16_t shown; // in the player's list; 0: left out
    };

    constexpr Entry kEntries[] = {
        { 1, 40, 40 },  { 2, 10, 10 },   { 3, 20, 20 },   { 4, 30, 30 },  { 5, 10, 10 },  { 6, 10, 10 },
        { 7, 20, 20 },  { 8, 10, 10 },   { 9, 20, 20 },   { 10, 10, 10 }, { 11, 20, 20 }, { 12, 10, 10 },
        { 15, 30, 30 }, { 16, 20, 20 },  { 17, 30, 30 },  { 18, 10, 10 }, { 19, 80, 80 }, { 20, 60, 60 },
        { 21, 40, 40 }, { 22, 80, 80 },  { 23, 100, 100 }, { 24, 60, 60 }, { 25, 90, 90 }, { 26, 20, 20 },
        { 27, 20, 20 }, { 29, 30, 30 },
        { 31, 80, 80 }, { 32, 20, 20 },  { 33, 20, 20 }, // online
    };

    // What RecompLauncher makes of an Xbox 360 achievement's gamerscore (its Recomp Achievements
    // README, "Points"): up to 10 G is 5 points, up to 30 G is 10, up to 75 G is 25, more is 50.
    // Here to check the list's total, and for the log: the launcher does the sum.
    constexpr uint32_t kLauncherPointsTotal = 515;
    constexpr uint32_t launcherPoints(uint32_t gamerscore)
    {
        return gamerscore <= 10 ? 5 : gamerscore <= 30 ? 10 : gamerscore <= 75 ? 25 : 50;
    }

    inline const Entry* find(uint16_t id)
    {
        for (const Entry& e : kEntries)
            if (e.id == id) return &e;
        return nullptr;
    }

    // Whether the table is for this list: the title, and the same achievements with the gamerscore
    // the table expects, no more and no fewer.
    inline bool matches(uint32_t titleId, const std::vector<spa::Achievement>& list)
    {
        if (titleId != kTitleId || list.size() != std::size(kEntries)) return false;
        for (size_t i = 0; i < list.size(); i++)
        {
            const Entry* e = find(list[i].id);
            if (!e || e->title != list[i].gamerscore) return false;
            for (size_t j = 0; j < i; j++)
                if (list[j].id == list[i].id) return false;
        }
        return true;
    }

    // The list as the player sees it: the achievements shown, in the title's order, with their
    // gamerscore. Anything else gets the title's own list.
    inline std::vector<spa::Achievement> playerList(uint32_t titleId, const std::vector<spa::Achievement>& list)
    {
        if (!matches(titleId, list)) return list;
        std::vector<spa::Achievement> out;
        for (const spa::Achievement& a : list)
            if (const Entry* e = find(a.id); e->shown)
            {
                out.push_back(a);
                out.back().gamerscore = e->shown;
            }
        return out;
    }
}
