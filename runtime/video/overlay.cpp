// In-window overlay: the achievements list and the unlock pop-up (issue #101), the fps readout
// (#146) and the text-entry panel (the console's on-screen keyboard). See overlay.h.
//
// GPU side, kept off the FPS-critical present path: nothing is created until something is first
// shown; then one RGBA8 image and one host-visible staging buffer the size of the swapchain
// image. A present that shows something records, at most, one buffer-to-image copy (only when
// the content changed; when only the fps readout did, just its rectangle) and one blit per
// visible panel (opaque, nearest filter, same size: a copy with format conversion). No extra
// submits, waits or allocations per present.
#include "overlay.h"
#include "text_entry.h"
#include "vk_context.h"
#include "../apu/apu.h"
#include "../gpu/gpu.h"
#include "../hid/hid.h"
#include "../kernel/kernel.h"
#include "../log.h"
#include "../recomp_achievements.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <ctime>
#include <deque>
#include <map>
#include <string>
#include <vector>

namespace overlay
{
    namespace
    {
        using clock = std::chrono::steady_clock;
        constexpr double kToastSeconds = 5.0; // each pop-up; several unlocks at once take turns
        constexpr double kNoticeSeconds = 12.0; // a notice from the runtime: long enough to read a friend code out
        constexpr uint16_t kUp = 0x0001, kDown = 0x0002, kLeft = 0x0004, kRight = 0x0008, kStart = 0x0010, kBack = 0x0020,
                           kLs = 0x0040, kLb = 0x0100, kRb = 0x0200, kA = 0x1000, kB = 0x2000, kX = 0x4000, kY = 0x8000,
                           kGuide = 0x0400, kCodeChord = 0x0800; // kCodeChord: View held with Y pressed (hid.h)
        constexpr uint32_t kNameChord = 0x10000;                  // View held with X pressed (hid.h)
        constexpr uint32_t kReportChord = 0x20000;                // View held with B pressed (hid.h)

        // ---- what is shown ----
        bool g_listOpen = false;
        bool g_detail = false; // the selected achievement in full, over the list
        int g_selected = 0, g_top = 0, g_rowsVisible = 1;
        SDL_FRect g_rowsRect{}; // where the visible rows are, in surface pixels, for clicks
        float g_rowH = 0;
        std::vector<kernel::AchievementView> g_list;
        uint64_t g_seenUnlocks = 0;
        bool g_toast = false;
        clock::time_point g_toastUntil;
        kernel::AchievementView g_toastItem;
        std::deque<kernel::AchievementView> g_toastQueue; // unlocks waiting for their pop-up
        bool g_notice = false; // a few words from the runtime (kernel::postNotice): a friend code, why one did not work
        clock::time_point g_noticeUntil;
        kernel::Notice g_noticeItem;
        bool g_dirty = true;
        bool g_showAchievements = false; // the list and the pop-up (show_achievements, #178)
        bool g_showFps = false;        // the readout (#146)
        gpu::FrameSecond g_fps;        // what it shows
        bool g_fpsDirty = false;       // only the readout changed: its rectangle is uploaded alone
        bool g_entryOpen = false;      // the text-entry panel: the game asked for the keyboard
        std::string g_entryTitle, g_entryDescription;
        text_entry::State g_entry;
        SDL_Window* g_entryWindow = nullptr; // the window taking typed text for it

        // ---- CPU drawing ----
        SDL_Surface* g_surface = nullptr;
        SDL_Renderer* g_sw = nullptr;
        std::map<const uint8_t*, SDL_Texture*> g_icons; // by PNG address in the SPA
        SDL_FRect g_listRect{}, g_toastRect{}, g_fpsRect{}, g_entryRect{}, g_noticeRect{};

        // ---- GPU ----
        struct Gpu
        {
            VkImage image = VK_NULL_HANDLE;
            VkDeviceMemory imageMemory = VK_NULL_HANDLE;
            VkBuffer staging = VK_NULL_HANDLE;
            VkDeviceMemory stagingMemory = VK_NULL_HANDLE;
            void* map = nullptr;
            uint32_t width = 0, height = 0;
            bool written = false; // the image has been filled once (layout TRANSFER_SRC_OPTIMAL)
        } g_gpu;

        struct Color { uint8_t r, g, b; };
        constexpr Color kPanel{ 14, 20, 34 }, kHeader{ 24, 38, 66 }, kBorder{ 72, 112, 176 }, kRowSel{ 40, 62, 104 };
        constexpr Color kText{ 236, 240, 248 }, kDim{ 128, 136, 152 }, kGold{ 242, 198, 76 }, kGreen{ 120, 206, 140 };

        void refreshList()
        {
            g_list = kernel::achievementList();
            g_selected = std::clamp(g_selected, 0, std::max(0, int(g_list.size()) - 1));
        }

        void setOpen(bool open)
        {
            if (open == g_listOpen) return;
            g_listOpen = open;
            g_detail = false;
            if (open) refreshList();
            hid::setInputCaptured(open);
            g_dirty = true;
            info("[overlay] achievements list %s", open ? "opened" : "closed");
        }

        void move(int delta)
        {
            if (g_list.empty()) return;
            int s = std::clamp(g_selected + delta, 0, int(g_list.size()) - 1);
            if (s != g_selected) { g_selected = s; g_dirty = true; }
        }

        // The selected achievement in full (A, Enter or a click), and back to the list
        void setDetail(bool on)
        {
            if (on && g_list.empty()) return;
            if (on == g_detail) return;
            g_detail = on;
            g_dirty = true;
            if (on) info("[overlay] achievement %u in full", g_list[size_t(g_selected)].id);
        }

        // A left click at (x, y), in surface pixels, while the list is open: on a row, that
        // achievement in full; anywhere while one is shown, back to the list
        void click(float x, float y)
        {
            if (g_detail) { setDetail(false); return; }
            if (g_rowH <= 0 || x < g_rowsRect.x || x >= g_rowsRect.x + g_rowsRect.w || y < g_rowsRect.y) return;
            const int i = int((y - g_rowsRect.y) / g_rowH);
            if (i >= g_rowsVisible || g_top + i >= int(g_list.size())) return;
            if (g_top + i != g_selected) { g_selected = g_top + i; g_dirty = true; }
            setDetail(true);
        }

        // ---- the text-entry panel ----
        std::string narrow(const std::u16string& s)
        {
            std::string out;
            for (char16_t c : s) out += c >= 0x20 && c < 0x7F ? char(c) : '?'; // the font has ASCII only
            return out;
        }

        void closeEntry(bool accepted)
        {
            if (!g_entryOpen) return;
            g_entryOpen = false;
            if (g_entryWindow) SDL_StopTextInput(g_entryWindow);
            g_entryWindow = nullptr;
            hid::setInputCaptured(false);
            g_dirty = true;
            kernel::finishTextEntry(accepted, g_entry.text); // the game gets its answer
        }

        // The game asked for the keyboard (XamShowKeyboardUI, on one of its threads): show the panel
        void openEntryIfAsked()
        {
            if (g_entryOpen || !kernel::textEntryAsked()) return;
            kernel::TextEntryRequest request;
            if (!kernel::takeTextEntry(request)) return;
            setOpen(false); // the list, if the game asked from under it (scripted presses reach the game)
            g_entryTitle = narrow(request.title);
            g_entryDescription = narrow(request.description);
            g_entry = text_entry::State{};
            g_entry.text = request.text;
            g_entry.maxLength = request.maxLength;
            g_entryOpen = true;
            hid::setInputCaptured(true);
            // Typed text comes as SDL_EVENT_TEXT_INPUT while a window takes it. The panel has its
            // own keys for a controller, so no system on-screen keyboard over it (Steam Deck).
            SDL_SetHint(SDL_HINT_ENABLE_SCREEN_KEYBOARD, "0");
            g_entryWindow = SDL_GetKeyboardFocus();
            if (!g_entryWindow)
            {
                int count = 0;
                if (SDL_Window** windows = SDL_GetWindows(&count))
                {
                    if (count > 0) g_entryWindow = windows[0];
                    SDL_free(windows);
                }
            }
            if (g_entryWindow && !SDL_StartTextInput(g_entryWindow))
                warn("[overlay] no typed text for the keyboard panel: %s", SDL_GetError());
            g_dirty = true;
        }

        void entryAction(text_entry::Action a)
        {
            if (a == text_entry::Action::Done) closeEntry(true);
            else if (a == text_entry::Action::Cancel) closeEntry(false);
            else g_dirty = true;
        }

        // ---- drawing helpers ----
        int g_scale = 2; // the 8x8 font's scale for body text

        void fill(const SDL_FRect& r, Color c)
        {
            SDL_SetRenderDrawColor(g_sw, c.r, c.g, c.b, 255);
            SDL_RenderFillRect(g_sw, &r);
        }

        void outline(const SDL_FRect& r, Color c, float thickness)
        {
            fill({ r.x, r.y, r.w, thickness }, c);
            fill({ r.x, r.y + r.h - thickness, r.w, thickness }, c);
            fill({ r.x, r.y, thickness, r.h }, c);
            fill({ r.x + r.w - thickness, r.y, thickness, r.h }, c);
        }

        // The built-in font has printable ASCII only.
        std::string ascii(const std::string& s)
        {
            std::string out;
            for (size_t i = 0; i < s.size(); i++)
            {
                unsigned char c = s[i];
                if (c >= 32 && c < 127) out += char(c);
                else if (c >= 0xC0) out += '?';  // first byte of a UTF-8 sequence
                // continuation bytes are dropped
            }
            return out;
        }

        // Text at (x, y) in pixels, glyphs 8 * scale; cut with ".." to fit maxWidth (0 = no limit).
        // Returns the width drawn.
        float text(float x, float y, int scale, Color c, const std::string& s, float maxWidth = 0)
        {
            std::string t = ascii(s);
            float glyph = 8.0f * scale;
            if (maxWidth > 0 && t.size() * glyph > maxWidth)
            {
                size_t fit = size_t(maxWidth / glyph);
                t = fit > 2 ? t.substr(0, fit - 2) + ".." : t.substr(0, fit);
            }
            SDL_SetRenderScale(g_sw, float(scale), float(scale));
            SDL_SetRenderDrawColor(g_sw, c.r, c.g, c.b, 255);
            SDL_RenderDebugText(g_sw, x / scale, y / scale, t.c_str());
            SDL_SetRenderScale(g_sw, 1, 1);
            return t.size() * glyph;
        }

        float textWidth(const std::string& s, int scale) { return ascii(s).size() * 8.0f * scale; }

        // Lines of at most `width` characters, broken at spaces; a longer word is broken where it
        // has to be
        std::vector<std::string> wrap(const std::string& s, size_t width)
        {
            std::vector<std::string> lines;
            const std::string t = ascii(s);
            width = std::max<size_t>(width, 1);
            std::string line;
            size_t at = 0;
            while (at < t.size()) {
                if (t[at] == ' ') { at++; continue; }
                size_t end = t.find(' ', at);
                if (end == std::string::npos) end = t.size();
                std::string word = t.substr(at, end - at);
                at = end;
                while (word.size() > width) {
                    if (!line.empty()) { lines.push_back(line); line.clear(); }
                    lines.push_back(word.substr(0, width));
                    word.erase(0, width);
                }
                if (line.empty()) line = word;
                else if (line.size() + 1 + word.size() <= width) line += " " + word;
                else { lines.push_back(line); line = word; }
            }
            if (!line.empty()) lines.push_back(line);
            return lines;
        }

        SDL_Texture* icon(const kernel::AchievementView& a)
        {
            if (!a.image) return nullptr;
            auto it = g_icons.find(a.image);
            if (it != g_icons.end()) return it->second;
            SDL_Texture* tex = nullptr;
            if (SDL_Surface* png = SDL_LoadPNG_IO(SDL_IOFromConstMem(a.image, a.imageSize), true))
            {
                tex = SDL_CreateTextureFromSurface(g_sw, png);
                if (tex) SDL_SetTextureScaleMode(tex, SDL_SCALEMODE_LINEAR);
                SDL_DestroySurface(png);
            }
            else
                warn("[overlay] achievement %u: icon not decoded: %s", a.id, SDL_GetError());
            g_icons[a.image] = tex;
            return tex;
        }

        void drawIcon(const kernel::AchievementView& a, const SDL_FRect& r, bool lit)
        {
            fill(r, { 30, 40, 60 });
            SDL_Texture* tex = (a.secret && !a.unlocked) ? nullptr : icon(a);
            if (tex)
            {
                SDL_SetTextureColorMod(tex, lit ? 255 : 70, lit ? 255 : 70, lit ? 255 : 80);
                SDL_RenderTexture(g_sw, tex, nullptr, &r);
            }
            else
            {
                int s = std::max(1, int(r.h / 16));
                text(r.x + (r.w - 8.0f * s) / 2, r.y + (r.h - 8.0f * s) / 2, s, kDim, "?");
            }
        }

        std::string date(uint64_t unixSeconds)
        {
            std::time_t t = std::time_t(unixSeconds);
            char buf[32];
            std::strftime(buf, sizeof(buf), "%Y-%m-%d", std::localtime(&t));
            return buf;
        }

        void drawList(float W, float H)
        {
            const int s = g_scale, small = std::max(1, s - 1), big = s + 1;
            const float glyph = 8.0f * s, pad = glyph;
            const float panelW = std::min(W * 0.86f, H * 1.55f), panelH = H * 0.86f;
            g_listRect = { std::floor((W - panelW) / 2), std::floor((H - panelH) / 2), std::floor(panelW), std::floor(panelH) };
            const SDL_FRect& P = g_listRect;
            fill(P, kPanel);

            // Header: title, totals
            const float headerH = glyph * 4.2f;
            fill({ P.x, P.y, P.w, headerH }, kHeader);
            text(P.x + pad * 1.5f, P.y + glyph * 0.8f, big, kText, "ACHIEVEMENTS");
            uint32_t got = 0, total = 0, gs = 0, gsTotal = 0;
            for (auto& a : g_list)
            {
                total++;
                gsTotal += a.gamerscore;
                if (a.unlocked) { got++; gs += a.gamerscore; }
            }
            char summary[96];
            std::snprintf(summary, sizeof(summary), "%u of %u unlocked", got, total);
            text(P.x + pad * 1.5f, P.y + glyph * 2.6f, small, kDim, summary);
            char score[64];
            std::snprintf(score, sizeof(score), "%u / %u G", gs, gsTotal);
            text(P.x + P.w - pad * 1.5f - textWidth(score, big), P.y + glyph * 1.4f, big, kGold, score);

            // Rows
            const float footerH = glyph * 2.2f, rowH = glyph * 3.4f;
            const float listY = P.y + headerH + pad * 0.5f, listH = P.h - headerH - footerH - pad;
            g_rowsVisible = std::max(1, int(listH / rowH));
            if (g_selected < g_top) g_top = g_selected;
            if (g_selected >= g_top + g_rowsVisible) g_top = g_selected - g_rowsVisible + 1;
            g_top = std::clamp(g_top, 0, std::max(0, int(g_list.size()) - g_rowsVisible));
            const float rowX = P.x + pad, rowW = P.w - pad * 3; // room for the scroll bar
            g_rowsRect = { rowX, listY, rowW, g_rowsVisible * rowH };
            g_rowH = rowH;
            for (int i = 0; i < g_rowsVisible && g_top + i < int(g_list.size()); i++)
            {
                const auto& a = g_list[size_t(g_top + i)];
                const float y = listY + i * rowH;
                if (g_top + i == g_selected) fill({ rowX, y, rowW, rowH - 2 }, kRowSel);
                const float iconSize = rowH - glyph * 0.8f;
                drawIcon(a, { rowX + glyph * 0.4f, y + glyph * 0.4f - 1, iconSize, iconSize }, a.unlocked);
                const float tx = rowX + iconSize + glyph * 1.2f;
                const bool hidden = a.secret && !a.unlocked;
                char gsText[16];
                std::snprintf(gsText, sizeof(gsText), "%u G", a.gamerscore);
                const float gsW = textWidth(gsText, s);
                text(rowX + rowW - gsW - glyph * 0.6f, y + glyph * 0.5f, s, a.unlocked ? kGold : kDim, gsText);
                text(tx, y + glyph * 0.5f, s, a.unlocked ? kText : kDim, hidden ? "Secret achievement" : a.label,
                     rowX + rowW - gsW - glyph * 1.6f - tx);
                std::string line2 = hidden ? "Keep playing to unlock this secret achievement."
                                           : (a.unlocked ? a.description : a.unachieved);
                float dateW = 0;
                if (a.unlocked)
                {
                    std::string d = "Unlocked " + date(a.unlockTime);
                    dateW = textWidth(d, small);
                    text(rowX + rowW - dateW - glyph * 0.6f, y + glyph * 1.9f, small, kGreen, d);
                }
                text(tx, y + glyph * 1.9f, small, kDim, line2, rowX + rowW - tx - dateW - glyph * 1.2f);
            }

            // Scroll bar
            if (int(g_list.size()) > g_rowsVisible)
            {
                const float barX = P.x + P.w - pad * 1.4f, barW = glyph * 0.5f;
                fill({ barX, listY, barW, listH }, { 30, 40, 60 });
                const float knobH = std::max(glyph, listH * g_rowsVisible / g_list.size());
                const float knobY = listY + (listH - knobH) * g_top / std::max(1, int(g_list.size()) - g_rowsVisible);
                fill({ barX, knobY, barW, knobH }, kBorder);
            }

            // Footer
            fill({ P.x, P.y + P.h - footerH, P.w, footerH }, kHeader);
            text(P.x + pad * 1.5f, P.y + P.h - footerH + (footerH - 8.0f * small) / 2, small, kDim,
                 kernel::canJoinByCode() ? "Up/Down: move  LB/RB: page  A: read  Y, F2: join by friend code  B, F1: close" // with online play connected; both fit 2160p's 78
                                         : "Up/Down: move   LB/RB: page   A, Enter, click: read   B, Esc, F1: close",
                 P.w - pad * 3);
            outline(P, kBorder, std::max(2.0f, float(s)));
        }

        // The selected achievement in full, on a card over the dimmed list (inside its rectangle,
        // which the present path blits): the large icon, the whole name, gamerscore and when it was
        // unlocked, and the whole description, wrapped. A row has room for one line of each.
        void drawDetail()
        {
            if (g_list.empty() || g_listRect.w <= 0) return;
            const auto& a = g_list[size_t(g_selected)];
            const SDL_FRect& P = g_listRect;
            const int s = g_scale, small = std::max(1, s - 1), big = s + 1;
            const float glyph = 8.0f * s, pad = glyph * 1.5f;

            SDL_SetRenderDrawBlendMode(g_sw, SDL_BLENDMODE_BLEND);
            SDL_SetRenderDrawColor(g_sw, 0, 0, 0, 150);
            SDL_RenderFillRect(g_sw, &P);
            SDL_SetRenderDrawBlendMode(g_sw, SDL_BLENDMODE_NONE);

            const bool hidden = a.secret && !a.unlocked;
            const std::string name = hidden ? "Secret achievement" : a.label;
            std::string body = hidden ? "Keep playing to unlock this secret achievement."
                                      : (a.unlocked ? a.description : a.unachieved);
            if (body.empty() && !hidden) body = a.unlocked ? a.unachieved : a.description;
            char gsText[16];
            std::snprintf(gsText, sizeof(gsText), "%u G", a.gamerscore);
            const std::string status = a.unlocked ? "Unlocked " + date(a.unlockTime) : "Locked";
            const std::string hint = "B, Esc, click: back   Up/Down: previous, next";

            const float cardW = std::floor(std::min(P.w - glyph * 4, glyph * 66));
            const float iconSize = glyph * 6, innerW = cardW - pad * 2;
            const float titleX = pad + iconSize + glyph * 1.5f, titleW = cardW - titleX - pad;
            const std::vector<std::string> title = wrap(name, size_t(titleW / (8.0f * big)));
            const float titleLineH = 8.0f * big + glyph * 0.4f, lineH = 8.0f * s + glyph * 0.6f;
            const float topH = std::max(iconSize, title.size() * titleLineH + glyph * 0.6f + 8.0f * s);
            std::vector<std::string> lines = wrap(body, size_t(innerW / glyph));
            // Never taller than the list: what doesn't fit ends with ".." (no description is that long)
            const float fixedH = pad + topH + glyph * 1.4f + glyph * 1.2f + 8.0f * small + pad;
            const size_t room = size_t(std::max(1.0f, (P.h - glyph * 4 - fixedH) / lineH));
            if (lines.size() > room) {
                lines.resize(room);
                std::string& last = lines.back();
                const size_t width = size_t(innerW / glyph);
                if (last.size() + 2 > width) last.resize(width > 2 ? width - 2 : 0);
                last += "..";
            }
            const float cardH = std::floor(fixedH + lines.size() * lineH);
            const SDL_FRect C = { std::floor(P.x + (P.w - cardW) / 2), std::floor(P.y + (P.h - cardH) / 2), cardW, cardH };
            fill(C, kPanel);

            drawIcon(a, { C.x + pad, C.y + pad, iconSize, iconSize }, a.unlocked);
            float y = C.y + pad;
            for (const std::string& l : title) {
                text(C.x + titleX, y, big, a.unlocked ? kText : kDim, l);
                y += titleLineH;
            }
            y += glyph * 0.6f - glyph * 0.4f;
            const float gsW = text(C.x + titleX, y, s, a.unlocked ? kGold : kDim, gsText);
            text(C.x + titleX + gsW + glyph * 2, y, s, a.unlocked ? kGreen : kDim, status,
                 titleW - gsW - glyph * 2);

            y = C.y + pad + topH + glyph * 1.4f;
            for (const std::string& l : lines) {
                text(C.x + pad, y, s, kText, l);
                y += lineH;
            }
            text(C.x + pad, C.y + C.h - pad - 8.0f * small, small, kDim, hint, innerW);
            outline(C, a.unlocked ? kGold : kBorder, std::max(2.0f, float(s)));
        }

        void drawToast(float W, float H)
        {
            const int s = g_scale, small = std::max(1, s - 1);
            const float glyph = 8.0f * s;
            const float h = glyph * 4.2f, iconSize = h - glyph * 1.2f;
            std::string title = "ACHIEVEMENT UNLOCKED";
            if (!g_toastQueue.empty())
                title += "   +" + std::to_string(g_toastQueue.size()) + " more";
            char line[160];
            std::snprintf(line, sizeof(line), "%s  -  %u G", ascii(g_toastItem.label).c_str(), g_toastItem.gamerscore);
            const float contentW = std::max(textWidth(title, small), textWidth(line, s));
            const float w = std::min(W * 0.9f, iconSize + contentW + glyph * 3.0f);
            // Top centre; over the open list, at its bottom instead (above the footer), so the
            // list's header and totals stay visible
            float y = H * 0.06f;
            if (g_listOpen && g_listRect.h > 0)
                y = g_listRect.y + g_listRect.h - glyph * 2.2f - h - glyph * 0.8f;
            g_toastRect = { std::floor((W - w) / 2), std::floor(y), std::floor(w), std::floor(h) };
            const SDL_FRect& R = g_toastRect;
            fill(R, kPanel);
            drawIcon(g_toastItem, { R.x + glyph * 0.6f, R.y + glyph * 0.6f, iconSize, iconSize }, true);
            const float tx = R.x + iconSize + glyph * 1.6f;
            text(tx, R.y + glyph * 0.9f, small, kGold, title);
            text(tx, R.y + glyph * 2.3f, s, kText, line, R.x + R.w - tx - glyph * 0.6f);
            outline(R, kGold, std::max(2.0f, float(s) * 0.75f));
        }

        // A notice: a title and a line under it, top centre, under the unlock pop-up when both show
        void drawNotice(float W, float H)
        {
            const int s = g_scale, small = std::max(1, s - 1);
            const float glyph = 8.0f * s;
            const float maxW = W * 0.9f - glyph * 3.4f;
            const std::vector<std::string> lines = wrap(g_noticeItem.text, size_t(std::max(20.0f, maxW / (8.0f * small))));
            float contentW = textWidth(g_noticeItem.title, s);
            for (const std::string& l : lines) contentW = std::max(contentW, textWidth(l, small));
            const float w = std::min(W * 0.9f, contentW + glyph * 3.4f); // a glyph to spare: the rectangle is floored
            const float h = glyph * 2.6f + lines.size() * 8.0f * small * 1.5f + glyph * 0.6f;
            float y = H * 0.06f;
            if (g_toast && g_toastRect.h > 0 && !g_listOpen) y = g_toastRect.y + g_toastRect.h + glyph * 0.6f;
            g_noticeRect = { std::floor((W - w) / 2), std::floor(y), std::floor(w), std::floor(h) };
            const SDL_FRect& R = g_noticeRect;
            fill(R, kPanel);
            text(R.x + glyph * 1.2f, R.y + glyph * 0.9f, s, kText, g_noticeItem.title, R.w - glyph * 2.4f);
            float ly = R.y + glyph * 2.6f;
            for (const std::string& l : lines)
            {
                text(R.x + glyph * 1.2f, ly, small, kDim, l, R.w - glyph * 2.4f);
                ly += 8.0f * small * 1.5f;
            }
            outline(R, kBorder, std::max(2.0f, float(s) * 0.75f));
        }

        // The text-entry panel, centred: what the game asks for, the text so far, the grid of keys
        // (text_entry.h) with the selected one lit, and what the buttons do.
        void drawEntry(float W, float H)
        {
            using namespace text_entry;
            const int s = g_scale, small = std::max(1, s - 1), big = s + 1;
            const float glyph = 8.0f * s, pad = glyph * 1.5f;
            const float cellW = glyph * 4, cellH = glyph * 2.8f, gap = std::max(2.0f, glyph * 0.15f);
            const float innerW = cellW * kColumns;
            const size_t smallChars = size_t(innerW / (8.0f * small));
            const std::vector<std::string> about = wrap(g_entryDescription, smallChars);
            // Each fits 2160p's 48 small characters across the grid
            const std::vector<std::string> hints = { "Type on a keyboard, or pick with the D-pad and A",
                                                     "X: delete   Y: space   Left stick click: abc/ABC",
                                                     "Start, Enter: done   B, Esc: cancel" };
            const float smallLine = 8.0f * small + glyph * 0.4f;
            // The title in big letters, or in normal ones when it is wider than the grid (THE GAME
            // CRASHED IN AN ONLINE MATCH), on more lines if it must be: never cut short
            const std::string titleText = g_entryTitle.empty() ? "ENTER TEXT" : g_entryTitle;
            const int titleScale = textWidth(titleText, big) <= innerW ? big : s;
            const std::vector<std::string> title = titleScale == big ? std::vector<std::string>{ titleText }
                                                                      : wrap(titleText, size_t(innerW / (8.0f * s)));
            const float titleLine = 8.0f * titleScale + glyph * 0.3f;
            const float titleH = title.size() * titleLine - glyph * 0.3f;
            const float headerH = glyph * 0.8f + titleH + glyph * 0.6f + about.size() * smallLine + glyph * 0.4f;
            const float fieldH = glyph * 2.6f;
            const float footerH = glyph * 0.7f + hints.size() * smallLine + glyph * 0.3f;
            const float panelW = innerW + pad * 2;
            const float panelH = headerH + pad * 0.7f + fieldH + smallLine + pad * 0.5f + cellH * kRows + pad * 0.7f + footerH;
            g_entryRect = { std::floor((W - panelW) / 2), std::floor((H - panelH) / 2), std::floor(panelW), std::floor(panelH) };
            const SDL_FRect& P = g_entryRect;
            fill(P, kPanel);

            // Header: the game's title for the field, and its description
            fill({ P.x, P.y, P.w, headerH }, kHeader);
            float y = P.y + glyph * 0.8f;
            for (size_t i = 0; i < title.size(); i++)
                text(P.x + pad, y + i * titleLine, titleScale, kText, title[i], innerW);
            y += titleH + glyph * 0.6f;
            for (const std::string& l : about)
            {
                text(P.x + pad, y, small, kDim, l);
                y += smallLine;
            }

            // The text so far, with the place of the next character; its end when it is too long to fit
            y = P.y + headerH + pad * 0.7f;
            const SDL_FRect field = { P.x + pad, y, innerW, fieldH };
            fill(field, { 8, 12, 22 });
            outline(field, kBorder, std::max(1.0f, float(s) * 0.5f));
            const bool full = g_entry.text.size() >= g_entry.maxLength;
            std::string shown = g_entry.shown();
            const size_t room = size_t((innerW - glyph * 1.6f) / glyph) - 1; // one for the cursor
            if (shown.size() > room) shown = ".." + shown.substr(shown.size() - (room - 2));
            const float tx = field.x + glyph * 0.8f, ty = field.y + (fieldH - glyph) / 2;
            const float tw = text(tx, ty, s, kText, shown);
            if (!full) text(tx + tw, ty, s, kGold, "_");
            y += fieldH + glyph * 0.3f;
            char count[48];
            std::snprintf(count, sizeof(count), "%zu of %zu", g_entry.text.size(), g_entry.maxLength);
            text(P.x + pad + innerW - textWidth(count, small), y, small, full ? kGold : kDim, count);
            y += smallLine - glyph * 0.3f + pad * 0.5f;

            // The keys
            constexpr Color kKey{ 30, 40, 60 };
            auto key = [&](const SDL_FRect& cell, const std::string& label, int scale, bool selected) {
                const SDL_FRect k = { cell.x + gap, cell.y + gap, cell.w - gap * 2, cell.h - gap * 2 };
                fill(k, selected ? kRowSel : kKey);
                if (selected) outline(k, kGold, std::max(2.0f, float(s) * 0.75f));
                text(k.x + (k.w - textWidth(label, scale)) / 2, k.y + (k.h - 8.0f * scale) / 2, scale, kText, label);
            };
            for (int r = 0; r < kCharRows; r++)
                for (int c = 0; c < kColumns; c++)
                    key({ P.x + pad + c * cellW, y + r * cellH, cellW, cellH }, std::string(1, g_entry.keyAt(r, c)), big,
                        g_entry.row == r && g_entry.column == c);
            const char* const actions[kBottomKeys] = { g_entry.lower ? "ABC" : "abc", "Space", "Delete", "Cancel", "Done" };
            for (int k = 0; k < kBottomKeys; k++)
                key({ P.x + pad + k * kBottomSpan * cellW, y + kCharRows * cellH, kBottomSpan * cellW, cellH }, actions[k], s,
                    g_entry.row == kCharRows && g_entry.bottomKey() == k);
            y += cellH * kRows + pad * 0.7f;

            // Footer
            fill({ P.x, y, P.w, P.y + P.h - y }, kHeader);
            y += glyph * 0.7f;
            for (const std::string& l : hints)
            {
                text(P.x + pad, y, small, kDim, l, innerW);
                y += smallLine;
            }
            outline(P, kBorder, std::max(2.0f, float(s)));
        }

        // Top-left: "28 fps  speed 94%" and, smaller, the longest frame. Its size comes from the widest
        // numbers it expects, so it doesn't change with the digits.
        void drawFps()
        {
            const int s = g_scale, small = std::max(1, s - 1);
            const float glyph = 8.0f * s, pad = glyph * 0.5f;
            const float w = std::max(textWidth("00 fps  speed 100%", s), textWidth("longest frame 0000 ms", small)) + pad * 2;
            const float h = glyph + 8.0f * small + pad * 3;
            g_fpsRect = { std::floor(glyph), std::floor(glyph), std::floor(w), std::floor(h) };
            const SDL_FRect& R = g_fpsRect;
            fill(R, kPanel);
            char fps[24], speed[24], longest[32];
            std::snprintf(fps, sizeof(fps), "%u fps", g_fps.frames);
            std::snprintf(speed, sizeof(speed), "speed %u%%", g_fps.speedPercent);
            std::snprintf(longest, sizeof(longest), "longest frame %u ms", g_fps.longestMs);
            const float x = R.x + pad, y = R.y + pad;
            const float fw = text(x, y, s, kText, fps);
            // Below 98% the game is visibly slower than real time (gpu/frame_stats.h)
            text(x + fw + glyph * 2, y, s, g_fps.speedPercent < 98 ? kGold : kText, speed, R.x + R.w - pad - (x + fw + glyph * 2));
            text(x, y + glyph + pad, small, kDim, longest, R.w - pad * 2);
        }

        // (Re)creates the CPU surface at this size; drops cached icons with the old renderer.
        bool ensureSurface(uint32_t w, uint32_t h)
        {
            if (g_surface && uint32_t(g_surface->w) == w && uint32_t(g_surface->h) == h) return true;
            for (auto& [_, t] : g_icons) if (t) SDL_DestroyTexture(t);
            g_icons.clear();
            if (g_sw) SDL_DestroyRenderer(g_sw);
            if (g_surface) SDL_DestroySurface(g_surface);
            g_sw = nullptr;
            g_surface = SDL_CreateSurface(int(w), int(h), SDL_PIXELFORMAT_RGBA32);
            if (g_surface) g_sw = SDL_CreateSoftwareRenderer(g_surface);
            if (!g_sw)
            {
                warn("[overlay] no software renderer: %s", SDL_GetError());
                return false;
            }
            g_scale = std::max(2, int(h / 360)); // 720p: 2, 1080p: 3, 1440p: 4, 2160p: 6
            return true;
        }

        void draw(uint32_t w, uint32_t h, bool backdrop)
        {
            if (backdrop)
            {
                SDL_SetRenderDrawColor(g_sw, 70, 90, 70, 255); // stands in for the game in a preview
                SDL_RenderClear(g_sw);
            }
            g_listRect = g_toastRect = g_fpsRect = g_entryRect = g_noticeRect = {};
            if (g_listOpen) drawList(float(w), float(h));
            if (g_listOpen && g_detail) drawDetail();
            if (g_entryOpen) drawEntry(float(w), float(h));
            if (g_toast) drawToast(float(w), float(h));
            if (g_notice) drawNotice(float(w), float(h));
            if (g_showFps && !g_listOpen) drawFps(); // last: on top, as its own upload and blit leave it
            SDL_FlushRenderer(g_sw);
        }

        // New unlocks join the queue; the pop-up shows them one after another, each with the chime.
        // None joins while the pop-ups are off (show_achievements), or while RecompLauncher shows
        // its own toast for them (#178): the list, if open, still shows them as unlocked.
        void updateToast()
        {
            uint64_t n = kernel::achievementUnlockCount();
            if (n != g_seenUnlocks)
            {
                std::vector<uint16_t> ids = kernel::unlockedSince(g_seenUnlocks);
                g_seenUnlocks = n;
                refreshList();
                const bool popUp = g_showAchievements && !recomp_achievements::quietToasts();
                for (uint16_t id : ids)
                    for (auto& a : g_list)
                        if (a.id == id && popUp) g_toastQueue.push_back(a);
                if (!popUp && !ids.empty())
                    info("[overlay] no pop-up for %zu unlock(s): %s", ids.size(),
                         g_showAchievements ? "RecompLauncher shows its own" : "show_achievements is off");
                g_dirty = true; // the list (if open) shows them as unlocked, the pop-up its "+N more"
            }
            const auto now = clock::now();
            if (g_toast && now >= g_toastUntil)
            {
                g_toast = false;
                g_dirty = true; // the list under it (if open) needs drawing again
            }
            if (!g_toast && !g_toastQueue.empty())
            {
                g_toastItem = g_toastQueue.front();
                g_toastQueue.pop_front();
                g_toast = true;
                g_toastUntil = now + std::chrono::milliseconds(int(kToastSeconds * 1000));
                g_dirty = true;
                apu::playUnlockSound();
                info("[overlay] pop-up: %s (%u G)%s", g_toastItem.label.c_str(), g_toastItem.gamerscore,
                     g_toastQueue.empty() ? "" : (", " + std::to_string(g_toastQueue.size()) + " more waiting").c_str());
            }
        }

        // The runtime's notices, one after another; a new one replaces the one showing
        void updateNotice()
        {
            const auto now = clock::now();
            if (kernel::noticePosted() && kernel::takeNotice(g_noticeItem))
            {
                g_notice = true;
                g_noticeUntil = now + std::chrono::milliseconds(int(kNoticeSeconds * 1000));
                g_dirty = true;
                if (!g_noticeItem.clipboard.empty() && !SDL_SetClipboardText(g_noticeItem.clipboard.c_str()))
                    warn("[overlay] nothing put on the clipboard: %s", SDL_GetError());
                info("[overlay] notice: %s", g_noticeItem.title.c_str());
            }
            else if (g_notice && now >= g_noticeUntil)
            {
                g_notice = false;
                g_dirty = true;
            }
        }

        // The friend-code panel (F2, View held with Y pressed, or Y in the list): only while online
        // play is connected and no match is being played (kernel::canJoinByCode). Not Guide: Steam
        // and the system take that button too, and opened their own over it.
        bool askFriendCode()
        {
            if (g_entryOpen || !kernel::canJoinByCode()) return false;
            kernel::askFriendCode();
            return true;
        }

        // A new second of the game's swaps (once a second): the readout's numbers
        void updateFps()
        {
            if (!g_showFps) return;
            const gpu::FrameSecond s = gpu::lastSecond();
            if (s.frames != g_fps.frames || s.longestMs != g_fps.longestMs || s.speedPercent != g_fps.speedPercent)
            {
                g_fps = s;
                g_fpsDirty = true;
            }
        }

        // ---- GPU resources ----
        void destroyGpu(VkDevice device)
        {
            if (g_gpu.map) vkUnmapMemory(device, g_gpu.stagingMemory);
            if (g_gpu.staging) vkDestroyBuffer(device, g_gpu.staging, nullptr);
            if (g_gpu.stagingMemory) vkFreeMemory(device, g_gpu.stagingMemory, nullptr);
            if (g_gpu.image) vkDestroyImage(device, g_gpu.image, nullptr);
            if (g_gpu.imageMemory) vkFreeMemory(device, g_gpu.imageMemory, nullptr);
            g_gpu = Gpu{};
        }

        bool createGpu(vkctx::Context& ctx, uint32_t w, uint32_t h)
        {
            destroyGpu(ctx.device);
            VkDeviceSize size = VkDeviceSize(w) * h * 4;
            VkBufferCreateInfo bci{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
            bci.size = size;
            bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
            VK_CHECK(vkCreateBuffer(ctx.device, &bci, nullptr, &g_gpu.staging));
            VkMemoryRequirements req;
            vkGetBufferMemoryRequirements(ctx.device, g_gpu.staging, &req);
            VkMemoryAllocateInfo mai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
            mai.allocationSize = req.size;
            mai.memoryTypeIndex = ctx.findMemory(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
            if (mai.memoryTypeIndex == UINT32_MAX) { warn("[overlay] no host-visible memory"); destroyGpu(ctx.device); return false; }
            VK_CHECK(vkAllocateMemory(ctx.device, &mai, nullptr, &g_gpu.stagingMemory));
            VK_CHECK(vkBindBufferMemory(ctx.device, g_gpu.staging, g_gpu.stagingMemory, 0));
            VK_CHECK(vkMapMemory(ctx.device, g_gpu.stagingMemory, 0, size, 0, &g_gpu.map));

            VkImageCreateInfo ici{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
            ici.imageType = VK_IMAGE_TYPE_2D;
            ici.format = VK_FORMAT_R8G8B8A8_UNORM; // SDL_PIXELFORMAT_RGBA32: bytes R, G, B, A
            ici.extent = { w, h, 1 };
            ici.mipLevels = 1;
            ici.arrayLayers = 1;
            ici.samples = VK_SAMPLE_COUNT_1_BIT;
            ici.tiling = VK_IMAGE_TILING_OPTIMAL;
            ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
            ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            VK_CHECK(vkCreateImage(ctx.device, &ici, nullptr, &g_gpu.image));
            vkGetImageMemoryRequirements(ctx.device, g_gpu.image, &req);
            mai.allocationSize = req.size;
            mai.memoryTypeIndex = ctx.findMemory(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            VK_CHECK(vkAllocateMemory(ctx.device, &mai, nullptr, &g_gpu.imageMemory));
            VK_CHECK(vkBindImageMemory(ctx.device, g_gpu.image, g_gpu.imageMemory, 0));
            g_gpu.width = w;
            g_gpu.height = h;
            info("[overlay] %ux%u overlay image (%.1f MB, made the first time something is shown)", w, h, double(size) / (1024 * 1024));
            return true;
        }

        void imageBarrier(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to, VkAccessFlags srcAccess,
                          VkAccessFlags dstAccess)
        {
            VkImageMemoryBarrier b{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
            b.oldLayout = from;
            b.newLayout = to;
            b.srcAccessMask = srcAccess;
            b.dstAccessMask = dstAccess;
            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = image;
            b.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        }

        void blitRect(VkCommandBuffer cmd, VkImage dst, const SDL_FRect& r)
        {
            if (r.w <= 0 || r.h <= 0) return;
            int32_t x0 = int32_t(r.x), y0 = int32_t(r.y);
            int32_t x1 = std::min(int32_t(r.x + r.w), int32_t(g_gpu.width)), y1 = std::min(int32_t(r.y + r.h), int32_t(g_gpu.height));
            if (x1 <= x0 || y1 <= y0) return;
            VkImageBlit blit{};
            blit.srcSubresource = blit.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            blit.srcOffsets[0] = blit.dstOffsets[0] = { x0, y0, 0 };
            blit.srcOffsets[1] = blit.dstOffsets[1] = { x1, y1, 1 };
            vkCmdBlitImage(cmd, g_gpu.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
                           VK_FILTER_NEAREST);
        }
    }

    bool handleEvent(const SDL_Event& e)
    {
        // The text-entry panel takes the keyboard while it is up: typed text, and the keys that
        // edit, confirm and cancel. F10-F12 and Alt+Enter stay the window's.
        if (g_entryOpen)
        {
            if (e.type == SDL_EVENT_TEXT_INPUT)
            {
                if (g_entry.typeUtf8(e.text.text)) g_dirty = true;
                return true;
            }
            if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN || e.type == SDL_EVENT_MOUSE_WHEEL) return true;
            if (e.type != SDL_EVENT_KEY_DOWN) return false;
            switch (e.key.key)
            {
            case SDLK_RETURN:
            case SDLK_KP_ENTER:
                if (e.key.mod & SDL_KMOD_ALT) return false;
                if (!e.key.repeat) closeEntry(true);
                return true;
            case SDLK_ESCAPE:
                if (!e.key.repeat) closeEntry(false);
                return true;
            case SDLK_BACKSPACE:
                if (g_entry.backspace()) g_dirty = true;
                return true;
            case SDLK_UP: g_entry.move(0, -1); g_dirty = true; return true;
            case SDLK_DOWN: g_entry.move(0, 1); g_dirty = true; return true;
            case SDLK_LEFT: g_entry.move(-1, 0); g_dirty = true; return true;
            case SDLK_RIGHT: g_entry.move(1, 0); g_dirty = true; return true;
            case SDLK_F1: return true; // not the achievements list over it
            default: return false;
            }
        }
        // The mouse, while the list is open: a click reads a row or goes back, the wheel scrolls
        if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN || e.type == SDL_EVENT_MOUSE_WHEEL)
        {
            if (!g_listOpen) return false;
            if (e.type == SDL_EVENT_MOUSE_WHEEL)
            {
                int n = e.wheel.integer_y;
                if (e.wheel.direction == SDL_MOUSEWHEEL_FLIPPED) n = -n;
                if (n) move(-n);
                return true;
            }
            // Window coordinates to the overlay's pixels: it is the swapchain's size, the window's
            // in pixels (more than its size in points on a scaled display)
            SDL_Window* window = SDL_GetWindowFromID(e.button.windowID);
            int w = 0, h = 0;
            if (e.button.button == SDL_BUTTON_LEFT && window && g_surface && SDL_GetWindowSize(window, &w, &h) && w > 0 && h > 0)
                click(e.button.x * float(g_surface->w) / float(w), e.button.y * float(g_surface->h) / float(h));
            return true;
        }
        if (e.type != SDL_EVENT_KEY_DOWN) return false;
        SDL_Keycode k = e.key.key;
        if (k == SDLK_F2 && kernel::canJoinByCode())
        {
            if (!e.key.repeat) askFriendCode();
            return true;
        }
        if (k == SDLK_F3 && kernel::canJoinByCode() && !g_entryOpen)
        {
            if (!e.key.repeat) kernel::askOnlineName(); // in a match lobby, a notice that it can't be now
            return true;
        }
        if (k == SDLK_F4 && !(e.key.mod & SDL_KMOD_ALT) && kernel::canJoinByCode() && !g_entryOpen) // Alt+F4 closes the window
        {
            if (!e.key.repeat) kernel::askReport(); // with nobody to report, a notice that says so
            return true;
        }
        if (k == SDLK_F1)
        {
            if (!g_showAchievements) return false; // the list is off (show_achievements): not our key
            if (!e.key.repeat) setOpen(!g_listOpen);
            return true;
        }
        if (!g_listOpen) return false;
        switch (k)
        {
        case SDLK_RETURN:
        case SDLK_KP_ENTER:
            if (e.key.mod & SDL_KMOD_ALT) return false; // Alt+Enter: full screen (presenter.cpp)
            if (!e.key.repeat) setDetail(!g_detail);
            return true;
        case SDLK_BACKSPACE: setDetail(false); return true;
        case SDLK_ESCAPE:
            if (g_detail) setDetail(false);
            else setOpen(false);
            return true;
        case SDLK_UP: move(-1); return true;
        case SDLK_DOWN: move(1); return true;
        case SDLK_PAGEUP: move(-g_rowsVisible); return true;
        case SDLK_PAGEDOWN: move(g_rowsVisible); return true;
        case SDLK_HOME: move(-int(g_list.size())); return true;
        case SDLK_END: move(int(g_list.size())); return true;
        default: return false;
        }
    }

    void handlePad(uint32_t presses)
    {
        openEntryIfAsked();
        {
            // View + Y works only at the menus with online play connected: the log says when that changes
            static bool joinable = false;
            const bool now = kernel::canJoinByCode();
            if (now != joinable)
            {
                joinable = now;
                info("[overlay] %s", now ? "the friend-code panel can be opened now (F2, or View + Y)"
                                         : "the friend-code panel can't be opened now (a match is being played, or online play isn't connected)");
            }
            const bool free = !g_entryOpen && !g_listOpen;
            hid::setCodeChordsArmed(free && now, free && kernel::canChangeOnlineName(), free && kernel::canReportPlayer());
        }
        if (!presses) return;
        if (g_entryOpen)
        {
            if (presses & (kB | kBack)) { closeEntry(false); return; }
            if (presses & kStart) { closeEntry(true); return; }
            if (presses & kUp) g_entry.move(0, -1);
            if (presses & kDown) g_entry.move(0, 1);
            if (presses & kLeft) g_entry.move(-1, 0);
            if (presses & kRight) g_entry.move(1, 0);
            if (presses & kX) g_entry.backspace();
            if (presses & kY) g_entry.type(u' ');
            if (presses & kLs) g_entry.lower = !g_entry.lower;
            entryAction((presses & kA) ? g_entry.press() : text_entry::Action::None);
            return;
        }
        if ((presses & kCodeChord) && askFriendCode()) return;
        if ((presses & kNameChord) && !g_entryOpen && kernel::canChangeOnlineName())
        {
            kernel::askOnlineName();
            return;
        }
        if ((presses & kReportChord) && !g_entryOpen && kernel::canReportPlayer())
        {
            kernel::askReport();
            return;
        }
        if ((presses & kGuide) && g_showAchievements) { setOpen(!g_listOpen); return; }
        if (!g_listOpen) return;
        if ((presses & kY) && askFriendCode()) return; // openEntryIfAsked closes the list
        if (presses & (kB | kBack))
        {
            if (g_detail) setDetail(false);
            else setOpen(false);
            return;
        }
        if (presses & kA) { setDetail(!g_detail); return; }
        if (presses & kUp) move(-1);
        if (presses & kDown) move(1);
        if (presses & kLb) move(-g_rowsVisible);
        if (presses & kRb) move(g_rowsVisible);
    }

    void record(vkctx::Context& ctx, VkCommandBuffer cmd, VkImage dst, VkExtent2D extent)
    {
        updateToast();
        updateNotice();
        updateFps();
        const bool fpsShown = g_showFps && !g_listOpen;
        if (!g_listOpen && !g_toast && !fpsShown && !g_entryOpen && !g_notice) return; // hidden: nothing recorded
        if (!extent.width || !extent.height) return;
        if (g_gpu.width != extent.width || g_gpu.height != extent.height)
        {
            if (!createGpu(ctx, extent.width, extent.height)) return;
            g_dirty = true;
        }
        if (!ensureSurface(extent.width, extent.height)) return;

        if (g_dirty)
        {
            draw(extent.width, extent.height, false);
            // Rows of the surface into the tightly packed staging buffer
            const uint8_t* src = static_cast<const uint8_t*>(g_surface->pixels);
            uint8_t* out = static_cast<uint8_t*>(g_gpu.map);
            const size_t row = size_t(extent.width) * 4;
            for (uint32_t y = 0; y < extent.height; y++)
                std::memcpy(out + y * row, src + size_t(y) * g_surface->pitch, row);
            imageBarrier(cmd, g_gpu.image, g_gpu.written ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
            VkBufferImageCopy copy{};
            copy.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            copy.imageExtent = { extent.width, extent.height, 1 };
            vkCmdCopyBufferToImage(cmd, g_gpu.staging, g_gpu.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
            imageBarrier(cmd, g_gpu.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                         VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
            g_gpu.written = true;
            g_dirty = false;
            g_fpsDirty = false;
        }
        else if (g_fpsDirty && fpsShown)
        {
            // Only the readout changed: redraw it and upload its rectangle. The staging buffer keeps
            // the surface's layout, so the copy reads its rows in place (bufferRowLength).
            drawFps();
            SDL_FlushRenderer(g_sw);
            const uint32_t x0 = uint32_t(g_fpsRect.x), y0 = uint32_t(g_fpsRect.y);
            const uint32_t x1 = std::min(uint32_t(g_fpsRect.x + g_fpsRect.w), extent.width);
            const uint32_t y1 = std::min(uint32_t(g_fpsRect.y + g_fpsRect.h), extent.height);
            if (x1 > x0 && y1 > y0)
            {
                const uint8_t* src = static_cast<const uint8_t*>(g_surface->pixels);
                uint8_t* out = static_cast<uint8_t*>(g_gpu.map);
                const size_t row = size_t(extent.width) * 4;
                for (uint32_t y = y0; y < y1; y++)
                    std::memcpy(out + y * row + size_t(x0) * 4, src + size_t(y) * g_surface->pitch + size_t(x0) * 4, size_t(x1 - x0) * 4);
                imageBarrier(cmd, g_gpu.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                             VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
                VkBufferImageCopy copy{};
                copy.bufferOffset = (VkDeviceSize(y0) * extent.width + x0) * 4;
                copy.bufferRowLength = extent.width;
                copy.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
                copy.imageOffset = { int32_t(x0), int32_t(y0), 0 };
                copy.imageExtent = { x1 - x0, y1 - y0, 1 };
                vkCmdCopyBufferToImage(cmd, g_gpu.staging, g_gpu.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
                imageBarrier(cmd, g_gpu.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                             VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
            }
            g_fpsDirty = false;
        }
        // The game's blit into dst comes first in this command buffer: order our writes after it.
        VkMemoryBarrier mb{ VK_STRUCTURE_TYPE_MEMORY_BARRIER };
        mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
        if (g_listOpen) blitRect(cmd, dst, g_listRect);
        if (g_entryOpen) blitRect(cmd, dst, g_entryRect);
        if (g_toast) blitRect(cmd, dst, g_toastRect);
        if (g_notice) blitRect(cmd, dst, g_noticeRect);
        if (fpsShown) blitRect(cmd, dst, g_fpsRect);
    }

    void setShowAchievements(bool on) { g_showAchievements = on; }

    void setShowFps(bool on)
    {
        g_showFps = on;
        g_dirty = true;
    }

    void destroy(VkDevice device)
    {
        destroyGpu(device);
        for (auto& [_, t] : g_icons) if (t) SDL_DestroyTexture(t);
        g_icons.clear();
        if (g_sw) SDL_DestroyRenderer(g_sw);
        if (g_surface) SDL_DestroySurface(g_surface);
        g_sw = nullptr;
        g_surface = nullptr;
    }

    bool writePreview(const char* path, uint32_t width, uint32_t height, bool detail, bool keyboard, bool friendCode)
    {
        if (!ensureSurface(width, height)) return false;
        if (friendCode)
        {
            // What kernel/xsession.cpp asks for and posts (askFriendCode, XamShowFriendsUI), part typed
            g_entryTitle = "JOIN A FRIEND'S MATCH";
            g_entryDescription = "Enter the friend code your friend's game shows in the match lobby, under Invite Friends.";
            g_entry = text_entry::State{};
            g_entry.text = u"K7M-2";
            g_entry.maxLength = 7;
            g_entry.row = 1;
            g_entry.column = 4;
            g_entryOpen = true;
            g_notice = true;
            g_noticeItem = { "FRIEND CODE  K7M-2QX", "Copied. Your friend presses F2 (or View + Y) and enters it.", {} };
            draw(width, height, true);
            bool ok = SDL_SavePNG(g_surface, path);
            if (!ok) warn("[overlay] could not write %s: %s", path, SDL_GetError());
            return ok;
        }
        if (keyboard)
        {
            // The panel as the game's team name field would open it, a few keys in
            g_entryTitle = "TEAM NAME";
            g_entryDescription = "Enter a name for your team.";
            g_entry = text_entry::State{};
            g_entry.text = u"MY TEAM";
            g_entry.maxLength = 15;
            g_entry.row = 2;
            g_entry.column = 3;
            g_entryOpen = true;
            draw(width, height, true);
            bool ok = SDL_SavePNG(g_surface, path);
            if (!ok) warn("[overlay] could not write %s: %s", path, SDL_GetError());
            return ok;
        }
        refreshList();
        g_listOpen = true;
        g_selected = 0;
        for (size_t i = 0; i < g_list.size(); i++)
            if (g_list[i].unlocked) { g_selected = int(i); break; }
        if (detail)
        {
            // The one with the longest text it would show, to check the wrapping
            size_t longest = 0;
            for (size_t i = 0; i < g_list.size(); i++)
            {
                const auto& a = g_list[i];
                const size_t n = (a.secret && !a.unlocked) ? 0 : (a.unlocked ? a.description : a.unachieved).size();
                if (n > longest) { longest = n; g_selected = int(i); }
            }
            g_detail = !g_list.empty();
        }
        g_toast = !g_list.empty() && !g_detail; // the card is what's being checked
        g_toastQueue.clear();
        if (g_toast) g_toastItem = g_list[size_t(g_selected)];
        if (g_list.size() > 1) g_toastQueue.push_back(g_list[0]); // shows "+1 more"
        if (g_showFps)
        {
            // No game runs here: sample numbers, with the list closed so the readout shows
            g_fps = { 28, 52, 94 };
            g_listOpen = false;
        }
        draw(width, height, true);
        bool ok = SDL_SavePNG(g_surface, path);
        if (!ok) warn("[overlay] could not write %s: %s", path, SDL_GetError());
        return ok;
    }
}
