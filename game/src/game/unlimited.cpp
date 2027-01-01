// UWP PORT: the player's own "unlimited" switches (settings menu, off at first). Our own work on version 1.
//   PON_TEST_HURT=<s>:<amount>[,<s>:<amount>]   test: damage to Neo through the game's own function, seconds after a level began
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "core/log.h"
#include "xdk/hle.h"

namespace pon_net { bool Active(); }
bool pon_unlimited_health = false;  // settings key unlimited_health

namespace {
constexpr uint32_t kGame = 0x2EEC54, kDamage = 0xB3F36;
constexpr float kOutOfWorld = 50000.0f;  // a fall out of the level is 100000 damage (0xFB00F): that one still ends it

float RF(uint32_t va) { const uint32_t u = kernel::R32(va); float f; std::memcpy(&f, &u, 4); return f; }
void WF(uint32_t va, float f) { uint32_t u; std::memcpy(&u, &f, 4); kernel::W32(va, u); }
uint32_t Neo() { const uint32_t g = kernel::R32(kGame); return g > 0x10000 ? kernel::R32(g + 0x144) : 0; }
bool On() { return pon_unlimited_health && !pon_net::Active(); }

void Test(X86Context& ctx, uint32_t neo) {
    static const char* next = std::getenv("PON_TEST_HURT");
    if (!next || !*next) return;
    const uint32_t g = kernel::R32(kGame), level = kernel::R32(g + 0x120);
    if (!level || level == 19) return;
    static const auto from = std::chrono::steady_clock::now();
    float at = 0, amount = 0;
    if (std::sscanf(next, "%f:%f", &at, &amount) != 2) { next = nullptr; return; }
    if (std::chrono::duration<float>(std::chrono::steady_clock::now() - from).count() < at) return;
    next = std::strchr(next, ',');
    if (next) next++;
    const float before = RF(neo + 0x3C0);
    const X86Context keep = ctx;
    uint32_t bits;
    std::memcpy(&bits, &amount, 4);
    ctx.ecx = neo;
    kernel::CallGuest(ctx, kDamage, {bits});
    ctx = keep;
    LOGR("unlimited: TEST damage %.0f (switch %d): health %.1f -> %.1f of %.1f", amount, int(On()), before, RF(neo + 0x3C0), RF(neo + 0x3C4));
}
}  // namespace

// before the game's damage function (thiscall actor, float amount at [esp+4]; its sign does not count): a hit on Neo leaves 1 health.
// Gives the full health to put back after it, or 0.
float PonUnlimitedDamage(X86Context& ctx) {
    if (!On() || !ctx.ecx || ctx.ecx != Neo()) return 0.0f;
    const float amount = std::fabs(RF(ctx.esp + 4)), health = RF(ctx.ecx + 0x3C0);
    if (amount >= kOutOfWorld || health <= 0.0f) return 0.0f;
    if (amount > health - 1.0f) WF(ctx.esp + 4, std::max(0.0f, health - 1.0f));
    return RF(ctx.ecx + 0x3C4);
}

// every frame end: full again. Not once he is dead (the story, a fall).
void PonUnlimitedTick(X86Context& ctx) {
    const uint32_t neo = Neo();
    if (neo <= 0x10000) return;
    Test(ctx, neo);
    static bool was = false;
    if (On() != was) was = On(), LOGR("unlimited: health %s", was ? "on" : "off");
    if (!was) return;
    const float health = RF(neo + 0x3C0), full = RF(neo + 0x3C4);
    if (health > 0.0f && health < full) WF(neo + 0x3C0, full);
}
