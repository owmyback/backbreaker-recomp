// The online name: what other players see of this game (the gamertag, XamUserGetName). The game
// asks for it at the first online start, in the overlay's text-entry panel, the one friend codes
// are typed in: it works with a controller alone. Until a name is chosen, other players see
// "Player" and four digits made from the XUID (online/client.cpp), the name the service also
// shows in place of a hidden one. At the menus the player changes it with View held and X pressed
// (F3 on a keyboard). A name the service takes is written to settings.ini (online_name); one it
// refuses (its names word list) gets the panel again, saying so.
//
// A change of name is a new handshake under it (online::rename): the service checks a name only
// when a game connects. That ends the old connection, and with it any session the game was in, so
// the name changes only outside one.
#include "kernel.h"
#include "spa.h"
#include "../frame_rate.h"
#include "../log.h"
#include "../online/online.h"

#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>

namespace kernel
{
    namespace
    {
        std::mutex g_lock;
        std::function<bool(const std::string&)> g_save; // a name the service took goes there (settings.ini), or nowhere
        std::atomic<bool> g_busy{ false };              // the panel is asked for or open, or a change is on its way
        // The panel asks again after an answer that can't be a name, saying why. The same answer
        // twice ends it with that said in a notice: --keyboard-text gives the same one every time.
        std::u16string g_last, g_again; // the latest answer; the one the panel was asked again for
        std::string g_againWhy;

        void ask(bool first, std::string why);

        void askAgain(bool first, const std::string& why)
        {
            {
                std::lock_guard guard(g_lock);
                g_again = g_last;
                g_againWhy = why;
            }
            ask(first, why);
        }

        void finished()
        {
            std::lock_guard guard(g_lock);
            g_last.clear();
            g_again.clear();
            g_againWhy.clear();
            g_busy = false;
        }

        // What the player typed, as a name: printable ASCII without the spaces at either end.
        // False when it holds anything else (an accent, an emoji): other games show only ASCII.
        bool asName(const std::u16string& text, std::string& out)
        {
            out.clear();
            for (char16_t c : text)
            {
                if (c < 0x20 || c >= 0x7F) return false;
                out += char(c);
            }
            while (!out.empty() && out.back() == ' ') out.pop_back();
            while (!out.empty() && out.front() == ' ') out.erase(out.begin());
            return true;
        }

        // The service's answer to a new name (online::rename), on the network thread
        void renamed(const std::string& name, uint8_t status, bool first)
        {
            if (status == 0)
            {
                std::function<bool(const std::string&)> save;
                {
                    std::lock_guard guard(g_lock);
                    save = g_save;
                }
                finished();
                // online::name(): a name the moderators hide stays hidden, whatever it is
                if (save && !save(name))
                    postNotice({ "YOUR ONLINE NAME", "Other players see you as " + online::name() + ". It could not be saved in "
                                                     "settings.ini: the game asks again at its next start.", {} });
                else
                    postNotice({ "YOUR ONLINE NAME", "Other players see you as " + online::name() + ".", {} });
                return;
            }
            if (status == online::kNameNotTaken)
            {
                askAgain(first, "\"" + name + "\" isn't allowed. Choose another name.");
                return;
            }
            finished();
            postNotice({ "NAME NOT CHANGED", (status == online::kNoAnswer ? "The session service did not answer. "
                                                                           : "The session service refused the game. ") +
                                                 std::string("Other players see you as ") + online::name() + ".", {} });
        }

        // The panel's answer, on the thread that draws the window
        void answered(bool accepted, const std::u16string& text, bool first)
        {
            std::string name;
            const bool ascii = asName(text, name);
            if (accepted)
            {
                std::string why;
                {
                    std::lock_guard guard(g_lock);
                    if (!g_again.empty() && text == g_again) why = g_againWhy;
                    g_last = text;
                }
                if (!why.empty())
                {
                    finished();
                    info("[online] the online name was not changed: the same answer again");
                    postNotice({ "NAME NOT CHANGED", why.substr(0, why.find(" Choose")) + " Other players see you as " + online::name() + ".", {} });
                    return;
                }
            }
            if (!accepted || (ascii && name.empty()))
            {
                finished();
                info("[online] no online name chosen: the player cancelled");
                if (!online::nameChosen())
                    postNotice({ "NO NAME CHOSEN", "Other players see you as " + online::name() +
                                                   ". At the menus, View + X (F3 on a keyboard) chooses a name.", {} });
                return;
            }
            if (!ascii)
            {
                askAgain(first, "Only letters without accents, digits, spaces and the signs on a keyboard.");
                return;
            }
            if (online::nameChosen() && name == online::name())
            {
                finished();
                return;
            }
            if (frame_rate::inOnlineSession())
            {
                // A session began while the panel was open (an invitation): a new connection now would end it
                finished();
                postNotice({ "NAME NOT CHANGED", "Your name can be changed at the menus, outside a match lobby.", {} });
                return;
            }
            if (!online::rename(name, [name, first](uint8_t status) { renamed(name, status, first); }))
            {
                finished();
                postNotice({ "NAME NOT CHANGED", "Not connected to the session service.", {} });
            }
        }

        // The panel, once the window is up and it is free: tried for a few minutes, on a thread of
        // its own (this may be the network thread, or the one that draws the window)
        void ask(bool first, std::string why)
        {
            std::thread([first, why] {
                for (int tries = 0; tries < 600; tries++)
                {
                    TextEntryRequest request;
                    request.title = first ? u"CHOOSE YOUR ONLINE NAME" : u"CHANGE YOUR ONLINE NAME";
                    request.description = spa::toUtf16(
                        (why.empty() ? "" : why + " ") +
                        (first ? "Other players see this name: up to 15 letters, digits, spaces and signs. Change it later at the menus "
                                 "with View + X (F3 on a keyboard)."
                               : "Other players see this name: up to 15 letters, digits, spaces and signs."));
                    if (online::nameChosen()) request.text = spa::toUtf16(online::name());
                    request.maxLength = online::kMaxName;
                    if (canJoinByCode() && askText(std::move(request), [first](bool accepted, const std::u16string& text) {
                            answered(accepted, text, first);
                        }))
                    {
                        info("[online] asking for the online name");
                        return;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(500));
                }
                finished();
                info("[online] the online name was not asked for: no window to ask in, or a match was being played");
            }).detach();
        }
    }

    void startOnlineName(std::function<bool(const std::string&)> save)
    {
        {
            std::lock_guard guard(g_lock);
            g_save = std::move(save);
        }
        if (online::nameChosen() || g_busy.exchange(true)) return;
        const std::string refused = online::refusedName();
        info("[online] %s: the player is asked for one once the window is up", refused.empty() ? "no online name chosen yet"
                                                                                                : "the session service does not take the name in the settings");
        ask(true, refused.empty() ? "" : "The name in your settings isn't allowed.");
    }

    bool canChangeOnlineName() { return canJoinByCode() && !frame_rate::inOnlineSession() && !g_busy.load(); }

    void askOnlineName()
    {
        if (!canJoinByCode() || g_busy.load()) return;
        if (frame_rate::inOnlineSession())
        {
            postNotice({ "YOUR ONLINE NAME", "Your name can be changed at the menus, outside a match lobby.", {} });
            return;
        }
        if (g_busy.exchange(true)) return;
        ask(!online::nameChosen(), "");
    }
}
