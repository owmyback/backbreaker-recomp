#pragma once
#include <ppc_config.h>
#include <ppc_context.h>
#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace kernel
{
    // Copy the XEX header into guest memory and create the module handle.
    void loadXexHeader(const std::string& path);
    uint32_t moduleHandle();
    // RtlImageXexHeaderField on the game module: value (key & 0xFF == 0) or guest pointer, 0 if absent
    uint32_t xexHeaderField(uint32_t key);

    // Map guest devices (game:, d:, cache:) to host directories. Saves (XAM content packages)
    // live under savesRoot.
    // updateRoot: the folder with a title update's files (update:\), or empty when the executable is the disc's
    void initFileSystem(const std::string& discRoot, const std::string& cacheRoot, const std::string& savesRoot,
                        const std::string& updateRoot = {});
    // The mods folder (#134): a file in dir replaces the disc's file at the same path. After initFileSystem.
    void setDiscOverlay(const std::string& dir);
    // One entry of a game archive (.pkh + .pkd), as the game reads it: with the mods folder's
    // replacement when there is one. `archive` is the guest path without its extension
    // ("game:\\packedfilesx360\\PackedOutputX360"), or for readHostArchiveEntry a host path
    // without one, for an archive that isn't mounted. False when the archive or the entry isn't there.
    bool readArchiveEntry(const std::string& archive, const std::string& entry, std::string& out);
    bool readHostArchiveEntry(const std::string& archive, const std::string& entry, std::string& out);
    // Achievements (xam_achievements.cpp): reads the title's list from the loaded image and the
    // unlocks earned so far from dir (game/achievements). After the image and XEX header load.
    void initAchievements(const std::string& dir);
    void printAchievements(); // --achievements
    // Tells RecompLauncher, when it started the game, the player's list and what is already earned
    // (#178; recomp_achievements.h). After initAchievements, before the game runs. Returns whether
    // the launcher is there.
    bool reportAchievementsToLauncher();

    // For the in-window achievements overlay (runtime/video/overlay.cpp, #101)
    struct AchievementView
    {
        uint16_t id = 0, gamerscore = 0;
        std::string label, description, unachieved; // UTF-8
        bool unlocked = false, secret = false;      // secret: description hidden while locked
        uint64_t unlockTime = 0;                    // unix seconds
        const uint8_t* image = nullptr;             // PNG in the SPA (the loaded image), or null
        uint32_t imageSize = 0;
    };
    std::vector<AchievementView> achievementList();
    uint64_t achievementUnlockCount();                 // new unlocks so far this run (cheap: an atomic)
    std::vector<uint16_t> unlockedSince(uint64_t index); // ids of this run's unlocks from that index on, in order
    const std::string& savesRoot();

    // The on-screen keyboard (xam_keyboard.cpp): XamShowKeyboardUI leaves a request for the overlay's
    // text-entry panel, which finishes it when the player confirms or cancels. Text is UTF-16, as
    // the game has it.
    struct TextEntryRequest
    {
        std::u16string title, description, text; // text: what the field starts with
        size_t maxLength = 0;                     // in characters
    };
    void setTextEntryInteractive(bool on);            // a window is there to ask in; without one, answered at once
    void setTextEntryAnswer(const std::string& utf8); // --keyboard-text: the answer to every request, never shown
    bool textEntryAsked();                            // a request nobody took yet (cheap: an atomic)
    bool takeTextEntry(TextEntryRequest& out);        // false when there is none
    void finishTextEntry(bool accepted, const std::u16string& text);
    // The same panel for a text the runtime itself wants (a friend code). `done` runs on the
    // presenter thread when the player confirms or cancels. False without a window, or while
    // the panel is up for something else. With --keyboard-text, answered with it at once: `done`
    // runs on the calling thread before this returns.
    bool askText(TextEntryRequest request, std::function<void(bool accepted, const std::u16string& text)> done);
    // A few words from the runtime for the player (a friend code, why a code did not work): the
    // overlay shows each for some seconds, and puts `clipboard`, when there is one, on the
    // clipboard. Without a window nobody takes them; the log has the same.
    struct Notice
    {
        std::string title, text, clipboard;
    };
    void postNotice(Notice notice);
    bool noticePosted(); // one waits (cheap: an atomic)
    bool takeNotice(Notice& out);
    // Runtime mounts, used by XAM content packages: device path prefix such as
    // "\Device\Content\1" -> host directory, and symbolic links such as "save:" -> device path.
    void addMount(const std::string& devicePrefix, const std::string& hostRoot, bool writable);
    void removeMount(const std::string& devicePrefix);
    void addSymbolicLink(const std::string& name, const std::string& target);
    void removeSymbolicLink(const std::string& name);

    // Complete an XOVERLAPPED (sets result/length/extended error, signals its event); returns
    // ERROR_IO_PENDING, or `result` itself when there is no overlapped.
    uint32_t completeOverlapped(uint32_t overlapped, uint32_t result, uint32_t length = 0);

    // The XGI app's session messages (xsession.cpp; XMsgStartIORequest passes them on). False when
    // the message isn't one of them; otherwise `result` is what the call returns and the
    // overlapped is completed, now or when the session service has answered.
    bool sessionMessage(uint32_t msg, uint32_t overlapped, uint32_t buf, uint32_t length, uint32_t& result);
    // A system notification to every listener that asked for its kind (xam.cpp): `id` is an XN_*
    // number, whose bits 25-30 are the kind's bit in a listener's mask. False when no listener
    // asked for that kind.
    bool notify(uint32_t id, uint32_t param);
    // The ID of the session this machine is in (its latest one), or false
    bool currentSessionId(uint8_t out[8]);
    void setCurrentSessionId(const uint8_t id[8]); // the fuzz harness's (BB_FUZZ builds only), from a capture
    // XCancelOverlapped on a session call that waits for the service: completes it as aborted,
    // and the reply, when it comes, writes nothing. False when `overlapped` is no such call's.
    bool cancelSessionRequest(uint32_t overlapped);
    // Friend codes (xsession.cpp). joinByCode asks the service for the code's session (waits for
    // the answer) and hands it to the game as an invitation the player accepted. `why`: when it
    // fails, a sentence for the player.
    bool joinByCode(const std::string& code, std::string* why = nullptr);
    bool canJoinByCode(); // online play is connected, and no match or practice is being played
    // The overlay's "join a friend's match" (F2, View held with Y pressed, or Y in the achievements
    // list): asks for the code in the text-entry panel, joins, and says how it went in a notice
    void askFriendCode();
    void tellOfInvite();                  // sends the notification, once a listener for it exists
    bool acceptedInvite(uint32_t info);   // XInviteGetAcceptedInfo's XINVITE_INFO
    std::string friendCode();             // of the private session this game hosts, or empty
    void onlineConnectionChanged(bool connected); // xam.cpp: tells the game, as the console does for LIVE
    // The last run crashed in a match with another player (online/crash_note.h): asks the player,
    // once the window is up, whether to report it. Once, after online play has started.
    void offerCrashReport();
    // The online name (online_name.cpp), once online play has started: with none chosen yet (the
    // first start, or the service refused the one in the settings), the player is asked for one
    // once the window is up and the panel is free. `save` keeps a name the service took (in
    // settings.ini), or is empty (headless runs, which don't read the file).
    void startOnlineName(std::function<bool(const std::string&)> save);
    // The overlay's "change your online name" (F3, View held with X pressed): the same panel.
    // In a match lobby it says the name changes only at the menus.
    void askOnlineName();
    bool canChangeOnlineName(); // connected, no match or session, no change on its way
    // Reports (xsession.cpp). reportPlayer: the panel that asks what happened and sends it to the
    // service, for Player Review and the overlay's. askReport: the overlay's (F4, View held with B
    // pressed), about the other player this game was last in a session with, which the game
    // itself offers only on the results screen of a whole match.
    void reportPlayer(uint64_t player, const char* how);
    void askReport();
    bool canReportPlayer(); // connected, no match being played, and a player to report

    // Patch variable and function-pointer import slots in the loaded image.
    void patchImports();

    // Windows FILETIME: 100 ns intervals since 1601-01-01. Used by KeQuerySystemTime, the
    // KeTimeStampBundle updater and absolute-timeout waits, so they all agree on "now".
    uint64_t systemTime();
    // BB_FUZZ builds only (tests/fuzz): the time base and the system time stand still at these
    void freezeTime(uint64_t timeBase, uint64_t systemTime);
    // --fixed-seed (issue #71): systemTime() starts at the same date at every launch and the boot
    // clock holds for its first second, so the C runtime's rand() gets the same seeds; the game's
    // own generator gets one stream per call site (fixed_seed.cpp).
    void setFixedSeed(bool on);
    bool fixedSeed();

    // KeTimeStampBundle: guest address of the bundle (0 when the game does not import it) and the
    // host thread that keeps it current. Call startTimeStampThread() after patchImports().
    uint32_t timeStampBundleAddress();
    void startTimeStampThread();

    // Guest-visible thread state (PCR + KTHREAD + stack) for the calling host thread.
    struct GuestThread
    {
        uint32_t pcr;
        uint32_t kthread;
        uint32_t stackBase;  // highest address
        uint32_t stackLimit; // lowest address
        uint32_t stackSize;  // 0 once the stack has been returned to the heap
        uint32_t tlsSlots;   // guest array of 64 u32 slots
        uint32_t id;
        // Ring of recent profiler scope names (guest string addresses), see scopes.cpp
        uint32_t scopes[16] = {};
        uint32_t scopePos = 0;
        // Host thread running it (for the thread sampler); valid from setCurrentThread until exit
        unsigned long hostThread = 0; // pthread_t
        std::atomic<bool> hostRunning{false};
    };

    GuestThread* createGuestThread(PPCContext& ctx, uint32_t stackSize);
    void setCurrentThread(GuestThread* t);
    GuestThread* currentThread();
    std::vector<GuestThread*> allThreads();

    void fillVideoMode(uint32_t guestMode);

    // --game-log: print the game's own debug text, which its code still passes to a print function
    // that was compiled to nothing (strings.cpp, scopes.cpp)
    void setGameLog(bool on);
    void printGameLog(PPCContext& ctx);

    void printTrace();
    void printTrace(uint32_t tid, size_t limit);
    // Most recent profiler scope names entered on the calling thread (from the game's markers)
    void printScopes(const GuestThread* t);
    void printSummary();

    // The guest's locks (critical sections and spinlocks, sync.cpp) that the calling thread takes
    // in a guarded call (online/peer_guards.cpp), so one that is ended early can let go of what it
    // held. Guarded calls nest: each begins with beginLockLog() and ends with endLockLog(), or,
    // ended early, with releaseLoggedLocks(), which puts each lock it (and the calls inside it)
    // took and this thread still holds back as it was before, and says how many it changed.
    struct LockLogMark
    {
        uint32_t at = 0, floor = 0, depth = 0;
    };
    LockLogMark beginLockLog();
    void endLockLog(const LockLogMark& mark);
    size_t releaseLoggedLocks(const LockLogMark& mark);
}
