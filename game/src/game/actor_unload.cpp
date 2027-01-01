// UWP PORT: a level is unloaded while a character of it has no model.
//
// The crash (Xbox, 2026-12-30, after the film at the end of the Rat Maze, 4:0): read of 0x4C in 0x14ABA7 <- 0x14B39D <- 0x14C4F5 <- 0x14E7DD.
// The resource manager [0x30FDE8] keeps the characters asked for by name (0x16C4BF) in a list at +0xA8; a node is next, prev, then the entry:
// +0 id, +8 the model, put in by the job worker when it is loaded. The unload 0x442BF waits once for the jobs (0x14C1A3), then frees the list,
// and the entry's destructor uses +8 without a look. The game's own step before it (0x14A83E) does allow a null there.
// Now: the unload waits once more if jobs are still open, and an entry without a model only frees what it does have.
// PON_ACTOR_FIX=0: the game's own way (test). PON_TEST_ACTOR_NULL=1: takes the model out of the first entry (test).
#define NOMINMAX
#include <windows.h>

#include <cstdlib>

#include "core/log.h"
#include "xdk/hle.h"

namespace {
bool Fix() { static const bool on = [] { const char* v = std::getenv("PON_ACTOR_FIX"); return !(v && *v == '0'); }(); return on; }
uint32_t This(X86Context& ctx, uint32_t fn, uint32_t self, std::initializer_list<uint32_t> args) {
    const uint32_t ecx = ctx.ecx;
    ctx.ecx = self;
    const uint32_t r = kernel::CallGuest(ctx, fn, args);
    ctx.ecx = ecx;
    return r;
}
}  // namespace

// thiscall (manager): unload everything
X86_EXTERN_FUNC(__imp__sub_0014E7DD);
X86_FUNC(sub_0014E7DD) {
    const uint32_t m = ctx.ecx;
    if (Fix() && kernel::R32(m + 0x28)) {
        const uint32_t jobs = kernel::R32(m + 0x28);
        const uint64_t t0 = GetTickCount64();
        while (kernel::R32(m + 0x28) && GetTickCount64() - t0 < 3000) {
            // the workers' reads move on when the game thread updates the disk manager (as 0x14C1A3 does)
            if (const uint32_t disk = kernel::R32(0x2EB708)) This(ctx, 0xF4ECB, disk, {1u});
            Sleep(1);
        }
        LOGR("actors: the unload waited %llu ms for %u jobs, %u left", (unsigned long long)(GetTickCount64() - t0), jobs, kernel::R32(m + 0x28));
    }
    static const bool test = std::getenv("PON_TEST_ACTOR_NULL") != nullptr;
    if (const uint32_t n = test ? kernel::R32(m + 0xA8) : 0) {
        LOGR("actors: test: entry %08X loses its model %08X", kernel::R32(n + 8), kernel::R32(n + 0x10));
        kernel::W32(n + 0x10, 0);
    }
    __imp__sub_0014E7DD(ctx, base);
}

// thiscall (list node): the destructor of its entry
X86_EXTERN_FUNC(__imp__sub_0014B39D);
X86_FUNC(sub_0014B39D) {
    const uint32_t e = ctx.ecx + 8;
    if (!Fix() || kernel::R32(e + 8)) { __imp__sub_0014B39D(ctx, base); return; }
    LOGR("actors: entry %08X (flags %04X) is freed without a model", kernel::R32(e), kernel::R32(e + 4) >> 16);
    const uint32_t release = kernel::R32(0x2EFB0C);
    for (const uint32_t at : {0x98u, 0xB0u})
        if (const uint32_t p = kernel::R32(e + at)) kernel::CallGuest(ctx, release, {p});
    This(ctx, 0x14A9F7, e + 0xB4, {});
    ctx.esp += 4;
}
