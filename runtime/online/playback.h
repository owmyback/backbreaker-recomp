#pragma once
// The joining game's playback of the host's frames (#223): how far behind the host it plays, logged
// during a match, and its catch-up rule (runtime/online/playback.cpp).

namespace online::playback
{
    // --online-catch-up 0: the game's own rule, which keeps the joining game up to two frames behind
    // the host for the rest of a match after a hiccup. On by default: two steps whenever two or
    // three of the host's frames wait. Before the first match.
    void setCatchUp(bool on);
}
