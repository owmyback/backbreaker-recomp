// Checks runtime/kernel/listener_list.h, the rule behind the notification-listener list xam keeps
// (#223): a listener the title closed leaves the list, the ones it still holds stay in order, and a
// title that makes and closes listeners in a loop cannot grow the list. No game files, no generated
// headers:
//   clang++ -std=c++20 -Wall -Wextra -O2 tests/listener_list_test.cpp -o build/listener_list_test
#include "../runtime/kernel/listener_list.h"

#include <algorithm>
#include <cstdio>
#include <set>
#include <vector>

using kernel::pruneListenerHandles;

static int failures = 0, checks = 0;

static void check(bool ok, const char* what)
{
    checks++;
    if (!ok)
    {
        failures++;
        printf("FAIL %s\n", what);
    }
}

int main()
{
    // The object table, as xam sees it: a handle resolves while the title holds it, and stops
    // resolving when the title closes it (kernel::closeHandle erases it from the table).
    std::set<uint32_t> open;
    auto alive = [&](uint32_t h) { return open.count(h) != 0; };

    // One closed listener among open ones.
    std::vector<uint32_t> list{0x100, 0x104, 0x108};
    open = {0x100, 0x108};
    check(pruneListenerHandles(list, alive) == 1, "one closed listener is named");
    check(list == std::vector<uint32_t>{0x100, 0x108}, "the open ones stay, in order");

    // Nothing to do, twice over: an empty list, and one where everything is still open.
    std::vector<uint32_t> empty;
    check(pruneListenerHandles(empty, alive) == 0, "an empty list changes nothing");
    check(pruneListenerHandles(list, alive) == 0, "an all-open list changes nothing");
    check(list == std::vector<uint32_t>{0x100, 0x108}, "and keeps both entries");

    // Everything closed.
    open = {};
    check(pruneListenerHandles(list, alive) == 2, "all closed: both go");
    check(list.empty(), "and the list comes out empty");

    // A listener the title duplicated a handle for: NtDuplicateObject makes a second number for the
    // same object, but only the handle XamNotifyCreateListener returned is ever in xam's list, and
    // closing that one stops it resolving even though the Listener stays alive - the object table never
    // frees objects. So the entry goes and the listener stops being notified: the rule asks about the
    // handle, not about the object behind it. That one number per listener also means the list can never
    // hold the same handle twice, since kernel::g_nextHandle only counts up in steps of 4 and a closed
    // number is never handed out again.
    list = {0x100};
    open = {}; // 0x100 closed; the listener lives on under the duplicated 0x104, which is not in the list
    check(pruneListenerHandles(list, alive) == 1, "a closed handle goes even while its listener stays alive");
    check(list.empty(), "and that listener is notified no more");

    // Handle 0 and handle numbers near the top of the range: xam never makes them, but the rule must
    // not treat them specially. All closed, so all go.
    list = {0, 0xFFFFFFFF, 0x80000000};
    check(pruneListenerHandles(list, alive) == 3, "handle 0 and the high handles are pruned like any other");
    open = {0, 0xFFFFFFFF};
    list = {0, 0xFFFFFFFF, 0x80000000};
    check(pruneListenerHandles(list, alive) == 1, "and they are kept like any other while open");
    check(list == std::vector<uint32_t>{0, 0xFFFFFFFF}, "still in order");

    // The case the rule exists for: a title that makes a listener, notifies through it and closes it,
    // over and over, with the list touched at both ends of that loop (the create, then a notification).
    list.clear();
    size_t longest = 0, pruned = 0;
    for (int round = 0; round < 10000; round++)
    {
        const uint32_t handle = 0x100 + 4 * round;
        // XamNotifyCreateListener: prune, then add the new handle.
        pruned += pruneListenerHandles(list, alive);
        list.push_back(handle);
        open = {handle}; // the title holds only the newest listener
        longest = std::max(longest, list.size());
        // kernel::notify(): prune, then walk a copy of what is left.
        pruned += pruneListenerHandles(list, alive);
        open.clear(); // ...and the title closes it before the next round
    }
    check(longest == 1, "the list never grows past the listeners the title still holds");
    check(pruned == 9999, "and every closed listener was accounted for once");
    check(list.size() == 1, "one entry is left: the newest listener, still open");
    pruned += pruneListenerHandles(list, alive);
    check(list.empty() && pruned == 10000, "a last prune empties it once that one closes too");

    printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
