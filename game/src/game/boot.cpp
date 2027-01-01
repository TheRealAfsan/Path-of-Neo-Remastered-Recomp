// Start-up straight to the main menu. LOCAL (PON)
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>

#include "app/app.h"
#include "core/input.h"
#include "xdk/hle.h"

namespace {
bool GameLog() {
    static const bool on = std::getenv("PON_GAMELOG") != nullptr;
    return on;
}
// The start-up after the logos (skip_intro): the legal text, then the front end's Louie movie (the one with the label
// "card_check_start") stops on frame 2, the autosave notice, until A; A goes to card_check_start (memory card check),
// then the main menu. With skip_intro the notice is answered by itself: A is pressed for the player while the movie
// stands on frame 2, and never again once card_check_start is reached (an A on the menu would start a new game).
enum BootState : int { kWaiting, kPressing, kDone };
std::atomic<int> g_boot{kWaiting};
std::atomic<int64_t> g_boot_since{0};
int64_t NowMs() {
    if (app::Deterministic()) return int64_t(app::g_net_frame.load()) * 100 / 3;  // LOCAL (PON): netplay: game frames, the same press on every PC
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
// a Louie movie's labels: list from [movie + 0xBC], node = {next, ?, string (char* first), frame}
bool HasLabel(uint32_t movie, const char* want) {
    uint32_t n = kernel::R32(movie + 0xBC);
    for (int guard = 0; n && guard < 512; guard++, n = kernel::R32(n)) {
        const uint32_t str = kernel::R32(n + 8);
        if (str && !std::strcmp(static_cast<const char*>(kernel::HostPtr(str)), want)) return true;
    }
    return false;
}
}  // namespace

bool PonStartUp() { return g_boot.load() == kWaiting; }  // UWP PORT: before the autosave notice (coop.cpp LegalCentre)

// called for every polled pad (src/common/game_info.cpp)
void PonBootPad(int port, input::Pad& pad) {
    if (port != 0 || g_boot.load() != kPressing) return;
    const int64_t t = NowMs() - g_boot_since.load();
    if (t > 8000) {  // the notice did not take it: leave it to the player
        g_boot = kDone;
        LOGR("skip intro: the autosave notice did not answer, left to the player");
        return;
    }
    // 120 ms down, 380 ms up: an edge the game sees whatever its frame rate, again if the first came during the fade in
    if (t % 500 < 120) pad.analog[0] = 0xFF;
}

// the game's debug print (format, ...): formats into 0x30D570 and drops it. PON_GAMELOG=1 writes it to the log.
X86_EXTERN_FUNC(__imp__sub_00117227);
X86_FUNC(sub_00117227) {
    __imp__sub_00117227(ctx, base);
    if (!GameLog()) return;
    char line[512];
    std::memcpy(line, kernel::HostPtr(0x30D570), sizeof(line) - 1);
    line[sizeof(line) - 1] = 0;
    size_t n = std::strlen(line);
    while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
    LOGI("game: %s", line);
}

// Louie: frame of a label (thiscall, string*): the first goto of each command looks its label up here
X86_EXTERN_FUNC(__imp__sub_00140609);
X86_FUNC(sub_00140609) {
    const uint32_t self = ctx.ecx, str = kernel::R32(kernel::R32(ctx.esp + 4));
    __imp__sub_00140609(ctx, base);
    if (str && g_boot.load() != kDone && !std::strcmp(static_cast<const char*>(kernel::HostPtr(str)), "card_check_start")) {
        g_boot = kDone;
        LOGR("skip intro: past the autosave notice");
    }
    if (GameLog() && str) LOGI("game label %08X %.48s -> %d", self, static_cast<const char*>(kernel::HostPtr(str)), int32_t(ctx.eax));
}

// Louie: go to a frame (thiscall, frame)
X86_EXTERN_FUNC(__imp__sub_001405C6);
X86_FUNC(sub_001405C6) {
    const uint32_t self = ctx.ecx, frame = kernel::R32(ctx.esp + 4), from = kernel::R32(ctx.esp);
    if (frame == 2 && app::g_skip_logos && g_boot.load() == kWaiting && HasLabel(self, "card_check_start")) {
        g_boot_since = NowMs();
        g_boot = kPressing;
        LOGR("skip intro: autosave notice, answering it");
    }
    if (GameLog()) {
        static std::unordered_map<uint32_t, uint32_t> last;
        auto [it, fresh] = last.try_emplace(self, ~0u);
        if (it->second != frame) LOGI("game goto %08X frame %u from %08X", self, frame, from);
        it->second = frame;
    }
    __imp__sub_001405C6(ctx, base);
}

// RIM: run one script (thiscall, script). PON_RIMTRACE=1 sets the script's trace flag (word +4, bit 12): every op is printed
X86_EXTERN_FUNC(__imp__sub_0012C41B);
X86_FUNC(sub_0012C41B) {
    static const bool trace = std::getenv("PON_RIMTRACE") != nullptr;
    if (trace) {
        const uint32_t s = kernel::R32(ctx.esp + 4);
        if (s) kernel::W16(s + 4, uint16_t(kernel::R16(s + 4) | 0x1000));
    }
    __imp__sub_0012C41B(ctx, base);
}

// RIM: run the commands of one key of a script's timeline (thiscall: script, key, flag). A key is {u16 frame, u16 count,
// commands (16 bytes each, op descriptor at +12)}; the script's time is the word at +0xC, its keys from [+0x1C], count +0x16.
X86_EXTERN_FUNC(__imp__sub_0012C272);
X86_FUNC(sub_0012C272) {
    const uint32_t script = kernel::R32(ctx.esp + 4), key = kernel::R32(ctx.esp + 8);
    if (GameLog() && script && key) {
        const uint32_t keys = kernel::R32(script + 0x1C), nkeys = kernel::R16(script + 0x16);
        const uint32_t idx = keys ? (key - keys) / 8 : 0;
        const uint32_t next = idx + 1 < nkeys ? kernel::R16(keys + (idx + 1) * 8) : 0xFFFF;
        const uint32_t cmds = kernel::R32(key + 4), n = kernel::R16(key + 2);
        char ops[160] = {};
        size_t at = 0;
        for (uint32_t i = 0; i < n && i < 8 && at < sizeof(ops) - 12; i++)
            at += snprintf(ops + at, sizeof(ops) - at, " %08X", kernel::R32(cmds + i * 16 + 12));
        LOGI("game rim %08X key %u/%u frame %u next %u time %d cmds %u:%s", script, idx, nkeys, kernel::R16(key), next,
             int16_t(kernel::R16(script + 0xC)), n, ops);
    }
    if (GameLog() && script == 0x83357640u) {
        char b[400] = {};
        size_t at = 0;
        for (uint32_t o = 0; o < 0x50; o += 4) at += snprintf(b + at, sizeof(b) - at, " %08X", kernel::R32(script + o));
        LOGI("game rimdump%s", b);
    }
    if (GameLog() && script == 0x83357640u && key) {
        char b[900] = {};
        size_t at = 0;
        const uint32_t cmds = kernel::R32(key + 4), n = kernel::R16(key + 2);
        for (uint32_t i = 0; i < n * 4 && i < 40; i++) at += snprintf(b + at, sizeof(b) - at, "%s%08X", i % 4 ? " " : " |", kernel::R32(cmds + i * 4));
        LOGI("game rimcmds%s", b);
        if (n == 5 || n == 6) {
            char d[600] = {};
            size_t q = 0;
            for (uint32_t i = 0; i < 6; i++) {
                const uint32_t a = kernel::R32(cmds + i * 16 + 8);
                q += snprintf(d + q, sizeof(d) - q, " [%08X:", a);
                if (a) for (int w = 0; w < 6; w++) q += snprintf(d + q, sizeof(d) - q, " %08X", kernel::R32(a + w * 4));
                q += snprintf(d + q, sizeof(d) - q, "]");
            }
            LOGI("game rimargs%s", d);
        }
    }
    __imp__sub_0012C272(ctx, base);
}
