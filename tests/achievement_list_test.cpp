// Checks runtime/kernel/achievement_list.h: the player's achievements list, all 29 at the title's own
// gamerscore (the online ones included since 2026-12-05), and what they come to in RecompLauncher's
// points (#178). No game files: the lists here are built from the header's own table. Build:
//   clang++ -std=c++20 -Wall -Wextra -O2 tests/achievement_list_test.cpp -o build/achievement_list_test
#include "../runtime/kernel/achievement_list.h"

#include <cstdio>
#include <set>
#include <string>
#include <vector>

using namespace kernel;
using namespace kernel::achievement_list;

static int failures = 0, checks = 0;

static void expect(bool ok, const std::string& what)
{
    checks++;
    if (!ok)
    {
        failures++;
        printf("FAIL %s\n", what.c_str());
    }
}

// The title's list as the table describes it, in the table's order
static std::vector<spa::Achievement> titleList()
{
    std::vector<spa::Achievement> list;
    for (const Entry& e : kEntries)
    {
        spa::Achievement a;
        a.id = e.id;
        a.gamerscore = e.title;
        a.label = "achievement " + std::to_string(e.id);
        a.imageId = 100 + e.id;
        list.push_back(a);
    }
    return list;
}

static uint32_t total(const std::vector<spa::Achievement>& list)
{
    uint32_t g = 0;
    for (auto& a : list) g += a.gamerscore;
    return g;
}

int main()
{
    // 1. The table itself: the title's 1000 G, every achievement shown at its own gamerscore
    {
        uint32_t title = 0;
        std::set<uint16_t> ids;
        bool own = true;
        for (const Entry& e : kEntries)
        {
            title += e.title;
            ids.insert(e.id);
            if (e.shown != e.title) own = false;
        }
        expect(ids.size() == 29 && std::size(kEntries) == 29, "29 achievements, every id once");
        expect(title == 1000, "the title's list is 1000 G (" + std::to_string(title) + ")");
        expect(own, "every achievement is shown at the title's own gamerscore");
        expect(ids.count(31) && ids.count(32) && ids.count(33), "the three online achievements are in the table");
    }

    // 2. The title's list is the player's, online ones included
    {
        auto list = titleList();
        expect(matches(kTitleId, list), "the title's list matches");
        auto shown = playerList(kTitleId, list);
        expect(shown.size() == 29, "29 in the player's list");
        expect(total(shown) == 1000, "1000 G in the player's list");
        bool kept = shown.size() == list.size();
        for (size_t i = 0; kept && i < shown.size(); i++)
            kept = shown[i].id == list[i].id && shown[i].gamerscore == list[i].gamerscore && shown[i].label == list[i].label &&
                   shown[i].imageId == list[i].imageId;
        expect(kept, "ids, gamerscore, texts, images and order are the title's");
        size_t online = 0;
        for (auto& a : shown)
            if (a.id == 31 || a.id == 32 || a.id == 33) online++;
        expect(online == 3, "the three online achievements are in the player's list");
    }

    // 3. Anything else is shown as the title has it
    {
        auto list = titleList();
        expect(playerList(0x4D530001, list).size() == list.size(), "another title: its own list");
        expect(total(playerList(0x4D530001, list)) == 1000, "another title: its own gamerscore");

        auto changed = list;
        changed[0].gamerscore = 50;
        expect(!matches(kTitleId, changed), "a different gamerscore doesn't match");
        expect(playerList(kTitleId, changed).size() == list.size(), "a different gamerscore: the title's own list");

        auto shorter = list;
        shorter.pop_back();
        expect(!matches(kTitleId, shorter), "a missing achievement doesn't match");

        auto twice = list;
        twice[1] = twice[0];
        expect(!matches(kTitleId, twice), "an id twice doesn't match");

        auto extra = list;
        extra.back().id = 40;
        expect(!matches(kTitleId, extra), "an id the table doesn't have doesn't match");

        expect(playerList(kTitleId, {}).empty(), "no achievements: none");
    }

    // RecompLauncher's points (#178): the launcher is sent all 29 at the title's own gamerscore, and
    // the total it makes of them is the 515 the header expects (445 without the online ones)
    {
        expect(launcherPoints(0) == 5 && launcherPoints(10) == 5, "up to 10 G: 5 points");
        expect(launcherPoints(11) == 10 && launcherPoints(30) == 10, "up to 30 G: 10 points");
        expect(launcherPoints(31) == 25 && launcherPoints(75) == 25, "up to 75 G: 25 points");
        expect(launcherPoints(76) == 50 && launcherPoints(200) == 50, "more: 50 points");
        uint32_t all = 0, offline = 0;
        for (const Entry& e : kEntries)
        {
            all += launcherPoints(e.shown);
            if (e.id < 31) offline += launcherPoints(e.shown);
        }
        expect(all == kLauncherPointsTotal && all == 515, "all 29: 515 points, got " + std::to_string(all));
        expect(offline == 445, "the 26 that can be earned offline: 445 points, got " + std::to_string(offline));
    }

    printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
