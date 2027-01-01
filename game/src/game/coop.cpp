// LOCAL (PON): co-op player 2 (agent/p2). See research/p2_status.md.
//
// What the engine already has (default.xbe, found by disassembly):
// - 4 control blocks 0x2EB870 + port * 0x2A4 (+8 port, +0xC connected, slot intensities +0x7C), filled every frame by the
//   pad update 0x155E8F for all four ports. [0x310188] = the block that drives player 0 (siLockPlayerController_Xbox,
//   0x15602C: the first port pressed), [0x31018C] = the block of player 1 ("debug control", the first other connected
//   port). Unused block = 0x2EC300.
// - 4 input commands 0x2EED68 + i * 0x134 (memset 0x4D0 at 0x43A0F, cleared together at 0x40C29).
// - 0x40C5A(actor, i): builds command i from block [0x310188 + i*4] (input builder 0x8228F) when actor flag
//   [+0x88] & 0x20000 ("player controlled") is set, otherwise clears command i.
// - 0xACB4C(actor, i, build): calls 0x40C5A, then actor+0xA0 = command flags, actor+0xC8 = &command i (zeroed while the
//   actor's brain [+0x16C] has 0x80 in +0xB1 = script control).
// - The actor update 0xB24D9(actor, b, b) (from the actor loop 0xB4989: player [gs+0x144] first, then the list
//   [gs+0x14C] linked by +0x80): the player gets 0xACB4C(actor, 0, 1); ANY other active actor with [+0x88] & 0x20000
//   gets 0xACB4C(actor, 1, 1), i.e. player 1's input. A second player slot is wired in the actor update already.
// So player 2 = pick an actor, set its 0x20000 flag, make [0x31018C] the block of port 2.
//
// Env (tests): PON_P2=auto (nearest other humanoid) | id:<n> (actor id +0x14C) | off. PON_P2LOG=1: positions and the
// command of both players twice a second, and the actor list every 5 s.
#include "xdk/hle.h"
#include "kernel/memory.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cctype>  // LOCAL (PON) agent/split60: std::toupper
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

#include "app/app.h"
#include "levelselect.h"
#include "app/coop_settings.h"  // launcher Multiplayer page (agent/mplaunch): coop_mode, coop_p2_pad
#include "core/log.h"
#include "coop.h"

void MoveLog(uint32_t p1);  // below: test PON_P2_MOVES
void CarryRestore(X86Context& ctx, uint32_t p1);  // below: player 2's health, Focus and weapons from the section before
namespace input { void Pad2ScriptRestart(); void SetScriptAnchor(); double ScriptSeconds(); }  // sdk/runtime/core/input.cpp (PON_PAD2_SCRIPT times)
void PonP2Played();  // LOCAL (PON) agent/p2keys: src/common/keyboard.cpp
void PonSetFaction(X86Context& ctx, uint32_t actor, uint32_t faction);  // below
namespace p2cam {  // LOCAL (PON): p2cam.cpp (agent/p2cam): camera 2 collision, respawn beside the partner
void CamTick(X86Context& ctx);
bool SpotBeside(X86Context& ctx, uint32_t p1, float* out);
void Teleport(X86Context& ctx, uint32_t actor, float x, float y, float z, uint32_t sector);
void RespawnBeside(X86Context& ctx, uint32_t who, uint32_t partner, const char* name);
void Fall(X86Context& ctx, int i);  // down until the respawn time is over (30 s)
bool IsFallen(int i);
int FallenSeconds(int i);
bool MissionLost();
void ResetFallen();
void PartnerLeft(X86Context& ctx, uint32_t neo, uint32_t gone);  // LOCAL (PON) overlay
}

extern uint32_t g_pon_last_hit_kind;  // haptics.cpp
namespace pon_net { bool OnlinePlayer2(); bool PeerGone(); }  // LOCAL (PON): netplay.cpp (agent/online, overlay)
namespace {
constexpr uint32_t kGs = 0x2EEC54;            // game system pointer: +0x144 player, +0x14C first actor
constexpr uint32_t kBlock0 = 0x2EB870, kBlockSize = 0x2A4;
constexpr uint32_t kCtlBlock = 0x310188;      // [+0] player 0's block, [+4] player 1's
constexpr uint32_t kFlagPlayer = 0x20000;     // actor +0x88: built from a pad
bool Ok(uint32_t a) { return (a >= 0x10000 && a < 0x04000000) || (a >= 0x80000000u && a < mem::PhysicalEnd()); }
float RF(uint32_t a) { uint32_t v = kernel::R32(a); float f; std::memcpy(&f, &v, 4); return f; }
uint32_t Gs() { return kernel::R32(kGs); }
// LOCAL (PON) agent/split60: the weapons a character carries are a list of 4 pairs at actor +0x440; every character gets its own (0xB16F4),
// THE player's is also [[0x2CF220]+0xD8], which the HUD, weapon switching and pickups read. During player 2's turns it is hers.
// PON_P2_WEAPONS=0: Neo's for both, as before.
uint32_t SwapWeapons(uint32_t actor) {  // returns the old one, 0 = nothing changed
    static const bool off = [] { const char* v = std::getenv("PON_P2_WEAPONS"); return v && *v == '0'; }();
    const uint32_t g = kernel::R32(0x2CF220), list = off || !Ok(actor) ? 0 : kernel::R32(actor + 0x440), old = Ok(g) ? kernel::R32(g + 0xD8) : 0;
    if (!Ok(g) || !Ok(list) || !Ok(old) || list == old) return 0;
    kernel::W32(g + 0xD8, list);
    return old;
}
void WeaponsBack(uint32_t old) {
    const uint32_t g = kernel::R32(0x2CF220);
    if (!old || !Ok(g)) return;
    kernel::W32(g + 0xD8, old);
}
uint32_t P1() { const uint32_t g = Gs(); return Ok(g) ? kernel::R32(g + 0x144) : 0; }

uint32_t g_p2 = 0;        // the actor pad 2 drives
uint32_t g_p2_id = ~0u;   // its actor id (+0x14C), to find it again after a level load
// LOCAL (PON) agent/split60: the type player 2 has in this level (0 none yet): a second spawn in the level is the same
// character even when the level's companion is out of reach by then
uint32_t g_spawn_type = 0;
constexpr uint32_t kSpawnId = 0x7D2;  // 2002: its actor id (+0x14C)
uint32_t g_spawned = 0;    // the actor we made
bool g_p2cmd_ok = false;   // g_p2cmd holds her command
uint32_t g_think_tick = 0;  // LOCAL (PON) agent/split60: the tick of player 2's last think
// LOCAL (PON) agent/split60: the lock camera's state ([[0x2CF220]+0x1A8]) and its counter [0x2EB584] are one for the whole game:
// player 2's are kept here and are in place whenever the game sees her as THE player (her think, body passes and lock step)
uint32_t g_p2_lockstate = 0, g_p2_lockcount = 0, g_p2_lockwho = 0, g_p1_lockabil = 0, g_p1_lockstate = 0, g_p1_lockcount = 0;
// test PON_P2_FRIENDLY_TEST=<s>: at that time the game's own hit (0x697FE, victim body; damage, attacker body, kind of the last real
// hit) from each player on the other, once outside and once inside player 2's context swap; the healths go to the log
void FriendlyTest(X86Context& ctx, uint32_t neo, uint32_t p2, const char* where) {
    const uint32_t nb = kernel::R32(neo + 0x178), hb = kernel::R32(p2 + 0x178);
    for (int dir = 0; dir < 2; dir++) {
        const uint32_t victim = dir ? hb : nb, attacker = dir ? nb : hb, actor = dir ? p2 : neo;
        if (!Ok(victim) || !Ok(attacker)) return;
        const float before = RF(actor + 0x3C0);
        const X86Context keep = ctx;
        ctx.esp -= 0x80;
        ctx.ecx = victim;
        kernel::CallGuest(ctx, 0x697FE, {0x42200000u /* 40.0f */, attacker, g_pon_last_hit_kind});
        ctx = keep;
        LOGI("p2: TEST friendly hit (%s) of %s on %s: health %.0f -> %.0f, kind %08X", where, dir ? "Neo" : "P2", dir ? "P2" : "Neo", before, RF(actor + 0x3C0), g_pon_last_hit_kind);
    }
}
void LockIn() {
    if (g_p2_lockwho != g_p2 || coop::CutsceneMode()) g_p2_lockwho = g_p2, g_p2_lockstate = g_p2_lockcount = 0;
    g_p1_lockabil = kernel::R32(0x2CF220);
    if (!Ok(g_p1_lockabil)) { g_p1_lockabil = 0; return; }
    g_p1_lockstate = kernel::R32(g_p1_lockabil + 0x1A8), g_p1_lockcount = kernel::R32(0x2EB584);
    kernel::W32(g_p1_lockabil + 0x1A8, g_p2_lockstate), kernel::W32(0x2EB584, g_p2_lockcount);
}
void LockOut() {
    if (!g_p1_lockabil) return;
    g_p2_lockstate = kernel::R32(g_p1_lockabil + 0x1A8), g_p2_lockcount = kernel::R32(0x2EB584);
    kernel::W32(g_p1_lockabil + 0x1A8, g_p1_lockstate), kernel::W32(0x2EB584, g_p1_lockcount);
}
bool g_log_choice = true;  // the next choice of a companion logs every candidate (PON_P2LOG)
uint32_t g_level_p1 = 0;  // P1 when g_p2 was chosen (a new player object = a new level)
int g_ctx = 0;
uint32_t g_seen_cmd = 0, g_seen_a0 = 0, g_seen_body = 0;  // after P2's update: cmd 1 flags, actor +0xA0, body +0x5E0

// LOCAL (PON) overlay: online, the other player is gone: co-op is over for this run (PartnerGone below)
bool g_left = false;
uint32_t g_leaving = 0;  // player 2's actor while the game takes it out
// player 2 is on: PON_P2 (tests), an online session, or local co-op from the launcher (coop_mode = local, EffectiveMode: the part is ready)
const char* Mode() {
    if (g_left) return nullptr;  // LOCAL (PON) overlay
    static const char* m = std::getenv("PON_P2");
    if (m && *m) return std::strcmp(m, "off") && std::strcmp(m, "0") ? m : nullptr;
    // LOCAL (PON) agent/online: an online start resets coop_mode to off (one-shot, ArmOnline), so asking the settings alone never
    // gave the joining player a character: no Trinity, no split, in every launcher / room-code session. The session itself says it.
    if (pon_net::OnlinePlayer2()) return "auto";
    return app::coop::EffectiveMode() == app::coop::kLocal ? "auto" : nullptr;
}
// the controller port of player 2: coop_p2_pad pad1..pad4, or auto = the first connected port after port 1
uint32_t P2Port() {
    // LOCAL (PON) agent/online: online the joining player's inputs arrive on port 2 on BOTH PCs (netplay.cpp); this PC's own
    // coop_p2_pad is a local co-op choice and would differ between the two games
    if (pon_net::OnlinePlayer2()) return 1;
    const uint32_t pad = app::coop::P2PadPlay();
    if (pad == app::coop::kP2Pad1) return 1;  // LOCAL (PON) agent/coopsweep: the first controller is fed to port 1 (keyboard.cpp)
    if (pad > app::coop::kP2Pad1 && pad <= app::coop::kP2Pad4) return pad - app::coop::kP2Pad1;
    if (pad == app::coop::kP2Keyboard) return 1;  // LOCAL (PON): the keyboard shows up as port 1's pad (keyboard.cpp Keyboard2Pad)
    for (uint32_t p = 1; p < 4; p++)
        if (kernel::R32(kBlock0 + p * kBlockSize + 0xC)) return p;
    return 1;
}
// LOCAL (PON) agent/coopsweep: "no pad" = the block of a port neither player uses. NOT 0x2EC300: that is the game's ANY pad
// block (+0xC 9: the pad queries then look at all four), so it was driven by both players.
uint32_t IdleBlock() { return kBlock0 + (P2Port() == 3 ? 2u : 3u) * kBlockSize; }
bool Log() { static const bool on = std::getenv("PON_P2LOG") != nullptr; return on; }
double Now() {
    static const auto t0 = std::chrono::steady_clock::now();
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

uint32_t Body(uint32_t a, uint32_t off) { const uint32_t b = Ok(a) ? kernel::R32(a + 0x178) : 0; return Ok(b) ? kernel::R32(b + off) : 0; }
uint32_t TypeOf(uint32_t a) { const uint32_t t = kernel::R32(a + 0x144); return Ok(t) ? t : 0; }
float Dist2(uint32_t a, uint32_t b) {
    const float dx = RF(a + 0x70) - RF(b + 0x70), dy = RF(a + 0x74) - RF(b + 0x74), dz = RF(a + 0x78) - RF(b + 0x78);
    return dx * dx + dy * dy + dz * dz;
}

void LogActors(uint32_t p1) {
    const uint32_t g = Gs();
    int n = 0;
    for (uint32_t a = kernel::R32(g + 0x14C); Ok(a) && n < 64; a = kernel::R32(a + 0x80), n++) {
        const uint32_t t = TypeOf(a);
        LOGI("p2: actor %08X id %d type %08X [28]=%X [2C]=%X think %08X f88 %08X hp %.0f/%.0f brain %08X body %08X pos %.1f %.1f %.1f d %.1f%s",
             a, int(kernel::R32(a + 0x14C)), t, t ? kernel::R32(t + 0x28) : 0, t ? kernel::R32(t + 0x2C) : 0, t ? kernel::R32(t + 0x24) : 0,
             kernel::R32(a + 0x88), RF(a + 0x3C0), RF(a + 0x3C4), kernel::R32(a + 0x16C), kernel::R32(a + 0x178), RF(a + 0x70),
             RF(a + 0x74), RF(a + 0x78), std::sqrt(Dist2(a, p1)), a == p1 ? " (P1)" : a == g_p2 ? " (P2)" : "");
    }
}

// LOCAL (PON) agent/split60: the type's own name (+4, 16 bytes)
std::string TypeName(uint32_t t) {
    std::string n;
    for (uint32_t k = 0; t && k < 16; k++) {
        const uint8_t c = uint8_t(kernel::R32(t + 4 + (k & ~3u)) >> (8 * (k & 3)));
        if (c < 0x20 || c >= 0x7F) break;
        n += char(c);
    }
    return n;
}
// LOCAL (PON) agent/split60: the game's own side of a character: AI object [[actor+0x16C]+0x5C], faction id +0x98 (0..9), and the
// relation table 0x2FD2EC (int16, [own faction * 10 + other faction]). -300 or less = friendly (the game's test 0x9C298, whose caller
// 0x87E8B warns "Target for AI set to Friendly"), 300 or more = hostile (0x9C2D5). The script command ChangeFaction (0x11D5E1) and
// the levels change it, so it is read live. -1 = no AI object.
int Faction(uint32_t a) {
    const uint32_t brain = kernel::R32(a + 0x16C), ai = Ok(brain) ? kernel::R32(brain + 0x5C) : 0;
    const uint32_t f = Ok(ai) ? kernel::R32(ai + 0x98) : ~0u;
    return f < 10 ? int(f) : -1;
}
int Relation(uint32_t a, uint32_t b) {  // how a's faction sees b's
    const int fa = Faction(a), fb = Faction(b);
    if (fa < 0 || fb < 0) return 0;
    const uint32_t at = 0x2FD2EC + uint32_t(fa * 10 + fb) * 2;
    return int16_t(kernel::R32(at & ~3u) >> (at & 2 ? 16 : 0));
}
// The table is filled by code (0x9CF60): 6 = Neo (0x89C61), 5 = his companions (5 and 6: -1000 both ways; 2, 3, 4 hostile to both),
// 0 = nobody's side (0 to all: enemies leave it alone), 8 = everybody's friend (so not a companion), 9 = everybody's enemy.
constexpr uint32_t kCompanionFaction = 5;
bool Friendly(uint32_t a, uint32_t p1) { return Faction(a) != 8 && Relation(a, p1) <= -300 && Relation(p1, a) <= -300; }
bool Hostile(uint32_t a, uint32_t p1) { return Relation(a, p1) >= 300 || Relation(p1, a) >= 300; }
void SetFaction(X86Context& ctx, uint32_t a, uint32_t faction) {  // what the script command ChangeFaction does (0x11D634)
    const uint32_t brain = kernel::R32(a + 0x16C), ai = Ok(brain) ? kernel::R32(brain + 0x5C) : 0;
    if (!Ok(ai)) return;
    const X86Context keep = ctx;
    ctx.ecx = 0x2FBEA8;
    kernel::CallGuest(ctx, 0x9DC69, {ai, faction});
    ctx = keep;
}
// the taken-over companion as the game had him, to hand him back
uint32_t g_keep_f88 = 0, g_keep_b0 = 0, g_keep_b8 = 0;
// Player 2's side while she plays. A script may turn a character against Neo (ChangeFaction): the companion we took over then goes back
// to the game (his own AI starts again) and player 2 gets a spawned one; our own spawned actor is put back on the companions' side.
// Only a hostile relation that lasts 30 ticks counts: a scene may make him neutral for a moment.
void KeepSide(X86Context& ctx, uint32_t p1) {
    static const char* ta = std::getenv("PON_P2_TURN_AT");  // test: "<s>:<faction>" turns player 2's actor once, as the script would
    static bool turned = false;
    double at = 0;
    int f = 0;
    if (ta && !turned && std::sscanf(ta, "%lf:%d", &at, &f) == 2 && Now() >= at) {
        turned = true;
        LOGI("p2: TEST turn: %08X %s faction %d -> %d", g_p2, TypeName(TypeOf(g_p2)).c_str(), Faction(g_p2), f);
        SetFaction(ctx, g_p2, uint32_t(f));
    }
    static int bad = 0;
    static const bool stay = std::getenv("PON_P2_FACTION") != nullptr;  // test: she stays on that side (runs pf3 / pf3c)
    if (stay || !Hostile(g_p2, p1)) { bad = 0; return; }
    if (++bad < 30) return;
    bad = 0;
    LOGI("p2: %08X %s id %d is hostile to Neo now (faction %d, relation %d / %d): %s", g_p2, TypeName(TypeOf(g_p2)).c_str(), int(g_p2_id), Faction(g_p2),
         Relation(g_p2, p1), Relation(p1, g_p2), g_p2 == g_spawned ? "back to the companions' side" : "given back to the game, choosing again");
    if (g_p2 == g_spawned) { SetFaction(ctx, g_p2, kCompanionFaction); return; }
    const uint32_t brain = kernel::R32(g_p2 + 0x16C), st = kernel::R32(g_p2 + 0x164);
    kernel::W32(g_p2 + 0x88, (kernel::R32(g_p2 + 0x88) & ~kFlagPlayer) | (g_keep_f88 & kFlagPlayer));
    if (Ok(brain)) kernel::W32(brain + 0xB0, (kernel::R32(brain + 0xB0) & ~0x8000u) | (g_keep_b0 & 0x8000u)), kernel::W32(brain + 0xB8, g_keep_b8);
    if (int32_t(kernel::R32(g_p2 + 0x94)) > 0) kernel::W32(g_p2 + 0x94, 0);  // his think starts again as his AI
    if (Ok(st)) kernel::W32(st, 0), kernel::W32(st + 4, 0);
    g_p2 = 0, g_p2_id = ~0u, g_p2cmd_ok = false, g_log_choice = true;
}

// LOCAL (PON) agent/split60: Neo's fighting companions by the type's own name. The side (Friendly) decides who may be player 2; the
// name decides who comes first: at 15:0 the Keymaker (100 health, the man they escort) is on Morpheus' side too and stood nearer.
bool AllyType(uint32_t t) {
    static const char* const names[] = {"Trinity", "Morpheus", "Niobe", "Ghost"};
    const std::string n = TypeName(t);
    for (const char* k : names) if (n.rfind(k, 0) == 0) return true;
    return false;
}

// test PON_P2_FACTION=1: type (0x64), actor (0x4EC) and brain (0x400) of every character, as hex, to find the game's side field
void DumpFaction(uint32_t p1) {
    static const bool on = std::getenv("PON_P2_FACTION") != nullptr;
    if (!on) return;
    const uint32_t g = Gs();
    const auto hex = [](const char* what, uint32_t a, uint32_t base, uint32_t size) {
        std::string h;
        char b[12];
        for (uint32_t o = 0; o < size; o += 4) { std::snprintf(b, sizeof b, "%08X", kernel::R32(base + o)); h += b; }
        LOGI("p2dump: %s %08X %s", what, a, h.c_str());
    };
    for (uint32_t f = 0; f < 10; f++) {
        std::string l;
        for (uint32_t o = 0; o < 10; o++) { const uint32_t at = 0x2FD2EC + (f * 10 + o) * 2; l += " " + std::to_string(int16_t(kernel::R32(at & ~3u) >> (at & 2 ? 16 : 0))); }
        LOGI("p2dump: relations of faction %u:%s", f, l.c_str());
    }
    int n = 0;
    for (uint32_t a = kernel::R32(g + 0x14C); Ok(a) && n < 40; a = kernel::R32(a + 0x80), n++) {
        const uint32_t t = TypeOf(a), brain = kernel::R32(a + 0x16C);
        if (!t || kernel::R32(t + 0x28) != 0xA) continue;
        LOGI("p2dump: who %08X %s id %d faction %d relation %d / %d named %d hp %.0f/%.0f dist %.0f%s", a, TypeName(t).c_str(), int(kernel::R32(a + 0x14C)), Faction(a), Relation(a, p1), Relation(p1, a), AllyType(t), RF(a + 0x3C0), RF(a + 0x3C4), std::sqrt(Dist2(a, p1)), a == p1 ? " P1" : "");
        hex("type", a, t, 0x64), hex("actor", a, a, 0x4EC);
        if (Ok(brain)) hex("brain", a, brain, 0x400);
    }
}

uint32_t Choose(uint32_t p1) {
    const char* m = Mode();
    const uint32_t g = Gs(), pt = TypeOf(p1);
    const uint32_t want_id = !std::strncmp(m, "id:", 3) ? uint32_t(std::atoi(m + 3)) : g_p2_id;
    uint32_t best = 0;
    float bd = 1e30f;
    int best_same = -1;
    int n = 0;
    static uint32_t log_n = 0;
    static const bool old_rule = [] { const char* v = std::getenv("PON_P2_ALLYRULE"); return v && *v == '0'; }();  // test: 0 = by health
    const bool log = Log() && (log_n++ % 60 == 0 || g_log_choice);  // while waiting for one: every 2 s
    for (uint32_t a = kernel::R32(g + 0x14C); Ok(a) && n < 256; a = kernel::R32(a + 0x80), n++) {
        if (a == p1) continue;
        const uint32_t t = TypeOf(a);
        if (!t) continue;
        if (want_id != ~0u) {
            if (kernel::R32(a + 0x14C) == want_id) return a;
            continue;
        }
        // a character: same kind as Neo ([type+0x28]), alive, with a body (+0x178)
        if (!pt || kernel::R32(t + 0x28) != kernel::R32(pt + 0x28) || RF(a + 0x3C0) <= 0.f || !Ok(kernel::R32(a + 0x178))) continue;
        const float d = Dist2(a, p1);
        const bool ok = (old_rule ? RF(a + 0x3C4) >= 500.f : Friendly(a, p1) && (AllyType(t) || RF(a + 0x3C4) >= 500.f)) && kernel::R32(a + 0x14C) != kSpawnId && d <= 4000.f * 4000.f;
        if (log) {
            LOGI("p2: candidate %08X %s id %d type %08X flags %08X faction %d (Neo %d) relation %d / %d named ally %d hp %.0f/%.0f d %.0f: %s", a, TypeName(t).c_str(), int(kernel::R32(a + 0x14C)), t, kernel::R32(t),
                 Faction(a), Faction(p1), Relation(a, p1), Relation(p1, a), AllyType(t), RF(a + 0x3C0), RF(a + 0x3C4), std::sqrt(d), ok ? "companion" : "no");
        }
        if (!ok) continue;
        const int same = g_spawn_type && t == g_spawn_type ? 2 : AllyType(t) && !old_rule ? 1 : 0;  // the character player 2 had in this level, then a named one, then the nearest
        if (same != best_same ? same > best_same : d < bd) { bd = d; best = a; best_same = same; }
    }
    g_log_choice = false;
    return best;
}

// LOCAL (PON): local co-op works (Gate A run gA: 10 min, split, ~30 ticks/s): the launcher may offer it (at startup)
const bool g_local_ready = (app::coop::MarkReady(app::coop::kPartLocal), true);

bool g_kill_after = false;
uint8_t g_p2cmd[0x134];    // LOCAL (PON): player 2's command as her update built it (slot 0 during the swap)
float g_seen_s20 = 0, g_seen_s18 = 0;  // her slot-0 command stick values after her update (log)

// LOCAL (PON): player 2 as a SEPARATE, newly spawned actor (like Shinobi's second CPlayer), not the level's AI ally.
// SX2SpawnMarker 0xB1ACD(spawninfo*, force) is how the game makes characters from markers (RIM SpawnAtActorPosition 0x11EC76
// builds one from a marker and an actor's position). spawninfo (0x94 bytes): +0 pos, +0xC 4x4 matrix (row 3 = position,
// as actor +0x40/+0x70), +0x4C character type index into [gs+0x154] (0x64 bytes each), +0x50 word section
// ([[actor+0x1A0]+4]), +0x54 flags, +0x58 actor id (used when byte +0x68), +0x5C script (-1 none), +0x60/+0x64 brain
// +0x2D4/+0x2D8 (team), +0x7C -> actor +0x494, +0x80 -1, +0x84 0. It calls the create 0xB1110 (alloc 0x4EC, links at the
// head of [gs+0x14C], never makes it THE player with arg 4 = 0) and the type's think once (init).
// PON_P2_SPAWN=0: the old way (take over the ally). PON_P2_CHAR=ally (default: the ally's type, else Neo's) | neo | <type index>.
int SpawnSetting() { static const int v = [] { const char* e = std::getenv("PON_P2_SPAWN"); return e ? (std::strcmp(e, "0") ? 1 : 0) : -1; }(); return v; }
// LOCAL (PON) agent/split60, the user's design (24 Dec): player 2 is ALWAYS an extra character with Neo's moves and another skin; the
// level's companion stays the game's AI helper, local and online. PON_P2_SPAWN=0 (tests only): the old takeover of the companion.
bool SpawnMode() { return SpawnSetting() != 0; }
uint32_t g_spawn_p1 = 0;   // P1 the spawn was done for (one spawn per level)

uint32_t TypeIndex(uint32_t type) {
    const uint32_t base = kernel::R32(Gs() + 0x154);
    if (!type || !base || type < base || (type - base) % 0x64) return ~0u;
    return (type - base) / 0x64;
}

// LOCAL (PON) agent/p2feat: character type table dump (PON_P2_TYPES=1 or PON_P2LOG): every entry of [gs+0x154] (0x64 bytes) with
// any field that points at a text, to find Trinity's type index (Neo = 14 in 7:0).
std::string GuestStr(uint32_t p) {
    std::string s;
    if (!Ok(p)) return s;
    for (int i = 0; i < 40; i++) {
        const uint8_t c = uint8_t(kernel::R32(p + i) & 0xFF);
        if (!c) break;
        if (c < 0x20 || c > 0x7E) return std::string();
        s += char(c);
    }
    return s.size() >= 3 ? s : std::string();
}
void DumpTypes() {
    const uint32_t base = kernel::R32(Gs() + 0x154);
    if (!Ok(base)) return;
    LOGI("p2t: type table %08X gs+150 %08X gs+158 %08X", base, kernel::R32(Gs() + 0x150), kernel::R32(Gs() + 0x158));
    // compact first: index, flags, inline name (+4, 16 bytes), think +0x24, kind +0x28, +0x30, model name
    for (uint32_t i = 0; i < 400; i++) {
        const uint32_t t = base + i * 0x64;
        if (!Ok(t + 0x60)) break;
        char nm[17] = {};
        for (int k = 0; k < 16; k++) { const uint8_t c = uint8_t(kernel::R32(t + 4 + k) & 0xFF); nm[k] = (c >= 0x20 && c < 0x7F) ? char(c) : (c ? '?' : 0); if (!c) break; }
        if (!nm[0]) continue;
        LOGI("p2tc: %3u flags %08X name %-16s think %08X kind %X f30 %X f34 %u model %s", i, kernel::R32(t), nm, kernel::R32(t + 0x24), kernel::R32(t + 0x28),
             kernel::R32(t + 0x30), kernel::R32(t + 0x34), GuestStr(kernel::R32(t + 0x48)).c_str());
    }
    for (uint32_t i = 0; i < 96 && std::getenv("PON_P2_TYPES"); i++) {
        const uint32_t t = base + i * 0x64;
        char line[1024];
        int n = std::snprintf(line, sizeof line, "p2t: %2u %08X:", i, t);
        std::string names;
        for (uint32_t o = 0; o < 0x64; o += 4) {
            const uint32_t v = kernel::R32(t + o);
            n += std::snprintf(line + n, sizeof line - n, " %08X", v);
            const std::string s = GuestStr(v);
            if (!s.empty()) names += " [" + std::to_string(o) + "]=" + s;
            // one level down too (a pointer to a struct whose first field is a name)
            if (s.empty() && Ok(v)) { const std::string s2 = GuestStr(kernel::R32(v)); if (!s2.empty()) names += " [" + std::to_string(o) + "]->" + s2; }
        }
        LOGI("%s%s", line, names.c_str());
    }
}
const char* g_p2_name = "P2";  // LOCAL (PON) agent/p2feat: the P2 panel title
// LOCAL (PON) agent/split60: the panel title from the spawned type's own name (+4, 16 bytes; the user's report: "P2 TRINITY" over
// Morpheus, the ally of that level). Known names in capitals, any other name as the type has it.
const char* P2NameOf(uint32_t type, bool same_as_p1) {
    static char buf[32];
    if (same_as_p1) return "P2 NEO";
    std::string nm;
    for (int k = 0; k < 16; k++) {
        const uint8_t c = uint8_t(kernel::R32(type + 4 + k) & 0xFF);
        if (c < 0x20 || c >= 0x7F) break;
        nm += char(std::toupper(c));
    }
    static const char* const known[] = {"TRINITY", "MORPHEUS", "NIOBE", "GHOST", "SPARKS", "SERAPH", "NEO"};
    for (const char* k : known)
        if (nm.find(std::string(k).substr(0, 5)) != std::string::npos) { std::snprintf(buf, sizeof buf, "P2 %s", k); return buf; }
    while (!nm.empty() && (nm.back() == ' ' || nm.back() == '_')) nm.pop_back();
    if (nm.size() < 3) return "P2";
    std::snprintf(buf, sizeof buf, "P2 %s", nm.c_str());
    LOGI("p2: panel name from the type: '%s'", nm.c_str());
    return buf;
}

// LOCAL (PON) agent/split60: PLAYER 2'S SKIN. A character is a type entry [gs+0x154] (0x64 bytes): all people share one skeleton and
// animation set ("chicken2", 0xB1471); the moves come from the entry's moveset id +0x30 (body +0x5E8, 0x6DBCC), its think +0x24, its
// index +0x2C and the player flags +0; the picture only from the models +0x48 (full), +0x4C, +0x50 (far ones), read when it is drawn
// (0x16E2F2). So player 2 = a copy of the entry NEO HAS IN THIS LEVEL with the skin's three model pointers, in an unused place of the
// table. The create function loads models that are not in memory (0xABAAD); the level's end frees every entry's (0x445EB), a shared one once.
uint32_t g_skin_level_p1 = 0, g_skin_from = 0;  // the skin chosen in this level (P1 object it was chosen for, entry it comes from)
bool InLevel(uint32_t p1, const std::string& stem) {  // is a character with this name in the level (now, or as a spawn marker)?
    int n = 0;
    for (uint32_t a = kernel::R32(Gs() + 0x14C); Ok(a) && n < 256; a = kernel::R32(a + 0x80), n++)
        if (a != p1 && kernel::R32(a + 0x14C) != kSpawnId && TypeName(TypeOf(a)).rfind(stem, 0) == 0) { LOGI("p2: skin: %s is in the level (actor id %d)", stem.c_str(), int(kernel::R32(a + 0x14C))); return true; }
    const uint32_t level = kernel::R32(Gs() + 0x13C), base = kernel::R32(Gs() + 0x154), types = kernel::R32(Gs() + 0x110);
    const uint32_t marks = Ok(level) ? kernel::R32(level + 0xB0) : 0, count = Ok(level) ? kernel::R32(level + 0x60) : 0;
    for (uint32_t i = 0; Ok(marks) && i < count && i < 4096; i++) {
        const uint32_t idx = kernel::R32(marks + i * 0x94 + 0x4C);
        if (idx < types && kernel::R32(base + idx * 0x64 + 0x28) == 0xA && TypeName(base + idx * 0x64).rfind(stem, 0) == 0) { LOGI("p2: skin: %s is in the level (marker %u of %u)", stem.c_str(), i, count); return true; }
    }
    return false;
}
// Each level file (Levels\\<name>.lvl_3) has the meshes of its own characters only (B12_Television_Superstore: no Trinity; run skin15:
// player 2 invisible). The file starts with a table of {hash of the path, offset, size, kind} from +0x80; a character is two entries:
// actors\\<name>.dcs_11 (mesh) and the same + "x" (its materials and textures). The game's resource manager [0x30FDE8] has the pack of the
// level at +0x70: count +4, table +0x58, file name +0x5C, memory plan +0x68; its load (0x16BA27) looks the hash up there and reads the
// file by name. So for one load it gets a small pack that names the level file which has the skin: the game itself loads, relocates and
// registers it, from the player's own game files.
uint32_t PathHash(const std::string& path) {  // 0x4C8BE, table 0x2CF290
    uint32_t h = 0;
    for (const char c : path) h = (h << 8) ^ kernel::R32(0x2CF290 + 4 * ((uint8_t(c) ^ (h >> 24)) & 0xFF));
    return h;
}
bool LoadModel(X86Context& ctx, uint32_t model, const char* level) {  // model = the entry's +0x48 / +0x4C / +0x50: name, +0x40 data
    if (!Ok(model)) return false;
    if (kernel::R32(model + 0x40)) return true;
    const uint32_t mgr = kernel::R32(0x30FDE8), pack = Ok(mgr) ? kernel::R32(mgr + 0x70) : 0;
    const uint32_t cur = Ok(pack) ? kernel::R32(pack + 0x5C) : 0;
    if (!Ok(cur)) { LOGI("p2: skin: no level pack"); return false; }
    std::string file, name;
    for (uint32_t i = 0; i < 200; i++) { const char c = char(kernel::R32(cur + i) & 0xFF); if (!c) break; file += c; }
    for (uint32_t i = 0; i < 60; i++) { const char c = char(kernel::R32(model + i) & 0xFF); if (!c || c == '.') break; name += char(std::tolower(uint8_t(c))); }
    name += ".dcs_11";
    const size_t slash = file.find_last_of("\\/"), dot = file.find('.', slash == std::string::npos ? 0 : slash);
    if (dot == std::string::npos) return false;
    const std::string from = file.substr(0, slash == std::string::npos ? 0 : slash + 1) + level + file.substr(dot);
    static std::map<std::string, std::vector<uint8_t>> heads;  // the table of each file we took a skin from
    std::vector<uint8_t>& head = heads[level];
    if (head.empty()) {
        const double t0 = Now();
        if (!kernel::ReadGameFile(from, head) || head.size() < 0x100) { LOGI("p2: skin: cannot read %s", from.c_str()); head.clear(); return false; }
        uint32_t end;
        std::memcpy(&end, head.data(), 4);
        head.resize(std::min<size_t>(end, std::min<size_t>(head.size(), 0x4000)));
        head.shrink_to_fit();
        LOGI("p2: skin: table of %s read in %.0f ms", from.c_str(), (Now() - t0) * 1000);
    }
    const uint32_t want[2] = {PathHash(name), PathHash(name + "x")};
    uint32_t found[2][4] = {};
    for (size_t o = 0x80; o + 16 <= head.size(); o += 16) {
        uint32_t e[4];
        std::memcpy(e, &head[o], 16);
        for (int k = 0; k < 2; k++) if (e[0] == want[k] && e[3] == 3) std::memcpy(found[k], e, 16);
    }
    if (!found[0][0] || !found[1][0]) { LOGI("p2: skin: %s is not in %s", name.c_str(), level); return false; }
    // the pack stays in the game's memory: the loaded resource keeps a pointer to its table entry (+0xAC)
    const uint32_t mem = kernel::CallGuest(ctx, 0x46D72, {0x240u});  // operator new
    if (!Ok(mem)) return false;
    for (uint32_t o = 0; o < 0x100; o += 4) kernel::W32(mem + o, kernel::R32(pack + o));
    for (uint32_t k = 0; k < 8; k++) kernel::W32(mem + 0x100 + 4 * k, found[k / 4][k % 4]);
    std::string f = from.substr(0, 0x5F);
    f.resize(0x60, '\0');
    std::memcpy(kernel::HostPtr(mem + 0x140), f.data(), 0x60);
    kernel::W32(mem + 4, 2), kernel::W32(mem + 0x58, mem + 0x100), kernel::W32(mem + 0x5C, mem + 0x140), kernel::W32(mem + 0x68, 0);
    const uint32_t queue = kernel::R32(0x33EBE0);
    kernel::W32(0x33EBE0, queue & ~0xFFu);  // load now, on this thread (not by the streaming thread): the same tick on both PCs online
    kernel::W32(mgr + 0x70, mem);
    kernel::CallGuest(ctx, 0xABA79, {model, model + 0x40});      // loads, returns nothing yet
    if (!kernel::R32(model + 0x40)) kernel::CallGuest(ctx, 0xABA79, {model, model + 0x40});  // finds it loaded
    kernel::W32(mgr + 0x70, pack);
    kernel::W32(0x33EBE0, (kernel::R32(0x33EBE0) & ~0xFFu) | (queue & 0xFFu));
    app::NoteLevel(file);  // opening the other file told the launcher it was the level
    LOGI("p2: skin: %s from %s: mesh %u bytes, materials %u bytes: %s %08X", name.c_str(), level, found[0][2], found[1][2],
         kernel::R32(model + 0x40) ? "loaded at" : "NOT LOADED", kernel::R32(model + 0x40));
    return kernel::R32(model + 0x40) != 0;
}

// the entry of player 2: Neo's with the skin's models, or 0 (then player 2 is not spawned yet: tried again later).
// LOCAL (PON) agent/coopsweep, the user's rule: player 2 is ALWAYS Trinity, in every level: no other character stands in for her. Where
// the type table has no Trinity_M1 entry her model records are built here (the same layout as Neo's: name at +0, data +0x40, flags
// +0x44) and the meshes come from a level file that has them, as always. PON_P2_SKIN=<type name|neo>: tests only. PON_P2_NOENTRY=1
// (tests): as if the level had no entry of hers.
uint32_t BuildModel(X86Context& ctx, uint32_t like, const char* name) {
    static std::map<std::string, uint32_t> made;  // one record per name for the whole run
    uint32_t& m = made[name];
    if (m) return m;
    const uint32_t mem = kernel::CallGuest(ctx, 0x46D72, {0x100u});  // operator new
    if (!Ok(mem) || !Ok(like)) return 0;
    for (uint32_t o = 0; o < 0x100; o += 4) kernel::W32(mem + o, 0);
    std::memcpy(kernel::HostPtr(mem), name, std::strlen(name) + 1);
    return m = mem;
}
uint32_t SkinType(X86Context& ctx, uint32_t p1) {
    const uint32_t base = kernel::R32(Gs() + 0x154), types = kernel::R32(Gs() + 0x110), neo = TypeOf(p1);
    if (!Ok(base) || !neo || types > 1000) return 0;
    static const char* want = std::getenv("PON_P2_SKIN");
    static const bool noentry = std::getenv("PON_P2_NOENTRY") != nullptr;
    const char* who = want && *want ? want : "Trinity_M1";
    if (want && !std::strcmp(want, "neo")) return 0;
    uint32_t from = 0, models[3] = {};
    for (uint32_t i = 0; i < types && !from && !noentry; i++) {
        const uint32_t t = base + i * 0x64;
        if (kernel::R32(t + 0x28) == 0xA && Ok(kernel::R32(t + 0x48)) && TypeName(t) == who) from = t;
    }
    if (from) {
        for (int k = 0; k < 3; k++) models[k] = kernel::R32(from + 0x48 + 4 * k);
    } else if (!std::strcmp(who, "Trinity_M1")) {
        const uint32_t like = kernel::R32(neo + 0x48);
        models[0] = BuildModel(ctx, like, "actors\\trinity_m1.dcn");
        models[1] = BuildModel(ctx, like, "actors\\trinity_m1_lp1.dcn");
        models[2] = BuildModel(ctx, like, "actors\\trinity_m1_lp2.dcn");
        LOGI("p2: skin: no Trinity_M1 entry in this level's type table: her model records built (%08X)", models[0]);
    }
    // every time: a level's end or a reload frees the models, and the current level's file may not have them
    static const char* const packs[][2] = {{"Trinity_M1", "B5_Ascent_Rooftop"}, {"Niobe", "B8_Sewer_Junction"},
                                           {"Switch", "B4_Lafayette_Hotel"}, {"Seraph", "B9_Teahouse"}};
    const char* pack = packs[0][1];
    for (const auto& k : packs) if (!std::strcmp(who, k[0])) pack = k[1];
    if (!models[0] || !LoadModel(ctx, models[0], pack)) {
        LOGI("p2: skin: ERROR: %s can NOT be loaded in this level: player 2 is not spawned, trying again", who);
        return 0;
    }
    for (int k = 1; k < 3; k++) if (Ok(models[k]) && !LoadModel(ctx, models[k], pack)) models[k] = models[0];  // far ones: may be missing
    const bool first = g_skin_level_p1 != p1;
    g_skin_level_p1 = p1;
    g_skin_from = from ? from : neo;  // non-zero = a skin is set
    if (first) {
        InLevel(p1, "Trinity");  // log only: does the level have its own
        LOGI("p2: skin: %s (entry %08X of %u) on %s's moves (moveset %X)", who, from, types, TypeName(neo).c_str(), kernel::R32(neo + 0x30));
    }
    static uint32_t slot_base = 0, slot = 0;
    for (uint32_t i = 1; i < types; i++) {
        const uint32_t t = base + i * 0x64;
        const bool ours = base == slot_base && i == slot;  // filled by us before (a restart may keep the table)
        if (!ours && (kernel::R32(t) || kernel::R32(t + 4) || kernel::R32(t + 0x28) || kernel::R32(t + 0x48))) continue;
        for (uint32_t o = 0; o < 0x64; o += 4) kernel::W32(t + o, kernel::R32(neo + o));
        for (int k = 0; k < 3; k++) kernel::W32(t + 0x48 + 4 * k, models[k]);
        slot_base = base, slot = i;
        return t;
    }
    LOGI("p2: skin: no free place in the type table (%u entries)", types);
    return 0;
}

uint32_t SpawnP2(X86Context& ctx, uint32_t p1) {
    static bool dumped = false;
    if (!dumped && (Log() || std::getenv("PON_P2_TYPES"))) { dumped = true; DumpTypes(); }
    const char* ch = std::getenv("PON_P2_CHAR");
    uint32_t type = TypeOf(p1);
    uint32_t skin = !ch ? SkinType(ctx, p1) : 0;  // LOCAL (PON) agent/split60: Neo's moves, another skin
    if (skin) type = skin;
    // LOCAL (PON) agent/coopsweep: never somebody else in her place (no Neo look-alike): the caller tries again
    static const bool anyskin = std::getenv("PON_P2_SKIN") != nullptr;
    if (!skin && !ch && !anyskin) return 0;
    if (ch && !std::strcmp(ch, "ally")) { const uint32_t a = Choose(p1); if (a) type = TypeOf(a); else if (g_spawn_type) type = g_spawn_type; }
    uint32_t idx = TypeIndex(type);
    if (ch && ch[0] >= '0' && ch[0] <= '9') idx = uint32_t(std::atoi(ch)), type = kernel::R32(Gs() + 0x154) + idx * 0x64;
    if (idx == ~0u) { LOGI("p2: spawn: no type index (type %08X)", type); return 0; }
    const uint32_t esp0 = ctx.esp;
    const uint32_t si = ((esp0 - 0x600) & ~0xFu);
    for (uint32_t o = 0; o < 0xA0; o += 4) kernel::W32(si + o, 0);
    const float off = std::getenv("PON_P2_SPAWN_OFF") ? float(std::atof(std::getenv("PON_P2_SPAWN_OFF"))) : 80.0f;
    for (uint32_t o = 0; o < 0x40; o += 4) kernel::W32(si + 0xC + o, kernel::R32(p1 + 0x40 + o));
    // LOCAL (PON) agent/split60: beside Neo, walls and floor checked (p2cam::SpotBeside); if nothing is free, or for the test switch
    // PON_P2_SPAWN_OFF=<units>, in front of him along his matrix row 2 as before
    float fx = RF(p1 + 0x60), fz = RF(p1 + 0x68);
    const float fl = std::hypot(fx, fz);
    if (fl > 0.1f) fx /= fl, fz /= fl; else fx = 1, fz = 0;
    float spot[3] = {RF(p1 + 0x70) + off * fx, RF(p1 + 0x74), RF(p1 + 0x78) + off * fz};
    if (!std::getenv("PON_P2_SPAWN_OFF") && !p2cam::SpotBeside(ctx, p1, spot)) LOGI("p2: spawn: no free place beside Neo: in front of him");
    const float px = spot[0], py = spot[1], pz = spot[2];
    uint32_t a, b, c;
    std::memcpy(&a, &px, 4), std::memcpy(&b, &py, 4), std::memcpy(&c, &pz, 4);
    kernel::W32(si + 0, a), kernel::W32(si + 4, b), kernel::W32(si + 8, c);
    kernel::W32(si + 0x3C, a), kernel::W32(si + 0x40, b), kernel::W32(si + 0x44, c);
    kernel::W32(si + 0x4C, idx);
    const uint32_t sec = kernel::R32(p1 + 0x1A0);
    kernel::W32(si + 0x50, Ok(sec) ? (kernel::R32(sec + 4) & 0xFFFF) : 0);
    kernel::W32(si + 0x58, kSpawnId);
    kernel::W32(si + 0x5C, 0xFFFFFFFFu);
    const uint32_t nb = kernel::R32(p1 + 0x16C);
    if (Ok(nb)) kernel::W32(si + 0x60, kernel::R32(nb + 0x2D4)), kernel::W32(si + 0x64, kernel::R32(nb + 0x2D8));
    kernel::W32(si + 0x68, 1);
    kernel::W32(si + 0x7C, kernel::R32(p1 + 0x494));
    kernel::W32(si + 0x80, 0xFFFFFFFFu);
    // LOCAL (PON) agent/split60: her side: 0xB1C75 puts the new actor in faction [+0x84]. It was 0, nobody's side: the enemies had no
    // reason to fight her. Now the companions' one. PON_P2_SIDE=<n>: another (0 = as before).
    static const uint32_t side_id = [] { const char* v = std::getenv("PON_P2_SIDE"); return v && *v ? uint32_t(std::atoi(v)) : kCompanionFaction; }();
    kernel::W32(si + 0x84, side_id < 10 ? side_id : kCompanionFaction);
    // the think's first run (player setup, level script 0x245C3) must happen as player 2 (context swap in its update):
    // no think during the spawn, and +0x94 = 0 afterwards so its first update does the init
    const uint32_t think = kernel::R32(type + 0x24);
    kernel::W32(type + 0x24, 0);
    // a player-class type (+0x498) registers itself as THE player's id/name (0x3069BC, 0x3069C0 16 bytes): keep Neo's
    uint32_t keep[5];
    for (int i = 0; i < 5; i++) keep[i] = kernel::R32(0x3069BC + 4 * i);
    const uint32_t spawning = kernel::R32(0x2EEC50);
    kernel::W32(0x2EEC50, (spawning & ~0xFFu) | 1u);
    ctx.esp = si - 0x20;
    const uint32_t actor = kernel::CallGuest(ctx, 0xB1ACD, {si, 1u});
    ctx.esp = esp0;
    kernel::W32(0x2EEC50, (kernel::R32(0x2EEC50) & ~0xFFu) | (spawning & 0xFFu));
    for (int i = 0; i < 5; i++) kernel::W32(0x3069BC + 4 * i, keep[i]);
    kernel::W32(type + 0x24, think);
    if (Ok(actor)) {
        kernel::W32(actor + 0x94, 0);
        g_spawn_type = type;
        if (skin) kernel::W32(actor + 0x148, kernel::R32(p1 + 0x148));  // the character number: Neo's, as in his entry's +0x2C
        // LOCAL (PON) agent/split60: the game's create 0xB1110 marks THE player's body (its 4th argument, 0xB14C0: body +0x5D8 |= 0x04000000,
        // read by the move code 0x6BCC3, 0x6C146, 0x6D645, 0x6E1BC, 0x7240A, 0x7A3C9, 0x81D98). We create her with 0 (or she would replace
        // Neo), so her punches did not chain and she kept a fighting stance. PON_P2_BODYFLAG=0: without.
        static const bool nomark = [] { const char* v = std::getenv("PON_P2_BODYFLAG"); return v && *v == '0'; }();
        if (const uint32_t body = kernel::R32(actor + 0x178); Ok(body) && !nomark && (!ch || skin)) kernel::W32(body + 0x5D8, kernel::R32(body + 0x5D8) | 0x04000000u);
        g_p2_name = skin && !anyskin ? "P2 TRINITY" : P2NameOf(skin ? g_skin_from : type, type == TypeOf(p1));  // LOCAL (PON) agent/split60: the character really spawned (Morpheus in some levels)
        if (const char* v = std::getenv("PON_P2_FACTION")) PonSetFaction(ctx, actor, uint32_t(std::atoi(v)));  // test: 3 = the agents' side, as she was in the user's build of 24 Dec
        LOGI("p2: spawned on side: faction %d (Neo %d), relation %d / %d, active %d", Faction(actor), Faction(p1), Relation(actor, p1), Relation(p1, actor), int(kernel::R32(actor + 0x498) & 0xFF));
        if (std::getenv("PON_P2_SWAP")) {  // test (move comparison): she starts on Neo's exact place, Neo on hers
            const float nx = RF(p1 + 0x70), ny = RF(p1 + 0x74), nz = RF(p1 + 0x78);
            const uint32_t s = kernel::R32(p1 + 0x1A0);
            p2cam::Teleport(ctx, p1, px, py, pz, s);
            p2cam::Teleport(ctx, actor, nx, ny, nz, s);
        }
        LOGI("p2: SPAWNED player 2 actor %08X id %d type %08X idx %u at %.1f %.1f %.1f (P1 %08X at %.1f %.1f %.1f) +498 %d body %08X",
             actor, int(kernel::R32(actor + 0x14C)), type, idx, RF(actor + 0x70), RF(actor + 0x74), RF(actor + 0x78), p1, RF(p1 + 0x70),
             RF(p1 + 0x74), RF(p1 + 0x78), int(kernel::R32(actor + 0x498) & 0xFF), kernel::R32(actor + 0x178));
    } else {
        LOGI("p2: spawn FAILED (type %08X idx %u)", type, idx);
    }
    return Ok(actor) ? actor : 0;
}

// LOCAL (PON) agent/p2feat: which action slots of player 2's control block (+0x18, 4 bytes each) are non-zero, on every change
void P2BlockLog(double t) {
    const uint32_t blk = kernel::R32(kCtlBlock + 4);
    if (!Ok(blk)) return;
    static std::string last;
    std::string now;
    for (int i = 0; i < 40; i++) {
        const uint32_t v = kernel::R32(blk + 0x18 + 4 * i);
        if (v) now += " " + std::to_string(i) + "=" + std::to_string(int32_t(v));
    }
    if (now != last) { last = now; LOGI("p2b: t %.2f blk %08X slots%s", t, blk, now.empty() ? " (none)" : now.c_str()); }
}

// LOCAL (PON) agent/p2feat: the world time scale is [[0x2EEC5C]+0x2B0] (0x40E85: [0x2EECC8] = it * dt), ramped by 0x4246C from
// +0x2B4 * +0x2BC towards +0x2C0 over +0x2C4, byte +0x2D4 forces [0x283BCC]. Log them every 0.25 s and on each Focus flag change.
void FocusScaleLog(double t, uint32_t p1) {
    const uint32_t w = kernel::R32(0x2EEC5C), g = kernel::R32(0x2CF220);
    if (!Ok(w) || !Ok(g)) return;
    static double last = 0;
    static uint32_t lastg = 9;
    const uint32_t fg = kernel::R32(g + 4);
    if (t - last < 0.25 && fg == lastg) return;
    last = t, lastg = fg;
    const uint32_t bp1 = kernel::R32(p1 + 0x178), bp2 = g_p2 ? kernel::R32(g_p2 + 0x178) : 0;
    LOGI("p2fs: t %.2f owner %08X (P1 %08X P2 %08X) state5D4 P1 %08X P2 %08X", t, kernel::R32(w + 0x278), p1, g_p2, Ok(bp1) ? kernel::R32(bp1 + 0x5D4) : 0,
         Ok(bp2) ? kernel::R32(bp2 + 0x5D4) : 0);
    LOGI("p2fs: t %.2f focusG %u scale 2B0 %.3f 2B4 %.3f 2B8 %.3f 2BC %.3f 2C0 %.3f 2C4 %.3f 2D4 %u 2EEC95 %u CC8 %.4f | E P1 %.1f/%.1f P2 %.1f/%.1f | a0 P1 %08X P2 %08X",
         t, fg, RF(w + 0x2B0), RF(w + 0x2B4), RF(w + 0x2B8), RF(w + 0x2BC), RF(w + 0x2C0), RF(w + 0x2C4), kernel::R32(w + 0x2D4) & 0xFF,
         kernel::R32(0x2EEC95) & 0xFF, RF(0x2EECC8), RF(p1 + 0x3D0), RF(p1 + 0x3D4), g_p2 ? RF(g_p2 + 0x3D0) : 0.f, g_p2 ? RF(g_p2 + 0x3D4) : 0.f,
         kernel::R32(p1 + 0xA0), g_p2 ? kernel::R32(g_p2 + 0xA0) : 0);
}

// LOCAL (PON) agent/p2feat: Focus slowdown for player 2. The slowdown is NOT set by the Focus flag: the body's animation events
// (0x7B5B6 / 0x7B68D) write the world time scale target [[0x2EEC5C]+0x2B4] (0.8 = 0.4 x the normal 2.0) and its ramp +0x2B8, but only
// for the actor at [[0x2EEC5C]+0x278] (the time-scale owner, P1) and while its body is in the Focus state (+0x5D4 & 0x100). Player 2's
// Focus animations ran but were skipped, so no slowdown (runs fz4/fz5). During her update passes she is made that owner too.
// PON_P2_FOCUSOWNER=0: off.
uint32_t g_owner_saved = 0, g_owner_2b4 = 0, g_owner_actor = 0;
int g_owner_depth = 0;
bool g_p2_slow = false;  // the world slowdown now in force was started by player 2's Focus
bool InFocusState(uint32_t actor) { const uint32_t b = Ok(actor) ? kernel::R32(actor + 0x178) : 0; return Ok(b) && (kernel::R32(b + 0x5D4) & 0x100); }
void FocusOwnerIn(uint32_t actor, uint32_t p1) {
    static const bool on = !std::getenv("PON_P2_FOCUSOWNER") || std::strcmp(std::getenv("PON_P2_FOCUSOWNER"), "0");
    const uint32_t w = kernel::R32(0x2EEC5C);
    if (!on || !Ok(w)) return;
    if (g_owner_depth++ == 0) {
        g_owner_saved = kernel::R32(w + 0x278);
        g_owner_2b4 = kernel::R32(w + 0x2B4);
        g_owner_actor = actor;
        if (g_owner_saved == p1 && Ok(actor)) kernel::W32(w + 0x278, actor);
    }
}
void FocusOwnerOut() {
    const uint32_t w = kernel::R32(0x2EEC5C);
    if (g_owner_depth <= 0 || !Ok(w)) return;
    if (--g_owner_depth == 0) {
        kernel::W32(w + 0x278, g_owner_saved);
        // her Focus animation set the slowdown target: remember it was hers, so it can be ended when her Focus ends
        if (kernel::R32(w + 0x2B4) != g_owner_2b4 && InFocusState(g_owner_actor) && RF(w + 0x2B4) < RF(0x2EECA4)) {
            if (!g_p2_slow && Log()) LOGI("p2fs: player 2's Focus started the world slowdown: target %.3f", RF(w + 0x2B4));
            g_p2_slow = true;
        }
    }
}
// once per tick (P1's update): her Focus is over and P1 is not in Focus -> normal speed comes back with the ramp the game uses
// when P1's own Focus ends (run fz5: target [0x2EECA4] = 2.0, ramp +0x2B8 = 16). Her exit animation's event is not seen by the
// owner check (run fz6: the scale stayed 0.8 after she let go).
void FocusSlowEnd(uint32_t p1) {
    const uint32_t w = kernel::R32(0x2EEC5C);
    if (!Ok(w)) return;
    // the user's rule: one shared slow motion, it ends when the LAST holder lets go. Neo's exit sets the normal speed also while player 2
    // still holds hers: within half a second of his exit her slow motion is put back
    static uint32_t slow_target = 0, slow_ramp = 0;
    static int left = 0;
    static bool p1_was = false;
    const bool p1_in = InFocusState(p1), p2_in = InFocusState(g_p2), slow_now = RF(w + 0x2B4) < RF(0x2EECA4);
    if ((p1_in || p2_in) && slow_now) slow_target = kernel::R32(w + 0x2B4), slow_ramp = kernel::R32(w + 0x2B8);
    if (p1_was && !p1_in && p2_in) left = 30, g_p2_slow = true;
    p1_was = p1_in;
    if (left > 0 && (left--, p1_in || !p2_in)) left = 0;
    if (left > 0 && !slow_now && slow_target) {
        kernel::W32(w + 0x2B4, slow_target), kernel::W32(w + 0x2B8, slow_ramp);
        LOGI("focus: Neo let go, player 2 still holds hers: the slow motion stays (target %.3f)", RF(w + 0x2B4));
    }
    if (!g_p2_slow) return;
    if (InFocusState(p1)) { g_p2_slow = false; return; }  // P1 holds Focus now: his own exit ends it
    if (InFocusState(g_p2)) return;
    g_p2_slow = false;
    const float ramp = 16.0f;
    uint32_t r;
    std::memcpy(&r, &ramp, 4);
    kernel::W32(w + 0x2B4, kernel::R32(0x2EECA4));
    kernel::W32(w + 0x2B8, r);
    if (Log()) LOGI("p2fs: player 2's Focus ended: world speed target back to %.3f", RF(0x2EECA4));
}

// LOCAL (PON) agent/coopsweep, the user: no player 2 where Neo is not on foot: the helicopter gun (7:2) and the mission menus
// (10:9 Red Pill Interface, 11:7 Captains Rescue Interface, level 19's menus), and the flying fights against Smith (17:2, 17:4, 17:5:
// she hung in mid-air). One full picture; she is back in the next section.
bool NoP2Level() {
    if (!Ok(Gs())) return false;
    const uint32_t l = kernel::R32(Gs() + 0x120), sc = kernel::R32(Gs() + 0x124);
    return l == 19 || (l == 7 && sc == 2) || (l == 10 && sc == 9) || (l == 11 && sc == 7) || (l == 17 && (sc == 2 || sc == 4 || sc == 5));
}
// once per logic tick, from the player's actor update: keep player 2 chosen and wired
std::atomic<double> g_last_tick{-1e9};  // LOCAL (PON): when Tick last ran

void Tick(uint32_t p1, X86Context& ctx) {
    if (!Mode() || !Ok(Gs()) || !Ok(p1)) return;
    if (kernel::R32(Gs() + 0x120) == 19 && kernel::R32(Gs() + 0x124) == 2) return;  // LOCAL (PON) agent/split60: the main menu's own level: no player 2
    g_last_tick.store(Now(), std::memory_order_relaxed);
    // LOCAL (PON): a new level (another player object, or another level / section id at gs +0x120 / +0x124: the new Neo can get
    // the old one's address): forget player 2 and spawn again once the new level plays (60 ticks without a cutscene)
    static uint32_t level_id = ~0u;
    const uint32_t lid = (kernel::R32(Gs() + 0x120) << 16) ^ kernel::R32(Gs() + 0x124);
    static uint32_t play_ticks = 0;
    if (p1 != g_level_p1 || lid != level_id) {
        if (g_level_p1 && Log()) LOGI("p2: new level %d:%d (P1 %08X -> %08X): player 2 %08X forgotten", int(kernel::R32(Gs() + 0x120)), int(kernel::R32(Gs() + 0x124)), g_level_p1, p1, g_p2);
        g_p2 = 0, g_spawned = 0, g_spawn_p1 = 0, g_p2cmd_ok = false, play_ticks = 0;
        // LOCAL (PON) agent/split60: the old id too. Choose() with an id set takes ONLY that id: online (id 2002, our spawned
        // actor) it found no companion any more and player 2 became a second Neo; the takeover could take any actor that has
        // the old companion's id in the new level
        g_p2_id = ~0u, g_spawn_type = 0, g_log_choice = true, g_skin_level_p1 = 0;
        g_level_p1 = p1, level_id = lid;
        p2cam::ResetFallen();
    }
    // the chosen actor left the list (killed, level unload): choose again
    if (g_p2) {
        bool found = false;
        int n = 0;
        for (uint32_t a = kernel::R32(Gs() + 0x14C); Ok(a) && n < 256; a = kernel::R32(a + 0x80), n++) found |= a == g_p2;
        if (found && g_p2 == g_spawned && kernel::R32(g_p2 + 0x14C) != kSpawnId) found = false;  // LOCAL (PON): its address went to another actor
        if (!found) { if (Log()) LOGI("p2: player 2 %08X id %d left the level: choosing again", g_p2, int(g_p2_id)); p2cam::ResetFallen(); if (g_p2 == g_spawned) { g_spawned = 0; g_spawn_p1 = 0; } g_p2 = 0; g_p2_id = ~0u; g_log_choice = true; }  // LOCAL (PON): spawn mode spawns again
    }
    if (g_p2) {  // LOCAL (PON) agent/split60 test hook: PON_P1_HIT_AT=<s>: one killing hit on Neo through the game's own damage
        static const char* ha = std::getenv("PON_P1_HIT_AT");
        static bool hit = false;
        if (ha && !hit && Now() >= std::atof(ha)) {
            hit = true;
            const X86Context keep = ctx;
            ctx.ecx = p1;
            kernel::CallGuest(ctx, 0xB3F36, {0x47C35000u});  // 100000.0f
            ctx = keep;
            LOGI("p2: TEST hit on Neo: health after it %.0f", RF(p1 + 0x3C0));
        }
    }
    if (g_p2) {  // LOCAL (PON): Neo "dies" while player 2 lives: he gets up beside her with full health (the mission fails only when both are dead)
        static const char* ka = std::getenv("PON_P1_KILL_AT");
        static bool killed = false;
        if (ka && !killed && Now() >= std::atof(ka)) { killed = true; kernel::W32(p1 + 0x3C0, 0); LOGI("p2: TEST kill: Neo's health set to 0"); }
        const float hp = RF(p1 + 0x3C0), mx = RF(p1 + 0x3C4);
        if (mx > 0 && hp <= 0 && RF(g_p2 + 0x3C0) > 0 && !p2cam::IsFallen(1) && !std::getenv("PON_P1_NORESPAWN")) {
            LOGI("p2: Neo's health is 0 (not by a hit): down");
            p2cam::Fall(ctx, 0);  // LOCAL (PON) agent/split60: the 30 s rule (was: back at once)
        }
    }
    {  // test hook: PON_P2_WARP_AT="<s>:<level>:<section>" warps once during play (level transition test)
        static const char* wa = std::getenv("PON_P2_WARP_AT");
        static bool warped = false;
        int lv = 0, sc = 0;
        double at = 0;
        if (wa && !warped && std::sscanf(wa, "%lf:%d:%d", &at, &lv, &sc) >= 2 && Now() >= at) {
            warped = true;
            LOGI("p2: TEST warp to %d:%d", lv, sc);
            pon_ls::Request(lv, sc);
        }
    }
    MoveLog(p1);
    if (g_p2) KeepSide(ctx, p1);  // LOCAL (PON) agent/split60
    if (g_p2) CarryRestore(ctx, p1);  // LOCAL (PON) agent/split60
    // LOCAL (PON): choose only in gameplay: not in a cutscene or film, and after 2 s of play (levels start with scripted scenes)
    // LOCAL (PON) agent/netdc: online / deterministic play: the cutscene test is wall-clock (when bars were last drawn), so the
    // two games would spawn player 2 on different frames. There it counts logic ticks since the level's player appeared
    // (the same on both games); single PC play keeps the cutscene rule.
    static uint32_t det_p1 = 0;
    if (app::Deterministic()) { if (p1 != det_p1) { det_p1 = p1; play_ticks = 0; } play_ticks++; }
    else if (app::CutsceneActive() || coop::CutsceneMode()) play_ticks = 0; else play_ticks++;
    static const uint32_t spawn_at = [] { const char* v = std::getenv("PON_P2_SPAWN_FRAME"); return v ? uint32_t(std::atoi(v)) : 0u; }();  // test: not before this net frame
    if (!g_p2 && play_ticks > 60 && app::g_net_frame.load() >= spawn_at && !NoP2Level()) {
        // LOCAL (PON): spawn mode: a new actor of our own, once per level (the level's ally stays the game's AI)
        if (SpawnMode()) {
            // LOCAL (PON): the ally may come into the level a little later (run lt3b: after a reload P2 got Neo's type at 60 ticks):
            // with the default character wait up to 10 s of play for an ally before falling back to Neo's type
            const char* ch = std::getenv("PON_P2_CHAR");
            const bool wait_ally = ch && !std::strcmp(ch, "ally") && !Choose(p1) && play_ticks < 300;
            if (g_spawn_p1 != p1 && !wait_ally) {
                g_spawn_p1 = p1; g_spawned = SpawnP2(ctx, p1);
                if (!g_spawned) g_spawn_p1 = 0, play_ticks = 0;  // LOCAL (PON) agent/coopsweep: again in 2 s
            }
            g_p2 = g_spawned;
        } else if (SpawnSetting() == 0) {
            g_p2 = Choose(p1);
        } else {  // auto: the level's companion if there is one (waiting up to 10 s of play for it), else a spawned player 2
            g_p2 = Choose(p1);
            if (!g_p2 && play_ticks >= 300) {
                if (g_spawn_p1 != p1) { g_spawn_p1 = p1; g_spawned = SpawnP2(ctx, p1); }
                g_p2 = g_spawned;
            }
            if (g_p2 && g_p2 != g_spawned) g_p2_name = P2NameOf(TypeOf(g_p2), TypeOf(g_p2) == TypeOf(p1));
            if (g_p2) g_spawn_type = TypeOf(g_p2);  // LOCAL (PON) agent/split60: his character if he is lost later in the level
        }
        if (g_p2) {
            g_p2_id = kernel::R32(g_p2 + 0x14C);
            const uint32_t kb = kernel::R32(g_p2 + 0x16C);
            g_keep_f88 = kernel::R32(g_p2 + 0x88), g_keep_b0 = Ok(kb) ? kernel::R32(kb + 0xB0) : 0, g_keep_b8 = Ok(kb) ? kernel::R32(kb + 0xB8) : 0;
            LOGI("p2: player 2 = actor %08X id %d (P1 %08X) at net frame %u", g_p2, int(g_p2_id), p1, app::g_net_frame.load());  // LOCAL (PON) agent/net
            static bool restarted = false;  // the pad 2 test script counts from the first choice
            if (!restarted) { restarted = true; input::Pad2ScriptRestart(); if (std::getenv("PON_P1_WITH_P2")) input::SetScriptAnchor(); }  // PON_P1_WITH_P2 + XBE_PAD_SCRIPT_ANCHOR: pad 1's script starts at the same moment
            if (Log()) LogActors(p1);
        }
    }
    // slot 0 = port 1's block, slot 1 = port 2's. The game locks slot 0 to the first port that presses a button
    // (0x15602C) and slot 1 to the first OTHER connected port: when pad 2 pressed first, BOTH slots read pad 2 (seen in
    // run 20261223_075434_p2c: pad 2's walk moved Neo). In co-op the ports are fixed.
    kernel::W32(kCtlBlock, kBlock0);
    kernel::W32(kCtlBlock + 4, kBlock0 + P2Port() * kBlockSize);  // keyboard for player 2: not yet (keys feed port 1)
    p2cam::CamTick(ctx);  // LOCAL (PON): camera 2 collision ray (p2cam.cpp)
    if (g_p2) FocusSlowEnd(p1);  // LOCAL (PON) agent/p2feat

    if (Log()) {
        static double last = 0, last_list = 0, last_dump = 0;
        const double t = Now();
        if (t - last_dump >= 12) last_dump = t, DumpFaction(p1);
        if (t - last >= 0.5) {
            last = t;
            const uint32_t c0 = coop::InputCommand(0), c1 = coop::InputCommand(1), blk = kernel::R32(kCtlBlock + 4);
            LOGI("p2: t %.2f P1 %.2f %.2f %.2f | P2 %08X %.2f %.2f %.2f hp %.0f f88 %08X fA0 %08X cmd %08X | cmd0 %08X %.1f | "
                 "cmd1 %08X %08X %.1f %.2f | seen cmd %08X a0 %08X body %08X | blk1 %08X conn %X actions %d %d %d %d a %d x %d | n94 %d yaw %.1f s %08X %08X %08X",
                 t, RF(p1 + 0x70), RF(p1 + 0x74), RF(p1 + 0x78), g_p2, g_p2 ? RF(g_p2 + 0x70) : 0.f, g_p2 ? RF(g_p2 + 0x74) : 0.f,
                 g_p2 ? RF(g_p2 + 0x78) : 0.f, g_p2 ? RF(g_p2 + 0x3C0) : 0.f, g_p2 ? kernel::R32(g_p2 + 0x88) : 0,
                 g_p2 ? kernel::R32(g_p2 + 0xA0) : 0, g_p2 ? kernel::R32(g_p2 + 0xC8) : 0, kernel::R32(c0), RF(c0 + 0x20),
                 kernel::R32(c1), kernel::R32(c1 + 4), g_seen_s20, g_seen_s18, g_seen_cmd, g_seen_a0, g_seen_body, blk, Ok(blk) ? kernel::R32(blk + 0xC) : 0,
                 Ok(blk) ? int(kernel::R32(blk + 0x18 + 16 * 4)) : -1, Ok(blk) ? int(kernel::R32(blk + 0x18 + 17 * 4)) : -1,
                 Ok(blk) ? int(kernel::R32(blk + 0x18 + 18 * 4)) : -1, Ok(blk) ? int(kernel::R32(blk + 0x18 + 19 * 4)) : -1,
                 Ok(blk) ? int(kernel::R32(blk + 0x18 + 8 * 4)) : -1, Ok(blk) ? int(kernel::R32(blk + 0x18 + 9 * 4)) : -1, g_p2 ? int(kernel::R32(g_p2 + 0x94)) : 0,
                 g_p2 ? std::atan2(RF(g_p2 + 0x48), RF(g_p2 + 0x40)) * 57.29578f : 0.f, Body(g_p2, 0x5D0), Body(g_p2, 0x5D4), Body(g_p2, 0x5D8));
        }
        static double last_s = 0;
        if (g_p2 && t - last_s >= 1.0) {  // LOCAL (PON): her think state: why she sometimes does not walk
            last_s = t;
            const uint32_t st = kernel::R32(g_p2 + 0x164), br = kernel::R32(g_p2 + 0x16C);
            const uint32_t abl = kernel::R32(0x2CF220);
            LOGI("p2s: focus P1 %.0f/%.0f P2 %.0f/%.0f timescale [2EECC4] %.3f [2E14A4] %.4f abilities %08X cmd0 %08X cmd1 %08X focusG %d a0 %08X blk4 %d %d %d %d", RF(p1 + 0x3D0), RF(p1 + 0x3D4), RF(g_p2 + 0x3D0), RF(g_p2 + 0x3D4),
                 RF(0x2EECC4), RF(0x2E14A4), Ok(abl) ? kernel::R32(abl + 0x98) : 0, kernel::R32(coop::InputCommand(0)), kernel::R32(coop::InputCommand(1)), Ok(kernel::R32(0x2CF220)) ? int(kernel::R32(kernel::R32(0x2CF220) + 4)) : -1, kernel::R32(g_p2 + 0xA0), Ok(kernel::R32(kCtlBlock + 4)) ? int(kernel::R32(kernel::R32(kCtlBlock + 4) + 0x18 + 20 * 4)) : -1, Ok(kernel::R32(kCtlBlock + 4)) ? int(kernel::R32(kernel::R32(kCtlBlock + 4) + 0x18 + 21 * 4)) : -1, Ok(kernel::R32(kCtlBlock + 4)) ? int(kernel::R32(kernel::R32(kCtlBlock + 4) + 0x18 + 22 * 4)) : -1, Ok(kernel::R32(kCtlBlock + 4)) ? int(kernel::R32(kernel::R32(kCtlBlock + 4) + 0x18 + 23 * 4)) : -1);
            LOGI("p2s: t %.1f st %08X %08X brain B0 %08X B8 %08X f8C %08X f90 %08X f94 %d lvl %d %d", t, Ok(st) ? kernel::R32(st) : 0, Ok(st) ? kernel::R32(st + 4) : 0,
                 Ok(br) ? kernel::R32(br + 0xB0) : 0, Ok(br) ? kernel::R32(br + 0xB8) : 0, kernel::R32(g_p2 + 0x8C), kernel::R32(g_p2 + 0x90),
                 int(kernel::R32(g_p2 + 0x94)), int(kernel::R32(Gs() + 0x120)), int(kernel::R32(Gs() + 0x124)));
        }
        if (t - last_list >= 5.0) { last_list = t; LogActors(p1); }
        static double last_foe = 0;  // LOCAL (PON) agent/coopsweep test PON_FIGHT_LOG=1: whom every character fights (body +0x660)
        if (static const bool fl = std::getenv("PON_FIGHT_LOG") != nullptr; fl && t - last_foe >= 0.5) {
            last_foe = t;
            std::string line;
            int n = 0;
            for (uint32_t a = kernel::R32(Gs() + 0x14C); Ok(a) && n < 64; a = kernel::R32(a + 0x80), n++) {
                const uint32_t b = kernel::R32(a + 0x178), ob = Ok(b) ? kernel::R32(b + 0x660) : 0, o = Ok(ob) ? kernel::R32(ob + 0x41C) : 0;
                if (!Ok(o)) continue;
                const auto who = [&](uint32_t c) { return c == p1 ? std::string("P1") : c == g_p2 ? std::string("P2") : std::to_string(int(kernel::R32(c + 0x14C))); };
                line += " " + who(a) + ">" + who(o);
            }
            LOGI("fight: hand P1 %08X P2 %08X", kernel::R32(p1 + 0x420), g_p2 ? kernel::R32(g_p2 + 0x420) : 0);
            LOGI("fight: t %.1f foes%s | hp P1 %.0f P2 %.0f", t, line.c_str(), RF(p1 + 0x3C0), g_p2 ? RF(g_p2 + 0x3C0) : 0.f);
        }
        P2BlockLog(t);  // LOCAL (PON) agent/p2feat
        FocusScaleLog(t, p1);
    }
}
// LOCAL (PON) overlay: online, the other player left / quit / timed out / the games split. The PC that remains plays on as a
// single player: player 2's actor is removed by the game's own path (+0x94 done, 0xB48CB), a taken-over companion (tests) is
// given back, and everything co-op held for two is let go. From here Mode() is null: no split, second HUD, camera or rules.
void PartnerGone(X86Context& ctx, uint32_t p1) {
    const uint32_t p2 = g_p2;
    LOGR("p2: the other player is gone: co-op ends (player 2 actor %08X, level %d:%d)", p2, Ok(Gs()) ? int(kernel::R32(Gs() + 0x120)) : -1,
         Ok(Gs()) ? int(kernel::R32(Gs() + 0x124)) : -1);
    if (Ok(p2) && p1 == g_level_p1) {  // (another player object: a new level, her actor is gone with the old one)
        p2cam::PartnerLeft(ctx, p1, p2);
        const uint32_t w = kernel::R32(0x2EEC5C);
        if (Ok(w) && (g_p2_slow || InFocusState(p2)) && !InFocusState(p1)) {  // her Focus slowdown ends with her
            const float ramp = 16.0f;
            uint32_t r;
            std::memcpy(&r, &ramp, 4);
            kernel::W32(w + 0x2B4, kernel::R32(0x2EECA4));
            kernel::W32(w + 0x2B8, r);
        }
        const uint32_t brain = kernel::R32(p2 + 0x16C), st = kernel::R32(p2 + 0x164);
        if (p2 == g_spawned) {
            SetFaction(ctx, p2, 8);  // everybody's friend: nobody picks her in the tick before she goes
            kernel::W32(p2 + 0x88, kernel::R32(p2 + 0x88) & ~kFlagPlayer);
            kernel::W32(p2 + 0x94, 0xFFFFFFFFu);
            g_leaving = p2;
        } else {
            kernel::W32(p2 + 0x88, (kernel::R32(p2 + 0x88) & ~kFlagPlayer) | (g_keep_f88 & kFlagPlayer));
            if (Ok(brain)) kernel::W32(brain + 0xB0, (kernel::R32(brain + 0xB0) & ~0x8000u) | (g_keep_b0 & 0x8000u)), kernel::W32(brain + 0xB8, g_keep_b8);
            if (int32_t(kernel::R32(p2 + 0x94)) > 0) kernel::W32(p2 + 0x94, 0);
            if (Ok(st)) kernel::W32(st, 0), kernel::W32(st + 4, 0);
        }
    }
    kernel::W32(kCtlBlock, kBlock0);
    kernel::W32(kCtlBlock + 4, kBlock0 + kBlockSize);  // port 2's block, which reports no controller now (netplay.cpp Pad)
    g_p2 = 0, g_p2_id = ~0u, g_p2cmd_ok = false, g_p2_slow = false;
    g_left = true;
}
// LOCAL (PON) overlay: what is left of her, once a second for a while after (the log is the test's proof)
void LeftCheck(uint32_t p1) {
    static uint32_t ticks = 0;
    if (++ticks > 600 || ticks % 60 || !Ok(Gs())) return;
    int actors = 0, there = 0, on_gone = 0, on_neo = 0;
    for (uint32_t a = kernel::R32(Gs() + 0x14C); Ok(a) && actors < 512; a = kernel::R32(a + 0x80), actors++) {
        if (g_leaving && a == g_leaving && kernel::R32(a + 0x14C) == kSpawnId) there = 1;
        const uint32_t brain = kernel::R32(a + 0x16C), t = a != p1 && Ok(brain) ? kernel::R32(brain + 0x1B4) : 0;
        on_gone += g_leaving && t == g_leaving, on_neo += t == p1;
    }
    LOGR("p2: left %u ticks ago: her actor still listed %d, characters targeting her %d, targeting Neo %d, actors %d, Neo %.1f %.1f %.1f hp %.0f",
         ticks, there, on_gone, on_neo, actors, RF(p1 + 0x70), RF(p1 + 0x74), RF(p1 + 0x78), RF(p1 + 0x3C0));
}
}  // namespace

int PonFaction(uint32_t actor) { return Faction(actor); }
void PonSetFaction(X86Context& ctx, uint32_t actor, uint32_t faction) { SetFaction(ctx, actor, faction); }

namespace coop {
uint32_t PlayerEntity(int i) { return i == 0 ? P1() : i == 1 ? g_p2 : 0; }
uint32_t RealP1() { const uint32_t p = P1(); return p && p == g_p2 ? g_level_p1 : p; }
uint32_t ControlBlock(int i) { return i >= 0 && i < 2 ? kernel::R32(kCtlBlock + uint32_t(i) * 4) : 0; }
// LOCAL (PON) agent/split60: not in the main menu's own level (19:2): after "quit" player 2 of the last level stayed set there and the menus were split
bool Active() { return Mode() && g_p2 && !(Ok(Gs()) && kernel::R32(Gs() + 0x120) == 19 && kernel::R32(Gs() + 0x124) == 2); }
int Context() { return g_ctx; }
void SetContext(int i) { g_ctx = i; }
}  // namespace coop

// LOCAL (PON) agent/split60 test PON_P2_MOVES=1: the move each player runs, every time it changes: the running move [body+0x6D4], its node
// +0x34 (0x711BC) in the shared animation set, the think state [actor+0x164], and the animations body +0x19C / +0x1B4.
void MoveLog(uint32_t p1) {
    static const bool on = std::getenv("PON_P2_MOVES") != nullptr;
    if (!on) return;
    if (const char* at = std::getenv("PON_P2_DIFFAT"); at && Ok(g_p2) && input::ScriptSeconds() >= std::atof(at)) {  // test: what differs between the two
        static bool done = false;
        if (!done) {
            done = true;
            const auto diff = [](const char* what, uint32_t a, uint32_t b, uint32_t n) {
                for (uint32_t o = 0; Ok(a) && Ok(b) && o < n; o += 4)
                    if (kernel::R32(a + o) != kernel::R32(b + o)) LOGI("p2sd: %s +%03X neo %08X her %08X", what, o, kernel::R32(a + o), kernel::R32(b + o));
            };
            diff("actor", p1, g_p2, 0x4EC), diff("body", kernel::R32(p1 + 0x178), kernel::R32(g_p2 + 0x178), 0x900);
            diff("brain", kernel::R32(p1 + 0x16C), kernel::R32(g_p2 + 0x16C), 0x400);
        }
    }
    static uint32_t last[2][5] = {};
    static uint32_t tick = 0;
    tick++;
    for (int k = 0; k < 2; k++) {
        const uint32_t a = k ? g_p2 : p1, body = Ok(a) ? kernel::R32(a + 0x178) : 0;
        if (!Ok(body)) continue;
        const uint32_t mv = kernel::R32(body + 0x6D4), node = Ok(mv) ? kernel::R32(mv + 0x34) : 0, st = kernel::R32(a + 0x164);
        const auto who = [](uint32_t b) { const uint32_t o = Ok(b) ? kernel::R32(b + 0x41C) : 0; return Ok(o) ? o : 0u; };  // the opponent (body +0x660)
        const uint32_t foe = who(kernel::R32(body + 0x660));
        const uint32_t now[5] = {node, Ok(st) ? kernel::R32(st) : 0, kernel::R32(body + 0x19C), kernel::R32(body + 0x1B4), foe};
        if (!std::memcmp(now, last[k], sizeof now)) continue;
        std::memcpy(last[k], now, sizeof now);
        // the move's name (body+0x524, text or pointer to one) and any text the node starts with or points at
        const auto heap = [](uint32_t p) { return p >= 0x80010000u && p < 0x83FF0000u; };  // low addresses may not be there
        const auto str = [&](uint32_t p) { return heap(p) ? GuestStr(p) : std::string(); };
        std::string names = str(body + 0x524);
        if (names.empty()) names = str(kernel::R32(body + 0x524));
        for (uint32_t o = 0; heap(node) && o < 0x40; o += 4) {
            std::string s = str(node + o);
            if (s.empty()) s = str(kernel::R32(node + o));
            if (s.size() > 3) { char b[16]; std::snprintf(b, sizeof b, " +%X=", o); names += b + s; }
        }
        LOGI("p2move: P%d tick %u net %u node %08X foe %s pos %.0f %.0f %.0f flags %08X state %X anim %08X %08X moveset %X cmd %08X name %s", k + 1, tick, app::g_net_frame.load(), now[0], foe ? (foe == p1 ? "NEO" : foe == g_p2 ? "P2" : TypeName(TypeOf(foe)).c_str()) : "-", RF(a + 0x70), RF(a + 0x74), RF(a + 0x78), kernel::R32(body + 0x5D8), now[1], now[2], now[3], kernel::R32(body + 0x5E8), kernel::R32(a + 0xC8), names.c_str());
    }
}

// LOCAL (PON) agent/split60: the script commands' actor lookup (cdecl: script id [actor+0x494], bool, bool), 247 callers. Our spawned
// player 2 carries Neo's script id and is first in the list, so commands for Neo (move, animate, faction...) found HER. They get Neo.
// PON_P2_SCRIPTID=0: as before (still logged).
X86_EXTERN_FUNC(__imp__sub_00118B0A);
X86_FUNC(sub_00118B0A) {
    const uint32_t ret = kernel::R32(ctx.esp), id = kernel::R32(ctx.esp + 4);
    __imp__sub_00118B0A(ctx, base);
    if (!g_spawned || ctx.eax != g_spawned) return;
    const uint32_t p1 = P1();
    if (!Ok(p1) || kernel::R32(p1 + 0x494) != id) return;
    static const bool old = [] { const char* v = std::getenv("PON_P2_SCRIPTID"); return v && *v == '0'; }();
    static uint32_t n = 0;
    if (Log() && (n < 60 || n % 600 == 0)) LOGI("p2: script lookup #%u for id %d (Neo's) from %08X found player 2: %s", n, int(id), ret, old ? "kept (old)" : "Neo instead");
    n++;
    if (!old) ctx.eax = p1;
}

// actor update (cdecl: actor, bool, bool), once per logic tick per active actor. Player 2's actor is marked as pad
// controlled before the game looks at it, so the game builds player 1's command for it (0xB26C5).
X86_EXTERN_FUNC(__imp__sub_000B24D9);
X86_FUNC(sub_000B24D9) {
    const uint32_t actor = kernel::R32(ctx.esp + 4);
    static const bool actorlog = std::getenv("PON_ACTORLOG") != nullptr;  // test: every actor every 5 s, single player too
    if (static double t = -99; actorlog && Ok(Gs()) && Ok(actor) && actor == P1() && Now() - t >= 5) { t = Now(); LogActors(actor); }
    if (g_left && Ok(actor)) {  // LOCAL (PON) overlay
        if (actor == P1()) LeftCheck(actor);
        else if (actor == g_leaving && kernel::R32(actor + 0x14C) == kSpawnId) kernel::W32(actor + 0x94, 0xFFFFFFFFu);
    }
    if (Mode() && Ok(actor) && actor == P1() && pon_net::OnlinePlayer2() && pon_net::PeerGone()) PartnerGone(ctx, actor);
    if (Mode() && Ok(actor)) {
        const uint32_t p1 = P1();
        // LOCAL (PON) agent/split60: a fallen player's pad does nothing (Start and Back stay: the pause menu)
        if (const int who = actor == p1 ? 0 : actor == g_p2 ? 1 : -1; who >= 0 && p2cam::IsFallen(who))
            for (uint32_t s = 2; s < 40; s++) kernel::W32(kBlock0 + (who ? P2Port() : 0) * kBlockSize + 0x18 + 4 * s, 0);
        if (actor == p1) Tick(p1, ctx);
        // LOCAL (PON) agent/coopsweep: an actor of the level's own that carries the pad flag (6:2 has a second Neo_Lafayette, id 27):
        // the game hands every such actor the second control block, which in co-op is player 2's pad. It gets no pad, as in single
        // player: player 2 drives only her own actor. PON_P2_OTHERPAD=1: as before.
        if (actor != p1 && actor != g_p2 && (kernel::R32(actor + 0x88) & kFlagPlayer)) {
            static const bool old_way = std::getenv("PON_P2_OTHERPAD") != nullptr;
            if (!old_way) {
                static uint32_t said = 0;
                if (said != actor) said = actor, LOGI("p2: actor %08X %s id %d has the pad flag too: it gets no pad", actor, TypeName(TypeOf(actor)).c_str(), int(kernel::R32(actor + 0x14C)));
                const uint32_t blk = kernel::R32(kCtlBlock + 4);
                kernel::W32(kCtlBlock + 4, IdleBlock());
                __imp__sub_000B24D9(ctx, base);
                kernel::W32(kCtlBlock + 4, blk);
                return;
            }
        }
        else if (actor == g_p2) {
            kernel::W32(actor + 0x88, kernel::R32(actor + 0x88) | kFlagPlayer);
            static const bool brain3 = std::getenv("PON_P2_BRAIN3") != nullptr;  // experiment: brain +0xB8 = 3 as Neo's
            const uint32_t brain = kernel::R32(actor + 0x16C);
            if (brain3 && Ok(brain)) kernel::W32(brain + 0xB8, 3);
            // LOCAL (PON): Neo's think (0x233DC) only runs the player's movement (0x220E1) when [[gs+0x144]+0x16C]+0xB0 has bit 15
            // ("player in control", read by 0x2B630); her brain lacks it (runs p2s: B0 0x50, she stands) unless a level script
            // happened to set it. Give her Neo's bit every tick (so cutscenes / script control that clear it on Neo clear it on her).
            {  // LOCAL (PON): player 2 "dies" -> respawn beside Neo with full health (coop default: the mission fails only if BOTH are dead;
               // in the escort levels the game fails the mission as soon as Trinity's health is 0, so she must never reach the check)
                static float maxhp = 0;
                // LOCAL (PON) agent/split60: per character: the taken-over companions have different healths (rebels 500, Neo 1000)
                static uint32_t maxhp_actor = 0;
                if (maxhp_actor != actor) maxhp_actor = actor, maxhp = 0;
                const float hp = RF(actor + 0x3C0);
                if (hp > maxhp) maxhp = hp;
                if (maxhp > 0 && hp <= 0 && RF(p1 + 0x3C0) > 0 && !p2cam::IsFallen(0) && !std::getenv("PON_P2_NORESPAWN")) {
                    LOGI("p2: player 2's health is 0 (not by a hit): down");
                    p2cam::Fall(ctx, 1);  // LOCAL (PON) agent/split60: the 30 s rule (was: back at once)
                    if (int32_t(kernel::R32(actor + 0x94)) > 0) kernel::W32(actor + 0x94, 0);
                    const uint32_t st = kernel::R32(actor + 0x164);
                    if (Ok(st)) { kernel::W32(st, 0); kernel::W32(st + 4, 0); }
                }
            }
            {  // LOCAL (PON) agent/split60 test hook: PON_P2_GONE_AT=<s>: player 2's actor marked done once, the game removes it itself (0xB48CB)
                static const char* ga = std::getenv("PON_P2_GONE_AT");
                static bool gone = false;
                if (ga && !gone && Now() >= std::atof(ga)) {
                    gone = true;
                    LOGI("p2: TEST gone: %08X %s id %d marked done", actor, TypeName(TypeOf(actor)).c_str(), int(kernel::R32(actor + 0x14C)));
                    kernel::W32(actor + 0x94, 0xFFFFFFFFu);
                }
            }
            {  // LOCAL (PON) agent/split60 test hook: PON_P2_HIT_AT=<s>: one killing hit through the game's own damage 0xB3F36 (as an enemy's)
                static const char* ha = std::getenv("PON_P2_HIT_AT");
                static bool hit = false;
                if (ha && !hit && Now() >= std::atof(ha)) {
                    hit = true;
                    LOGI("p2: TEST hit: 100000 damage through 0xB3F36, health %.0f", RF(actor + 0x3C0));
                    const X86Context keep = ctx;
                    ctx.ecx = actor;
                    kernel::CallGuest(ctx, 0xB3F36, {0x47C35000u});  // 100000.0f
                    ctx = keep;
                    LOGI("p2: TEST hit: health after it %.0f", RF(actor + 0x3C0));
                }
            }
            {  // test hook: PON_P2_KILL_AT=<s> sets her health to 0 once (death / respawn tests)
                static const char* ka = std::getenv("PON_P2_KILL_AT");
                static bool killed = false;
                if (ka && !killed && Now() >= std::atof(ka)) killed = g_kill_after = true;  // written after her update, like an enemy's hit
            }
            if (Ok(brain)) {
                const uint32_t nb = kernel::R32(p1 + 0x16C);
                // Focus lives in the other branch of the player think (bit 15 clear): while she holds Focus (command bit 0x80000 of last tick) or her Focus is on, leave the bit clear
                static bool focus_on = false;
                const bool focus_held = (kernel::R32(actor + 0xA0) & 0x80000u) != 0 && RF(actor + 0x3D0) > 0;
                focus_on = focus_held;
                // LOCAL (PON): bit 15 SET = the think runs 0x220E1, which is the auto / scripted movement (it walked and fought on its own with
                // an all-zero command: runs sp1-sp3); Neo has it clear (0x10) and is driven by the pad through 0x22E46. So she gets Neo's
                // bit (set only in his scripted moments). PON_P2_B0FORCE=1: the old forcing (bit set unless Focus).
                static const bool b0force = std::getenv("PON_P2_B0FORCE") != nullptr;
                if (Ok(nb)) kernel::W32(brain + 0xB0, (kernel::R32(brain + 0xB0) & ~0x8000u) | (!b0force ? (kernel::R32(nb + 0xB0) & 0x8000u) : (focus_held ? 0u : 0x8000u)));
                // LOCAL (PON): the ally AI left a chase target in her brain (+0x88 and position +0x64..6C, +0x1C0..1C8); Neo's has none
                // and stands still with an idle pad. Clear it every tick so only her pad moves her.
                static const bool keeptgt = std::getenv("PON_P2_CLEARTGT") == nullptr;  // LOCAL (PON): old hack, now off by default (PON_P2_CLEARTGT=1 turns it on)
                if (!keeptgt) {
                    kernel::W32(brain + 0x88, 0);
                    for (uint32_t o : {0x64u, 0x68u, 0x6Cu, 0x1C0u, 0x1C4u, 0x1C8u}) kernel::W32(brain + o, 0);
                }
                if (Log() && std::getenv("PON_P2_BRAINDIFF")) {  // one-off dump of brain fields that differ from Neo's
                    static int bd = 0;
                    if (bd == 600) {
                        const uint32_t bn = kernel::R32(p1 + 0x178), bh = kernel::R32(actor + 0x178);
                        LOGI("p2vt: actor vt neo %08X her %08X | brain vt neo %08X her %08X | body vt neo %08X her %08X", kernel::R32(p1), kernel::R32(actor),
                             kernel::R32(nb), kernel::R32(brain), Ok(bn) ? kernel::R32(bn) : 0, Ok(bh) ? kernel::R32(bh) : 0);
                    }
                    if (bd++ == 600) {
                        for (uint32_t o = 0; o < 0x200; o += 4)
                            if (kernel::R32(nb + o) != kernel::R32(brain + o)) LOGI("p2bd: +%03X neo %08X her %08X", o, kernel::R32(nb + o), kernel::R32(brain + o));
                    }
                }
                static uint32_t nbn = 0;
                if (Log() && nbn++ % 120 == 0) LOGI("p2s: Neo brain B0 %08X, hers %08X", kernel::R32(nb + 0xB0), kernel::R32(brain + 0xB0));
            }
            // the character's think function [type+0x24] (called at 0xB27C5 after the command is built) is its AI: an ally's
            // AI rewrites +0xA0 (what the body plays, 0xB2898) after the pad command went in. PON_P2_THINK=player runs
            // Neo's think instead (the player's logic), none skips it, ai keeps it. Default player.
            static const char* think_env = std::getenv("PON_P2_THINK");
            const int think = !think_env ? 1 : !std::strcmp(think_env, "none") ? 2 : !std::strcmp(think_env, "ai") ? 0 : 1;
            const uint32_t type = TypeOf(actor), ptype = TypeOf(p1);
            const uint32_t saved = type ? kernel::R32(type + 0x24) : 0;
            if (type && think) kernel::W32(type + 0x24, think == 2 ? 0 : (ptype ? kernel::R32(ptype + 0x24) : saved));
            // Neo's think sets the character up as a player only on its first run ([actor+0x94] == 0: 0x233DC, brain
            // +0xB8 = 3, speeds +0xC0..+0xC8, +0x458, 0x1F0AE, 0x2A905). The ally ran her own AI first, so restart it once
            // and give the think its own fresh state (+0x164, 8 bytes: state, sub state).
            static uint32_t reinit_done = 0;
            static const bool reinit = !std::getenv("PON_P2_REINIT") || std::strcmp(std::getenv("PON_P2_REINIT"), "0");
            if (think == 1 && reinit && reinit_done != actor) {
                reinit_done = actor;
                const uint32_t st = kernel::R32(actor + 0x164);
                LOGI("p2: restarting the think of %08X as a player (+0x94 %d, state %08X %08X)", actor, int(kernel::R32(actor + 0x94)),
                     Ok(st) ? kernel::R32(st) : 0, Ok(st) ? kernel::R32(st + 4) : 0);
                if (int32_t(kernel::R32(actor + 0x94)) > 0) kernel::W32(actor + 0x94, 0);
                if (Ok(st)) { kernel::W32(st, 0); kernel::W32(st + 4, 0); }
            }
            if (const char* f = std::getenv("PON_P2_FORCE")) {  // test: give her Neo's value of one field each update
                const auto copy = [&](uint32_t a, uint32_t b, uint32_t mask) { if (Ok(a) && Ok(b)) kernel::W32(b, (kernel::R32(b) & ~mask) | (kernel::R32(a) & mask)); };
                if (std::strstr(f, "a88")) copy(p1 + 0x88, actor + 0x88, 0x4000u);
                if (std::strstr(f, "a3bc")) copy(p1 + 0x3BC, actor + 0x3BC, ~0u);
                if (std::strstr(f, "b608")) copy(kernel::R32(p1 + 0x178) + 0x608, kernel::R32(actor + 0x178) + 0x608, ~0u), copy(kernel::R32(p1 + 0x178) + 0x64C, kernel::R32(actor + 0x178) + 0x64C, ~0u);
                if (std::strstr(f, "bra8")) copy(kernel::R32(p1 + 0x16C) + 0xA8, brain + 0xA8, ~0u);
                if (std::strstr(f, "b5d4")) copy(kernel::R32(p1 + 0x178) + 0x5D4, kernel::R32(actor + 0x178) + 0x5D4, ~0u), copy(kernel::R32(p1 + 0x178) + 0x5C8, kernel::R32(actor + 0x178) + 0x5C8, ~0u);
            }
            {   // LOCAL (PON): the user's "Trinity is stuck in the fighting pose": body +0x5D4 bit 4 = combat stance (think 0x22ED1, move
                // events 0x7B4BC), bit 1 = relaxed. Neo's is taken back after the level's start, hers stayed (runs s1, s2, s7:
                // P1 00800001, P2 00808004), and every move then ended in the stance. With nobody fighting (no opponent, body
                // +0x660, for either) and Neo relaxed, she is relaxed too. PON_P2_RELAX=0: as before (the control run).
                static const bool relax = [] { const char* v = std::getenv("PON_P2_RELAX"); return !v || *v != '0'; }();
                const uint32_t nb = kernel::R32(p1 + 0x178), hb = kernel::R32(actor + 0x178);
                if (relax && Ok(nb) && Ok(hb) && !kernel::R32(nb + 0x660) && !kernel::R32(hb + 0x660) && (kernel::R32(nb + 0x5D4) & 5u) == 1u)
                    kernel::W32(hb + 0x5D4, (kernel::R32(hb + 0x5D4) & ~4u) | 1u);
            }
            // PON_P2_CTX (default 1, 0 = off): player context swap (coop_plan.md 3 step 3): during P2's update the game sees P2 as THE player
            // ([gs+0x144]), reading pad 2 through slot 0; Neo's command 0 and slot 0 are put back afterwards.
            static const bool ctx_swap = !std::getenv("PON_P2_CTX") || std::strcmp(std::getenv("PON_P2_CTX"), "0");  // default on (run p2f)
            static uint8_t cmd0[0x134];
            const uint32_t gs = Gs(), c0 = coop::InputCommand(0), slot0 = kernel::R32(kCtlBlock);
            static const char* ft = std::getenv("PON_P2_FRIENDLY_TEST");
            static bool ft_done = false;
            const bool ft_now = ft && !ft_done && Now() >= std::atof(ft) && ctx_swap;
            if (ft_now) FriendlyTest(ctx, P1(), actor, "outside her update");
            if (ctx_swap) {
                for (uint32_t i = 0; i < 0x134; i += 4) { const uint32_t v = kernel::R32(c0 + i); std::memcpy(cmd0 + i, &v, 4); }
                kernel::W32(gs + 0x144, actor);
                kernel::W32(kCtlBlock, kernel::R32(kCtlBlock + 4));
            }
            const uint32_t weapons = ctx_swap ? SwapWeapons(actor) : 0;  // LOCAL (PON) agent/split60
            if (ctx_swap) LockIn();  // LOCAL (PON) agent/split60
            if (ft_now) ft_done = true, FriendlyTest(ctx, p1, actor, "inside her update");
            // LOCAL (PON): test PON_P2_TYPEALL: the actor types are plain tables of callbacks (no vtables); lend her Neo's whole table during her update
            static uint32_t tsave[40];
            const bool typeall = type && ptype && type != ptype && std::getenv("PON_P2_TYPEALL");
            if (typeall) for (int i = 0; i < 40; i++) { tsave[i] = kernel::R32(type + 0x1C + 4 * i); if (i != 2) kernel::W32(type + 0x1C + 4 * i, kernel::R32(ptype + 0x1C + 4 * i)); }
            const uint32_t hx = kernel::R32(actor + 0x70), hz = kernel::R32(actor + 0x78);
            static uint32_t snapA[0x80], snapB[0x200];  // PON_P2_WRITERS: which fields her update changes when she moves
            const uint32_t bodyp = kernel::R32(actor + 0x178);
            const bool wr = std::getenv("PON_P2_WRITERS") && Ok(bodyp);
            if (wr) { for (int i = 0; i < 0x80; i++) snapA[i] = kernel::R32(actor + 4 * i); for (int i = 0; i < 0x200; i++) snapB[i] = kernel::R32(bodyp + 4 * i); }
            PonP2Played();  // LOCAL (PON) agent/p2keys: player 2 is being played: a player 2 on the keyboard has the keys now
            g_think_tick = kernel::R32(0x2EEC88);
            coop::SetContext(1);
            if (ctx_swap) cam2::Enter();  // LOCAL (PON) agent/split60: she walks, aims and locks on by HER camera
            FocusOwnerIn(actor, p1);  // LOCAL (PON) agent/p2feat
            __imp__sub_000B24D9(ctx, base);
            FocusOwnerOut();  // LOCAL (PON) agent/p2feat
            if (ctx_swap) cam2::Leave();  // LOCAL (PON) agent/split60
            coop::SetContext(0);
            if (wr) {
                static int wn = 0;
                float dx = RF(actor + 0x70) - *reinterpret_cast<float*>(&snapA[0x70 / 4]), dz = RF(actor + 0x78) - *reinterpret_cast<float*>(&snapA[0x78 / 4]);
                if (wn < 3 && (std::fabs(dx) > 0.05f || std::fabs(dz) > 0.05f)) {
                    wn++;
                    LOGI("p2w: her update moved her by %.2f %.2f (pre-hold). actor fields changed:", dx, dz);
                    for (int i = 0; i < 0x80; i++) if (kernel::R32(actor + 4 * i) != snapA[i]) LOGI("p2w: actor+%03X %08X -> %08X", 4 * i, snapA[i], kernel::R32(actor + 4 * i));
                    for (int i = 0; i < 0x200; i++) if (kernel::R32(bodyp + 4 * i) != snapB[i]) LOGI("p2w: body+%03X %08X -> %08X", 4 * i, snapB[i], kernel::R32(bodyp + 4 * i));
                }
            }
            // LOCAL (PON): hold-still bridge. Neo's think run on her still walks/chases on its own with an idle pad (cause not found:
            // not the callback, not the brain target), so while her pad command is idle her x/z are kept where they were.
            if (ctx_swap && std::getenv("PON_P2_HOLD")) {  // LOCAL (PON): old hack, off by default (PON_P2_HOLD=1)
                const uint32_t w0 = kernel::R32(c0);
                const bool idle = (w0 & ~0x2000u) == 0 && std::fabs(RF(c0 + 0x18)) < 0.05f;  // +0x20 is the stick angle, +0x18 its magnitude
                static int hn = 0, hd = 0;
                if (Log() && hd++ % 300 == 0) LOGI("p2: hold dbg w0 %08X s20 %.2f s18 %.2f +94 %d", w0, RF(c0 + 0x20), RF(c0 + 0x18), int(kernel::R32(actor + 0x94)));
                if (idle) {
                    kernel::W32(actor + 0x70, hx), kernel::W32(actor + 0x78, hz);
                    if (Log() && hn++ % 600 == 0) LOGI("p2: hold-still active (pad idle)");
                }
            }
            if (g_kill_after) { g_kill_after = false; kernel::W32(actor + 0x3C0, 0); LOGI("p2: TEST kill: her health set to 0 after her update"); }
            if (ctx_swap) {
                for (uint32_t i = 0; i < 0x134; i += 4) { const uint32_t v = kernel::R32(c0 + i); std::memcpy(g_p2cmd + i, &v, 4); }  // LOCAL (PON): for her body update
                g_p2cmd_ok = true;
                g_seen_cmd = kernel::R32(c0);  // P2's command was built in slot 0
                g_seen_s20 = RF(c0 + 0x20), g_seen_s18 = RF(c0 + 0x18);
                WeaponsBack(weapons);
                kernel::W32(gs + 0x144, p1);
                kernel::W32(kCtlBlock, slot0);
                LockOut();
                for (uint32_t i = 0; i < 0x134; i += 4) { uint32_t v; std::memcpy(&v, cmd0 + i, 4); kernel::W32(c0 + i, v); }
            }
            {   // LOCAL (PON): p2diag, a player's report (stuck in the fighting pose, buttons dead): what her command and state are
                static uint64_t was = 0;
                static double at = 0, beat = 0;
                static int n = 0;
                const uint32_t b = kernel::R32(actor + 0x178), br = kernel::R32(actor + 0x16C), blk = kernel::R32(kCtlBlock + 4), ab = kernel::R32(0x2CF220);
                const uint32_t w0 = g_seen_cmd;  // her command's flags
                uint32_t held = 0;  // the slots the game reads as down in her block: 2..15, the buttons
                if (Ok(blk)) for (int s = 2; s < 16; s++) held |= uint32_t(kernel::R32(blk + 0x7C + 4 * s) > 76) << s;
                const uint32_t a0 = kernel::R32(actor + 0xA0), s0 = Ok(b) ? kernel::R32(b + 0x5D0) : 0, s8 = Ok(b) ? kernel::R32(b + 0x5D8) : 0;
                const uint32_t foe = Ok(b) ? kernel::R32(b + 0x660) : 0, b0 = Ok(br) ? kernel::R32(br + 0xB0) : 0, mode = Ok(ab) ? kernel::R32(ab + 8) : 0;
                const uint64_t key = (uint64_t(w0) << 32 | a0) ^ uint64_t(s0) << 11 ^ uint64_t(s8) << 23 ^ uint64_t(held) << 3 ^ uint64_t(g_p2_lockstate) << 40 ^ uint64_t(foe != 0) << 63 ^ uint64_t(mode) << 17;
                const double t = Now();
                if (((key != was && t - at >= 0.25) || t - beat >= 10) && n < 3000) {
                    was = key, at = beat = t, n++;
                    LOGR("p2diag: her cmd %08X slots %04X lock %u/%u (toggle options %u %u) a0 %08X body 5D0 %08X 5D8 %08X 5E0 %08X foe %08X brainB0 %08X mode %u",
                         w0, held, g_p2_lockstate, g_p2_lockcount, kernel::R32(0x2EF5E0) & 0xFF, kernel::R32(0x2EF5E0) >> 8 & 0xFF, a0, s0, s8,
                         Ok(b) ? kernel::R32(b + 0x5E0) : 0, foe, b0, mode);
                }
            }
            if (typeall) for (int i = 0; i < 40; i++) kernel::W32(type + 0x1C + 4 * i, tsave[i]);
            if (type && think) kernel::W32(type + 0x24, saved);
            const uint32_t body = kernel::R32(actor + 0x178);
            if (!ctx_swap) g_seen_cmd = kernel::R32(coop::InputCommand(1));
            {   // LOCAL (PON): Focus trace (PON_P2LOG): every tick her command or the global Focus state changes
                static int nlog = 0;
                static uint32_t last_a0 = 0, last_g = 9;
                const uint32_t abl2 = kernel::R32(0x2CF220), gstate = Ok(abl2) ? kernel::R32(abl2 + 4) : 9;
                const uint32_t a0 = kernel::R32(actor + 0xA0);
                if (Log() && nlog < 400 && ((a0 & 0x80000) != (last_a0 & 0x80000) || gstate != last_g)) {
                    nlog++;
                    LOGI("p2f: tick a0 %08X (focus bit %d) global focus %u energy P1 %.1f P2 %.1f B0 %08X scale [2EECC8] %.3f", a0, (a0 >> 19) & 1, gstate,
                         RF(p1 + 0x3D0), RF(actor + 0x3D0), Ok(brain) ? kernel::R32(brain + 0xB0) : 0, RF(0x2EECC8));
                }
                last_a0 = a0, last_g = gstate;
            }
            if (Log()) {  // LOCAL (PON): every change of her built command (attack / move proofs; the 0.5 s lines miss taps)
                static uint32_t lastc = 0;
                const uint32_t cc = g_seen_cmd & ~0x2000u;
                if (cc != lastc) { lastc = cc; LOGI("p2c: t %.2f cmd %08X a0 %08X pos %.1f %.1f yaw %.1f | P1 %.1f %.1f cmd0 %08X", Now(), g_seen_cmd, kernel::R32(actor + 0xA0),
                                         RF(actor + 0x70), RF(actor + 0x78), std::atan2(RF(actor + 0x48), RF(actor + 0x40)) * 57.29578f, RF(p1 + 0x70), RF(p1 + 0x78), kernel::R32(coop::InputCommand(0))); }
            }
            g_seen_a0 = kernel::R32(actor + 0xA0);
            g_seen_body = Ok(body) ? kernel::R32(body + 0x5E0) : 0;
            return;
        }
    }
    __imp__sub_000B24D9(ctx, base);
}

// LOCAL (PON): player 2's HUD in her half of the split screen (ImGui, game_info.cpp .ui): the game's own HUD is drawn once for
// player 1; hers is a panel with her name and health bar at the top of her half. Reads guest memory from the UI thread (floats).
#include <imgui.h>
#include "gpu/backend.h"
// LOCAL (PON) agent/p2feat: player 2's Focus energy (actor +0x3D0 of max +0x3D4), blue; brighter while the shared Focus is on
static void PonCoopFocusBar(ImDrawList* dl, uint32_t p2, ImVec2 fa, ImVec2 fb) {
    const float e = RF(p2 + 0x3D0), m = RF(p2 + 0x3D4);
    const float f = m > 0 ? std::clamp(e / m, 0.0f, 1.0f) : 0.0f;
    const uint32_t g = kernel::R32(0x2CF220);
    const bool on = Ok(g) && kernel::R32(g + 4) != 0;
    dl->AddRectFilled(fa, fb, IM_COL32(16, 24, 44, 255));
    dl->AddRectFilled(fa, ImVec2(fa.x + (fb.x - fa.x) * f, fb.y), on ? IM_COL32(120, 200, 255, 255) : IM_COL32(50, 120, 230, 255));
}
static const char* PonCoopP2Name() { return g_p2_name; }
// LOCAL (PON) agent/split60: a fallen player's half: the seconds until the respawn
static void PonCoopFallenUi() {
    // only in play: not once both are down (it stood on "Mission failed", run bd7), not in a scene, not in a menu (no logic running; a renderer
    // capture stops the logic too, so test runs with captures wait longer)
    static const bool shots = std::getenv("PON_CAPTURE_AT") || std::getenv("PON_P2CAM_SHOTS");
    if (p2cam::MissionLost() || app::CutsceneActive() || coop::CutsceneMode() || (!shots && Now() - g_last_tick.load(std::memory_order_relaxed) > 0.3)) return;
    const ImVec2 ds = ImGui::GetIO().DisplaySize;
    const bool tb = gpu::g_split_layout.load(std::memory_order_relaxed) == 1;
    const float s = std::max(0.6f, ds.y / 1080.0f);
    for (int i = 0; i < 2; i++) {
        if (!p2cam::IsFallen(i)) continue;
        const float w = tb ? ds.x : ds.x * 0.5f, h = tb ? ds.y * 0.5f : ds.y;
        const float cx = (tb ? 0.0f : i * w) + w * 0.5f, cy = (tb ? i * h : 0.0f) + h * 0.72f;
        const int left = p2cam::FallenSeconds(i);
        static double said[2] = {};  // LOCAL (PON): the box is not in renderer captures: the log says when it was drawn
        if (Log() && Now() - said[i] > 1.0) said[i] = Now(), LOGI("p2ui: fallen box drawn for %s, %d s", i ? "P2" : "Neo", left);
        char line[48];
        if (left >= 0) std::snprintf(line, sizeof line, "BACK IN %d", left); else std::snprintf(line, sizeof line, "DOWN");
        const char* who = i ? g_p2_name : "P1 NEO";
        ImDrawList* dl = ImGui::GetForegroundDrawList();
        ImFont* font = ImGui::GetFont();
        const float f1 = 44 * s, f2 = 22 * s;
        const ImVec2 t1 = font->CalcTextSizeA(f1, 1e6f, 0, line), t2 = font->CalcTextSizeA(f2, 1e6f, 0, who);
        const float bw = std::max(t1.x, t2.x) + 48 * s;
        dl->AddRectFilled(ImVec2(cx - bw * 0.5f, cy - 14 * s), ImVec2(cx + bw * 0.5f, cy + 86 * s), IM_COL32(8, 24, 28, 200), 6 * s);
        dl->AddText(font, f2, ImVec2(cx - t2.x * 0.5f, cy - 2 * s), IM_COL32(120, 255, 230, 255), who);
        dl->AddText(font, f1, ImVec2(cx - t1.x * 0.5f, cy + 28 * s), IM_COL32(255, 255, 255, 255), line);
    }
}
bool PonP1PadLost();  // src/common/keyboard.cpp
void PonCoopUi() {
    if (PonP1PadLost()) {  // LOCAL (PON): the keyboard stays player 2's: say why player 1 stands still
        const char* msg = "Reconnect controller 1";
        const ImVec2 d = ImGui::GetIO().DisplaySize, t = ImGui::CalcTextSize(msg), at((d.x - t.x) * 0.5f, d.y * 0.18f);
        ImGui::GetForegroundDrawList()->AddRectFilled(ImVec2(at.x - 16, at.y - 10), ImVec2(at.x + t.x + 16, at.y + t.y + 10), IM_COL32(0, 0, 0, 200), 6.0f);
        ImGui::GetForegroundDrawList()->AddText(at, IM_COL32(120, 255, 140, 255), msg);
    }
    const int view = gpu::g_split_view.load(std::memory_order_relaxed);
    if (Log()) {  // LOCAL (PON) agent/p2feat: why the panel is not drawn (it was missing from the fz6 / fz7 captures)
        static double last = 0;
        const double t = Now();
        if (t - last > 5.0) {
            last = t;
            LOGI("p2ui: view %d active %d tick age %.2f p2 %08X display %.0fx%.0f", view, int(coop::Active()), t - g_last_tick.load(std::memory_order_relaxed), coop::PlayerEntity(1),
                 ImGui::GetIO().DisplaySize.x, ImGui::GetIO().DisplaySize.y);
        }
    }
    if (view < 0 || !coop::Active()) return;
    // no logic running: loading, menus. LOCAL (PON) agent/p2feat: 0.3 s hid the panel in every renderer capture (the capture stalls
    // the logic ~1 s: p2ui 'tick age 0.97' at a capture in run tf1), so 2.5 s
    if (Now() - g_last_tick.load(std::memory_order_relaxed) > 2.5) return;
    const uint32_t p2 = coop::PlayerEntity(1);
    if (!Ok(p2)) return;
    PonCoopFallenUi();
    if (coop::P2Hud()) return;  // LOCAL (PON) agent/split60: she has the game's own HUD in her half (below); PON_P2_HUD=0: this panel
    static float maxhp = 1;
    const float hp = std::max(0.0f, RF(p2 + 0x3C0));
    maxhp = std::max(maxhp, hp);
    const ImVec2 ds = ImGui::GetIO().DisplaySize;
    const bool tb = gpu::g_split_layout.load(std::memory_order_relaxed) == 1;
    const float x0 = tb ? 0.0f : ds.x * 0.5f, y0 = tb ? ds.y * 0.5f : 0.0f;
    const float s = std::max(0.6f, ds.y / 1080.0f);
    const float w = (tb ? ds.x : ds.x * 0.5f);
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    const ImVec2 a(x0 + w * 0.5f - 210 * s, y0 + 20 * s), b(a.x + 420 * s, a.y + 62 * s);  // LOCAL (PON): taller for the Focus bar
    dl->AddRectFilled(a, b, IM_COL32(8, 24, 28, 190), 6 * s);
    dl->AddRect(a, b, IM_COL32(60, 220, 190, 220), 6 * s, 0, 2 * s);
    dl->AddText(nullptr, 22 * s, ImVec2(a.x + 12 * s, a.y + 18 * s), IM_COL32(120, 255, 230, 255), PonCoopP2Name());
    const ImVec2 ba(a.x + 160 * s, a.y + 14 * s), bb(b.x - 14 * s, a.y + 30 * s);
    dl->AddRectFilled(ba, bb, IM_COL32(20, 40, 20, 255));
    const float f = std::min(1.0f, hp / maxhp);
    dl->AddRectFilled(ba, ImVec2(ba.x + (bb.x - ba.x) * f, bb.y), f > 0.3f ? IM_COL32(40, 230, 60, 255) : IM_COL32(230, 60, 40, 255));
    PonCoopFocusBar(dl, p2, ImVec2(ba.x, a.y + 36 * s), ImVec2(bb.x, a.y + 48 * s));  // LOCAL (PON): her own Focus meter
}

// LOCAL (PON): Focus (bullet time) in co-op. 0x2A829 (thiscall, actor; returns al = this actor's Focus is on) is called from the
// player's think (0x22EDA, only in the branch where [[gs+0x144]+0x16C]+0xB0 bit 15 is CLEAR) and the game keeps ONE global state
// [[0x2CF220]+4] that follows its result: with two players the one that does not Focus would switch it off again every tick.
// So the result is the OR of both players' last results: one shared slowdown, each player's own energy (+0x3D0) as the game keeps it.
// LOCAL (PON): the player think 0x233DC calls a script callback [arg3+0x20] after the movement; on player 2 that is Neo's level script
// behaviour (she wandered with an idle pad). Clear it for her so only her pad drives her.
X86_EXTERN_FUNC(__imp__sub_000233DC);
X86_FUNC(sub_000233DC) {
    const uint32_t actor = kernel::R32(ctx.esp + 8), st = kernel::R32(ctx.esp + 12);
    static const bool keep = !std::getenv("PON_P2_CLEARCB");  // LOCAL (PON): old hack, off by default (PON_P2_CLEARCB=1)
    { static int d = 0; if (Log() && actor == coop::PlayerEntity(1) && d++ < 6) LOGI("p2: 233DC actor %08X p2 %08X active %d st %08X cb %08X", actor, coop::PlayerEntity(1), int(coop::Active()), st, Ok(st) ? kernel::R32(st + 0x20) : 0); }
    if (!keep && coop::Active() && actor && actor == coop::PlayerEntity(1) && Ok(st)) {
        static int n = 0;
        if (Log() && n++ < 5) LOGI("p2: think callback %08X cleared (actor %08X)", kernel::R32(st + 0x20), actor);
        kernel::W32(st + 0x20, 0);
    }
    __imp__sub_000233DC(ctx, base);
}

X86_EXTERN_FUNC(__imp__sub_0002A829);
X86_FUNC(sub_0002A829) {
    const uint32_t actor = ctx.ecx;
    // LOCAL (PON) agent/p2feat: her Focus drain / recharge rates come from the character data [body+0x864] (+0x10+0xAE..0xB3 drain per
    // state, +0xBA recharge limit, +0xBB rate; 0xB0FC2, 0xB20BA). Trinity's (ally type) drained nothing (run fz6: 100/100 while held);
    // during her Focus update she uses Neo's numbers. PON_P2_FOCUSSTATS=0: off.
    static const bool stats = !std::getenv("PON_P2_FOCUSSTATS") || std::strcmp(std::getenv("PON_P2_FOCUSSTATS"), "0");
    const uint32_t realp1 = g_level_p1;
    const uint32_t hb = coop::Active() && actor == g_p2 && Ok(realp1) ? kernel::R32(actor + 0x178) : 0, nbody = Ok(realp1) ? kernel::R32(realp1 + 0x178) : 0;
    uint32_t keep864 = 0;
    if (stats && Ok(hb) && Ok(nbody) && kernel::R32(hb + 0x864) != kernel::R32(nbody + 0x864)) {
        keep864 = kernel::R32(hb + 0x864);
        static bool logged = false;
        if (!logged && Log() && Ok(keep864) && Ok(kernel::R32(nbody + 0x864))) {
            logged = true;
            const uint32_t a = keep864 + 0x10, b = kernel::R32(nbody + 0x864) + 0x10;
            LOGI("p2fs: focus stats AE..BB hers %08X %08X %08X Neo's %08X %08X %08X (lent Neo's during her Focus update)", kernel::R32(a + 0xAC),
                 kernel::R32(a + 0xB0), kernel::R32(a + 0xB8), kernel::R32(b + 0xAC), kernel::R32(b + 0xB0), kernel::R32(b + 0xB8));
        }
        kernel::W32(hb + 0x864, kernel::R32(nbody + 0x864));
    }
    __imp__sub_0002A829(ctx, base);
    if (keep864) kernel::W32(hb + 0x864, keep864);
    static bool on[2] = {false, false};
    if (!coop::Active()) return;
    // LOCAL (PON) agent/p2feat: the real P1 (during her update [gs+0x144] is her, so PlayerEntity(0) named her player 0)
    const int me = actor == realp1 ? 0 : actor == coop::PlayerEntity(1) ? 1 : -1;
    if (me < 0) return;
    on[me] = (ctx.eax & 0xFF) != 0;
    if (on[1 - me]) ctx.eax = 1;
}

// LOCAL (PON): the actor loop 0xB4989 runs, for every actor, the update 0xB24D9 and THEN, outside it, the body update 0x80A50
// (ecx = body [actor+0x178]) and later 0xAFEA3 (eax = actor). Those passes moved player 2 with an idle pad (the write-watch saw
// no movement inside her update): outside the context swap the game sees her as a non-player and drives her body like an AI's.
// So the same swap (THE player [gs+0x144] = her, command 0 = her command) is done around both for her. PON_P2_BODYCTX=0: off.
namespace {
bool BodyCtx() { static const bool on = !std::getenv("PON_P2_BODYCTX") || std::strcmp(std::getenv("PON_P2_BODYCTX"), "0"); return on; }
struct P2Swap {
    bool on = false, lock = false;
    uint32_t gs = 0, p1 = 0, slot0 = 0, weapons = 0;
    uint8_t cmd0[0x134];
    explicit P2Swap(uint32_t actor) {
        if (!BodyCtx() || !coop::Active() || !g_p2cmd_ok || actor != g_p2) return;
        gs = Gs(); p1 = P1();
        if (!Ok(gs) || !Ok(p1)) return;
        on = true;
        if (p1 != g_p2) LockIn(), lock = true;  // not twice when nested
        const uint32_t c0 = coop::InputCommand(0);
        for (uint32_t i = 0; i < 0x134; i += 4) { const uint32_t v = kernel::R32(c0 + i); std::memcpy(cmd0 + i, &v, 4); uint32_t w; std::memcpy(&w, g_p2cmd + i, 4); kernel::W32(c0 + i, w); }
        slot0 = kernel::R32(kCtlBlock);
        kernel::W32(gs + 0x144, actor);
        kernel::W32(kCtlBlock, kernel::R32(kCtlBlock + 4));
        weapons = SwapWeapons(actor);
        coop::SetContext(1);
        cam2::Enter();  // LOCAL (PON) agent/split60
        FocusOwnerIn(actor, p1);  // LOCAL (PON) agent/p2feat
    }
    ~P2Swap() {
        if (!on) return;
        FocusOwnerOut();  // LOCAL (PON) agent/p2feat
        cam2::Leave();  // LOCAL (PON) agent/split60
        coop::SetContext(0);
        const uint32_t c0 = coop::InputCommand(0);
        for (uint32_t i = 0; i < 0x134; i += 4) { uint32_t v; std::memcpy(&v, cmd0 + i, 4); kernel::W32(c0 + i, v); }
        WeaponsBack(weapons);
        kernel::W32(gs + 0x144, p1);
        kernel::W32(kCtlBlock, slot0);
        if (lock) LockOut();
    }
};
}  // namespace
// LOCAL (PON) agent/split60: cam2.cpp runs her camera update as hers
void PonCoopRunAsP2(X86Context& ctx, void (*fn)(X86Context&)) {
    P2Swap sw(g_p2);
    if (sw.on) fn(ctx);
}
// LOCAL (PON) agent/p2feat: the body's animation event pass (thiscall, ecx = body; callers 0x713E4, action starts 0x8000B / 0x8016C,
// body update 0x80A50) runs the time-scale events 0x7B5B6 / 0x7B68D. Some of its calls for her come outside her update passes (her Focus
// exit was missed in run fz6), so she is the time-scale owner in every one of them.
X86_EXTERN_FUNC(__imp__sub_0007AF15);
X86_FUNC(sub_0007AF15) {
    const uint32_t body = ctx.ecx;
    const uint32_t p2 = g_p2;
    const bool mine = coop::Active() && Ok(p2) && Ok(body) && kernel::R32(body + 0x41C) == p2 && Ok(g_level_p1);
    if (mine) FocusOwnerIn(p2, g_level_p1);
    __imp__sub_0007AF15(ctx, base);
    if (mine) FocusOwnerOut();
}
// LOCAL (PON) agent/split60 test PON_P2_CONDS=<first net frame>: the value of every condition the move scripts ask for (body +0x5F0 =
// 0xB65AB, cdecl: id | argument << 8, body, arguments; the answer in ST0), each time it changes, for both players: which one makes her
// choose another move than Neo. "own" = the game's THE player pointer is this actor during the question.
X86_EXTERN_FUNC(__imp__sub_000B65AB);
X86_FUNC(sub_000B65AB) {
    static const int from = std::getenv("PON_P2_CONDS") ? std::atoi(std::getenv("PON_P2_CONDS")) : -1;
    const uint32_t id = kernel::R32(ctx.esp + 4), body = kernel::R32(ctx.esp + 8);
    __imp__sub_000B65AB(ctx, base);
    if (from < 0 || int(app::g_net_frame.load()) < from || !Ok(body)) return;
    const uint32_t a = kernel::R32(body + 0x41C), the = Ok(Gs()) ? kernel::R32(Gs() + 0x144) : 0;
    const int k = a && a == g_p2 ? 2 : a && a == (Ok(g_level_p1) ? g_level_p1 : the) ? 1 : 0;
    if (!k) return;
    const double v = ctx.st[ctx.top & 7];
    static std::map<uint64_t, double> last;
    const uint64_t key = uint64_t(k) << 32 | id;
    const auto it = last.find(key);
    if (it != last.end() && std::abs(it->second - v) < 1e-3) return;
    last[key] = v;
    LOGI("p2cond: P%d net %u id %02X arg %X = %.4g own %d", k, app::g_net_frame.load(), id & 0xFF, id >> 8, v, the == a);
}
X86_EXTERN_FUNC(__imp__sub_00080A50);
X86_FUNC(sub_00080A50) {
    const uint32_t body = ctx.ecx;
    const uint32_t p2 = g_p2;
    const bool mine = Ok(p2) && Ok(body) && kernel::R32(p2 + 0x178) == body;
    P2Swap sw(mine ? p2 : 0);
    // LOCAL (PON) agent/split60: her body moves on every tick, her think not always (knock-down, grab): she keeps the keyboard and
    // mouse as long as her body plays (not in menus: nothing is updated there)
    if (mine && coop::Active()) {
        const uint32_t tick = kernel::R32(0x2EEC88);
        static uint32_t said = 0;
        if (Log() && g_think_tick && tick - g_think_tick > 8 && tick - said > 30) said = tick, LOGI("p2: no think for %u ticks (f88 %08X a0 %08X): the body keeps her keys", tick - g_think_tick, kernel::R32(p2 + 0x88), kernel::R32(p2 + 0xA0));
        PonP2Played();
    }
    __imp__sub_00080A50(ctx, base);
}
X86_EXTERN_FUNC(__imp__sub_000AFEA3);
X86_FUNC(sub_000AFEA3) {
    P2Swap sw(ctx.eax);
    __imp__sub_000AFEA3(ctx, base);
}

// LOCAL (PON) agent/split60: PLAYER 2's HEALTH, FOCUS AND WEAPONS FROM ONE SECTION TO THE NEXT. The game carries THE player's in the block
// [0x2EED60]: saved by 0x42EA1 (end of a section, checkpoint; Focus +0x78, highest health +0x7C, both only if +0x82; weapon types +0x38[4]
// (first gun) and +0x48[4] (the second of a pair), in the hand +0x84, rounds +0x58 / +0x60, spare +0x68 / +0x70, only if +0x80), put back by 0x26AC2: full health at the
// carried maximum, the weapons made again by type (0xB1110 create, 0x3B1C0 into the list, 0xB4F02 into the hand). The same for hers, kept
// here on our side with a copy of Neo's block: another save loaded from the menu has another block, then hers does not count. Weapons Neo
// has without having carried them (given at the start of the level) she gets as well. PON_P2_CARRY=0: off.
namespace {
struct P2Weapon { uint32_t type = 0; uint16_t rounds = 0, spare = 0; };
struct P2Carry { bool ok = false; uint8_t neo[0x50]; float focus = 0, health = 0; P2Weapon w[4][2]; uint32_t hand = 0; } g_carry;
uint8_t g_neo_back[0x50] = {};  // Neo's block when the game last put his things back (0x26AC2 changes it while it works)
uint32_t g_carry_done = 0;  // the player 2 actor that has got hers
constexpr uint32_t kCarryBlock = 0x2EED60;
bool CarryOff() { static const bool off = [] { const char* v = std::getenv("PON_P2_CARRY"); return v && *v == '0'; }(); return off; }
uint32_t WeaponData(uint32_t w) {  // as 0x3B38F
    const uint32_t d = kernel::R32(w + 0x43C), h = d ? 0 : kernel::R32(w + 0x3FC);
    return d ? d : Ok(h) ? kernel::R32(h + 0x43C) : 0;
}
bool IsCarriedKind(uint32_t w) {  // not a thing picked up to hit with (kind 0x1E, never saved at the end of a section)
    const uint32_t t = kernel::R32(w + 0x144);
    return Ok(t) && kernel::R32(t + 0x28) != 0x1E;
}
void ReadWeapons(uint32_t actor, P2Weapon (&out)[4][2]) {
    const uint32_t list = kernel::R32(actor + 0x440);
    for (uint32_t i = 0; i < 4; i++) for (uint32_t k = 0; k < 2; k++) {
        out[i][k] = {};
        const uint32_t w = Ok(list) ? kernel::R32(list + i * 8 + k * 4) : 0;
        if (!Ok(w) || !IsCarriedKind(w)) continue;
        out[i][k].type = kernel::R32(w + 0x148);
        if (const uint32_t d = WeaponData(w); Ok(d)) { const uint32_t v = kernel::R32(d + 0x9C); out[i][k].rounds = uint16_t(v), out[i][k].spare = uint16_t(v >> 16); }
    }
}
void CopyNeoBlock(uint8_t* out) {
    const uint32_t b = kernel::R32(kCarryBlock);
    for (uint32_t o = 0; o < 0x50; o += 4) { const uint32_t v = Ok(b) ? kernel::R32(b + 0x38 + o) : 0; std::memcpy(out + o, &v, 4); }
}
bool InLevel(uint32_t actor) {
    int n = 0;
    for (uint32_t a = kernel::R32(Gs() + 0x14C); Ok(a) && n < 256; a = kernel::R32(a + 0x80), n++) if (a == actor) return true;
    return false;
}
// one weapon for her, the game's own steps (0x26D2F..0x26E0B); false: its model is not in this level, or no room
bool GiveWeapon(X86Context& ctx, uint32_t actor, const P2Weapon& pw, bool hand) {
    const uint32_t types = kernel::R32(Gs() + 0x154), list = kernel::R32(actor + 0x440);
    if (!pw.type || pw.type >= kernel::R32(Gs() + 0x110) || !Ok(types) || !Ok(list)) return false;
    const uint32_t mdl = kernel::R32(types + pw.type * 0x64 + 0x48);
    if (!Ok(mdl) || !kernel::R32(mdl + 0x40)) return false;
    const uint32_t sec = kernel::R32(actor + 0x1A0);
    X86Context c = ctx;
    const uint32_t w = kernel::CallGuest(c, 0xB1110, {pw.type, Ok(sec) ? kernel::R32(sec + 4) : 0u, actor + 0x40, 0u, 0u, 0u, 0u, 0u});
    if (!Ok(w)) return false;
    c = ctx;
    c.ecx = list;
    if (kernel::CallGuest(c, 0x3B1C0, {actor, w, 0u}) == 0xFFFFFFFFu) {  // no room: gone the way the game drops one (0x3B451)
        kernel::W32(w + 0x94, 0xFFFFFFFFu);
        kernel::W32(w + 0x98, 0x3F000000u);
        return false;
    }
    if (const uint32_t t = kernel::R32(w + 0x144); Ok(t) && kernel::R32(t + 0x28) != 1) {
        kernel::W32(w + 0x88, (kernel::R32(w + 0x88) & 0xFFFFFBFFu) | 4u);
        if (const uint32_t e = kernel::R32(w + 0x3E8); Ok(e)) kernel::W32(e + 8, 0);
        kernel::W32(w + 0x3E0, 0), kernel::W32(w + 0x3E4, 0);
    }
    if (const uint32_t d = kernel::R32(w + 0x43C); Ok(d)) {
        kernel::W32(d + 0x9C, uint32_t(pw.rounds) | uint32_t(pw.spare) << 16);
        if (hand) { c = ctx; kernel::CallGuest(c, 0xB4F02, {actor, w, 1u}); }
    }
    return true;
}
void CarrySave() {
    const uint32_t p2 = g_p2, body = Ok(p2) ? kernel::R32(p2 + 0x178) : 0;
    if (CarryOff() || !coop::Active() || p2 != g_spawned || !Ok(body) || !InLevel(p2)) { g_carry.ok = false; return; }
    if (g_carry_done != p2) return;  // she has not got hers yet: what is kept still counts
    g_carry.ok = true;
    CopyNeoBlock(g_carry.neo);
    g_carry.focus = RF(p2 + 0x3D0), g_carry.health = RF(p2 + 0x3C4);
    ReadWeapons(p2, g_carry.w);
    const uint32_t h = kernel::R32(p2 + 0x420);
    g_carry.hand = Ok(h) && IsCarriedKind(h) ? kernel::R32(h + 0x148) : 0;
    int n = 0;
    for (const auto& pr : g_carry.w) for (const auto& w : pr) n += w.type != 0;
    LOGI("p2carry: saved at %d:%d: health max %.0f, Focus %.0f, %d weapons, hand %u", int(kernel::R32(Gs() + 0x120)), int(kernel::R32(Gs() + 0x124)), g_carry.health, g_carry.focus, n, g_carry.hand);
}
}  // namespace
void CarryRestore(X86Context& ctx, uint32_t p1) {
    const uint32_t p2 = g_p2;
    if (CarryOff() || g_carry_done == p2 || p2 != g_spawned || !g_p2cmd_ok || !Ok(kernel::R32(p2 + 0x440))) return;
    g_carry_done = p2;
    const uint8_t (&now)[0x50] = g_neo_back;
    uint32_t flags, neo_types[8];
    std::memcpy(&flags, now + 0x48, 4), std::memcpy(neo_types, now, sizeof neo_types);  // +0x80 weapons, +0x82 health and Focus
    const bool mine = g_carry.ok && !std::memcmp(now, g_carry.neo, sizeof now);
    P2Swap sw(p2);
    // health: full at her carried highest value (hits lower it, 0xB40AC), without one at Neo's. Focus: her own
    if (RF(p1 + 0x3C4) > 0) kernel::W32(p2 + 0x3C4, kernel::R32(p1 + 0x3C4)), kernel::W32(p2 + 0x3C0, kernel::R32(p1 + 0x3C4));
    if (mine && flags >> 16) {
        uint32_t v;
        if (g_carry.health > 0) std::memcpy(&v, &g_carry.health, 4), kernel::W32(p2 + 0x3C4, v), kernel::W32(p2 + 0x3C0, v);
        std::memcpy(&v, &g_carry.focus, 4), kernel::W32(p2 + 0x3D0, v);
    }
    int given = 0, missing = 0;
    if (mine && (flags & 0xFFFF))
        for (int i = 0; i < 4; i++) for (int k : {0, 1}) if (const P2Weapon& w = g_carry.w[i][k ^ 1]; w.type) (GiveWeapon(ctx, p2, w, w.type == g_carry.hand) ? given : missing)++;
    P2Weapon his[4][2];
    ReadWeapons(p1, his);
    int gifts = 0;
    for (int i = 0; i < 4; i++) for (int k : {1, 0}) {  // the first gun, then the second of a pair
        const P2Weapon& w = his[i][k];
        if (!w.type || ((flags & 0xFFFF) && std::find(neo_types, neo_types + 8, w.type) != neo_types + 8)) continue;
        GiveWeapon(ctx, p2, w, false) ? gifts++ : missing++;
    }
    LOGI("p2carry: player 2 %08X: %s, health %.0f/%.0f, Focus %.0f, %d weapons back, %d as Neo's, %d not possible", p2, mine ? "carried" : "nothing carried", RF(p2 + 0x3C0), RF(p2 + 0x3C4), RF(p2 + 0x3D0), given, gifts, missing);
    std::memset(g_neo_back, 0, sizeof g_neo_back);  // used once
}
X86_EXTERN_FUNC(__imp__sub_00042EA1);
X86_FUNC(sub_00042EA1) {
    __imp__sub_00042EA1(ctx, base);
    if (Ok(Gs())) CarrySave();
}
X86_EXTERN_FUNC(__imp__sub_00026AC2);
X86_FUNC(sub_00026AC2) {
    CopyNeoBlock(g_neo_back);
    __imp__sub_00026AC2(ctx, base);
}

// LOCAL (PON) agent/split60: an actor's draw 0xAF5B3 (cdecl: object, actor, attached). Once a tick (actor +0x8C bit 0x20) it takes the
// actor's depth in the view being drawn (+0x130) and from it the detail level (+0x158) and, nearer than 120 to the lens, steps the fade
// +0x134 down to half (up again when further). Under split that was player 1's camera for both halves: player 2 standing behind it was
// "too near" and went half transparent in her own half (run pa1, 15:0), and far from it she got the coarse model. Now each view has
// its own depth, detail level and fade. The function also gives only THE player [gs+0x144] every tick's pose at a distance: player 2 is
// that too during her own draw. PON_SPLIT_FADE=0: as before.
X86_EXTERN_FUNC(__imp__sub_000AF5B3);
X86_FUNC(sub_000AF5B3) {
    static const bool off = [] { const char* v = std::getenv("PON_SPLIT_FADE"); return v && *v == '0'; }();
    const int view = gpu::g_split_view.load(std::memory_order_relaxed);
    const uint32_t a = kernel::R32(ctx.esp + 8), gs = Gs(), camera = kernel::R32(0x303E00);
    if (off || view < 0 || !coop::Active() || !Ok(a) || !Ok(gs) || !Ok(camera)) { __imp__sub_000AF5B3(ctx, base); return; }
    const auto put = [](uint32_t at, float f) { uint32_t v; std::memcpy(&v, &f, 4); kernel::W32(at, v); };
    struct Fade { uint32_t id = 0, frame = 0; float f[2] = {1, 1}; };
    static std::unordered_map<uint32_t, Fade> fades;
    if (fades.size() > 1024) fades.clear();
    Fade& fade = fades[a];
    const uint32_t id = kernel::R32(a + 0x14C), frame = kernel::R32(0x2EEC88);
    if (fade.id != id || frame - fade.frame > 30) fade.f[0] = fade.f[1] = RF(a + 0x134);  // new, or not drawn for a while
    fade.id = id, fade.frame = frame;
    const uint32_t k130 = kernel::R32(a + 0x130), k158 = kernel::R32(a + 0x158);
    const bool done = kernel::R32(a + 0x8C) & 0x20;  // this tick's depth is taken already, in the other view (or an earlier frame)
    if (done) {
        const uint32_t parent = kernel::R32(a + 0x3F4), at = (Ok(parent) ? parent : a) + 0x120, m = camera + 0x238;
        const float depth = -(RF(at) * RF(m + 0x08) + RF(at + 4) * RF(m + 0x18) + RF(at + 8) * RF(m + 0x28) + RF(m + 0x38));
        put(a + 0x130, depth);
        if (!Ok(parent) && !(kernel::R32(gs) & 0x30)) {
            const float s = RF(0x2EED1C), n = RF(a + 0x150) * 0.5f, f = RF(a + 0x154) * 0.5f, lo = s * n + n, hi = s * f + f;
            if (hi > lo) put(a + 0x158, std::min(std::max((std::clamp(depth, lo, hi) - lo) / (hi - lo) * 2.0f, RF(a + 0x15C)), RF(a + 0x160)));
        }
    }
    put(a + 0x134, fade.f[view]);
    const uint32_t p1 = kernel::R32(gs + 0x144);
    if (a == g_p2) kernel::W32(gs + 0x144, a);
    __imp__sub_000AF5B3(ctx, base);
    if (a == g_p2) kernel::W32(gs + 0x144, p1);
    fade.f[view] = RF(a + 0x134);  // the picture reads it when the queue is drawn (0x1799B1), in this frame
    if (done) kernel::W32(a + 0x130, k130), kernel::W32(a + 0x158, k158);
}

// LOCAL (PON) agent/split60: PLAYER 2'S HUD = the game's own, a second set. The HUD is a list of Louie overlay files ([manager+0x608],
// manager = [0x2EFB4C]), each found by (id +0x208, index +0x20C); 0x145551(id, index) finds one or makes and loads it. The game only uses
// index 0 of the player's four (focusbar 2, healthbar 3, reticle 5, weaponselector 7, and the 0x86..0x88 variants), so player 2's are
// index 1 of the same files: same art, same scripts, own state. They are opened and closed with player 1's, updated with THE player
// [gs+0x144] = her (P2Swap), and drawn in her half (gpu::g_hud_half, d3d8.cpp PonSqueeze2D). The companions' health bars (0x54) are drawn
// again in her half; subtitles, prompts and mission overlays are drawn once over the whole picture. PON_P2_HUD=0: the old panel.
#include <chrono>
#include <optional>
// LOCAL (PON) agent/split60: "a cutscene is the whole screen, one view": the game's own cutscene mode, bit 0x10 of [gs], set and cleared only
// by the script command 0x126D0D. It is on before the first bars are drawn and also in scenes without bars. Held for 15 ticks after it, so
// scenes that follow each other do not flip the picture. Read by the split, the area teleport and player 2's entry.
// Some levels are left in this mode while the player plays (agent/flicker's census): the game's health bar open for 60 ticks = play.
namespace { bool HealthBarOpen(); }
bool coop::CutsceneMode() {
    static uint32_t last = 0, closed = 0;
    static bool ever = false;
    const uint32_t gs = Gs(), tick = kernel::R32(0x2EEC88);
    if (!Ok(gs)) return false;
    if (!HealthBarOpen() || tick < closed) closed = tick;
    if (tick - closed > 60) return false;
    if (kernel::R32(gs) & 0x10) { last = tick, ever = true; return true; }
    return ever && tick - last < 15;
}
namespace coop { bool P2Hud() { static const bool on = [] { const char* v = std::getenv("PON_P2_HUD"); return !(v && *v == '0'); }(); return on; } }
namespace {
constexpr uint32_t kLouie = 0x2EFB4C;
enum { kHudIdle, kHudUpdate, kHudDraw0, kHudDraw1 };
int g_hud_loop = kHudIdle;       // which overlay loop runs
bool g_hud_reticle_now = false;  // draw loop: the file being drawn is a reticle (stays centred in the half)
bool g_hud_own_now = false;     // draw loop: a file of one player's own HUD
bool g_hud_shared = false;       // draw pass 2: the file was drawn in pass 1 already (a companion's bar)
std::optional<P2Swap> g_hud_swap;  // update loop: open while one of her files is updated
uint32_t g_hud_pad = 0, g_hud_reticle = 1, g_hud_reticle1 = 1;  // [manager+0x628] pad, [manager+8] reticle spread: hers / player 1's
bool OwnHudId(uint32_t id) { return id == 2 || id == 3 || id == 5 || id == 7 || (id >= 0x86 && id <= 0x88) || id == 0x90 || id == 0x91; }  // 0x90: the counter prompt
uint32_t LouieFind(uint32_t mgr, uint32_t id, uint32_t index) {
    int n = 0;
    for (uint32_t e = kernel::R32(mgr + 0x608); Ok(e) && n < 256; e = kernel::R32(e), n++) {
        const uint32_t f = kernel::R32(e + 8);
        if (Ok(f) && kernel::R32(f + 0x208) == id && kernel::R32(f + 0x20C) == index) return f;
    }
    return 0;
}
bool HealthBarOpen() {
    const uint32_t mgr = kernel::R32(kLouie), f = Ok(mgr) ? LouieFind(mgr, 3, 0) : 0;
    return f && (kernel::R32(f + 0x25C) & 1);
}
// LOCAL (PON) agent/coopsweep: the game gives the HUD the "any pad" block (0x2EC300, set at 0x145807): player 2's d-pad then
// changed Neo's weapon too (0xF808F / 0xF8109 ask it). In co-op player 1's own HUD files get player 1's block.
uint32_t g_hud_p1_saved = 0;
void HudP1PadEnd() {
    if (g_hud_p1_saved) kernel::W32(kernel::R32(kLouie) + 0x628, g_hud_p1_saved), g_hud_p1_saved = 0;
}
void HudSwapEnd() {
    HudP1PadEnd();
    if (!g_hud_swap) return;
    g_hud_swap.reset();
    const uint32_t mgr = kernel::R32(kLouie);
    g_hud_reticle = kernel::R32(mgr + 8);
    kernel::W32(mgr + 8, g_hud_reticle1);
    kernel::W32(mgr + 0x628, g_hud_pad);
}
void HudSwapBegin() {
    const uint32_t mgr = kernel::R32(kLouie);
    g_hud_swap.emplace(g_p2);
    g_hud_reticle1 = kernel::R32(mgr + 8);
    kernel::W32(mgr + 8, g_hud_reticle);
    g_hud_pad = kernel::R32(mgr + 0x628);
    // the weapon box also CHANGES the weapon from this pad: hers, unless she is down
    kernel::W32(mgr + 0x628, p2cam::IsFallen(1) ? IdleBlock() : kernel::R32(kCtlBlock + 4));
}
// the manager's shortcuts (+4 the reticle, ...) and the health bar's [0x30B8FC] stay player 1's while hers are made or reset
struct HudKeep {
    uint32_t mgr, head[9], bar;
    explicit HudKeep(uint32_t m) : mgr(m) { for (int i = 0; i < 9; i++) head[i] = kernel::R32(m + 4 * i); bar = kernel::R32(0x30B8FC); }
    ~HudKeep() { for (int i = 0; i < 9; i++) kernel::W32(mgr + 4 * i, head[i]); kernel::W32(0x30B8FC, bar); }
};
// once per overlay update (each logic tick): her files exist and are open exactly while player 1's are
void HudMirror(X86Context& ctx, uint32_t mgr) {
    const bool live = coop::P2Hud() && coop::Active() && Ok(g_p2) && g_p2cmd_ok;
    static const uint32_t ids[] = {2, 3, 5, 7, 0x86, 0x87, 0x88, 0x90, 0x91};
    const X86Context keep = ctx;
    for (const uint32_t id : ids) {
        const uint32_t f0 = LouieFind(mgr, id, 0);
        const uint32_t f1 = LouieFind(mgr, id, 1);
        const bool want = live && f0 && f1 && (kernel::R32(f0 + 0x25C) & 1);
        const bool open = f1 && (kernel::R32(f1 + 0x25C) & 1);
        if (want == open) continue;
        if (!want) {
            ctx.ecx = f1;
            kernel::CallGuest(ctx, 0x1384DA, {0u});
            ctx = keep;
            continue;
        }
        HudKeep keep_head(mgr);
        if (Ok(f1)) {
            // the focus bar's reset (0xF82FD) also FILLS the player's Focus: at the first opening as for Neo, later her amount stays
            const float e = RF(g_p2 + 0x3D0), m = RF(g_p2 + 0x3D4);
            static uint32_t filled = 0;
            HudSwapBegin();
            ctx.ecx = mgr;
            kernel::CallGuest(ctx, 0x145A2D, {f1, 1u, 1u});
            ctx = keep;
            HudSwapEnd();
            if ((id == 2 || id == 0x87) && m > 0 && filled == g_p2) { uint32_t v; const float k = std::min(e, RF(g_p2 + 0x3D4)); std::memcpy(&v, &k, 4); kernel::W32(g_p2 + 0x3D0, v); }
            if (id == 2 || id == 0x87) filled = g_p2;
        }
    }
    static const bool log = std::getenv("PON_P2_HUDLOG") != nullptr;  // every overlay that opens or closes
    if (log) {
        static std::unordered_map<uint32_t, uint32_t> seen;
        for (uint32_t e = kernel::R32(mgr + 0x608), n = 0; Ok(e) && n < 256; e = kernel::R32(e), n++) {
            const uint32_t f = kernel::R32(e + 8);
            if (!Ok(f)) continue;
            const uint32_t key = kernel::R32(f + 0x208) << 8 | (kernel::R32(f + 0x20C) & 0xFF), v = kernel::R32(f + 0x25C) & 1;
            if (seen.count(key) ? seen[key] == v : !v) { seen[key] = v; continue; }
            seen[key] = v;
            LOGI("p2hud: overlay %X/%u %s (class %06X, flags %08X)", key >> 8, key & 0xFF, v ? "open" : "closed", kernel::R32(f), kernel::R32(f + 0x25C));
        }
    }
}
}  // namespace
// find or make an overlay (thiscall manager, id, index). The overlays' data is only in memory while the level loads (run hu1: made during
// play the file was empty and crashed), so player 2's are made right after player 1's.
X86_EXTERN_FUNC(__imp__sub_00145551);
X86_FUNC(sub_00145551) {
    const uint32_t mgr = ctx.ecx, id = kernel::R32(ctx.esp + 4), index = kernel::R32(ctx.esp + 8);
    const bool twin = index == 0 && OwnHudId(id) && Mode() && coop::P2Hud() && Ok(mgr) && !LouieFind(mgr, id, 0);
    __imp__sub_00145551(ctx, base);
    if (!twin || !Ok(ctx.eax) || LouieFind(mgr, id, 1)) return;
    const X86Context keep = ctx;
    HudKeep keep_head(mgr);
    ctx.ecx = mgr;
    const uint32_t f1 = kernel::CallGuest(ctx, 0x145551, {id, 1u});
    ctx = keep;
    LOGI("p2hud: overlay %X: %08X for player 1, %08X for player 2", id, ctx.eax, f1);
}
// the overlays' update, each logic tick (thiscall, manager)
X86_EXTERN_FUNC(__imp__sub_00145C5D);
X86_FUNC(sub_00145C5D) {
    const uint32_t mgr = ctx.ecx;
    if (Ok(mgr)) HudMirror(ctx, mgr);
    g_hud_loop = kHudUpdate;
    __imp__sub_00145C5D(ctx, base);
    HudSwapEnd();
    g_hud_loop = kHudIdle;
}
namespace { uint8_t g_hud_tag[1024]; uint32_t g_hud_file_now = 0; }  // the overlay asked last in the draw loop
// "may this overlay run" (thiscall manager, file): asked first for every file by the update loop and the draw loop
X86_EXTERN_FUNC(__imp__sub_00145829);
X86_FUNC(sub_00145829) {
    const uint32_t f = kernel::R32(ctx.esp + 4);
    __imp__sub_00145829(ctx, base);
    if (g_hud_loop == kHudIdle || !Ok(f)) return;
    const uint32_t id = kernel::R32(f + 0x208), index = kernel::R32(f + 0x20C);
    const bool own = OwnHudId(id), hers = own && index == 1;
    g_hud_file_now = f;
    if (g_hud_loop == kHudUpdate) {
        HudSwapEnd();
        if (own && index == 0 && coop::Active() && Ok(g_p2)) {
            const uint32_t mgr = kernel::R32(kLouie);
            g_hud_p1_saved = kernel::R32(mgr + 0x628);
            kernel::W32(mgr + 0x628, kernel::R32(kCtlBlock));
        }
        if (!hers) return;
        if (coop::Active() && Ok(g_p2)) HudSwapBegin(); else ctx.eax = 0;
        return;
    }
    const bool split = gpu::g_split_view.load(std::memory_order_relaxed) >= 0 && coop::Active();
    g_hud_shared = false;
    g_hud_reticle_now = id == 5;
    g_hud_own_now = split && own;
    // LOCAL (PON) agent/split60: in both halves: the companions' bars (0x54) and the radio call's portrait (class 0x2A8070: ids 0x28,
    // 0x71). Drawn once over the whole picture, the portrait lay across player 2's health and Focus bars and Neo had none.
    const bool both = id == 0x54 || kernel::R32(f) == 0x2A8070;
    if (g_hud_loop == kHudDraw0) {
        gpu::g_hud_half = !split || own || both ? 0 : 2;
        if (hers || (split && (own || both) && p2cam::IsFallen(0))) ctx.eax = 0;
    } else {
        gpu::g_hud_half = 1;
        g_hud_shared = both;
        if ((!hers && !g_hud_shared) || p2cam::IsFallen(1)) ctx.eax = 0;
    }
}
// a file's dropped textures are released here once per draw: not a second time for a file drawn in both halves
X86_EXTERN_FUNC(__imp__sub_001386D8);
X86_FUNC(sub_001386D8) {
    if (g_hud_loop == kHudDraw1 && g_hud_shared) { ctx.esp += 4; return; }
    __imp__sub_001386D8(ctx, base);
}
// the overlays' draw, once per frame (thiscall, manager): under split a second time for player 2's half
X86_EXTERN_FUNC(__imp__sub_001458C0);
X86_FUNC(sub_001458C0) {
    const uint32_t mgr = ctx.ecx;
    g_hud_loop = kHudDraw0;
    __imp__sub_001458C0(ctx, base);
    if (coop::P2Hud() && coop::Active() && gpu::g_split_view.load(std::memory_order_relaxed) >= 0 && Ok(mgr)) {
        g_hud_loop = kHudDraw1;
        ctx.esp -= 4;  // the same call again: its return address is still there
        ctx.ecx = mgr;
        __imp__sub_001458C0(ctx, base);
    }
    g_hud_loop = kHudIdle, g_hud_shared = g_hud_reticle_now = g_hud_own_now = false;
    gpu::g_hud_half = 0;
}
// The overlays only QUEUE their pictures (0x16F5D1: entry n at 0x353B50 + n*0x4C, count [0x353B2C]); 0x16F8C2 sorts and draws them later. So each
// entry keeps the half it was queued for, and the queue is drawn once per half (hu2 at 20:38: both HUDs were drawn on top of each other).
// UWP PORT: menu shape fix: at 3/4 of the width the HUD stood bunched in the middle. Its files (weapon box, health, Focus, a companion's
// bar, the radio portrait) keep their size and go out toward the side they are on. A file moves as one: its first piece decides the side.
// The reticle, prompts, subtitles, menus and full screen layers stay. Entry n: +0 x0, +8 x1, 0..1 of the 2D width.
extern bool pon_menu_shape_fix;  // local_stubs.cpp
float etm_present_aspect();      // sdk/runtime
static void HudOut(uint32_t n) {
    constexpr float kOut = 0.08f / 0.75f;  // 8 % of the screen, in the 2D width
    static uint32_t last_file = 0, last_n = 0;
    static float move = 0.0f;
    const uint32_t f = g_hud_file_now;
    if (!pon_menu_shape_fix || g_hud_loop != kHudDraw0 || n >= 0x3FF || !Ok(f) || gpu::g_split_view.load(std::memory_order_relaxed) >= 0 || etm_present_aspect() > 1.79f) return;
    const uint32_t id = kernel::R32(f + 0x208), e = 0x353B50 + n * 0x4C;
    const bool hud = id == 2 || id == 3 || id == 7 || (id >= 0x86 && id <= 0x88) || id == 0x54 || kernel::R32(f) == 0x2A8070;
    if (!hud) { last_file = 0; return; }
    float x0 = RF(e), x1 = RF(e + 8);
    if (f != last_file || n <= last_n) {
        const float mid = (x0 + x1) * 0.5f;
        move = mid < 0.45f ? -kOut : mid > 0.55f ? kOut : 0.0f;
    }
    last_file = f, last_n = n;
    if (std::fabs(x1 - x0) > 0.6f) return;
    x0 += move, x1 += move;
    uint32_t v;
    std::memcpy(&v, &x0, 4), kernel::W32(e, v);
    std::memcpy(&v, &x1, 4), kernel::W32(e + 8, v);
}
// UWP PORT: menu shape fix: the start-up's copyright text (overlay 0x28 before the front end) stands left of the middle, its lines flush
// left. Each entry is one letter, a line's letters share their y0: every line is centred, and the block up and down.
bool PonStartUp();  // boot.cpp
static bool g_legal[1024];
static void LegalCentre(uint32_t n) {
    struct Line { float y, x0, x1; };
    static std::vector<Line> lines;
    lines.clear();
    float top = 9.0f, bottom = -9.0f;
    auto line = [&](float y) -> Line* {
        for (Line& l : lines) if (std::fabs(l.y - y) < 0.002f) return &l;
        return nullptr;
    };
    auto put = [](uint32_t at, float v) { uint32_t w; std::memcpy(&w, &v, 4), kernel::W32(at, w); };
    for (int pass = 0; pass < 2; pass++) {
        for (uint32_t i = 0; i < n; i++) {
            const uint32_t e = 0x353B50 + i * 0x4C;
            const float x0 = RF(e), y0 = RF(e + 4), x1 = RF(e + 8), y1 = RF(e + 12);
            if (!g_legal[i] || x1 - x0 > 0.2f || y1 - y0 > 0.2f) continue;  // not a letter
            Line* l = line(y0);
            if (!pass) {
                if (l) l->x0 = std::min(l->x0, x0), l->x1 = std::max(l->x1, x1);
                else lines.push_back({y0, x0, x1});
                top = std::min(top, y0), bottom = std::max(bottom, y1);
            } else if (l) {
                const float dx = 0.5f - (l->x0 + l->x1) * 0.5f, dy = 0.5f - (top + bottom) * 0.5f;
                put(e, x0 + dx), put(e + 4, y0 + dy), put(e + 8, x1 + dx), put(e + 12, y1 + dy);
                g_legal[i] = false;  // a queue that is kept for the next picture is not moved again
            }
        }
        if (lines.size() < 3) return;
    }
}
X86_EXTERN_FUNC(__imp__sub_0016F5D1);
X86_FUNC(sub_0016F5D1) {
    const uint32_t n = kernel::R32(0x353B2C);
    static const bool qlog = std::getenv("PON_HUD_QLOG") != nullptr;  // test: which overlay queues pictures, and for which half
    if (qlog) {
        static std::unordered_map<uint64_t, uint32_t> last;
        const uint32_t f = g_hud_loop == kHudIdle ? 0 : g_hud_file_now, tick = kernel::R32(0x2EEC88), ret = kernel::R32(ctx.esp);
        uint32_t& at = last[uint64_t(ret) << 32 | (Ok(f) ? kernel::R32(f + 0x208) << 8 | (kernel::R32(f + 0x20C) & 15) << 4 : 0) | (gpu::g_hud_half & 3)];
        if (!at || tick > at + 60) LOGR("hudq: from %08X overlay %X/%u loop %d half %d own %d", ret, Ok(f) ? kernel::R32(f + 0x208) : 0, Ok(f) ? kernel::R32(f + 0x20C) : 0, g_hud_loop, gpu::g_hud_half, int(g_hud_own_now));
        at = tick;
    }
    if (n < 1024) g_hud_tag[n] = uint8_t(gpu::g_hud_half | (g_hud_reticle_now ? 4 : 0) | (g_hud_own_now ? 8 : 0) | (g_hud_own_now && Ok(g_hud_file_now) && kernel::R32(g_hud_file_now + 0x208) == 0x90 ? 16 : 0));
    if (n < 1024) g_legal[n] = pon_menu_shape_fix && PonStartUp() && g_hud_loop == kHudDraw0 && Ok(g_hud_file_now) && kernel::R32(g_hud_file_now + 0x208) == 0x28;
    __imp__sub_0016F5D1(ctx, base);
    HudOut(n);
}
// LOCAL (PON) agent/coopsweep: the level scripts' "overlay id, index, to frame" (cdecl). The counter / combo prompt (0x90) comes this way: the
// engine raises an event for the character ([queue 0x30F7B4 + 0xC] = the event being run, +0 the character), player 2 too, but the scripts
// always name index 0. Her windows then lit Neo's prompt. An event of hers goes to her own.
X86_EXTERN_FUNC(__imp__sub_00144F22);
X86_FUNC(sub_00144F22) {
    if (const uint32_t mgr = kernel::R32(kLouie); kernel::R32(ctx.esp + 4) == 0x90 && !kernel::R32(ctx.esp + 8) && coop::Active() && Ok(g_p2) && Ok(mgr)) {
        const uint32_t event = kernel::R32(0x30F7B4 + 0xC), who = Ok(event) ? kernel::R32(event) : 0;
        if (who == g_p2 && LouieFind(mgr, 0x90, 1)) kernel::W32(ctx.esp + 8, 1);
        static const bool qlog = std::getenv("PON_HUD_QLOG") != nullptr;  // test
        static int up[2] = {};
        if (int& n = up[who == g_p2]; qlog && kernel::R32(ctx.esp + 12) != 1 && ++n % 40 == 6 && n < 240) gpu::g_capture = true;  // a picture while it is up
        if (qlog) LOGI("hudg: prompt %u to frame %u, event of %s", kernel::R32(ctx.esp + 8), kernel::R32(ctx.esp + 12), who == g_p2 ? "P2" : who == P1() ? "Neo" : "someone else");
    }
    __imp__sub_00144F22(ctx, base);
}
// the same for 0x91 (0xF5DE0 finds player 1's)
X86_EXTERN_FUNC(__imp__sub_00144DA7);
X86_FUNC(sub_00144DA7) {
    if (kernel::R32(ctx.esp) == 0xF5DF3 && coop::Active() && Ok(g_p2) && P1() == g_p2 && LouieFind(ctx.ecx, 0x91, 1)) kernel::W32(ctx.esp + 8, 1);
    __imp__sub_00144DA7(ctx, base);
}
X86_EXTERN_FUNC(__imp__sub_0016F8C2);
extern bool pon_menu_shape_fix;  // UWP PORT: local_stubs.cpp
X86_FUNC(sub_0016F8C2) {
    constexpr uint32_t kCount = 0x353B2C, kTable = 0x352B08, kEntries = 0x353B50, kSize = 0x4C;
    const uint32_t n = kernel::R32(kCount);
    if (n && n <= 1023 && pon_menu_shape_fix && PonStartUp()) LegalCentre(n);  // UWP PORT
    // UWP PORT: menu shape fix: the aim marker's pieces (an entry starts with its box: x0 y0 x1 y1) are drawn in a pass of their own,
    // last, with the marker's middle told to d3d8.cpp PonSqueeze2D
    if (pon_menu_shape_fix && n && n <= 1023 && gpu::g_split_view.load(std::memory_order_relaxed) < 0) {
        uint32_t marks = 0;
        float sum = 0;
        for (uint32_t i = 0; i < n; i++)
            if (g_hud_tag[i] & 4) marks++, sum += (RF(kEntries + i * kSize) + RF(kEntries + i * kSize + 8)) * 0.5f;
        if (marks) {
            const X86Context start = ctx;
            const uint32_t back = kernel::R32(ctx.esp);
            bool held = false;
            for (const bool mark : {false, true}) {
                uint32_t k = 0;
                for (uint32_t i = 0; i < n; i++) if (((g_hud_tag[i] & 4) != 0) == mark) kernel::W32(kTable + 4 * k++, kEntries + i * kSize);
                if (!k || held) continue;
                ctx = start;
                kernel::W32(ctx.esp, back);
                kernel::W32(kCount, k);
                gpu::g_mark_x = mark ? sum / float(marks) : -100.0f;
                __imp__sub_0016F8C2(ctx, base);
                held = kernel::R32(kCount) != 0;  // a texture is not there yet: the whole queue is kept, as the game does
            }
            gpu::g_mark_x = -100.0f;
            if (held) for (uint32_t i = 0; i < n; i++) kernel::W32(kTable + 4 * i, kEntries + i * kSize);
            kernel::W32(kCount, held ? n : 0);
            return;
        }
    }
    if (!n || n > 1023 || !coop::P2Hud() || !coop::Active() || gpu::g_split_view.load(std::memory_order_relaxed) < 0) { __imp__sub_0016F8C2(ctx, base); return; }
    const X86Context keep = ctx;
    const uint32_t ret = kernel::R32(ctx.esp);
    bool stopped = false;  // it stops at a picture whose texture is not there yet and keeps the queue (0x16FABB); else it empties it
    for (const int tag : {0, 8, 4, 12, 24, 1, 9, 5, 13, 25, 2, 6}) {
        if (stopped) break;
        uint32_t k = 0;
        for (uint32_t i = 0; i < n; i++) if (g_hud_tag[i] == tag) kernel::W32(kTable + 4 * k++, kEntries + i * kSize);
        if (!k) continue;
        ctx = keep;
        kernel::W32(ctx.esp, ret);
        kernel::W32(kCount, k);
        gpu::g_hud_half = tag & 3, gpu::g_hud_anchor = !(tag & 4), gpu::g_hud_own = tag & 8, gpu::g_hud_prompt = tag & 16;
        __imp__sub_0016F8C2(ctx, base);
        stopped = kernel::R32(kCount) != 0;
    }
    gpu::g_hud_half = 0, gpu::g_hud_anchor = gpu::g_hud_own = gpu::g_hud_prompt = false;
    if (stopped) for (uint32_t i = 0; i < n; i++) kernel::W32(kTable + 4 * i, kEntries + i * kSize);
    kernel::W32(kCount, stopped ? n : 0);
}
// a shot that hit somebody (cdecl, hit: +0x3F8 the shooter): the reticle of THE player flashes; for hers, her own
X86_EXTERN_FUNC(__imp__sub_000F7166);
X86_FUNC(sub_000F7166) {
    const uint32_t hit = kernel::R32(ctx.esp + 4), mgr = kernel::R32(kLouie), gs = Gs();
    const uint32_t mine = coop::P2Hud() && coop::Active() && Ok(hit) && Ok(mgr) && Ok(gs) && kernel::R32(hit + 0x3F8) == g_p2 ? LouieFind(mgr, 5, 1) : 0;
    if (!mine) { __imp__sub_000F7166(ctx, base); return; }
    const uint32_t p1 = kernel::R32(gs + 0x144), ret = kernel::R32(mgr + 4);
    kernel::W32(gs + 0x144, g_p2), kernel::W32(mgr + 4, mine);
    __imp__sub_000F7166(ctx, base);
    kernel::W32(gs + 0x144, p1), kernel::W32(mgr + 4, ret);
}

// LOCAL (PON): test PON_P2_CMDMASK=<hex>: bits cleared from player 2's built command (0x40C5A(actor, i) builds command i) before
// her think sees it. Idle pad 2 still gave her 0x2010 (0x2000 holster request, 0x10 = analog 0x26 past its threshold).
X86_EXTERN_FUNC(__imp__sub_00040C5A);
X86_FUNC(sub_00040C5A) {
    const uint32_t actor = kernel::R32(ctx.esp + 4), i = kernel::R32(ctx.esp + 8);
    // LOCAL (PON) agent/split60: the target lock and Focus toggles are ONE byte each for the whole game (0x2FBE08, 0x2FBE09, with the
    // time 0x2FBE24), whatever pad the command is built from: player 2's R3 locked Neo on too, gun out, and his undid hers. Hers are
    // kept here and put in only while her command is built. Cleared for a new actor and in cutscenes, as the game clears its own.
    if (coop::Active() && actor && actor == coop::PlayerEntity(1)) {
        static uint32_t who = 0, when = 0;
        static uint8_t lock = 0, focus = 0;
        if (who != actor || coop::CutsceneMode()) who = actor, when = 0, lock = focus = 0;
        const uint8_t l1 = kernel::G<uint8_t>(0x2FBE08), f1 = kernel::G<uint8_t>(0x2FBE09);
        const uint32_t t1 = kernel::R32(0x2FBE24);
        kernel::G<uint8_t>(0x2FBE08) = lock, kernel::G<uint8_t>(0x2FBE09) = focus, kernel::W32(0x2FBE24, when);
        __imp__sub_00040C5A(ctx, base);
        lock = kernel::G<uint8_t>(0x2FBE08), focus = kernel::G<uint8_t>(0x2FBE09), when = kernel::R32(0x2FBE24);
        kernel::G<uint8_t>(0x2FBE08) = l1, kernel::G<uint8_t>(0x2FBE09) = f1, kernel::W32(0x2FBE24, t1);
    } else {
        __imp__sub_00040C5A(ctx, base);
    }
    static const char* m = std::getenv("PON_P2_CMDMASK");
    static const uint32_t mask = m ? uint32_t(std::strtoul(m, nullptr, 16)) : 0;
    if (mask && coop::Active() && actor == coop::PlayerEntity(1) && i < 4) {
        const uint32_t c = coop::InputCommand(int(i));
        kernel::W32(c, kernel::R32(c) & ~mask);
    }
}

// LOCAL (PON) agent/mp: warp 7:0 (Lobby) crash with the SPAWNED player 2 (rf3, m71-m75: both games at lockstep frame ~360,
// C0000005 reading guest 0x88, return 0xB9F5B). At 0xB9F4A an actor update whose body [+0x5D8] has a hold/grab state
// (0x484000) clears its partner's flags: 0xB500B(0xB5059([body+0x41C])). 0xB5059 returns the partner only when that one
// links back (its [+0x41C] set and [+0x88] bit 4), else 0, and 0xB500B writes [arg+0x88] with no check. The game's own
// actors never get there with a broken link; player 2's spawned body does. There is nothing to clear then: skip the
// call (the console would have crashed on this path, so no working path changes). Same on every PC (lockstep safe).
X86_EXTERN_FUNC(__imp__sub_000B500B);
X86_FUNC(sub_000B500B) {
    if (kernel::R32(ctx.esp + 4) == 0) {
        static uint32_t n = 0;
        if (n++ < 8) {
            const uint32_t body = ctx.esi, partner = body ? kernel::R32(body + 0x41C) : 0;
            const uint32_t p2 = coop::PlayerEntity(1), p2body = p2 ? kernel::R32(p2 + 0x178) : 0;
            LOGR("p2 guard: 0xB500B(null) from %X skipped (#%u): body %08X%s flags5D8 %08X partner %08X partner41C %08X partner88 %08X",
                 kernel::R32(ctx.esp), n, body, body && body == p2body ? " (player 2's)" : "", body ? kernel::R32(body + 0x5D8) : 0, partner,
                 partner ? kernel::R32(partner + 0x41C) : 0, partner ? kernel::R32(partner + 0x88) : 0);
        }
        ctx.esp += 4;  // cdecl, plain ret: the caller pops its argument
        return;
    }
    __imp__sub_000B500B(ctx, base);
}