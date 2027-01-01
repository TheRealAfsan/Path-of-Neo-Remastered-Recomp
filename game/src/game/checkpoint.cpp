// LOCAL (PON): the last checkpoint is kept between runs.
// The title keeps the checkpoint only in memory, in the player object [0x2CF220]: id +0x4C (0 none), sub index +0x50,
// name +0x54. A script sets it (0x48414), a restart after death reads it back, a new level clears it (0x14FED4).
// Here it is written beside the saves with the level it belongs to, and put back in a LATER run the first time that
// level is set up, unless a save has been written since (a new game, a finished level: the checkpoint is then stale).
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>

#include "app/app.h"
#include "common/features.h"
#include "core/log.h"
#include "xdk/hle.h"

bool PonDevUnlockWanted();  // LOCAL (PON): developer tools unlock all: the real checkpoint file and saves stay untouched

namespace {

constexpr uint32_t kPlayer = 0x2CF220, kGameState = 0x2EEC54;
constexpr uint32_t kCpId = 0x4C, kCpSub = 0x50, kCpName = 0x54, kNameMax = 0x24;
constexpr uint32_t kLevel = 0x120, kSection = 0x124;

struct Checkpoint {
    uint32_t level = 0, section = 0, id = 0, sub = 0;
    char name[kNameMax] = {};
};

const wchar_t* Hdd() { return std::getenv("PON_TEST_SAVES") ? (PonDevUnlockWanted() ? L"hdd_test" : L"hdd_test_normal") : PonDevUnlockWanted() ? L"hdd_dev" : L"hdd"; }
std::filesystem::path File() { return app::ExeDir() / Hdd() / "pon_checkpoint.txt"; }

bool Read(Checkpoint& c) {
    FILE* f = _wfopen(File().c_str(), L"r");
    if (!f) return false;
    const int n = std::fscanf(f, "%u %u %u %u %35[^\n]", &c.level, &c.section, &c.id, &c.sub, c.name);
    std::fclose(f);
    return n >= 4 && c.id;
}

void Write(const Checkpoint& c) {
    std::error_code ec;
    std::filesystem::create_directories(File().parent_path(), ec);
    if (FILE* f = _wfopen(File().c_str(), L"w")) {
        std::fprintf(f, "%u %u %u %u %s\n", c.level, c.section, c.id, c.sub, c.name);
        std::fclose(f);
    }
}

// a saved game (hdd\E\UDATA, the title's save folder) written after the checkpoint file: the checkpoint no longer belongs to what is loaded
bool SavedSince() {
    std::error_code ec;
    const auto at = std::filesystem::last_write_time(File(), ec);
    if (ec) return true;
    for (std::filesystem::recursive_directory_iterator i(app::ExeDir() / Hdd() / "E" / "UDATA", ec), end; !ec && i != end; i.increment(ec)) {
        std::error_code e2;
        if (!i->is_regular_file(e2)) continue;
        const auto t = i->last_write_time(e2);
        // a margin: the game saves around the moment it sets a checkpoint
        if (!e2 && t > at + std::chrono::seconds(20)) return true;
    }
    return false;
}

// the checkpoint an earlier run left, offered to one level set-up
struct Pending {
    Checkpoint c;
    bool have;
    Pending() : have(Read(c) && !SavedSince()) {}
};
Pending& Left() {
    static Pending p;  // first asked before this run has written anything
    return p;
}

void Restore(uint32_t player, uint32_t level, uint32_t section) {
    Pending& p = Left();
    if (!p.have || !features::Cfg().keep_checkpoint || kernel::R32(player + kCpId)) return;
    if (p.c.level != level || p.c.section != section) return;
    // a New Game must not get it: only after the title read a saved game in this run (a Load Game)
    if (!app::g_save_data_opened) {
        LOGR("checkpoint: level %u section %u matches the kept checkpoint, but no saved game was loaded: not restored", level, section);
        return;
    }
    p.have = false;
    if (SavedSince()) return;  // a new game or another save made in this run
    kernel::W32(player + kCpId, p.c.id);
    kernel::W32(player + kCpSub, p.c.sub);
    for (uint32_t i = 0; i < kNameMax; i += 4) {
        uint32_t v;
        std::memcpy(&v, p.c.name + i, 4);
        kernel::W32(player + kCpName + i, v);
    }
    LOGR("checkpoint: restored id %u sub %u '%s'", p.c.id, p.c.sub, p.c.name);
}

}  // namespace

// SetCheckpoint(id, sub), thiscall on the player
void PonMusicLevelSetup();  // LOCAL (PON) agent/music: music.cpp
namespace p2cam { void AreaCheckpoint(uint32_t id, uint32_t sub); }
X86_EXTERN_FUNC(__imp__sub_00048414);
X86_FUNC(sub_00048414) {
    const uint32_t player = ctx.ecx;
    __imp__sub_00048414(ctx, base);
    const uint32_t state = kernel::R32(kGameState);
    if (!player || !state) return;
    p2cam::AreaCheckpoint(kernel::R32(player + kCpId), kernel::R32(player + kCpSub));  // LOCAL (PON) agent/split60: co-op, area.cpp
    Left();  // what the earlier run left is read before it is written over
    Checkpoint c;
    c.level = kernel::R32(state + kLevel);
    c.section = kernel::R32(state + kSection);
    c.id = kernel::R32(player + kCpId);
    c.sub = kernel::R32(player + kCpSub);
    for (uint32_t i = 0; i + 1 < kNameMax; i++) {
        const char ch = char(kernel::R32(player + kCpName + i) & 0xFF);
        if (ch < ' ') break;
        c.name[i] = ch;
    }
    // a level script may set the same checkpoint on every frame while the player stands in its zone
    static Checkpoint last;
    if (c.id == last.id && c.sub == last.sub && c.level == last.level && c.section == last.section) return;
    last = c;
    LOGR("checkpoint: set id %u sub %u '%s' at level %u section %u", c.id, c.sub, c.name, c.level, c.section);
    app::NoteLevelPlay();  // LOCAL (PON): launcher art: the player is in the level's play
    if (features::Cfg().keep_checkpoint && c.id) Write(c);
}

// level set-up (reads the player's checkpoint to choose how the level starts)
X86_EXTERN_FUNC(__imp__sub_00043913);
X86_FUNC(sub_00043913) {
    const uint32_t state = kernel::R32(kGameState), player = kernel::R32(kPlayer);
    if (state && player) {
        const uint32_t level = kernel::R32(state + kLevel), section = kernel::R32(state + kSection);
        LOGR("checkpoint: level %u section %u starts (checkpoint in memory %u)", level, section, kernel::R32(player + kCpId));
        Restore(player, level, section);
        PonMusicLevelSetup();  // LOCAL (PON) agent/music
    }
    __imp__sub_00043913(ctx, base);
}
