// The windows a double-click shows on Linux when the game isn't installed yet (main.cpp): there is
// no terminal to read then, so the installer asks for the disc image, shows the install's progress
// and says how it went through the desktop's own dialog program, zenity (GNOME's; a Steam Deck has
// it too) or else kdialog (KDE's). They are programs of their own, so the installer links no
// toolkit. Windows has its console window for this instead (platform::pickDiscImage).
#pragma once
#ifndef _WIN32
#include <string>
#include <sys/types.h>

namespace installer::desktop
{
    enum class Tool { None, Zenity, Kdialog };

    // A desktop to show windows on: WAYLAND_DISPLAY or DISPLAY is set
    bool hasDisplay();

    // Failed: the program didn't start, or couldn't show its window
    enum class Answer { Yes, No, Failed };

    class Dialogs
    {
    public:
        // The program to use: none without a display or when neither is on the PATH; kdialog only
        // with dbus-send, which its progress window is driven through
        bool find(const std::string& title);
        Tool tool() const { return tool_; }

        Answer ask(const std::string& text, const std::string& yes, const std::string& no) const;
        // The file chosen; empty when they closed the window, or it couldn't be shown
        std::string pickDiscImage(const std::string& startDir) const;
        void tell(const std::string& text, bool error) const;

    private:
        friend class ProgressWindow;
        Tool tool_ = Tool::None;
        std::string title_;
    };

    // A desktop notification (notify-send), for when there is neither dialog program; false when it
    // couldn't be sent
    bool notify(const std::string& summary, const std::string& body);

    // The install's progress, from start() until close(). Closing the window by hand doesn't stop
    // the install: its updates go nowhere from then on.
    class ProgressWindow
    {
    public:
        bool start(const Dialogs& dialogs, const std::string& text);
        void update(double fraction, const std::string& text);
        void close();
        ~ProgressWindow() { close(); }

    private:
        Tool tool_ = Tool::None;
        pid_t pid_ = -1;       // zenity, reading its updates from `input_`
        int input_ = -1;
        std::string service_;  // kdialog's: it runs on its own and takes them over D-Bus
        int percent_ = -1;
        std::string text_;
        double lastUpdate_ = 0;
    };
}
#endif
