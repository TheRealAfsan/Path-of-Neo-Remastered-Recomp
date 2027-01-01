// LOCAL (PON): developer level select / warp (agent/levelselect). research\levelselect.md.
// The game's level table: [[0x2EEC54]+0x180] beats (the "level" of ScheduleLoadLevel), array [[0x2EEC54]+0x18C] of 12-byte
// beat records {u32 count, u32 ?, u32 entries}, entries 0x34 bytes each (the "section"): +4 id, +0xC display name,
// +0x10 level file, +0x14 internal name, +0x18 byte flag. ScheduleLoadLevel is cdecl 0x1383B3 (level, section, 0, 0): it
// stores them at 0x2EED4C/0x2EED50 and the game loads at the next frame boundary.
#include "xdk/hle.h"
#include "kernel/memory.h"

#define NOMINMAX
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cctype>
#include <filesystem>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <string>
#include <vector>

#include "app/app.h"
#include "core/log.h"
#include "game/levelselect.h"
#include "gpu/backend.h"  // LOCAL (PON): g_pon_level

namespace {
constexpr uint32_t kGameState = 0x2EEC54;
constexpr uint32_t kSchedule = 0x1383B3;

std::mutex g_mu;
std::vector<pon_ls::Level> g_levels;
bool g_dumped = false;

std::atomic<int> g_req_level{-1}, g_req_section{0};
std::atomic<bool> g_god{false}, g_enabled{false}, g_unlock{false}, g_give{false}, g_focus{false};
std::atomic<int64_t> g_skip_until{0};
std::atomic<int64_t> g_warp_ms{0};
int64_t NowMs() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
std::string g_spec;           // --warp / PON_WARP: "level:section" or a level's name, fired once after start-up
bool g_spec_done = true;
uint32_t g_ready_frames = 0;  // frames since the table was first read

std::string Str(uint32_t p) {
    std::string s;
    if (!p) return s;
    for (int i = 0; i < 160; i++) {
        const char c = char(kernel::R32(p + (i & ~3)) >> (8 * (i & 3)));
        if (!c) break;
        s += c;
    }
    return s;
}

// the level's data file (assets\Levels\<name>.lvl_3): the debug levels in the table (Gun Range, test levels) have none and crash
bool HasDataUncached(const std::string& file);
// LOCAL (PON) agent/perflow: ReadTable runs every 30 frames and asked the disk about every level each time (a 25-35 ms frame
// every 0.3 s: 60% of the long frames were this); the answer cannot change while the game runs, so it is asked once per file
bool HasData(const std::string& file) {
    static std::unordered_map<std::string, bool> cache;
    static const bool nocache = std::getenv("PON_LS_NOCACHE") != nullptr;  // before/after measurements only
    if (nocache) return HasDataUncached(file);
    auto it = cache.find(file);
    if (it != cache.end()) return it->second;
    return cache[file] = HasDataUncached(file);
}
bool HasDataUncached(const std::string& file) {
    static const std::filesystem::path dir = app::ExeDir() / "../../../assets/Levels";
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec)) return true;  // layout unknown: do not hide anything
    const size_t a = file.find_last_of("\\/"), b = file.find_last_of('.');
    if (b == std::string::npos) return false;
    return std::filesystem::exists(dir / (file.substr(a == std::string::npos ? 0 : a + 1, b - (a == std::string::npos ? 0 : a + 1)) + ".lvl_3"), ec);
}

void ReadTable() {
    const uint32_t gs = kernel::R32(kGameState);
    if (!gs) return;
    const uint32_t beats = kernel::R32(gs + 0x180), arr = kernel::R32(gs + 0x18C);
    if (!beats || beats > 64 || !arr) return;
    std::vector<pon_ls::Level> v;
    for (uint32_t b = 0; b < beats; b++) {
        const uint32_t rec = arr + b * 12, count = kernel::R32(rec), ents = kernel::R32(rec + 8);
        if (count > 64 || !ents) continue;
        for (uint32_t s = 0; s < count; s++) {
            const uint32_t e = ents + s * 0x34;
            pon_ls::Level l;
            l.level = int(b);
            l.section = int(s);
            l.id = Str(kernel::R32(e + 0x14));
            l.name = Str(kernel::R32(e + 0xC));
            l.file = Str(kernel::R32(e + 0x10));
            l.flag = kernel::R32(e + 0x18) & 0xFF;
            l.deps = Str(kernel::R32(e + 0x1C));
            l.present = HasData(l.file);
            v.push_back(std::move(l));
        }
    }
    std::lock_guard lock(g_mu);
    if (v.size() != g_levels.size() || !g_dumped) {
        g_levels = std::move(v);
        if (!g_dumped) {
            g_dumped = true;
            for (const auto& l : g_levels)
                LOGR("levelselect: [%d,%d] %s | %s | %s | flag %d | data %d | %s", l.level, l.section, l.id.c_str(), l.name.c_str(), l.file.c_str(), l.flag, l.present, l.deps.c_str());
        }
    }
}

uint32_t ReadyDelay() {
    static const uint32_t d = std::getenv("PON_WARP_DELAY") ? uint32_t(std::atoi(std::getenv("PON_WARP_DELAY"))) : 150;
    return d;
}

bool IEq(const std::string& a, const char* b) {
    if (a.size() != std::strlen(b)) return false;
    for (size_t i = 0; i < a.size(); i++)
        if (std::tolower((unsigned char)a[i]) != std::tolower((unsigned char)b[i])) return false;
    return true;
}
bool IFind(const std::string& hay, const std::string& needle) {
    std::string h, n;
    for (char c : hay) h += char(std::tolower((unsigned char)c));
    for (char c : needle) n += char(std::tolower((unsigned char)c));
    return h.find(n) != std::string::npos;
}

// "4:0", "4" (section 0), an internal name (B2_Rat_Maze) or part of a name
bool Resolve(const std::string& spec, int* level, int* section) {
    int a, b;
    if (std::sscanf(spec.c_str(), "%d:%d", &a, &b) == 2) { *level = a; *section = b; return true; }
    char* end = nullptr;
    const long v = std::strtol(spec.c_str(), &end, 10);
    if (end && !*end && end != spec.c_str()) { *level = int(v); *section = 0; return true; }
    std::lock_guard lock(g_mu);
    for (const auto& e : g_levels)
        if (IEq(spec, e.id.c_str()) || IEq(spec, e.name.c_str())) { *level = e.level; *section = e.section; return true; }
    for (const auto& e : g_levels)
        if (IFind(e.id, spec) || IFind(e.name, spec)) { *level = e.level; *section = e.section; return true; }
    return false;
}

// LOCAL (PON): "unlock all" (developer tools, in memory only; the game then runs on a copy of the save drive, see levelselect_ui.cpp).
// The game's level select asks IsLevelUnlocked(idx) (0x13D7EC): idx 0x21 yes, 0x22 the extras bit set, else the word at record+4 of the
// 0x8C-byte progress record idx at 0x2F04EC (the level number the player reached; 0 = locked). idx comes from the 50-entry table at
// 0x282A50 (12 bytes: u16 text id, s16 level, s16 section, +8 idx). The record's +0/+2 (checkpoint) stay -1: the level starts at its
// beginning. Extras (movies, making of, cheats, e-music): the bit sets at 0x2F04D8 / 0x2EFCDC have an "everything" byte at +0x10.
// LOCAL (PON) agent/unlock: New Game (0x42878) zeroes the whole save block 0x2EFB60..0x2F20D0 (records, extras, cheats) and the
// caller (0x126AB4) queues the slot's first save right after it; a loaded save replaces the block too. So this runs EVERY frame
// (a no-op unless something reset a record) and straight after New Game's reset (hook below), so the slot's first save and the
// level select both see the unlocked records. The table of shipped levels is worked out once.
// LOCAL (PON) agent/controls2: the abilities (the player's 128-bit set +0x98..+0xA4) a chapter started from unlock all or a warp
// gets when it has none: the set a New Game's first chapter (Lobby Dream 3:0) gives Neo, read from the game (test fx_unlock: words
// 4FA493E6 0000000C, ids 1 2 5-9 12 15 18 21 23-27 30 34 35; 0x1B = Focus, without which the input builder makes no Focus command),
// plus every ability in the player's real progress records and the live player's own set, so a chapter ahead of the save keeps
// what the player has earned. Only ever ORed in: nothing is taken away. Which upgrades a player owns at a chapter depends on what was bought
// (the upgrade menu 0x3EDCF) and what the level scripts gave (script calls 0x48 GiveAbility, 0xAF MakeAvailable), so there is no
// single "normal" set per chapter to copy; the real records are the best per-player data.
void StartAbilities(uint32_t out[4]) {
    constexpr uint32_t kRecords = 0x2F04EC;
    out[0] = 0x4FA493E6u; out[1] = 0x0000000Cu; out[2] = out[3] = 0;
    // LOCAL (PON) agent/mp: netplay / deterministic mode: never the save's records (each PC has its own save: two players with
    // different progress would get different sets and the games would split); the fixed New Game set + the live player's own
    for (uint32_t i = 0; i < 50 && !app::Deterministic(); i++) {
        const uint32_t r = kRecords + i * 0x8C;
        if (kernel::R16(r + 4) == 0) continue;
        for (int k = 0; k < 4; k++) out[k] |= kernel::R32(r + 0x10 + k * 4);
    }
    if (const uint32_t pl = kernel::R32(0x2CF220); pl > 0x10000)
        for (int k = 0; k < 4; k++) out[k] |= kernel::R32(pl + 0x98 + k * 4);
}

struct UnlockEntry { uint32_t idx; uint16_t level, section; };
std::vector<UnlockEntry> g_unlock_list;
void ApplyUnlock() {
    constexpr uint32_t kTable = 0x282A50, kRecords = 0x2F04EC, kExtras = 0x2F04D8, kCheats = 0x2EFCDC;
    if (kernel::R32(kGameState) == 0) return;
    if (!g_unlock && app::ConsoleLook()) return;  // UWP PORT: the switch off means the game as it shipped: chapters open as they are reached
    if (g_unlock_list.empty()) {
        std::lock_guard lock(g_mu);
        if (g_levels.empty()) return;
        for (uint32_t i = 0; i < 50; i++) {
            const uint32_t t = kTable + i * 12;
            const int level = int16_t(kernel::R16(t + 2)), section = int16_t(kernel::R16(t + 4));
            const uint32_t idx = kernel::R32(t + 8);
            if (idx > 48) continue;
            bool present = false;  // only the levels the game ships: a debug entry crashes when loaded
            for (const auto& e : g_levels)
                if (e.level == level && e.section == section) present = e.present;
            if (present) g_unlock_list.push_back({idx, uint16_t(level), uint16_t(section)});
        }
        if (g_unlock_list.empty()) return;
    }
    int changed = 0;
    uint32_t base[4];  // LOCAL (PON) agent/controls2: the abilities an unlocked (never reached) chapter starts with, see StartAbilities
    StartAbilities(base);
    for (const auto& u : g_unlock_list) {
        const uint32_t idx = u.idx;
        const int level = u.level, section = u.section;
        const uint32_t r = kRecords + idx * 0x8C;
        if (kernel::R16(r + 4) != uint16_t(level) || kernel::R16(r + 6) != uint16_t(section)) {
            if (kernel::R16(r + 4) == 0) {  // keep what the player really reached (a later section of the same record)
                kernel::W16(r + 4, uint16_t(level));
                kernel::W16(r + 6, uint16_t(section));
                changed++;
            }
        }
        // LOCAL (PON) agent/combos: no "all abilities" byte in a record (older builds saved it), see the skill tree part of the tick
        if (kernel::G<uint8_t>(r + 0x20)) kernel::G<uint8_t>(r + 0x20) = 0, changed++;
        // LOCAL (PON) agent/controls2: the record's ability snapshot (+0x10, a copy of the player's +0x98 set; the chapter select
        // 0x40B7D copies it to the chapter state and 0x26B37 gives it to Neo) is all zero in a record unlock all made (here or in
        // an earlier session's save copy), so such a chapter started with no Focus (0x1B gates the Focus command at 0x82910 and
        // the Focus state at 0x81218). An all-zero snapshot (the "all" byte +0x20 too) gets StartAbilities; OR only.
        if (kernel::R16(r + 4) != 0 && !kernel::R32(r + 0x10) && !kernel::R32(r + 0x14) && !kernel::R32(r + 0x18) && !kernel::R32(r + 0x1C) &&
            !kernel::G<uint8_t>(r + 0x20)) {
            for (int i = 0; i < 4; i++) kernel::W32(r + 0x10 + i * 4, kernel::R32(r + 0x10 + i * 4) | base[i]);
            changed++;
        }
    }
    // LOCAL (PON): the levels above are open for everyone; the extras and cheats only with "Unlock everything"
    if (g_unlock && (kernel::G<uint8_t>(kExtras + 0x10) != 1 || kernel::G<uint8_t>(kCheats + 0x10) != 1)) {
        kernel::G<uint8_t>(kExtras + 0x10) = 1;
        kernel::G<uint8_t>(kCheats + 0x10) = 1;
        changed++;
    }
    // the player object keeps its own copy of the extras bit set (+0xAC, 0x14 bytes) and copies it back over 0x2F04D8 at level
    // changes (0x4068C, 0x42FA2, 0x4450B): set it there too
    if (const uint32_t pl = kernel::R32(0x2CF220); g_unlock && pl > 0x10000 && kernel::G<uint8_t>(pl + 0xAC + 0x10) != 1) kernel::G<uint8_t>(pl + 0xAC + 0x10) = 1;
    if (changed) LOGR("levelselect: unlock: %d records / flags set in memory (gs %08X)", changed, kernel::R32(kGameState));
}

// LOCAL (PON): developer "give weapons": Neo's weapon inventory is [[0x2CF220]+0xD8]: 3 slots of 8 bytes from +4, [slot*8] and
// [slot*8+4] hold weapon actors (left / right hand), count at +0x28. A weapon actor's gun part is [w+0x43C]: magazine word +0x9C,
// reserve word +0x9E, its stats [gun+0x128] with the clip size at +0x30 (setter 0x11D2E8). This tops up every weapon already in the
// inventory (the level / pickups put them there); it does not create weapons the level has not given.
int GiveAmmo() {
    const uint32_t cp = kernel::R32(0x2CF220), inv = cp > 0x10000 ? kernel::R32(cp + 0xD8) : 0;
    if (inv < 0x10000) return -1;
    int n = 0;
    for (int i = 0; i < 6; i++) {
        const uint32_t w = kernel::R32(inv + 4 + i * 4);
        if (w < 0x10000) continue;
        const uint32_t gun = kernel::R32(w + 0x43C), st = gun > 0x10000 ? kernel::R32(gun + 0x128) : 0;
        if (st < 0x10000) continue;
        const int clip = int(kernel::R32(st + 0x30)), before = int(kernel::R16(gun + 0x9C)) + int(kernel::R16(gun + 0x9E)) * 0x10000;
        if (clip <= 0 || clip > 999) continue;
        kernel::W16(gun + 0x9C, uint16_t(clip));
        kernel::W16(gun + 0x9E, uint16_t(clip * 6));
        LOGR("levelselect: weapon %08X ammo %d/%d -> %d/%d", w, before & 0xFFFF, before >> 16, clip, clip * 6);
        n++;
    }
    return n;
}
}  // namespace

namespace pon_ls {
void GiveWeapons() { g_give = true; }
bool Focus() { return g_focus; }
void SetFocus(bool on) { g_focus = on; }
bool UnlockAll() { return g_unlock; }
void SetUnlockAll(bool on) { g_unlock = on; }
bool Enabled() { return g_enabled; }
void StartupWarp(const std::string& spec) {
    g_spec = spec;
    g_spec_done = spec.empty();
}
void Enable(bool on) { g_enabled = on; }
std::vector<Level> Levels() {
    std::lock_guard lock(g_mu);
    return g_levels;
}
void Request(int level, int section) {
    g_req_section = section;
    g_req_level = level;
}
void CurrentLevel(int* level, int* section) {
    const uint32_t gs = kernel::R32(kGameState);
    *level = gs ? int(kernel::R32(gs + 0x120)) : -1;
    *section = gs ? int(kernel::R32(gs + 0x124)) : -1;
}
bool God() { return g_god; }
void SetGod(bool on) { g_god = on; }
void SkipCutscene() { g_skip_until.store(app::Deterministic() ? int64_t(app::g_net_frame.load()) + 120 : NowMs() + 4000); }
bool WarpSkipping() {
    if (app::Deterministic()) {  // LOCAL (PON): netplay: counted in game frames (120 s = 3600), the same on every PC
        static const bool off_d = [] { const char* v = std::getenv("PON_WARP_SKIP"); return v && *v == '0'; }();
        const int64_t f = int64_t(app::g_net_frame.load());
        return f < g_skip_until.load() || (!off_d && g_warp_ms.load() && f - g_warp_ms.load() < 3600);
    }
    static const bool off = [] { const char* v = std::getenv("PON_WARP_SKIP"); return v && *v == '0'; }();
    return NowMs() < g_skip_until.load() || (!off && g_warp_ms.load() && NowMs() - g_warp_ms.load() < 120000);
}
}  // namespace pon_ls

// called every frame end on the game thread (hooks.cpp sub_00161208)
void PonLevelSelectTick(X86Context& ctx) {
    {  // LOCAL (PON): the storm (gpu/storm_hlsl.h) is told the level, developer tools or not
        int l, s;
        pon_ls::CurrentLevel(&l, &s);
        gpu::g_pon_level.store(l < 0 ? -1 : l * 256 + s, std::memory_order_relaxed);
    }
    if (!g_enabled) return;
    static uint32_t frame = 0;
    if (++frame % 30 == 1) ReadTable();
    static int last_l = -2, last_s = -2;
    int l, s;
    pon_ls::CurrentLevel(&l, &s);
    if (l != last_l || s != last_s) {
        last_l = l;
        last_s = s;
        std::string name;
        {
            std::lock_guard lock(g_mu);
            for (const auto& e : g_levels)
                if (e.level == l && e.section == s) name = e.id + " (" + e.name + ")";
        }
        LOGR("levelselect: now in level %d section %d %s", l, s, name.c_str());
    }
    if (!g_levels.empty()) g_ready_frames++;
    // LOCAL (PON): agent/netdiff: netplay: the warp waits for lockstep game frames, not frame ends (frame ends before the
    // lockstep starts come at host speed: pair nd3 warped at game frame 22 on one PC, 174 on the other)
    static const bool warpfix = [] { const char* v = std::getenv("PON_NET_WARPFIX"); return !(v && *v == '0'); }();  // =0: old (test)
    if (warpfix && app::Deterministic()) g_ready_frames = g_levels.empty() ? 0 : app::g_net_frame.load();
    {
        static bool logged = false;
        if (!logged && app::Deterministic() && g_ready_frames > ReadyDelay()) {
            logged = true;
            LOGR("levelselect: warp due at lockstep frame %u (warpfix %d)", (unsigned)app::g_net_frame.load(), warpfix ? 1 : 0);
        }
    }
    {  // LOCAL (PON): PON_LS_WEAPDUMP=1: the player's inventory and weapon objects, every 4 s
        static const bool wd = std::getenv("PON_LS_WEAPDUMP") != nullptr;
        const uint32_t pl0 = kernel::R32(kernel::R32(kGameState) ? kernel::R32(kGameState) + 0x144 : 0x10000), cp = kernel::R32(0x2CF220);
        if (wd && frame % 120 == 7 && pl0 > 0x10000 && cp > 0x10000 && kernel::R32(cp + 0xD8) > 0x10000) {
            const uint32_t inv = kernel::R32(cp + 0xD8);
            std::string o;
            char b[64];
            for (int i = 0; i < 16; i++) { std::snprintf(b, sizeof b, "%08X ", kernel::R32(inv + i * 4)); o += b; }
            { float fe; const uint32_t fb = kernel::R32(pl0 + 0x3D0); std::memcpy(&fe, &fb, 4); LOGR("weapdump: focus energy %.1f ability bits %08X", fe, kernel::R32(cp + 0x98)); }
            LOGR("weapdump: pl %08X cp %08X inv %08X: %s| slots %08X %08X %08X", pl0, cp, inv, o.c_str(), kernel::R32(pl0 + 0x41C), kernel::R32(pl0 + 0x420), kernel::R32(pl0 + 0x424));
            for (int i = 0; i < 8; i++) {
                const uint32_t w = kernel::R32(inv + i * 4);
                if (w < 0x10000) continue;
                std::string q;
                for (int j = 0; j < 80; j++) { std::snprintf(b, sizeof b, "%08X ", kernel::R32(w + j * 4)); q += b; }
                LOGR("weapdump:  item %d %08X: %s", i, w, q.c_str());
            }
        }
    }
    {  // LOCAL (PON): PON_LS_WATCH=1: every change of the progress records (+0..+7 of the 50) and of the extras bytes, with the frame
        static const bool watch = std::getenv("PON_LS_WATCH") != nullptr;
        static uint64_t last = 0;
        if (watch) {
            uint64_t h = 1469598103934665603ull;
            for (int i = 0; i < 50; i++) {
                const uint32_t r = 0x2F04EC + i * 0x8C;
                h = (h ^ kernel::R32(r)) * 1099511628211ull;
                h = (h ^ kernel::R32(r + 4)) * 1099511628211ull;
            }
            h = (h ^ kernel::G<uint8_t>(0x2F04D8 + 0x10)) * 1099511628211ull;
            h = (h ^ kernel::G<uint8_t>(0x2EFCDC + 0x10)) * 1099511628211ull;
            if (h != last) {
                last = h;
                std::string o;
                int locked = 0;
                for (int i = 0; i < 50; i++) {
                    const uint32_t r = 0x2F04EC + i * 0x8C;
                    if (kernel::R16(r + 4) == 0) locked++;
                    if (i < 14) {
                        char b[64];
                        std::snprintf(b, sizeof b, "%d:%d,%d,%d,%d ", i, int16_t(kernel::R16(r)), int16_t(kernel::R16(r + 2)), int16_t(kernel::R16(r + 4)), int16_t(kernel::R16(r + 6)));
                        o += b;
                    }
                }
                LOGR("lswatch: frame %u gs %08X lvl %d:%d levels %zu: records changed, %d of 50 locked, extras %d cheats %d | %s", frame, kernel::R32(kGameState), l, s,
                     g_levels.size(), locked, kernel::G<uint8_t>(0x2F04D8 + 0x10), kernel::G<uint8_t>(0x2EFCDC + 0x10), o.c_str());
            }
        }
    }
    ApplyUnlock();  // LOCAL (PON): every level is always open. agent/unlock: every frame (was every 15): a load or New Game is undone at once
    if (g_give.exchange(false)) LOGR("levelselect: give weapons: %d weapon(s) topped up", GiveAmmo());
    if (g_focus) {  // the Focus ability (0x1B, bit 27 of [[0x2CF220]+0x98])
        const uint32_t ab = kernel::R32(0x2CF220);
        if (ab > 0x10000) kernel::W32(ab + 0x98, kernel::R32(ab + 0x98) | 0x08000000u);
    }
    // LOCAL (PON) agent/controls2: a warp (--warp, the F1 level list) starts the level with the chapter state the game had, which
    // after a boot is empty: Neo had no Focus and no upgrades (the level may give a few of its own, e.g. the Dojo's +0xA0 0x94). So
    // // within 2 minutes of a warp and in a level (not the menus 0 / 19), a set without Focus gets StartAbilities (OR only; again if the
    // level load's chapter state restore 0x26B37 lands after it).
    static int64_t warp_logged = 0;
    static const bool warp_off = std::getenv("PON_WARP_ABILITIES_OFF") != nullptr;  // test only: the unlock-all path on its own
    // LOCAL (PON) agent/mp: in netplay g_warp_ms holds the lockstep frame of the warp (not ms), so the window is in frames there
    // (3600 = 2 minutes at 30): with NowMs() it was never open in netplay. The test reads only game state then: same frame on both PCs.
    const bool warp_recent = app::Deterministic() ? int64_t(app::g_net_frame.load()) - g_warp_ms.load() < 3600 : NowMs() - g_warp_ms.load() < 120000;
    if (!warp_off && g_warp_ms.load() && warp_recent && l > 0 && l != 19) {
        const uint32_t ab = kernel::R32(0x2CF220);
        if (ab > 0x10000 && !(kernel::R32(ab + 0x98) & (1u << 0x1B)) && !kernel::G<uint8_t>(ab + 0xA8)) {
            uint32_t base[4];
            StartAbilities(base);
            for (int i = 0; i < 4; i++) kernel::W32(ab + 0x98 + i * 4, kernel::R32(ab + 0x98 + i * 4) | base[i]);
            if (warp_logged != g_warp_ms.load()) warp_logged = g_warp_ms.load(), LOGR("levelselect: warp: Neo had no Focus in level %d:%d; given %08X %08X %08X %08X (net frame %u)", l, s, base[0], base[1], base[2], base[3], unsigned(app::g_net_frame.load()));
        }
    }
    // LOCAL (PON): "Unlock everything" also gives Neo every move and combo; its saves are the copy made for this mode, the real ones
    // never get it. agent/combos: the whole skill tree is ids 0..0x29 (words +0x98 / +0x9C). NOT the game's "all abilities" byte (+0xA8):
    // that one also answers yes for 0x40..0x47, which a level's script gives for its own special moves and which DIVERT a move where the
    // tree asks for them: 0x40 ended every Focus + strike chain in one move (17 places), and 0x44, asked first, hid the Captains'
    // Meeting's own 0x45. The byte is taken back (a save of an older build has it), so each level has only its own.
    if (pon_ls::UnlockAll()) {
        const uint32_t ab = kernel::R32(0x2CF220);
        if (ab > 0x10000 && kernel::G<uint8_t>(ab + 0xA8)) kernel::G<uint8_t>(ab + 0xA8) = 0;
        if (ab > 0x10000 && l > 0 && l != 19 && (kernel::R32(ab + 0x98) != 0xFFFFFFFFu || (kernel::R32(ab + 0x9C) & 0x3FFu) != 0x3FFu)) {
            kernel::W32(ab + 0x98, 0xFFFFFFFFu);
            kernel::W32(ab + 0x9C, kernel::R32(ab + 0x9C) | 0x3FFu);
            LOGR("levelselect: unlock all: the whole skill tree given (level %d:%d, level's own %08X)", l, s, kernel::R32(ab + 0xA0));
        }
    }
    {  // LOCAL (PON) agent/controls2: PON_ABILITIES=all sets the "all abilities" byte [[0x2CF220]+0xA8] (every 0x3A4B6 test true);
        // PON_ABILITIES=<w0>[,<w1>,<w2>,<w3>] ORs hex words into the 128-bit ability set +0x98..+0xA4 (ids 0..127) every frame.
        // PON_ABILITY_LOG logs the set on a change (test only: which moves need which abilities)
        static const char* env = std::getenv("PON_ABILITIES");
        static const char* logab = std::getenv("PON_ABILITY_LOG");
        const uint32_t ab = kernel::R32(0x2CF220);
        static int seen = 0;
        if ((env || logab) && seen++ < 3) LOGR("abilities: hook on, player object %08X (env %s)", ab, env ? env : "none");
        if (ab > 0x10000 && (env || logab)) {
            if (env) {
                if (std::strcmp(env, "all") == 0) {
                    kernel::G<uint8_t>(ab + 0xA8) = 1;
                } else {
                    uint32_t w[4] = {0, 0, 0, 0};
                    std::sscanf(env, "%x,%x,%x,%x", &w[0], &w[1], &w[2], &w[3]);
                    for (int i = 0; i < 4; i++) kernel::W32(ab + 0x98 + i * 4, kernel::R32(ab + 0x98 + i * 4) | w[i]);
                }
            }
            static uint64_t lasth = 0;
            static bool first = true;
            uint64_t h = kernel::G<uint8_t>(ab + 0xA8);
            for (int i = 0; i < 4; i++) h = (h * 1099511628211ull) ^ kernel::R32(ab + 0x98 + i * 4);
            if (first || h != lasth || frame % 600 == 0) {
                first = false;
                lasth = h;
                LOGR("abilities: %08X %08X %08X %08X all %d avail %08X %08X (level %d:%d, frame %u)", kernel::R32(ab + 0x98), kernel::R32(ab + 0x9C),
                     kernel::R32(ab + 0xA0), kernel::R32(ab + 0xA4), kernel::G<uint8_t>(ab + 0xA8), kernel::R32(ab + 0xC0), kernel::R32(ab + 0xC4), l, s, frame);
            }
        }
    }
    {  // LOCAL (PON) agent/combos: PON_P1_MOVES=1 (test): Neo's running move (body +0x6D4, its node +0x34) and the ids of the animations
        // he plays (body +0x19C / +0x1B4, id at +2), at every change
        static const bool on = std::getenv("PON_P1_MOVES") != nullptr;
        const uint32_t gs = on ? kernel::R32(0x2EEC54) : 0, act = gs > 0x10000 ? kernel::R32(gs + 0x144) : 0, body = act > 0x10000 ? kernel::R32(act + 0x178) : 0;
        if (body > 0x10000 && l > 0 && l != 19) {
            static uint32_t last[3] = {};
            const uint32_t mv = kernel::R32(body + 0x6D4), a1 = kernel::R32(body + 0x19C), a2 = kernel::R32(body + 0x1B4);
            const uint32_t now[3] = {mv > 0x10000 ? kernel::R32(mv + 0x34) : 0, a1, a2};
            if (std::memcmp(now, last, sizeof now)) {
                std::memcpy(last, now, sizeof now);
                LOGR("p1move: frame %u node %08X anim %d %d", frame, now[0], a1 > 0x10000 ? int16_t(kernel::R16(a1 + 2)) : 0, a2 > 0x10000 ? int16_t(kernel::R16(a2 + 2)) : 0);
            }
        }
    }
    {  // LOCAL (PON) agent/combos: PON_MOVESET_DUMP=1: Neo's animation bank (body +0x420) once per level: the entries (+0x5C, 0x4C each:
        // key, set id) and the priority of every set id for each move set (the byte matrix 0x6DB8C reads; the highest one is played)
        static const bool dump = std::getenv("PON_MOVESET_DUMP") != nullptr;
        static int done = -1;
        const uint32_t p1 = dump ? kernel::R32(0x2EEC54) : 0, act = p1 > 0x10000 ? kernel::R32(p1 + 0x144) : 0, body = act > 0x10000 ? kernel::R32(act + 0x178) : 0;
        const uint32_t bank = body > 0x10000 ? kernel::R32(body + 0x420) : 0;
        if (bank > 0x10000 && done != l * 100 + s && frame % 60 == 7) {
            done = l * 100 + s;
            const uint32_t n = kernel::R32(bank + 0x58), e = kernel::R32(bank + 0x5C), cols = kernel::R32(bank + 0x68), m = kernel::R32(bank + 0x6C);
            LOGR("movebank: level %d:%d moveset %X bank %08X entries %u cols %u matrix %08X", l, s, kernel::R32(body + 0x5E8), bank, n, cols, m);
            std::string o;
            char b[96];
            for (uint32_t i = 0; i < 0x90; i += 4) { std::snprintf(b, sizeof b, "%08X ", kernel::R32(bank + i)); o += b; }
            LOGR("movebank: head %s", o.c_str());
            for (uint32_t r = 0; r < cols && r < 0x60; r++) {
                o.clear();
                for (uint32_t c = 0; c < cols && c < 0x60; c++) { std::snprintf(b, sizeof b, "%d ", int(int8_t(kernel::G<uint8_t>(m + r * cols + c)))); o += b; }
                LOGR("movebank: row %X %s", r, o.c_str());
            }
            if (l != 0 && l != 19) {  // PON_MOVESET_DUMP=<file>: also the game's memory (address, size, bytes per readable block)
                if (FILE* f = std::fopen(std::getenv("PON_MOVESET_DUMP"), "wb")) {
                    for (uint64_t at = 0x10000; at < 0x84000000ull;) {
                        MEMORY_BASIC_INFORMATION mi{};
                        uint8_t* q = &kernel::G<uint8_t>(uint32_t(at));
                        if (!VirtualQuery(q, &mi, sizeof mi)) break;
                        const uint64_t size = (std::min<uint64_t>)(uint64_t(static_cast<uint8_t*>(mi.BaseAddress) + mi.RegionSize - q), 0x84000000ull - at);
                        if (mi.State == MEM_COMMIT && !(mi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) && (at < 0x1000000 || at >= 0x80000000ull)) {
                            const uint32_t h[2] = {uint32_t(at), uint32_t(size)};
                            std::fwrite(h, 4, 2, f);
                            std::fwrite(q, 1, size_t(size), f);
                        }
                        at += size;
                    }
                    std::fclose(f);
                }
            }
            for (uint32_t i = 0; i < n && i < 6000; i++) {
                const uint32_t q = e + i * 0x4C;
                LOGR("movebank: ent %u key %X set %X %08X %08X %08X %08X", i, kernel::R32(q), kernel::R32(q + 4), kernel::R32(q + 8), kernel::R32(q + 12), kernel::R32(q + 16), kernel::R32(q + 20));
            }
        }
    }
    {  // LOCAL (PON): PON_LS_RECDUMP=1: the progress records at 0x2F04EC (0x8C bytes each, 50), once a second
        static const bool dump = std::getenv("PON_LS_RECDUMP") != nullptr;
        if (dump && frame % 60 == 5 && kernel::R32(0x2EED60) > 0x10000) {
            std::string o;
            int used = 0;
            for (int i = 0; i < 50; i++) {
                const uint32_t r = 0x2F04EC + i * 0x8C;
                if (int16_t(kernel::R32(r) & 0xFFFF) != -1) used++;
                char b[128];
                std::snprintf(b, sizeof b, "%d:%d,%d,%d,%d ", i, int16_t(kernel::R32(r)), int16_t(kernel::R32(r) >> 16), int16_t(kernel::R32(r + 4)), int16_t(kernel::R32(r + 4) >> 16));
                o += b;
                if (kernel::R16(r + 4) != 0) {  // LOCAL (PON) agent/controls2: the record's ability snapshot (+0x10, 4 words)
                    std::snprintf(b, sizeof b, "[ab %X %X %X %X] ", kernel::R32(r + 0x10), kernel::R32(r + 0x14), kernel::R32(r + 0x18), kernel::R32(r + 0x1C));
                    o += b;
                }
            }
            LOGR("levelselect: records used %d | %s | cur %d,%d,%d,%d", used, o.c_str(), int16_t(kernel::R32(kernel::R32(0x2EED60))), int16_t(kernel::R32(kernel::R32(0x2EED60)) >> 16), int16_t(kernel::R32(kernel::R32(0x2EED60) + 4)), int16_t(kernel::R32(kernel::R32(0x2EED60) + 4) >> 16));
        }
    }
    if (!g_spec_done && g_ready_frames > ReadyDelay()) {
        int wl = -1, ws = 0;
        if (Resolve(g_spec, &wl, &ws)) {
            g_spec_done = true;
            pon_ls::Request(wl, ws);
        } else if (g_ready_frames > ReadyDelay() + 5) {
            g_spec_done = true;
            LOGW("levelselect: --warp '%s' matches no level", g_spec.c_str());
        }
    }
    if (g_god) {  // Neo's health stays full ([[0x2EEC54]+0x144]+0x3C0 = max +0x3C4)
        const uint32_t gs = kernel::R32(kGameState), pl = gs ? kernel::R32(gs + 0x144) : 0;
        if ((pl >= 0x10000 && pl < 0x04000000) || (pl >= 0x80000000u && pl < mem::PhysicalEnd())) kernel::W32(pl + 0x3C0, kernel::R32(pl + 0x3C4));
    }
    const int rl = g_req_level.load();
    if (rl >= 0) {
        g_req_level = -1;
        const int rs = g_req_section.load();
        {
            std::lock_guard lock(g_mu);
            for (const auto& e : g_levels)
                if (e.level == rl && e.section == rs && !e.present && !std::getenv("PON_WARP_FORCE")) {
                    LOGW("levelselect: [%d,%d] %s has no level file (debug entry); not warping (PON_WARP_FORCE=1 to try)", rl, rs, e.id.c_str());
                    return;
                }
        }
        g_warp_ms = app::Deterministic() ? std::max<int64_t>(1, int64_t(app::g_net_frame.load())) : NowMs();  // LOCAL (PON): frames in netplay
        LOGR("levelselect: warp to [%d,%d]", rl, rs);
        if (std::getenv("PON_TEST_CHAPTER_COPY")) {  // LOCAL (PON) agent/controls2 test: do what the game's level select does first
            // (0x13D9C0: 0x40B1D copies the chapter's progress record into the chapter state [0x2EED60] when at the menu 19:2), so a
            // warp from the menu starts the chapter the way the unlock-all level select does
            kernel::CallGuest(ctx, 0x40B1D, {uint32_t(rl), uint32_t(rs), 0xFFFFFFFFu, 0xFFFFFFFFu});
            const uint32_t st = kernel::R32(0x2EED60);
            LOGR("levelselect: test chapter copy: state %d:%d abilities %08X %08X %08X %08X", int16_t(kernel::R16(st + 4)), int16_t(kernel::R16(st + 6)),
                 kernel::R32(st + 0x10), kernel::R32(st + 0x14), kernel::R32(st + 0x18), kernel::R32(st + 0x1C));
        }
        kernel::CallGuest(ctx, kSchedule, {uint32_t(rl), uint32_t(rs), 0u, 0u});
    }
}

// LOCAL (PON) agent/unlock: New Game's reset of the save block (records, extras, cheats). Its caller saves the block to the new
// slot straight after, so the unlock is put back here, before that save is queued.
X86_EXTERN_FUNC(__imp__sub_00042878);
X86_FUNC(sub_00042878) {
    __imp__sub_00042878(ctx, base);
    LOGR("levelselect: New Game reset the progress records; unlock applied again at once");
    const uint32_t eax = ctx.eax, ecx = ctx.ecx, edx = ctx.edx;
    ApplyUnlock();
    ctx.eax = eax; ctx.ecx = ecx; ctx.edx = edx;
}

// LOCAL (PON) agent/unlock: PON_LS_WATCH=1 also logs what the menus' IsLevelUnlocked (0x13D7EC, Louie hook 68) answers: a line
// whenever the set of unlocked / locked record indexes it has answered changes. After the original returns, eax = idx * 0x8C
// (idx < 0x21) and cl = the answer.
X86_EXTERN_FUNC(__imp__sub_0013D7EC);
X86_FUNC(sub_0013D7EC) {
    __imp__sub_0013D7EC(ctx, base);
    static const bool watch = std::getenv("PON_LS_WATCH") != nullptr;
    if (!watch) return;
    static uint64_t yes = 0, no = 0;
    static uint32_t calls = 0;
    calls++;
    if (ctx.eax % 0x8C || ctx.eax / 0x8C >= 50) return;
    const uint32_t idx = ctx.eax / 0x8C;
    const uint64_t oy = yes, on = no;
    if (ctx.ecx & 0xFF) { yes |= 1ull << idx; no &= ~(1ull << idx); }
    else { no |= 1ull << idx; yes &= ~(1ull << idx); }
    if (yes != oy || no != on) LOGR("lswatch: IsLevelUnlocked call %u idx %u -> %u | unlocked mask %013llX locked mask %013llX", calls, idx, ctx.ecx & 0xFF,
                                    (unsigned long long)yes, (unsigned long long)no);
}

// time scale multiplier for the game's per-frame animation clocks ([0x2EECC4/8]): PON_WARP_FF (default 4), only while a warp skip
// is on and an in-engine cutscene is being drawn (app::CutsceneFreshMs); 1 = off
float PonLevelSelectFastForward() {
    static const float ff = [] { const char* v = std::getenv("PON_WARP_FF"); return v && *v ? float(std::atof(v)) : 4.0f; }();
    if (ff <= 1.0f || !pon_ls::WarpSkipping() || app::CutsceneFreshMs() > 250) return 1.0f;
    return ff;
}

// LOCAL (PON) agent/combos: PON_ABILITY_ASK=1 (test): every ability the game asks about (0x3A4B6: set in ecx, id at +4), who asks and
// the answer; one line per id, caller and answer
X86_EXTERN_FUNC(__imp__sub_0003A4B6);
X86_FUNC(sub_0003A4B6) {
    static const bool on = std::getenv("PON_ABILITY_ASK") != nullptr;
    if (!on) return __imp__sub_0003A4B6(ctx, base);
    const uint32_t set = ctx.ecx, ret = kernel::R32(ctx.esp), id = kernel::R32(ctx.esp + 4);
    __imp__sub_0003A4B6(ctx, base);
    static std::mutex mx;
    static std::unordered_map<uint64_t, int> seen;
    std::lock_guard<std::mutex> g(mx);
    const uint32_t yes = ctx.eax & 0xFF;
    if (seen[(uint64_t(ret) << 16) | (uint64_t(id & 0x7F) << 1) | (yes ? 1 : 0)]++ == 0) LOGR("abilityask: id %02X from %08X set +%X answer %u", id, ret, set - kernel::R32(0x2CF220), yes);
}
