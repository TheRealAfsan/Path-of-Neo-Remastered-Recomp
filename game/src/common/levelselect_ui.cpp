// LOCAL (PON): developer level select overlay (F7), --warp, developer_tools setting. research\levelselect.md.
// Host side (render thread, ImGui). The level table, the warp and the cheats are in src/game/levelselect.cpp.
//   settings.toml: developer_tools = true  (launcher: Developer page). Off by default: F7 does nothing, no log lines.
//   --warp <level:section | name>  or  PON_WARP=...  starts straight into that level (works with developer_tools off).
//   PON_DEVTOOLS=1 turns the tools on for one run (self-tests). PON_LS_SCRIPT="40:f7,42:down:3,44:enter" posts keys.
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <imgui.h>

#include "app/app.h"
#include "app/launcher_api.h"
#include "core/input.h"
#include "core/log.h"
#include "game/levelselect.h"

bool pon_developer_tools = false;  // settings key developer_tools
bool pon_dev_unlock_all = true;  // LOCAL (PON): settings key dev_unlock_all, on by default
bool pon_dev_god = false;          // settings are not kept: a new run starts mortal

namespace {
using Clock = std::chrono::steady_clock;
std::atomic<bool> g_open{false};
std::mutex g_mu;
int g_row = 0, g_top = 0;
std::string g_toast;
Clock::time_point g_toast_at;

bool EnvDev() { static const bool on = [] { const char* t = std::getenv("PON_DEVTOOLS"); return t && *t && *t != '0'; }(); return on; }
bool Dev() { return pon_developer_tools || EnvDev(); }
void Toast(const std::string& s) { std::lock_guard l(g_mu); g_toast = s; g_toast_at = Clock::now(); }

std::string WarpArg() {
    if (const char* v = std::getenv("PON_WARP"); v && *v) return v;
    const wchar_t* cl = GetCommandLineW();
    const wchar_t* p = std::wcsstr(cl, L"--warp");
    if (!p) return {};
    p += 6;
    while (*p == L' ' || *p == L'=') p++;
    std::wstring w;
    if (*p == L'"') { p++; while (*p && *p != L'"') w += *p++; }
    else while (*p && *p != L' ') w += *p++;
    std::string s;
    for (wchar_t c : w) s += char(c);
    return s;
}

bool Blocked() { return app::LauncherOverGame(); }
}  // namespace

// kGame.pad: after a warp, A is pulsed while an in-engine cutscene is drawn (only with PON_WARP_SKIP_BTN=1: it did not skip anything)
bool PonRimPressA();  // game/rimplay.cpp
void PonLevelSelectPad(int port, input::Pad& pad) {
    if (port == 0 && PonRimPressA()) pad.analog[0] = 0xFF;  // LOCAL (PON) agent/flicker: a scene test stands at a message (rimplay.cpp)
    if (port != 0 || !pon_ls::WarpSkipping()) return;
    static const bool off = [] { const char* v = std::getenv("PON_WARP_SKIP_BTN"); return !(v && *v == '1'); }();  // A does not skip these cutscenes: off unless asked
    if (off || app::CutsceneFreshMs() > 250) return;
    const int64_t ms = int64_t(GetTickCount64());
    static int64_t lastlog = 0;
    if (ms - lastlog > 3000) { lastlog = ms; LOGR("levelselect: pulsing A to skip the cutscene"); }
    if (ms % 500 < 120) pad.analog[0] = 0xFF;
}

bool PonLevelSelectOpen() { return g_open; }

// LOCAL (PON): dev_unlock_all / PON_UNLOCK=1 (with developer tools): the real save folder is never touched. The game runs on a copy
// (hdd_dev<N> beside hdd<N>, made fresh at every start), so whatever the unlocked menus make the game save stays in the copy.
// UWP PORT: the choice is fixed once the save drive is picked: the settings menu can change it while the game runs, and saves and
// checkpoint must stay in the drive this run started with. The menu's choice counts from the next start.
static std::atomic<int> g_unlock_run{-1};
bool PonDevUnlockWanted() {
    if (const int run = g_unlock_run; run >= 0) return run != 0;
    static const bool env = [] { const char* t = std::getenv("PON_UNLOCK"); return t && *t && *t != '0'; }();
    return pon_dev_unlock_all || env;  // LOCAL (PON): a normal launcher option now, no developer tools needed
}

std::wstring PonDevHddName(const std::wstring& hdd) {
    g_unlock_run = PonDevUnlockWanted() ? 1 : 0;  // UWP PORT
    pon_ls::SetUnlockAll(PonDevUnlockWanted());
    LOGR("levelselect: unlock everything is %s for this run", PonDevUnlockWanted() ? "on" : "off");
    if (std::getenv("PON_TEST_SAVES")) {  // UWP PORT: a test run keeps away from the player's saves and checkpoint
        const wchar_t* t = PonDevUnlockWanted() ? L"hdd_test" : L"hdd_test_normal";
        LOGR("test run: its own save drive %ls", t);
        return t;
    }
    if (!PonDevUnlockWanted()) return hdd;
    // LOCAL (PON): this runs after the launcher, so the toggle the player set there is known. PonLevelSelectInit ran before the
    // launcher, with the setting still off, and the unlock never started (levels stayed locked)
    pon_ls::Enable(true);
    pon_ls::SetUnlockAll(true);
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path src = app::ExeDir() / hdd, dst = app::ExeDir() / (hdd + L"_dev");
    // UWP PORT: with the switch in the settings menu the player goes back and forth, so the two sets of saves stay apart: once the
    // unlocked set is there, nothing from the normal one replaces it (below, a newer normal save would delete the unlocked one)
    if (app::ConsoleLook() && fs::exists(dst / "E" / "UDATA", ec)) {
        LOGR("levelselect: unlock all is on: its own saves (%ls) are used as they are", dst.c_str());
        return hdd + L"_dev";
    }
    ec.clear();
    // LOCAL (PON) agent/unlock: the copy is KEPT between runs (it was wiped at every start, so a game started in this mode was gone
    // the next time and the player had to start a new game again). Each start adds what the real drive has and the copy lacks, and
    // a save folder the player has since played in normal mode (newer in the real drive) replaces the copy's.
    fs::create_directories(dst, ec);
    int added = 0, refreshed = 0;
    if (fs::exists(src, ec)) {
        auto newest = [](const fs::path& dir) {
            fs::file_time_type t{};
            std::error_code e;
            for (fs::recursive_directory_iterator i(dir, e), end; !e && i != end; i.increment(e)) {
                std::error_code e2;
                if (i->is_regular_file(e2)) t = std::max(t, i->last_write_time(e2));
            }
            return t;
        };
        const fs::path udata = fs::path("E") / "UDATA";
        for (fs::directory_iterator ti(src / udata, ec), tend; !ec && ti != tend; ti.increment(ec)) {
            if (!ti->is_directory()) continue;
            for (fs::directory_iterator si(ti->path(), ec), send; !ec && si != send; si.increment(ec)) {
                if (!si->is_directory()) continue;
                const fs::path rel = udata / ti->path().filename() / si->path().filename(), d = dst / rel;
                std::error_code e;
                if (!fs::exists(d, e)) added++;
                else if (newest(si->path()) > newest(d)) { fs::remove_all(d, e); refreshed++; }
                else continue;
                fs::create_directories(d, e);
                fs::copy(si->path(), d, fs::copy_options::recursive | fs::copy_options::overwrite_existing, e);
            }
        }
        ec.clear();
        fs::copy(src, dst, fs::copy_options::recursive | fs::copy_options::skip_existing, ec);  // anything else the copy lacks
    }
    LOGR("levelselect: unlock all is on: the game uses its own copy of the save drive (%ls, kept between runs; %d save(s) added, %d "
         "refreshed from the real drive), the real saves are not touched", dst.c_str(), added, refreshed);
    return hdd + L"_dev";
}

void PonLevelSelectInit() {
    pon_ls::Enable(true);  // LOCAL (PON): the tick keeps every level open (levelselect.cpp ApplyUnlock)
    if (Dev()) pon_ls::Enable(true);
    if (PonDevUnlockWanted()) {
        pon_ls::Enable(true);  // the unlock runs on the level-select tick (no overlay, god mode or warp comes with it)
        pon_ls::SetUnlockAll(true);
    }
    if (Dev()) { if (const char* f = std::getenv("PON_DEV_FOCUS"); f && *f && *f != '0') pon_ls::SetFocus(true); }
    if (std::wcsstr(GetCommandLineW(), L"--no-skip")) _putenv("PON_WARP_SKIP=0");
    const std::string warp = WarpArg();
    if (!warp.empty()) {
        pon_ls::Enable(true);  // a warp needs the tick; it does not turn the overlay or the cheats on by itself
        pon_ls::StartupWarp(warp);
        LOGR("levelselect: --warp %s", warp.c_str());
    }
    if (const char* g = std::getenv("PON_GOD"); g && *g && *g != '0') pon_ls::SetGod(true);
    if (const char* v = std::getenv("PON_LS_SCRIPT"); v && *v) {
        std::thread([s = std::string(v)] {
            const auto start = Clock::now();
            size_t pos = 0;
            while (pos < s.size()) {
                size_t end = s.find(',', pos);
                if (end == std::string::npos) end = s.size();
                const std::string tok = s.substr(pos, end - pos);
                pos = end + 1;
                char name[16] = {};
                double at = 0;
                int count = 1;
                if (std::sscanf(tok.c_str(), "%lf:%15[^:]:%d", &at, name, &count) < 2) continue;
                static const struct { const char* n; int vk; } kKeys[] = {
                    {"f7", VK_F7}, {"esc", VK_ESCAPE}, {"up", VK_UP}, {"down", VK_DOWN}, {"pgup", VK_PRIOR},
                    {"pgdn", VK_NEXT}, {"enter", VK_RETURN}, {"g", 'G'}, {"c", 'C'}, {"w", 'W'}, {"f", 'F'}};
                int vk = 0;
                for (const auto& k : kKeys) if (!std::strcmp(k.n, name)) vk = k.vk;
                if (!vk) continue;
                std::this_thread::sleep_until(start + std::chrono::milliseconds(int64_t(at * 1000)));
                for (int i = 0; i < std::max(1, count); i++) {
                    if (HWND w = static_cast<HWND>(app::Window())) {
                        PostMessageW(w, WM_KEYDOWN, WPARAM(vk), 1);
                        PostMessageW(w, WM_KEYUP, WPARAM(vk), LPARAM(0xC0000001));
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(120));
                }
            }
        }).detach();
    }
}

bool PonLevelSelectMessage(void*, uint32_t m, uintptr_t wp, intptr_t lp, intptr_t* result) {
    if (m != WM_KEYDOWN || !Dev()) return false;
    const bool repeat = (lp & (1 << 30)) != 0;
    if (wp == VK_F7) {
        if (!repeat && (g_open || !Blocked())) {
            g_open = !g_open;
            LOGR("levelselect: overlay %s", g_open ? "open" : "closed");
        }
        *result = 0;
        return true;
    }
    if (!g_open) return false;
    const auto levels = pon_ls::Levels();
    const int n = int(levels.size());
    std::lock_guard l(g_mu);
    switch (wp) {
        case VK_ESCAPE: if (!repeat) g_open = false; break;
        case VK_UP: if (n) g_row = (g_row + n - 1) % n; break;
        case VK_DOWN: if (n) g_row = (g_row + 1) % n; break;
        case VK_PRIOR: g_row = std::max(0, g_row - 12); break;
        case VK_NEXT: if (n) g_row = std::min(n - 1, g_row + 12); break;
        case VK_RETURN:
            if (!repeat && g_row < n) {
                if (!levels[g_row].present) { g_toast = "That level has no data file (debug entry): not warping"; g_toast_at = Clock::now(); break; }
                pon_ls::Request(levels[g_row].level, levels[g_row].section);
                g_toast = "Warping to " + levels[g_row].id;
                g_toast_at = Clock::now();
                g_open = false;
            }
            break;
        case 'G': if (!repeat) { pon_ls::SetGod(!pon_ls::God()); g_toast = pon_ls::God() ? "God mode ON" : "God mode off"; g_toast_at = Clock::now(); } break;
        case 'W': if (!repeat) { pon_ls::GiveWeapons(); g_toast = "Weapons: ammo topped up"; g_toast_at = Clock::now(); } break;
        case 'F': if (!repeat) { pon_ls::SetFocus(!pon_ls::Focus()); g_toast = pon_ls::Focus() ? "Focus ability ON" : "Focus ability off"; g_toast_at = Clock::now(); } break;
        case 'C': if (!repeat) { pon_ls::SkipCutscene(); g_toast = "Films end at once for 4 s"; g_toast_at = Clock::now(); } break;
        default: return false;
    }
    *result = 0;
    return true;
}

void PonLevelSelectUi() {
    if (!Dev()) return;
    ImGuiIO& io = ImGui::GetIO();
    const float h = io.DisplaySize.y;
    const float scale = std::max(0.6f, h / 1080.0f * 1.15f);
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                                   ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings |
                                   ImGuiWindowFlags_AlwaysAutoResize;
    std::lock_guard l(g_mu);
    if (!g_toast.empty()) {
        const float age = std::chrono::duration<float>(Clock::now() - g_toast_at).count();
        if (age > 2.5f) g_toast.clear();
        else {
            ImGui::SetNextWindowBgAlpha(0.8f);
            ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, h * 0.84f), ImGuiCond_Always, ImVec2(0.5f, 1));
            ImGui::Begin("##pon_ls_toast", nullptr, flags);
            ImGui::SetWindowFontScale(scale);
            ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1), "%s", g_toast.c_str());
            ImGui::End();
        }
    }
    if (!g_open) return;
    const auto levels = pon_ls::Levels();
    int cl, cs;
    pon_ls::CurrentLevel(&cl, &cs);
    ImGui::SetNextWindowBgAlpha(0.85f);
    ImGui::SetNextWindowPos(ImVec2(h * 0.02f, h * 0.02f), ImGuiCond_Always);
    ImGui::Begin("##pon_ls", nullptr, flags);
    ImGui::SetWindowFontScale(scale);
    ImGui::TextColored(ImVec4(1, 0.9f, 0.4f, 1), "LEVEL SELECT   now [%d,%d]", cl, cs);
    ImGui::TextColored(ImVec4(0.65f, 0.65f, 0.65f, 1), "Up/Down PgUp/PgDn  Enter warp  G god:%s  W weapons+ammo  F focus:%s  C end film  F7/Esc close",
                       pon_ls::God() ? "ON" : "off", pon_ls::Focus() ? "ON" : "off");
    ImGui::Separator();
    if (levels.empty()) ImGui::Text("(the game has not built its level table yet)");
    const int n = int(levels.size()), rows = 24;
    g_row = std::clamp(g_row, 0, std::max(0, n - 1));
    if (g_row < g_top) g_top = g_row;
    if (g_row >= g_top + rows) g_top = g_row - rows + 1;
    for (int i = g_top; i < std::min(n, g_top + rows); i++) {
        const auto& e = levels[i];
        const bool sel = i == g_row, here = e.level == cl && e.section == cs;
        ImGui::TextColored(!e.present ? ImVec4(0.45f, 0.45f, 0.45f, 1) : sel ? ImVec4(0.3f, 1, 0.4f, 1) : here ? ImVec4(1, 0.8f, 0.3f, 1) : ImVec4(0.85f, 0.85f, 0.85f, 1),
                           "%s [%2d,%d] %-28s %s", sel ? ">" : " ", e.level, e.section, e.id.c_str(), (e.name + (e.present ? "" : "  (no data: crashes)")).c_str());
    }
    ImGui::End();
}

namespace {
app::launcher::RegisterRow r_dev("Developer", app::launcher::Toggle("Developer tools", &pon_developer_tools,
    "For testing: F7 opens a level select overlay (warp to any level and section, god mode). Every level and section "
    "can be warped to without unlocking it. Off for normal play."));
app::launcher::RegisterRow r_dev2("Game", app::launcher::Toggle("Unlock everything", &pon_dev_unlock_all,
    "Every level is already open. This adds every move and combo, the movies, making-of, cheats and extras. Your real saves are never touched: "
    "while this is on the game plays on its own copy of your save folder (games started in this mode are kept there, apart from your real saves). "
    "Takes effect when you press Play. On by default: turn it off to earn moves and extras as you play."));
}  // namespace
