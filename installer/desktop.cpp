// installer/desktop.h: the desktop's dialog program, for a double-click on Linux
#ifndef _WIN32
#include "desktop.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

extern char** environ;

namespace installer::desktop
{
    namespace
    {
        bool onPath(const char* name)
        {
            const char* path = std::getenv("PATH");
            const std::string dirs = path && *path ? path : "/usr/local/bin:/usr/bin:/bin";
            for (size_t start = 0; start <= dirs.size();) {
                size_t end = dirs.find(':', start);
                if (end == std::string::npos) end = dirs.size();
                const std::string dir = dirs.substr(start, end - start);
                if (!dir.empty() && dir[0] == '/' && access((dir + "/" + name).c_str(), X_OK) == 0) return true;
                start = end + 1;
            }
            return false;
        }

        // Starts argv (looked up on the PATH) with `in` as its stdin (else /dev/null) and its
        // stdout into `out` when there is one; stderr is this program's. -1 when it can't start.
        pid_t start(const std::vector<std::string>& argv, int in, int out)
        {
            posix_spawn_file_actions_t actions;
            posix_spawn_file_actions_init(&actions);
            if (in >= 0) posix_spawn_file_actions_adddup2(&actions, in, 0);
            else posix_spawn_file_actions_addopen(&actions, 0, "/dev/null", O_RDONLY, 0);
            if (out >= 0) posix_spawn_file_actions_adddup2(&actions, out, 1);
            std::vector<char*> args;
            for (const std::string& s : argv) args.push_back(const_cast<char*>(s.c_str()));
            args.push_back(nullptr);
            pid_t pid = -1;
            const int rc = posix_spawnp(&pid, args[0], &actions, nullptr, args.data(), environ);
            posix_spawn_file_actions_destroy(&actions);
            return rc == 0 ? pid : -1;
        }

        int waitFor(pid_t pid)
        {
            int status = 0;
            while (waitpid(pid, &status, 0) < 0)
                if (errno != EINTR) return -1;
            return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        }

        // Runs argv to its end: its exit code, or -1 when it didn't start or a signal ended it. What
        // it printed is in `out` when that's asked for.
        int run(const std::vector<std::string>& argv, std::string* out = nullptr)
        {
            int fds[2] = {-1, -1};
            if (out && pipe2(fds, O_CLOEXEC) != 0) return -1;
            const pid_t pid = start(argv, -1, fds[1]);
            if (fds[1] >= 0) ::close(fds[1]);
            if (out) {
                char buf[4096];
                for (ssize_t n; (n = read(fds[0], buf, sizeof buf)) != 0;) {
                    if (n > 0) out->append(buf, size_t(n));
                    else if (errno != EINTR) break;
                }
                ::close(fds[0]);
            }
            return pid < 0 ? -1 : waitFor(pid);
        }

        std::string firstLine(const std::string& s)
        {
            const size_t end = s.find_first_of("\r\n");
            return end == std::string::npos ? s : s.substr(0, end);
        }

        // A step as a window shows it: a capital first, one line, and nothing zenity could read as
        // markup in a progress line (the installer's own steps have none)
        std::string shown(std::string text)
        {
            for (char& c : text) {
                if (c == '\n' || c == '\r') c = ' ';
                else if (c == '<') c = '(';
                else if (c == '>') c = ')';
                else if (c == '&') c = '+';
            }
            if (!text.empty()) text[0] = char(std::toupper(static_cast<unsigned char>(text[0])));
            return text;
        }

        double now()
        {
            return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
        }
    }

    bool hasDisplay()
    {
        const char* wayland = std::getenv("WAYLAND_DISPLAY");
        const char* x11 = std::getenv("DISPLAY");
        return (wayland && *wayland) || (x11 && *x11);
    }

    bool Dialogs::find(const std::string& title)
    {
        title_ = title;
        tool_ = Tool::None;
        if (!hasDisplay()) return false;
        if (onPath("zenity")) tool_ = Tool::Zenity;
        else if (onPath("kdialog") && onPath("dbus-send")) tool_ = Tool::Kdialog;
        return tool_ != Tool::None;
    }

    Answer Dialogs::ask(const std::string& text, const std::string& yes, const std::string& no) const
    {
        int rc = -1;
        if (tool_ == Tool::Zenity)
            rc = run({"zenity", "--question", "--no-markup", "--title", title_, "--width", "460", "--text", text,
                      "--ok-label", yes, "--cancel-label", no});
        else if (tool_ == Tool::Kdialog)
            rc = run({"kdialog", "--title", title_, "--yesno", text, "--yes-label", yes, "--no-label", no});
        return rc == 0 ? Answer::Yes : rc == 1 ? Answer::No : Answer::Failed;
    }

    std::string Dialogs::pickDiscImage(const std::string& startDir) const
    {
        const std::string title = "Choose your disc image of Backbreaker (Xbox 360)";
        std::string out;
        int rc = -1;
        if (tool_ == Tool::Zenity)
            rc = run({"zenity", "--file-selection", "--title", title, "--filename", startDir + "/",
                      "--file-filter", "Disc images (*.iso) | *.iso *.ISO", "--file-filter", "All files | *"}, &out);
        else if (tool_ == Tool::Kdialog)
            rc = run({"kdialog", "--title", title, "--getopenfilename", startDir,
                      "*.iso *.ISO|Disc images (*.iso)\n*|All files"}, &out);
        return rc == 0 ? firstLine(out) : std::string();
    }

    void Dialogs::tell(const std::string& text, bool error) const
    {
        if (tool_ == Tool::Zenity)
            run({"zenity", error ? "--error" : "--info", "--no-markup", "--title", title_, "--width", "460", "--text", text});
        else if (tool_ == Tool::Kdialog)
            run({"kdialog", "--title", title_, error ? "--error" : "--msgbox", text});
    }

    bool notify(const std::string& summary, const std::string& body)
    {
        return onPath("notify-send") && run({"notify-send", "--app-name", "Backbreaker Installer", summary, body}) == 0;
    }

    bool ProgressWindow::start(const Dialogs& dialogs, const std::string& text)
    {
        close();
        text_ = shown(text);
        percent_ = 0;
        lastUpdate_ = now();
        if (dialogs.tool_ == Tool::Zenity) {
            int fds[2];
            if (pipe2(fds, O_CLOEXEC) != 0) return false;
            // No Cancel: the install can't stop halfway through a step, and the window's own close
            // leaves it going
            pid_ = desktop::start({"zenity", "--progress", "--title", dialogs.title_, "--text", text_, "--percentage", "0",
                                   "--auto-close", "--no-cancel", "--width", "460"},
                                  fds[0], -1);
            ::close(fds[0]);
            if (pid_ < 0) {
                ::close(fds[1]);
                return false;
            }
            input_ = fds[1];
        } else if (dialogs.tool_ == Tool::Kdialog) {
            // kdialog prints its D-Bus name ("org.kde.kdialog-<pid> /ProgressDialog") and goes on in
            // the background
            std::string out;
            if (run({"kdialog", "--title", dialogs.title_, "--progressbar", text_, "100"}, &out) != 0) return false;
            const std::string line = firstLine(out);
            service_ = line.substr(0, line.find(' '));
            if (service_.rfind("org.kde.kdialog", 0) != 0) {
                service_.clear();
                return false;
            }
        } else {
            return false;
        }
        tool_ = dialogs.tool_;
        return true;
    }

    void ProgressWindow::update(double fraction, const std::string& step)
    {
        if (tool_ == Tool::None) return;
        const int percent = std::max(0, std::min(100, int(fraction * 100)));
        const std::string text = shown(step);
        if (percent == percent_ && text == text_) return;
        // A new step shows at once; a count within one (copying, compiling) at most four times a
        // second, as each kdialog update is a process of its own
        const auto kind = [](const std::string& s) { return s.substr(0, s.find(" (")); };
        const double t = now();
        if (kind(text) == kind(text_) && t - lastUpdate_ < 0.25) return;
        lastUpdate_ = t;
        if (tool_ == Tool::Zenity) {
            std::string lines;
            if (percent != percent_) lines += std::to_string(percent) + "\n";
            if (text != text_) lines += "# " + text + "\n";
            // A window closed by hand: the write fails and the install goes on. SIGPIPE is ignored
            // for the write alone, so the compilers this program starts don't inherit that.
            struct sigaction ignore{}, old{};
            ignore.sa_handler = SIG_IGN;
            sigaction(SIGPIPE, &ignore, &old);
            if (write(input_, lines.data(), lines.size()) < 0 && errno == EPIPE) {
                ::close(input_);
                input_ = -1;
            }
            sigaction(SIGPIPE, &old, nullptr);
            if (input_ < 0) close();
        } else {
            const std::string dest = "--dest=" + service_;
            if (percent != percent_)
                run({"dbus-send", "--session", dest, "/ProgressDialog", "org.freedesktop.DBus.Properties.Set",
                     "string:org.kde.kdialog.ProgressDialog", "string:value", "variant:int32:" + std::to_string(percent)});
            if (text != text_)
                run({"dbus-send", "--session", dest, "/ProgressDialog", "org.kde.kdialog.ProgressDialog.setLabelText",
                     "string:" + text});
        }
        percent_ = percent;
        text_ = text;
    }

    void ProgressWindow::close()
    {
        if (tool_ == Tool::Zenity) {
            if (input_ >= 0) ::close(input_);
            if (pid_ > 0) {
                kill(pid_, SIGTERM);
                waitFor(pid_);
            }
        } else if (tool_ == Tool::Kdialog) {
            run({"dbus-send", "--session", "--dest=" + service_, "/ProgressDialog", "org.kde.kdialog.ProgressDialog.close"});
        }
        tool_ = Tool::None;
        pid_ = -1;
        input_ = -1;
        service_.clear();
    }
}
#endif
