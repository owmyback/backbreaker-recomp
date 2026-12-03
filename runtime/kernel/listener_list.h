// The list of notification listeners xam keeps (`runtime/kernel/xam.cpp`, #223): the handles of the
// listeners the title made with `XamNotifyCreateListener`, which xam walks to deliver system
// notifications (`XN_*`) - the LIVE connection's state today, a sign-in change, and what a controller
// that appears later would need.
//
// Both ends of that list are guest code: `XamNotifyCreateListener` is an import, and closing a handle
// is an import. A closed handle stops resolving in the object table but stays in the list, so a title
// that makes a listener and closes it in a loop grows this host-side list once per call. Every place
// the list is touched drops the closed handles first, which keeps it at the listeners the title still
// holds. That bounds the list only: each create also leaves a `Listener`, a 0x20-byte guest header and
// an entry in the object table, and the table never frees an object, so a create/close loop still grows
// elsewhere. The rule is here rather than inline in xam.cpp so it can be tested without the game: the
// resolver comes in as an argument instead of being `kernel::objectFromHandle`.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

namespace kernel
{
    // Drop every handle `alive` does not recognise, and return how many went. The rest keep their
    // order. The list holds one number per listener - only the handle `XamNotifyCreateListener` returned
    // is ever added, and numbers are not reused (`g_nextHandle` counts up in steps of 4) - so the same
    // handle never appears twice, and a listener kept alive by a duplicated handle still drops out once
    // the handle in the list is closed.
    inline size_t pruneListenerHandles(std::vector<uint32_t>& handles, const std::function<bool(uint32_t)>& alive)
    {
        const size_t before = handles.size();
        std::erase_if(handles, [&](uint32_t h) { return !alive(h); });
        return before - handles.size();
    }
}
