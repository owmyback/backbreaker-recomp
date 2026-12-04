// Checks runtime/hid/user_slots.h, which controller is which user (#110): users follow SDL's order
// at start, the first controller to press a button becomes user 0 (the one signed in), once, and a
// controller keeps its user until it disconnects. No game files, no generated headers:
//   clang++ -std=c++20 -Wall -Wextra -O2 tests/user_slots_test.cpp -o build/user_slots_test
#include "../runtime/hid/user_slots.h"

#include <cstdio>
#include <vector>

using hid::UserSlots;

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

namespace
{
    struct Look { uint8_t gone, came; };
    Look look(UserSlots& s, std::vector<uint32_t> ids)
    {
        Look l{};
        s.update(ids.data(), int(ids.size()), l.gone, l.came);
        return l;
    }
    int press(UserSlots& s, int user)
    {
        bool pressing[UserSlots::kUsers] = {};
        pressing[user] = true;
        return s.firstPress(pressing);
    }
}

int main()
{
    {
        UserSlots s;
        Look l = look(s, {7, 9});
        check(s.id[0] == 7 && s.id[1] == 9 && l.came == 0b11 && !l.gone, "at start: SDL's order");
        l = look(s, {7, 9});
        check(!l.came && !l.gone, "no change, nothing to do");
        check(press(s, 1) == 1 && s.id[0] == 9 && s.id[1] == 7, "the second presses first: it is user 0, the first user 1");
        check(press(s, 0) == -1 && press(s, 1) == -1 && s.id[0] == 9, "once only: later presses change nothing");
        l = look(s, {7, 9});
        check(!l.came && !l.gone && s.id[0] == 9 && s.id[1] == 7, "SDL's order doesn't undo it");
    }
    {
        UserSlots s;
        look(s, {7, 9});
        check(press(s, 0) == -1 && s.settled && s.id[0] == 7, "the first presses first: nothing moves, settled");
    }
    {
        UserSlots s;
        look(s, {7, 9, 11});
        bool none[UserSlots::kUsers] = {};
        check(s.firstPress(none) == -1 && !s.settled, "nothing pressed: not settled");
        bool two[UserSlots::kUsers] = {false, true, true, false};
        check(s.firstPress(two) == 1 && s.id[0] == 9 && s.id[1] == 7 && s.id[2] == 11, "two at once: the lower user wins");
    }
    {
        UserSlots s;
        look(s, {7, 9});
        press(s, 1);                       // 9 is user 0, 7 user 1
        Look l = look(s, {7});
        check(l.gone == 0b01 && s.id[0] == 0 && s.id[1] == 7, "user 0's controller leaves: user 0 is free, the other keeps user 1");
        l = look(s, {7, 12});
        check(l.came == 0b01 && s.id[0] == 12 && s.id[1] == 7, "a controller that comes takes the lowest free user");
        l = look(s, {12});
        l = look(s, {12, 7, 13});
        check(s.id[1] == 7 && s.id[2] == 13, "one back with another: the lowest free users, in SDL's order");
    }
    {
        UserSlots s;
        look(s, {1, 2, 3, 4, 5});
        check(s.id[3] == 4 && !s.has(5), "a fifth controller waits");
        look(s, {1, 3, 4, 5});
        check(s.id[1] == 5, "and takes the user a controller leaves");
    }
    {
        UserSlots s;
        look(s, {});
        bool any[UserSlots::kUsers] = {true, true, true, true};
        check(s.firstPress(any) == -1 && !s.settled, "no controllers: a press from none settles nothing");
        look(s, {0});
        check(s.id[0] == 0, "an id of 0 (SDL's none) is never taken");
    }

    printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
