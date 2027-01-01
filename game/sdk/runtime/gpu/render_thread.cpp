// The Direct3D 12 backend on a thread of its own. The title's render thread records each call with what the console
// takes at call time (state changes, resource headers, indices, rects) and goes on; vertex, texture and surface memory
// are read when the draw runs, as the console's GPU reads them after the call returns. The XDK's fences, busy checks
// and locks wait for that.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
namespace app { void SampleRegisterRenderThread(); }  // LOCAL (PON) agent/perflow
#include <smmintrin.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>

#include "gpu/streamline.h"  // LOCAL (PON)
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "app/app.h"
#include "app/pace_stats.h"  // LOCAL (ETM)
#include "core/diag.h"
#include "core/log.h"
#include "gpu/backend.h"
#include "gpu/objmv.h"  // LOCAL (PON)
#include "gpu/fsr_backend.h"  // LOCAL (PON)
#include "gpu/simple_dirty.h"
#include "gpu/texture.h"  // LOCAL (PON)
#include "kernel/kernel.h"
#include "kernel/memory.h"

namespace app {
void RecordFrame();  // LOCAL (ETM): app\title_stats.cpp
}

#include <atomic>
namespace gpu { extern std::atomic<uint32_t> g_scene_faults[5]; }  // LOCAL (PON) agent/flicker: uncapped counts for scene checks (src/game/rimplay.cpp)
namespace gpu {

uint32_t SimpleState(const State& s, uint32_t method);  // LOCAL (ETM): backend_common.cpp

namespace {

// commands handed over at once, so the render thread keeps close behind and a wait is short
constexpr uint32_t kBatchCommands = 64;

// resource headers the render thread reads: common, data, lock, format, size
constexpr uint32_t kHeaderBytes = 20, kHeaderSlot = 32;
constexpr uint32_t kHeaderRing = 1u << 20;  // guest memory for header copies; a copy is renewed after half a ring

enum class WaitFor : uint8_t { ReadBack, Resource, Fence, Flush, Copy, Frame, Count };

enum class Op : uint8_t { State, Draw, Clear, Copy, Present, Sync, RecordLate, Flush, Gamma, ClearReport, GetReport, MotionBlur, PostEffects,
                      FxMaster, SceneMotion,  // LOCAL (PON): FxMaster, the frame's remaster effect bits (gpu::g_fx_frame); SceneMotion (upscale_inputs.h)
                      ObjMvTick,
                      Split };  // LOCAL (PON): the game's logic tick count as the draws after it see it (gpu/objmv.h)

struct Cmd {
    Op op;
    uint32_t a = 0, b = 0, c = 0, d = 0;
    float f = 0, g = 0;
    uint32_t data = 0, size = 0;  // bytes in Batch::bytes
    int32_t vs = -1, ps = -1;     // index in Batch::vs / ps: the shader changed
    Surface s1, s2;
};

struct Batch {
    uint64_t id = 0;
    std::vector<Cmd> cmds;
    std::vector<uint8_t> bytes;
    std::vector<std::shared_ptr<VertexShader>> vs;
    std::vector<std::shared_ptr<PixelShader>> ps;
};

// the plain data in State, around its shader pointers and the resource headers (sent as copies); of the transforms only
// view, projection, texture and world are drawn with
struct Range {
    size_t off, len;
};
size_t At(const State& s, const void* p) { return size_t(static_cast<const uint8_t*>(p) - reinterpret_cast<const uint8_t*>(&s)); }
std::vector<Range> StateRanges() {
    static const State s;
    return {
        {At(s, &s.rs), At(s, &s.textures) - At(s, &s.rs)},  // simple goes by SendSimple
        {At(s, &s.index_buffer), At(s, &s.vs) - At(s, &s.index_buffer)},
        {At(s, &s.vsc), At(s, &s.rt) - At(s, &s.vsc)},
        {At(s, &s.scissor_count), At(s, &s.transforms) - At(s, &s.scissor_count)},
        {At(s, &s.transforms[2]), 2 * sizeof(s.transforms[0])},
        {At(s, &s.transforms[16]), 4 * sizeof(s.transforms[0])},
        {At(s, &s.transforms[256]), sizeof(s.transforms[0])},
        {At(s, &s.material), sizeof(State) - At(s, &s.material)},
    };
}

// equal bytes, 16 at a time: most of the state is compared on every draw
bool Same(const uint8_t* a, const uint8_t* b, size_t n) {
    size_t i = 0;
    __m128i diff = _mm_setzero_si128();
    for (; i + 16 <= n; i += 16)
        diff = _mm_or_si128(diff, _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(a + i)),
                                                _mm_loadu_si128(reinterpret_cast<const __m128i*>(b + i))));
    if (!_mm_testz_si128(diff, diff)) return false;
    return i == n || !std::memcmp(a + i, b + i, n - i);
}

using Clock = std::chrono::steady_clock;
uint64_t Ns(Clock::time_point t) { return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t).count()); }

// LOCAL (ETM): the post effect settings, each replaced by its ETM_FX_* variable when that is set (for testing)
// LOCAL (PON): allow = the frame's remaster effect bits (gpu::FxBit, 0 with the master off): the settings are masked, not changed
Effects WantedEffects(uint32_t allow) {
    auto env = [](const char* name) {
        const char* v = std::getenv(name);
        return v && *v ? std::clamp(std::atoi(v), 0, 100) : -1;
    };
    static const int aa = env("ETM_FX_ANTIALIASING"), grade = env("ETM_FX_COLOUR_GRADE"),
                     sharpen = env("ETM_FX_SHARPEN"), bloom = env("ETM_FX_BLOOM"), ao = env("ETM_FX_SSAO");
    const app::Settings& s = app::Get();
    Effects fx;
    fx.fxaa = aa >= 0 ? aa != 0 : s.fx_antialiasing;
    fx.grade = std::min(grade >= 0 ? uint32_t(grade) : uint32_t(s.fx_colour_grade), 2u);
    if (grade < 0 && g_lighting) fx.grade = std::min(g_lighting, 3u) + 2;  // UWP PORT: the Lighting setting goes before the colour grade
    fx.sharpen = sharpen >= 0 ? uint32_t(sharpen) : s.fx_sharpen;
    fx.bloom = bloom >= 0 ? uint32_t(bloom) : s.fx_bloom;
    fx.ao = ao >= 0 ? uint32_t(ao) : s.fx_ssao;
    // LOCAL (PON): light shafts; PON_FX_SHAFTS / PON_FX_BEAMS (0 to 100) override the settings for tests
    static const int shafts = env("PON_FX_SHAFTS"), beams = env("PON_FX_BEAMS");
    fx.shafts = shafts >= 0 ? uint32_t(shafts) : s.light_shafts ? s.light_shafts_strength : 0;
    fx.beam_strength = beams >= 0 ? uint32_t(beams) : s.light_beams ? s.light_shafts_strength : 0;
    fx.beams = fx.beam_strength != 0;
    static const int haze = env("PON_FX_HAZE");  // LOCAL (PON): depth haze, 0 to 100 overrides the setting
    fx.haze = haze >= 0 ? uint32_t(haze) : s.depth_haze ? s.depth_haze_strength : 0;
    // PON_FX_BLINK=N (tests): N seconds each of: every effect off, then the shafts without the beams, then the beams without
    // the shafts (the other effects on in both), round again: off and on captures of one scene from one run
    static const int blink = env("PON_FX_BLINK");
    static const auto t0 = std::chrono::steady_clock::now();
    if (blink > 0) {
        const auto phase = (std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - t0).count() / blink) % 3;
        static long long logged = -1;
        if (phase != logged) LOGI("fx blink: phase %lld (%s)", (long long)phase, phase == 0 ? "all off" : phase == 1 ? "shafts" : "beams"), logged = phase;
        if (phase == 0) return Effects{};
        if (phase == 1) fx.beam_strength = 0, fx.beams = false;
        if (phase == 2) fx.shafts = 0;
    }
    // LOCAL (PON): the remaster master switch (F6) and the PON_FX_PAIRS single-effect tests
    if (!allow) return Effects{};
    if (!(allow & kFxAa)) fx.fxaa = false;
    if (!(allow & kFxGrade)) fx.grade = 0;
    if (!(allow & kFxSharpen)) fx.sharpen = 0;
    if (!(allow & kFxBloom)) fx.bloom = 0;
    if (fx.grade >= 3) fx.bloom = std::max(fx.bloom, 55u);  // UWP PORT: these looks have a softer glow
    if (!(allow & kFxAo)) fx.ao = 0;
    if (!(allow & kFxShafts)) fx.shafts = 0;
    if (!(allow & kFxBeams)) fx.beam_strength = 0, fx.beams = false;
    if (!(allow & kFxHaze)) fx.haze = 0;
    // LOCAL (PON): weather (wet look, lightning kick); PON_FX_WEATHER=0/1 overrides the setting for tests
    static const int weather = env("PON_FX_WEATHER");
    fx.weather = (allow & kFxWeather) && (weather >= 0 ? weather > 0 : g_weather != 0);
    return fx;
}

class Threaded final : public Backend {
public:
    // live: inner follows the renderer setting and falls back to the others; renderer: the one inner is
    Threaded(std::unique_ptr<Backend> inner, bool live, app::Renderer renderer)
        : inner_(std::move(inner)), live_(live), renderer_(renderer), ranges_(StateRanges()) {
        ring_ = mem::AllocSystem(kHeaderRing, 64);
        cur_ = NewBatch();
        std::thread([this] { Run(); }).detach();
    }
    ~Threaded() override {
        {
            std::lock_guard lock(m_);
            stop_ = true;
        }
        cv_.notify_all();
        std::unique_lock lock(m_);
        // at exit the worker may be gone mid-batch: then the inner backend is left, not freed under it
        if (!done_cv_.wait_for(lock, std::chrono::milliseconds(500), [&] { return exited_; })) (void)inner_.release();
    }

    bool Init(uint32_t width, uint32_t height) override {
        width_ = width;
        height_ = height;
        if (inner_->Init(width, height)) return true;
        if (!live_) return false;
        LOGE("Renderer: %s could not be started", app::RendererName(renderer_));
        return StartOther(renderer_);
    }

    void Draw(const State& s, uint32_t prim, uint32_t start, uint32_t count, const uint8_t* indices) override {
        auto t = Clock::now();
        g_title_draws.fetch_add(1, std::memory_order_relaxed);  // LOCAL (PON) agent/split60
        // LOCAL (PON): a new logic tick reaches the render stream before the draws of its frame (motion vectors, objmv.h)
        if (const uint64_t tick = app::g_visual_ticks.load(std::memory_order_relaxed); tick != objmv_tick_sent_) {  // LOCAL (PON) agent/pace60: smooth_60 pictures count
            objmv_tick_sent_ = tick;
            Cmd tc{Op::ObjMvTick};
            tc.a = uint32_t(tick);
            cur_->cmds.push_back(tc);
        }
        SendState(s);
        Cmd c{Op::Draw};
        c.a = prim;
        c.b = start;
        c.c = count;
        if (indices) {
            c.d = 1;
            c.data = Put(indices, size_t(count) * 2);
        }
        cur_->cmds.push_back(c);
        for (uint32_t tex : s.textures) Use(tex);
        for (uint32_t pal : s.palettes) Use(pal);
        for (const auto& st : s.streams) Use(st.vb);
        Use(s.rt.header);
        Use(s.zs.header);
        Written(s.rt);
        SceneEndAfter(s);  // LOCAL (ETM): motion blur and post effects
        if (cur_->cmds.size() >= kBatchCommands) Submit();
        Captured(Ns(t));  // LOCAL (ETM): also the frame's own total for the pace line
    }

    void Clear(const State& s, uint32_t count, const uint8_t* rects, uint32_t flags, uint32_t color, float z, uint32_t stencil) override {
        auto t = Clock::now();
        SendState(s);
        Cmd c{Op::Clear};
        c.a = count;
        c.b = flags;
        c.c = color;
        c.d = stencil;
        c.f = z;
        if (count && rects) {
            c.data = Put(rects, size_t(count) * 16);
            c.size = count * 16;
        }
        cur_->cmds.push_back(c);
        Use(s.rt.header);
        Use(s.zs.header);
        if (flags & kClearTarget) Written(s.rt);
        Captured(Ns(t));  // LOCAL (ETM): also the frame's own total for the pace line
    }

    // rects and points are taken now; the copy itself, CPU or GPU, runs in order like the console's
    void Copy(const Surface& src, const Surface& dst, uint32_t count, uint32_t src_rects, uint32_t dst_points,
              float src_kx, float src_ky) override {
        auto t = Clock::now();
        Cmd c{Op::Copy};
        c.a = count;
        c.f = src_kx;
        c.g = src_ky;
        c.b = count && src_rects ? Scratch(kernel::HostPtr(src_rects), count * 16) : 0;
        c.c = count && dst_points ? Scratch(kernel::HostPtr(dst_points), count * 8) : 0;
        c.s1 = src;
        c.s1.header = Header(src.header);
        c.s2 = dst;
        c.s2.header = Header(dst.header);
        cur_->cmds.push_back(c);
        Use(src.header);
        Use(dst.header);
        Written(dst);
        Captured(Ns(t));  // LOCAL (ETM): also the frame's own total for the pace line
    }

    void Present(const Surface& front) override {
        auto t = Clock::now();
        nvsl::TitleFrameEnd(uint32_t(presents_));  // LOCAL (PON): Reflex / PC latency: the game frame ends here
        Cmd c{Op::Present};
        c.b = g_capture_next_present.exchange(false) ? 1u : 0u;  // LOCAL (PON): netplay shots: the capture is tied to this frame
        c.a = uint32_t(presents_);  // LOCAL (PON): the frame's number for Streamline on the render thread
        c.s1 = front;
        c.s1.header = Header(front.header);
        cur_->cmds.push_back(c);
        Use(front.header);
        scene_count_ = 0;  // LOCAL (ETM)
        blur_done_ = false;
        // LOCAL (PON) agent/objmvpick: the scene pick's memory (ScenePick)
        if (fx_done_) frames_no_scene_ = 0, scene_held_ = 0;
        else if (++frames_no_scene_ > 10) last_scene_rt_ = last_scene_draws_ = 0;
        scene_held_now_ = false;
        FxFrameEnd();  // LOCAL (ETM)
        uint64_t id = Submit();
        FxLatch();  // LOCAL (PON): the remaster switch for the next frame, first in its commands
        Captured(Ns(t));  // LOCAL (ETM): also the frame's own total for the pace line
        // the title records one frame while the one before it draws, on the GPU too: a GPU bound frame rate then paces
        // the game like a frame rate cap, and the frame times the game measures match the frames shown
        Wait(last_present_, WaitFor::Frame, nullptr);
        // LOCAL (ETM): the GPU wait was not timed anywhere; with XBE_PERF=1 it goes into the pace line
        uint64_t gpu_ns = 0;
        if (presents_) {
            auto tg = Clock::now();
            inner_->WaitGpuFrame(presents_ - 1);
            gpu_ns = Ns(tg);
        }
        if (diag::Perf()) {
            namespace pace = app::pace;
            pace::frame_record.store(pace_record_ns_ / 1000, std::memory_order_relaxed);
            pace::frame_wait.store((pace_wait_ns_ + gpu_ns) / 1000, std::memory_order_relaxed);
            pace::frame_gpu_wait.store(gpu_ns / 1000, std::memory_order_relaxed);
            pace::Max(pace::gpu_wait_max, gpu_ns / 1000);
            pace::gpu_wait_sum += gpu_ns / 1000;
        }
        pace_record_ns_ = pace_wait_ns_ = 0;
        presents_++;
        app::g_frames_presented.fetch_add(1, std::memory_order_relaxed);  // LOCAL (ETM): FPS in the window title
        app::RecordFrame();  // LOCAL (ETM): frame time ring for the title bar's 1% low
        last_present_ = id;
        nvsl::TitleFrameStart(uint32_t(presents_));  // LOCAL (PON): Reflex sleep, then the next game frame starts
        if (!live_) return;
        if (inner_->Lost()) {
            Recover();
        } else if (Renderer(app::Get().renderer) != renderer_) {
            SwapRenderer();
        }
    }

    void Sync(uint32_t data, uint32_t) override { ReadBack(data, false); }

    void SyncLate(uint32_t data) override {
        if (!inner_->DeliverLate(data)) {
            if (diag::Perf()) LOG_FIRST(16, "render thread: no finished copy of %08X for a NOOVERWRITE lock, reading it back now", data);
            written_.insert(data);
            ReadBack(data, true);
        }
        Cmd c{Op::RecordLate};
        c.a = data;
        cur_->cmds.push_back(c);
    }

    void Flush() override {
        cur_->cmds.push_back(Cmd{Op::Flush});
        Wait(Submit(), WaitFor::Flush, "flush");
    }

    void SetGamma(const uint8_t* ramp) override {
        ramp_.assign(ramp, ramp + 768);
        Cmd c{Op::Gamma};
        c.data = Put(ramp, 768);
        cur_->cmds.push_back(c);
    }

    void ClearReport() override { cur_->cmds.push_back(Cmd{Op::ClearReport}); }
    void GetReport(uint32_t report) override {
        Cmd c{Op::GetReport};
        c.a = report;
        cur_->cmds.push_back(c);
    }

    uint32_t Fence() override { return uint32_t(cur_->id); }
    bool FencePending(uint32_t fence) override { return fence > done_.load(); }
    void WaitFence(uint32_t fence) override { Wait(fence, WaitFor::Fence, "fence"); }
    bool Busy(uint32_t resource) override {
        auto it = last_use_.find(resource);
        return it != last_use_.end() && it->second > done_.load();
    }
    void WaitResource(uint32_t resource) override {
        auto it = last_use_.find(resource);
        if (it != last_use_.end()) Wait(it->second, WaitFor::Resource, "resource");
    }

private:
    // on the title's thread with the render thread idle: the title's own calls to inner_ (DeliverLate, WaitGpuFrame)
    // are on this thread too
    void SwapRenderer() {
        app::Renderer want = Renderer(app::Get().renderer);
        app::Renderer was = renderer_;
        Wait(Submit(), WaitFor::Flush, nullptr);
        LOGR("Renderer: %s to %s", app::RendererName(was), app::RendererName(want));
        inner_.reset();
        inner_ = CreateRenderer(want);
        if (!inner_->Init(width_, height_)) {
            LOGE("Renderer: %s could not be started, back to %s", app::RendererName(want), app::RendererName(was));
            inner_.reset();
            inner_ = CreateRenderer(was);
            if (!inner_->Init(width_, height_)) LOGE("Renderer: %s could not be started again", app::RendererName(was));
            want = was;
            app::Get().renderer = was;
            app::Save();
        }
        renderer_ = want;
        Restarted();
    }

    // the first renderer in order that starts, skip aside, and none an extension rules out; the settings keep it
    bool StartOther(app::Renderer skip) {
        for (app::Renderer r : {app::Renderer::D3D12, app::Renderer::D3D11, app::Renderer::Vulkan}) {
            if (r == skip || Renderer(r) != r) continue;
            inner_.reset();
            inner_ = CreateRenderer(r);
            if (!inner_->Init(width_, height_)) {
                LOGE("Renderer: %s could not be started", app::RendererName(r));
                continue;
            }
            LOGR("Renderer: %s in place of %s", app::RendererName(r), app::RendererName(skip));
            renderer_ = r;
            app::Get().renderer = r;
            app::Save();
            return true;
        }
        return false;
    }

    // the same renderer again only when none of the others starts
    void Recover() {
        app::Renderer lost = renderer_;
        LOGE("Renderer: %s lost the GPU", app::RendererName(lost));
        Wait(Submit(), WaitFor::Flush, nullptr);
        if (!StartOther(lost)) {
            inner_.reset();
            inner_ = CreateRenderer(lost);
            if (!inner_->Init(width_, height_)) LOGE("Renderer: %s could not be started again", app::RendererName(lost));
        }
        Restarted();
    }

    // the new renderer starts without the old one's targets: nothing it holds is newer than guest memory
    void Restarted() {
        if (!ramp_.empty()) inner_->SetGamma(ramp_.data());
        written_.clear();
    }

    Batch* NewBatch() {
        Batch* b;
        {
            std::lock_guard lock(m_);
            if (free_.empty()) {
                b = new Batch;
            } else {
                b = free_.back();
                free_.pop_back();
            }
        }
        b->id = ++next_id_;
        return b;
    }

    uint32_t Put(const void* p, size_t n) {
        size_t at = (cur_->bytes.size() + 3) & ~size_t(3);
        cur_->bytes.resize(at + n);
        std::memcpy(cur_->bytes.data() + at, p, n);
        return uint32_t(at);
    }

    void ReadBack(uint32_t data, bool late) {
        // only surfaces the GPU wrote since the last read-back hold anything newer than guest memory
        if (!written_.erase(data)) return;
        (late ? g_perf_sync_late : g_perf_sync_block)++;
        if (diag::Perf() && logged_.insert(uint64_t(data) << 1 | (late ? 1 : 0)).second)
            LOGI("render thread: read-back of %08X for %s", data, late ? "a NOOVERWRITE lock without a finished copy" : "a lock / BlockOnResource");
        Cmd c{Op::Sync};
        c.a = data;
        cur_->cmds.push_back(c);
        Wait(Submit(), WaitFor::ReadBack, "read-back");
    }

    // bytes the render thread reads through a guest address, in the header ring
    uint32_t Scratch(const void* p, uint32_t n) {
        uint32_t size = (n + kHeaderSlot - 1) & ~(kHeaderSlot - 1);
        if (ring_pos_ % kHeaderRing + size > kHeaderRing) ring_pos_ += kHeaderRing - ring_pos_ % kHeaderRing;
        uint32_t at = ring_ + uint32_t(ring_pos_ % kHeaderRing);
        ring_pos_ += size;
        std::memcpy(kernel::HostPtr(at), p, n);
        return at;
    }

    // A header as it is now. The console's push buffer takes a texture's format and address, and a surface's or vertex
    // buffer's address, when they are set; the title points the same header elsewhere before the GPU gets there.
    uint32_t Header(uint32_t header) {
        if (!header || !ring_) return header;
        // vertex buffer, index buffer and palette headers are 12 bytes: reading 20 can run off the end of the heap
        const uint32_t type = kernel::R32(header) & 0x70000;  // 0 vertex, 0x10000 index, 0x30000 palette
        uint8_t now[kHeaderBytes] = {};
        std::memcpy(now, kernel::HostPtr(header), type < 0x20000 || type == 0x30000 ? 12 : kHeaderBytes);
        Recent<HeaderCopy>& r = recent_headers_[(header >> 3) & 63];
        HeaderCopy& c = r.key == header ? *r.value : headers_[header];
        r = {header, &c};
        if (c.made && !std::memcmp(c.bytes, now, kHeaderBytes) && ring_pos_ - c.made < kHeaderRing / 2) return c.at;
        c.at = Scratch(now, kHeaderBytes);
        c.made = ring_pos_;
        std::memcpy(c.bytes, now, kHeaderBytes);
        return c.at;
    }

    // a field of the render thread's State, when it differs from what was sent
    void Delta(const void* field, const void* value, size_t n) {
        uint8_t* sent = reinterpret_cast<uint8_t*>(&sent_) + At(sent_, field);
        if (Same(sent, static_cast<const uint8_t*>(value), n)) return;
        std::memcpy(sent, value, n);
        uint32_t head[2] = {uint32_t(At(sent_, field)), uint32_t(n)};
        size_t at = cur_->bytes.size();
        cur_->bytes.resize(at + 8 + n);
        std::memcpy(cur_->bytes.data() + at, head, 8);
        std::memcpy(cur_->bytes.data() + at + 8, value, n);
    }

    void DeltaRange(const Range& r, const uint8_t* now) {
        // LOCAL (PON) agent/opt: ~2000 draws a frame compare ~5 KB of state each: whole 64 byte pieces are compared
        // inline (4 x 16 bytes, no call), and only a piece that differs goes through Delta's copy and append
        static const bool opt_off = std::getenv("PON_OPT_OFF") != nullptr;
        if (!opt_off) {
            uint8_t* sent = reinterpret_cast<uint8_t*>(&sent_);
            const size_t end = r.off + r.len;
            size_t off = r.off;
            for (; off + 64 <= end; off += 64) {
                const __m128i* a = reinterpret_cast<const __m128i*>(sent + off);
                const __m128i* b = reinterpret_cast<const __m128i*>(now + off);
                __m128i d = _mm_or_si128(_mm_or_si128(_mm_xor_si128(_mm_loadu_si128(a), _mm_loadu_si128(b)),
                                                      _mm_xor_si128(_mm_loadu_si128(a + 1), _mm_loadu_si128(b + 1))),
                                         _mm_or_si128(_mm_xor_si128(_mm_loadu_si128(a + 2), _mm_loadu_si128(b + 2)),
                                                      _mm_xor_si128(_mm_loadu_si128(a + 3), _mm_loadu_si128(b + 3))));
                if (_mm_testz_si128(d, d)) continue;
                Delta(sent + off, now + off, 64);
            }
            if (off < end) Delta(sent + off, now + off, end - off);
            return;
        }
        for (size_t off = r.off, end = r.off + r.len; off < end; off += 64)
            Delta(reinterpret_cast<const uint8_t*>(&sent_) + off, now + off, std::min<size_t>(64, end - off));
    }

    // simple whole, or only the pieces the title marked when its Direct3D layer marks every write
    void SendSimple(const State& s) {
        static_assert(sizeof(State::simple) == sizeof(g_simple_dirty) * 8 * kSimplePiece * sizeof(uint32_t));
        if (!g_simple_tracked) {
            DeltaRange({At(s, &s.simple), sizeof(s.simple)}, reinterpret_cast<const uint8_t*>(&s));
            return;
        }
        for (size_t w = 0; w < g_simple_dirty.size(); w++) {
            for (uint64_t bits = g_simple_dirty[w]; bits; bits &= bits - 1) {
                size_t first = (w * 64 + size_t(std::countr_zero(bits))) * kSimplePiece;
                Delta(&sent_.simple[first], &s.simple[first], kSimplePiece * sizeof(uint32_t));
            }
            g_simple_dirty[w] = 0;
        }
    }

    // what changed since the last command, in 64 byte pieces
    void SendState(const State& s) {
        const uint8_t* now = reinterpret_cast<const uint8_t*>(&s);
        Cmd c{Op::State};
        size_t first = cur_->bytes.size();
        SendSimple(s);
        // LOCAL (PON) agent/opt: with g_vsc_tracked the vertex constants go by their dirty bits, the rest of that range
        // (from psc on) is compared as before
        if (g_vsc_tracked) {
            static const bool verify = std::getenv("PON_VSC_VERIFY") != nullptr;
            if (verify) {
                for (size_t p = 0; p < 48; p++) {
                    if (g_vsc_dirty & (1ull << p)) continue;
                    if (!Same(reinterpret_cast<const uint8_t*>(&sent_.vsc[p * 4]), reinterpret_cast<const uint8_t*>(&s.vsc[p * 4]), 64))
                        LOG_FIRST(32, "vsc verify: registers %zu..%zu changed without a mark", p * 4, p * 4 + 3);
                }
            }
            for (uint64_t bits = g_vsc_dirty; bits; bits &= bits - 1) {
                const size_t p = size_t(std::countr_zero(bits));
                if (p < 48) Delta(&sent_.vsc[p * 4], &s.vsc[p * 4], 64);
            }
            g_vsc_dirty = 0;
            const Range rest{At(s, &s.psc), At(s, &s.rt) - At(s, &s.psc)};
            for (size_t i = 0; i < ranges_.size(); i++) DeltaRange(i == 2 ? rest : ranges_[i], now);
        } else {
            for (const Range& r : ranges_) DeltaRange(r, now);
        }
        std::array<uint32_t, 4> textures;
        for (size_t i = 0; i < 4; i++) textures[i] = Header(s.textures[i]);
        Delta(&sent_.textures, &textures, sizeof(textures));
        std::array<uint32_t, 4> palettes;
        for (size_t i = 0; i < 4; i++) palettes[i] = Header(s.palettes[i]);
        Delta(&sent_.palettes, &palettes, sizeof(palettes));
        auto streams = s.streams;
        for (auto& st : streams) st.vb = Header(st.vb);
        Delta(&sent_.streams, &streams, sizeof(streams));
        Surface rt = s.rt, zs = s.zs;
        rt.header = Header(rt.header);
        zs.header = Header(zs.header);
        Delta(&sent_.rt, &rt, sizeof(rt));
        Delta(&sent_.zs, &zs, sizeof(zs));
        if (s.vs.get() != sent_.vs.get()) {
            sent_.vs = s.vs;
            c.vs = int32_t(cur_->vs.size());
            cur_->vs.push_back(s.vs);
        }
        if (s.ps.get() != sent_.ps.get()) {
            sent_.ps = s.ps;
            c.ps = int32_t(cur_->ps.size());
            cur_->ps.push_back(s.ps);
        }
        if (cur_->bytes.size() == first && c.vs < 0 && c.ps < 0) return;
        c.data = uint32_t(first);
        c.size = uint32_t(cur_->bytes.size() - first);
        cur_->cmds.push_back(c);
    }

    // resources by guest header: the batch that last read them
    void Use(uint32_t header) {
        if (!header) return;
        Recent<uint64_t>& r = recent_uses_[(header >> 3) & 63];
        if (r.key != header) r = {header, &last_use_[header]};
        *r.value = cur_->id;
    }
    void Written(const Surface& s) {
        if (s.header) written_.insert(mem::VirtualFromPhysical(s.data));
    }

    uint64_t Submit() {
        uint64_t id = cur_->id;
        {
            std::lock_guard lock(m_);
            queue_.push_back(cur_);
        }
        cv_.notify_one();
        cur_ = NewBatch();
        return id;
    }

    void Wait(uint64_t id, WaitFor kind, const char* why) {
        if (!id || done_.load() >= id) return;
        if (id >= cur_->id) id = Submit();
        auto t = Clock::now();
        {
            std::unique_lock lock(m_);
            done_cv_.wait(lock, [&] { return done_.load() >= id; });
        }
        uint64_t ns = Ns(t);
        pace_wait_ns_ += ns;  // LOCAL (ETM)
        g_perf_wait_ns += ns;
        g_perf_wait_kind_ns[size_t(kind)] += ns;
        if (why) {
            g_perf_waits++;
            if (diag::Perf()) LOG_FIRST(32, "render thread: the title waited %.2f ms for a %s", ns / 1e6, why);
        }
    }

    // LOCAL (ETM): recording time, for the frame and for the per second perf line
    void Captured(uint64_t ns) {
        g_perf_capture_ns += ns;
        pace_record_ns_ += ns;
    }

    void Run() {
        using SetDescription = HRESULT(WINAPI*)(HANDLE, PCWSTR);
        if (auto set = reinterpret_cast<SetDescription>(
                reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetThreadDescription"))))
            set(GetCurrentThread(), L"render");
        app::SampleRegisterRenderThread();  // LOCAL (PON) agent/perflow: PON_SAMPLE
        for (;;) {
            Batch* b;
            {
                std::unique_lock lock(m_);
                cv_.wait(lock, [&] { return stop_ || !queue_.empty(); });
                if (queue_.empty()) break;
                b = queue_.front();
                queue_.pop_front();
            }
            auto t_batch = Clock::now();  // LOCAL (ETM): render thread time per frame for the pace line
            for (const Cmd& c : b->cmds) Execute(*b, c);
            if (diag::Perf()) {
                render_frame_ns_ += Ns(t_batch);
                if (render_presented_) {
                    app::pace::Max(app::pace::render_max, render_frame_ns_ / 1000);
                    render_frame_ns_ = 0;
                    render_presented_ = false;
                }
            }
            uint64_t id = b->id;
            b->cmds.clear();
            b->bytes.clear();
            b->vs.clear();
            b->ps.clear();
            {
                std::lock_guard lock(m_);
                free_.push_back(b);
                done_.store(id);
            }
            done_cv_.notify_all();
        }
        std::lock_guard lock(m_);
        exited_ = true;
        done_cv_.notify_all();
    }

    void Execute(const Batch& b, const Cmd& c) {
        const uint8_t* data = b.bytes.data() + c.data;
        switch (c.op) {
            case Op::State: {
                uint8_t* s = reinterpret_cast<uint8_t*>(&state_);
                for (const uint8_t* p = data; p < data + c.size;) {
                    uint32_t head[2];
                    std::memcpy(head, p, 8);
                    std::memcpy(s + head[0], p + 8, head[1]);
                    p += 8 + head[1];
                }
                if (c.vs >= 0) state_.vs = b.vs[size_t(c.vs)];
                if (c.ps >= 0) state_.ps = b.ps[size_t(c.ps)];
                break;
            }
            case Op::Draw: inner_->Draw(state_, c.a, c.b, c.c, c.d ? data : nullptr); break;
            case Op::Clear: inner_->Clear(state_, c.a, c.size ? data : nullptr, c.b, c.c, c.f, c.d); break;
            case Op::Copy: inner_->Copy(c.s1, c.s2, c.a, c.b, c.c, c.f, c.g); break;
            case Op::Present:
                if (c.b) g_capture = true;  // LOCAL (PON): captures the next frame's draws, at the same game frame on every PC
                nvsl::SetRenderFrame(c.a);  // LOCAL (PON)
                inner_->Present(c.s1);
                nvsl::SetRenderFrame(c.a + 1);  // LOCAL (PON): the next frame's draws and tags
                nvsl::RenderSubmitStart();
                render_presented_ = true;  // LOCAL (ETM)
                break;
            case Op::Sync: inner_->Sync(c.a, 0); break;
            case Op::RecordLate: inner_->RecordLate(c.a); break;
            case Op::Flush: inner_->Flush(); break;
            case Op::Gamma: inner_->SetGamma(data); break;
            case Op::ClearReport: inner_->ClearReport(); break;
            case Op::GetReport: inner_->GetReport(c.a); break;
            case Op::MotionBlur: inner_->MotionBlur(c.s1, c.f, c.g); break;  // LOCAL (ETM)
            case Op::FxMaster: g_fx_frame.store(c.a, std::memory_order_relaxed); break;  // LOCAL (PON)
            case Op::ObjMvTick:  // LOCAL (PON)
                g_objmv_tick.store(c.a, std::memory_order_relaxed);
                g_objmv_tick_fed.store(true, std::memory_order_relaxed);
                break;
            case Op::SceneMotion: {  // LOCAL (PON)
                SceneMotionArgs m;
                std::memcpy(&m, data, sizeof m);
                inner_->SceneMotion(c.s1, c.s2, m);
                break;
            }
            case Op::Split: inner_->SplitMark(int(c.a), int(c.b), c.s1); break;  // LOCAL (PON)
            case Op::PostEffects: {
                Effects fx{c.a != 0, c.b, c.c, c.d};
                fx.ao = uint32_t(c.f);
                fx.shafts = uint32_t(c.g) & 0xFF;  // LOCAL (PON)
                fx.beam_strength = (uint32_t(c.g) >> 8) & 0xFF;
                fx.haze = (uint32_t(c.g) >> 16) & 0x7F;  // LOCAL (PON)
                fx.weather = (uint32_t(c.g) >> 23) & 1;  // LOCAL (PON)
                if (c.size == sizeof(StormCam)) fx.storm = true, std::memcpy(&fx.cam, data, sizeof(StormCam));  // LOCAL (PON)
                fx.beams = fx.beam_strength != 0;
                fx.zs = c.s2;
                inner_->PostEffects(c.s1, fx);
                break;
            }  // LOCAL (ETM)
        }
    }

    std::unique_ptr<Backend> inner_;
    bool live_;
    app::Renderer renderer_;
    uint32_t width_ = 0, height_ = 0;  // the guest size Init had, for a renderer swapped in
    std::vector<Range> ranges_;

    // the title's thread
    struct HeaderCopy {
        uint32_t at = 0;
        uint64_t made = 0;  // ring_pos_ after it was written
        uint8_t bytes[kHeaderBytes];
    };
    std::unordered_map<uint32_t, HeaderCopy> headers_;
    std::vector<uint8_t> ramp_;  // the game's last gamma ramp, given again to a swapped in renderer
    // the last few lookups, in front of the maps (their elements stay put)
    template <typename T>
    struct Recent {
        uint32_t key = 0;
        T* value = nullptr;
    };
    std::array<Recent<HeaderCopy>, 64> recent_headers_{};
    std::array<Recent<uint64_t>, 64> recent_uses_{};
    uint32_t ring_ = 0;
    uint64_t ring_pos_ = 0;
    Batch* cur_ = nullptr;
    State sent_;  // the state as the render thread will have it
    std::unordered_map<uint32_t, uint64_t> last_use_;
    std::unordered_set<uint32_t> written_;  // surfaces drawn since their last read-back, by data address
    std::unordered_set<uint64_t> logged_;   // perf diagnostic: read-backs named once, by address and kind
    uint64_t next_id_ = 0, last_present_ = 0;
    uint64_t pace_record_ns_ = 0, pace_wait_ns_ = 0;  // LOCAL (ETM): this frame's recording and waiting
    uint64_t presents_ = 0;

    // LOCAL (ETM): camera motion blur (research\camera_smooth_blur.md). Enter the Matrix draws the 3D scene with depth,
    // then composites its glow onto the same target with depth off, then draws the HUD: the blur goes right after that
    // composite, so the HUD, menus and films stay sharp. Title's thread.
    // the frame's targets drawn with depth, each with its own count: with a gun drawn the game draws some 40 pieces to a
    // second target between the scene and its composite, and one shared count then forgot the scene (no effects at all)
    // LOCAL (PON): the scene draws' distinct world-view-projections (camera motion vectors): draws of static geometry share one
    struct MvGroup {
        float m[4][4];
        float vp[2][4];
        uint32_t draws;
        uint32_t nkeys;
        uint64_t keys[16];  // some of its draws (vertex buffer, shader, index data), to find the same group next frame
    };
    struct SceneTarget {
        uint32_t rt = 0, draws = 0;
        Surface zs;
        uint32_t ngroups = 0;  // LOCAL (PON)
        std::array<MvGroup, 24> groups;  // LOCAL (PON)
    };
    std::array<SceneTarget, 8> scenes_{};
    uint32_t scene_count_ = 0;
    SceneTarget* Scene(uint32_t rt) {
        for (uint32_t i = 0; i < scene_count_; i++)
            if (scenes_[i].rt == rt) return &scenes_[i];
        return nullptr;
    }
    // LOCAL (PON): this game's glow composite: added (one, one) over the scene from a smaller target
    bool GlowAdd(const State& s) {
        if (SimpleState(s, kMSrcBlend) != 1 || SimpleState(s, kMDestBlend) != 1 || !s.textures[0]) return false;
        TextureDesc g{};
        uint32_t sw = 0, sh = 0;
        SurfaceSize(s.rt, sw, sh);
        return Describe(s.textures[0], g) && g.width && sw && g.width < sw && g.height < sh && g.width * 4 >= sw;
    }
    bool blur_done_ = false, blur_have_ = false;
    bool fx_done_ = false, fx_was_ = false;  // LOCAL (ETM): post effects given this frame, and the frame before
    std::string fx_draws_, fx_draws_was_;    // ETM_FX_LOG=1: the frame's depth-off draws up to the effects
    uint32_t fx_seen_ = 0;

    // LOCAL (PON) agent/objmvpick: the scene end's choice of target (see the post effects' test)
    uint32_t main_scene_rt_ = 0;  // LOCAL (PON) agent/flicker: the last full scene's target, kept over loading screens
    uint32_t last_scene_rt_ = 0, last_scene_draws_ = 0, scene_held_ = 0, frames_no_scene_ = 0, scene_held_log_ = 0, scene_change_log_ = 0;
    uint64_t scene_held_total_ = 0;
    bool scene_held_now_ = false;
    static bool ScenePick() {
        static const bool on = [] { const char* v = std::getenv("PON_SCENE_PICK"); return !(v && *v == '0'); }();
        return on;
    }
    static bool FxLog() {
        static const bool on = std::getenv("ETM_FX_LOG") != nullptr;
        return on;
    }
    // ETM_FX_LOG=1: says when the effects start or stop being applied, and what was drawn in the frames either side
    void FxFrameEnd() {
        if (FxLog() && fx_done_ != fx_was_) {
            LOGR("etm fx: effects %s at frame %llu (scene draws %u)\n  before:%s\n  now:%s", fx_done_ ? "ON" : "OFF",
                 (unsigned long long)presents_, fx_scene_, fx_draws_was_.c_str(), fx_draws_.c_str());
        }
        fx_was_ = fx_done_;
        fx_done_ = false;
        fx_seen_ = 0;
        if (FxLog()) {
            fx_draws_was_.swap(fx_draws_);
            fx_draws_.clear();
        }
    }
    uint32_t fx_scene_ = 0;
    // LOCAL (PON): the remaster master switch (gpu::g_remaster, F6) taken once per frame, at Present, on the title's thread.
    // The post effects and the motion blur of the frame are decided here with it (SceneEndAfter); the draw-time effects
    // (depth of field) get it through Op::FxMaster, the first command of the frame, so nothing changes mid-frame.
    uint32_t fx_frame_ = kFxAll;
    uint64_t objmv_tick_sent_ = ~0ull;  // LOCAL (PON)
    void FxLatch() {
        const uint32_t bits = g_remaster.load(std::memory_order_relaxed) ? g_fx_allow.load(std::memory_order_relaxed) : 0u;
        if (bits == fx_frame_) return;
        if (!bits != !fx_frame_) LOGR("fx master: remaster %s at present %llu", bits ? "ON" : "OFF (original look)", (unsigned long long)presents_);
        else LOGI("fx master: effect bits %X at present %llu", bits, (unsigned long long)presents_);
        fx_frame_ = bits;
        Cmd c{Op::FxMaster};
        c.a = bits;
        cur_->cmds.push_back(c);
    }
    float blur_yaw_ = 0, blur_pitch_ = 0;
    uint64_t blur_frame_ = 0;

    // the end of the 3D scene, under the HUD: motion blur, then the post effects (research\camera_smooth_blur.md)
    int split_pass_ = -1;  // LOCAL (PON) agent/split60
    void SceneEndAfter(const State& s) {
        // LOCAL (PON) agent/split60: both split views in one frame: player 2's pass, then player 1's, before one present. A new
        // view starts a new scene: its own scene targets, motion blur and post effects (+ its Op::Split mark)
        if (const int sv = g_split_view.load(std::memory_order_relaxed); sv != split_pass_) {
            split_pass_ = sv;
            if (sv >= 0 && g_split_two_pass.load(std::memory_order_relaxed)) fx_done_ = blur_done_ = false, scene_count_ = 0;
        }
        if (fx_done_ || !s.rt.header) return;
        const bool blur = app::Get().motion_blur && (fx_frame_ & kFxBlur);  // LOCAL (PON): masked by the remaster switch
        const Effects fx = WantedEffects(fx_frame_);
        const bool split = app::Get().frame_generation || app::DlssMode() || gpu::fsr::Wanted();  // frame generation wants the scene without the HUD; LOCAL (PON): DLAA / FSR the scene and its depth
        const bool mv = UpscaleInputsWanted();  // LOCAL (PON): camera motion vectors (upscale_inputs.h)
        const int split_view = g_split_view.load(std::memory_order_relaxed);  // LOCAL (PON): split screen, -1 off
        if (!blur && !fx.Any() && !split && !mv && split_view < 0) return;
        const bool split_scene = split || split_view >= 0;  // LOCAL (PON): the scene copy paths run for split screen too
        if (s.rs[kRsZEnable] || s.rs[kRsStencilEnable]) {
            if (!s.zs.header || blur_done_) return;  // the scene is over: what comes now is the HUD's
            SceneTarget* t = Scene(s.rt.data);
            if (!t) {
                if (scene_count_ == scenes_.size()) return;
                t = &scenes_[scene_count_++];
                *t = {s.rt.data, 0, {}};
            }
            t->draws++;
            t->zs = s.zs;  // the depth buffer as last drawn with, for ambient occlusion
            if (mv || fx.weather) MvNote(*t, s);  // LOCAL (PON): the storm wants the camera too
            return;
        }
        constexpr uint32_t kSceneDraws = 100;  // a level, not a menu's model
        const SceneTarget* scene = Scene(s.rt.data);
        if (FxLog() && fx_seen_ < 24) {
            fx_scene_ = scene ? scene->draws : 0;
            char one[96];
            std::snprintf(one, sizeof one, " [%08X%s blend %u %X/%X tex %08X]", s.rt.data, scene ? "" : " other",
                          SimpleState(s, kMBlendEnable), SimpleState(s, kMSrcBlend), SimpleState(s, kMDestBlend), s.textures[0]);
            fx_draws_ += one;
        }
        fx_seen_++;
        if (!scene) return;
        if (scene->draws < kSceneDraws) {
            // LOCAL (PON) agent/split60: a view close to a wall (Neo in cover at 15:0) draws fewer than 100: the views were not joined and
            // player 1's filled the whole screen. Under split screen the level's glow composite itself is enough.
            const bool split_join = split_view >= 0 && scene->draws >= 4 && SimpleState(s, kMBlendEnable) && GlowAdd(s);
            // LOCAL (PON) agent/flicker: a sparse shot of a cutscene stands around 100 draws (10:2 Chinatown outro: 97 to 105, then 67),
            // so the frames fell on both sides of it: effects, motion vectors, jitter and upscaler went on and off every few frames.
            // In a cutscene, last frame's scene target stays the scene with fewer draws: at least half as many as last frame's, or at
            // its glow composite (a cut to a sparse shot). PON_SCENE_LOW=0: as before
            static const bool low = [] { const char* v = std::getenv("PON_SCENE_LOW"); return !(v && *v == '0'); }();
            const bool cut_join = low && scene->draws >= 16 && app::CutsceneActive() && (s.rt.data & 0x0FFFFFFF) == ((last_scene_rt_ ? last_scene_rt_ : main_scene_rt_) & 0x0FFFFFFF) &&
                                  (scene->draws * 2 >= last_scene_draws_ || GlowAdd(s));
            if (!split_join && !cut_join) return;
            if (split_join) LOG_FIRST(4, "split: joined at the glow after only %u scene draws", scene->draws);
        }
        // LOCAL (PON) agent/objmvpick: and not a side target of the scene. 15:0's additive layer (83C9C000, the scene's size,
        // ~103 depth tested draws against the scene's depth) gets a (one, one) add from the 512x256 target and passed as
        // the scene: the effects, the motion vectors, the jitter and DLSS went to it for seconds at a time while the real
        // scene (430-570 draws) went without. Held for at most 120 frames; last frame's scene is forgotten after 10 frames
        // without a scene (a load, a menu). PON_SCENE_PICK=0: the old test alone.
        // LOCAL (PON) agent/split60: under split screen last frame was the OTHER view, its draw count says nothing about this one
        if (ScenePick()) {
            // not last frame's scene, and either another target drew more this frame already (15:0: the scene 206, then the
            // layer 103 with the add) or it has less than half of last frame's scene's draws (the 512x256 target, 261 vs 540)
            const bool same = (s.rt.data & 0x0FFFFFFF) == (last_scene_rt_ & 0x0FFFFFFF);
            uint32_t other = 0;
            for (uint32_t i = 0; i < scene_count_; i++)
                if (&scenes_[i] != scene) other = std::max(other, scenes_[i].draws);
            const bool side = !same && scene_held_ < 120 && (other > scene->draws || (split_view < 0 && last_scene_rt_ && scene->draws * 2 < last_scene_draws_));
            if (side) {
                if (!scene_held_now_) {
                    scene_held_now_ = true, scene_held_++, scene_held_total_++;
                    if (scene_held_log_ < 20 && scene_held_ == 1) {
                        scene_held_log_++;
                        LOGI("scene end: %08X with %u depth tested draws is not the scene (last frame's %08X had %u); %llu frames held so far",
                             s.rt.data, scene->draws, last_scene_rt_, last_scene_draws_, (unsigned long long)scene_held_total_);
                    }
                }
                return;
            }
        }
        const bool first = !blur_done_;
        blur_done_ = true;
        float dx, dy;
        if (first && blur && CameraTurn(dx, dy)) {
            Cmd c{Op::MotionBlur};
            c.s1 = s.rt;
            c.s1.header = Header(s.rt.header);
            c.f = dx;
            c.g = dy;
            cur_->cmds.push_back(c);
        }
        // The effects only after the glow composite itself (screen blend: one, inverse source colour): some menus draw
        // a full picture as their first depth-off draw, and they must stay as they are.
        // LOCAL (PON): Path of Neo has no such composite: its glow is added (one, one) over the scene from a smaller target
        // (512x256 at 720x480), research\light_shafts.md. An earlier full size (one, one) draw is part of the scene and is
        // drawn over afterwards. PON_FX_AT_FIRST=1: the first depth-off draw on the scene instead
        static const bool first_any = std::getenv("PON_FX_AT_FIRST") != nullptr;
        const bool etm_glow = SimpleState(s, kMSrcBlend) == 1 && SimpleState(s, kMDestBlend) == 0x301;
        const bool pon_glow = GlowAdd(s);
        if ((!fx.Any() && !split_scene && !mv) || (!first_any && (!SimpleState(s, kMBlendEnable) || !(etm_glow || pon_glow))))
            return;
        // LOCAL (ETM): keeps looking until the composite: with a gun drawn something else comes first, and the effects
        // used to be dropped for the whole frame
        fx_done_ = true;
        if ((s.rt.data & 0x0FFFFFFF) != (last_scene_rt_ & 0x0FFFFFFF)) g_scene_faults[4]++;  // LOCAL (PON) agent/flicker
        if ((s.rt.data & 0x0FFFFFFF) != (last_scene_rt_ & 0x0FFFFFFF) && scene_change_log_ < 40) {  // LOCAL (PON) agent/objmvpick
            scene_change_log_++;
            std::string list;
            for (uint32_t i = 0; i < scene_count_; i++) {
                char one[40];
                std::snprintf(one, sizeof one, " %08X:%u", scenes_[i].rt, scenes_[i].draws);
                list += one;
            }
            LOGI("scene end: now %08X (%u depth tested draws; last %08X %u, %u frames without a scene); this frame's targets:%s", s.rt.data,
                 scene->draws, last_scene_rt_, last_scene_draws_, frames_no_scene_, list.c_str());
        }
        if (scene->draws >= kSceneDraws) main_scene_rt_ = s.rt.data;  // LOCAL (PON) agent/flicker
        last_scene_rt_ = s.rt.data, last_scene_draws_ = scene->draws;  // LOCAL (PON) agent/objmvpick
        Cmd c{Op::PostEffects};
        c.s1 = s.rt;
        c.s1.header = Header(s.rt.header);
        c.a = fx.fxaa;
        c.b = fx.grade;
        c.c = fx.sharpen;
        c.d = fx.bloom;
        c.f = float(fx.ao);
        // LOCAL (PON): ambient occlusion was held off here at PoN's glow composite (dark blotches from ETM's depth guesses
        // and a screen space radius); it now reads the w buffer's own constants with a world radius (pass_hlsl.h kAoHlsl),
        // so it runs. PON_FX_AO=0 still holds it off for comparisons.
        static const bool ao_off = [] { const char* v = std::getenv("PON_FX_AO"); return v && *v == '0'; }();
        if (!etm_glow && ao_off) c.f = 0;
        c.g = float(fx.shafts | fx.beam_strength << 8 | fx.haze << 16 | (fx.weather ? 1u << 23 : 0u));  // LOCAL (PON)
        if (fx.ao && !scene->zs.header) LOG_FIRST(4, "ao: wanted but no depth surface was seen in the scene draws");
        // LOCAL (PON): frame generation (DLSS-G, gpu/streamline.h) also wants the scene's depth
        if ((fx.ao || fx.shafts || fx.beams || fx.haze || fx.weather || split_scene || gpu::fsr::Wanted()) && scene->zs.header) {
            c.s2 = scene->zs;
            c.s2.header = Header(scene->zs.header);
        }
        // LOCAL (PON): with an upscaler (DLAA) the motion pass and the upscale go BEFORE the post effects (fxaa, sharpen,
        // bloom, grade run on the anti-aliased scene); frame generation still tags the finished picture in PostEffects
        const bool mv_first = false;  // LOCAL (PON) agent/int: DLSS / DLAA run in agent/hud's hook at Present now (after the post effects)
        if (mv_first) MvDecide(*scene, s.rt);
        // LOCAL (PON): the storm's camera (not in split screen: the storm is off there)
        if (fx.weather && split_view < 0) {
            StormCam sc;
            if (StormCamera(*scene, sc)) {
                c.data = Put(&sc, sizeof sc);
                c.size = sizeof sc;
            }
        }
        cur_->cmds.push_back(c);
        // LOCAL (PON): split screen: the frame's view kept and both views joined, after the post effects, under the HUD
        if (split_view >= 0) {
            Cmd sc{Op::Split};
            sc.a = uint32_t(split_view);
            sc.b = g_split_layout.load(std::memory_order_relaxed);
            sc.s1 = c.s1;
            cur_->cmds.push_back(sc);
        }
        if (mv && !mv_first) MvDecide(*scene, s.rt);  // LOCAL (PON): after the post effects: the colour is the picture as shown, without the HUD
    }

    // LOCAL (PON): camera motion vectors (research/dlss_plan.md stage A, research/mv_status.md). Every scene draw with a
    // programmable shader whose c-94..c-91 look like a perspective world-view-projection (rows z and w the same direction,
    // as d3d8.cpp PonCamNote checks) is grouped by that exact matrix: static level geometry shares one, each moving thing has
    // its own. At the end of the scene the biggest group that also drew last real frame (a shared draw) is the anchor.
    static bool MvLog() {
        static const bool on = std::getenv("PON_MVLOG") != nullptr;
        return on;
    }
    void MvNote(SceneTarget& t, const State& s) {
        if (!(s.vs_handle & 1)) return;
        const auto &z = s.vsc[4], &w = s.vsc[5];
        if (!(std::fabs(z[0] - w[0]) + std::fabs(z[1] - w[1]) + std::fabs(z[2] - w[2]) < 0.01f && std::fabs(w[0]) + std::fabs(w[2]) > 0.1f))
            return;
        const uint64_t key = (uint64_t(s.streams[0].vb) << 32 | s.index_data) ^ (uint64_t(s.vs_handle) * 0x9E3779B97F4A7C15ull);
        MvGroup* g = nullptr;
        for (uint32_t i = 0; i < t.ngroups && !g; i++)
            if (!std::memcmp(t.groups[i].m, &s.vsc[2], sizeof(float) * 16)) g = &t.groups[i];
        if (!g) {
            if (t.ngroups == t.groups.size()) return;
            g = &t.groups[t.ngroups++];
            std::memcpy(g->m, &s.vsc[2], sizeof(float) * 16);
            std::memcpy(g->vp, &s.vsc[0], sizeof(float) * 8);
            g->draws = 0;
            g->nkeys = 0;
        }
        g->draws++;
        for (uint32_t i = 0; i < g->nkeys; i++)
            if (g->keys[i] == key) return;
        if (g->nkeys < 16) g->keys[g->nkeys++] = key;
    }
    struct MvCam {
        bool ok = false;
        float pos[3] = {}, fwd[3] = {};
    };
    // where rows x, y and w are all 0 (the eye) and the w row's direction (forward), in the anchor draw's own space
    static MvCam MvCamera(const float (&m)[4][4]) {
        MvCam c;
        const float a[3][3] = {{m[0][0], m[0][1], m[0][2]}, {m[1][0], m[1][1], m[1][2]}, {m[3][0], m[3][1], m[3][2]}};
        const float t[3] = {m[0][3], m[1][3], m[3][3]};
        const float det = a[0][0] * (a[1][1] * a[2][2] - a[1][2] * a[2][1]) - a[0][1] * (a[1][0] * a[2][2] - a[1][2] * a[2][0]) +
                          a[0][2] * (a[1][0] * a[2][1] - a[1][1] * a[2][0]);
        if (!(std::fabs(det) > 1e-20f)) return c;
        float inv[3][3];
        inv[0][0] = (a[1][1] * a[2][2] - a[1][2] * a[2][1]) / det;
        inv[0][1] = (a[0][2] * a[2][1] - a[0][1] * a[2][2]) / det;
        inv[0][2] = (a[0][1] * a[1][2] - a[0][2] * a[1][1]) / det;
        inv[1][0] = (a[1][2] * a[2][0] - a[1][0] * a[2][2]) / det;
        inv[1][1] = (a[0][0] * a[2][2] - a[0][2] * a[2][0]) / det;
        inv[1][2] = (a[0][2] * a[1][0] - a[0][0] * a[1][2]) / det;
        inv[2][0] = (a[1][0] * a[2][1] - a[1][1] * a[2][0]) / det;
        inv[2][1] = (a[0][1] * a[2][0] - a[0][0] * a[2][1]) / det;
        inv[2][2] = (a[0][0] * a[1][1] - a[0][1] * a[1][0]) / det;
        for (int i = 0; i < 3; i++) c.pos[i] = -(inv[i][0] * t[0] + inv[i][1] * t[1] + inv[i][2] * t[2]);
        const float n = std::sqrt(a[2][0] * a[2][0] + a[2][1] * a[2][1] + a[2][2] * a[2][2]);
        if (!(n > 0)) return c;
        for (int i = 0; i < 3; i++) c.fwd[i] = a[2][i] / n;
        c.ok = true;
        return c;
    }
    // LOCAL (PON): the storm's camera: the level geometry's matrix, the group that shares a draw with the one taken last
    // time (so the storm's own space never jumps between the level and a moving thing), else the biggest
    bool StormCamera(const SceneTarget& scene, StormCam& out) {
        const MvGroup* best = nullptr;
        const MvGroup* kept = nullptr;
        for (uint32_t i = 0; i < scene.ngroups; i++) {
            const MvGroup& g = scene.groups[i];
            if (!best || g.draws > best->draws) best = &g;
            for (uint32_t k = 0; k < g.nkeys; k++)
                for (uint32_t l = 0; l < storm_nkeys_; l++)
                    if (g.keys[k] == storm_keys_[l] && (!kept || g.draws > kept->draws)) kept = &g;
        }
        const MvGroup* use = kept && kept->draws * 4 >= best->draws ? kept : best;
        if (!use) return false;
        storm_nkeys_ = use->nkeys;
        std::copy(use->keys, use->keys + use->nkeys, storm_keys_);
        std::memcpy(out.m, use->m, sizeof out.m);
        std::memcpy(out.vp, use->vp, sizeof out.vp);
        static const bool log = std::getenv("PON_STORM_LOG") != nullptr;
        if (log) {
            static uint32_t n = 0;
            if (n++ % 120 == 0)
                for (uint32_t i = 0; i < scene.ngroups; i++) {
                    const MvGroup& g = scene.groups[i];
                    const MvCam mc = MvCamera(g.m);
                    if (g.draws < 8 && &g != use) continue;
                    LOGI("stormcam: group %u%s draws %u eye %.2f %.2f %.2f fwd %.3f %.3f %.3f | x %.4f %.4f %.4f y %.4f %.4f %.4f | vp %.2f %.2f %.4f %.2f %.2f",
                         i, &g == use ? "*" : "", g.draws, mc.pos[0], mc.pos[1], mc.pos[2], mc.fwd[0], mc.fwd[1], mc.fwd[2],
                         g.m[0][0], g.m[0][1], g.m[0][2], g.m[1][0], g.m[1][1], g.m[1][2], g.vp[0][0], g.vp[0][1], g.vp[0][3], g.vp[1][0], g.vp[1][1]);
                }
        }
        return true;
    }
    uint64_t storm_keys_[16] = {};
    uint32_t storm_nkeys_ = 0;
    // the end of the scene (after its post effects): this frame's motion arguments to the backend. Only a frame the game's
    // logic advanced (app::g_game_ticks moved, hooks.cpp 0x40D80) is a real one; at 60+ fps the others redraw the same tick.
    void MvDecide(const SceneTarget& scene, const Surface& rt) {
        const uint64_t ticks = app::g_visual_ticks.load(std::memory_order_relaxed);  // LOCAL (PON) agent/pace60
        const auto now = Clock::now();
        SceneMotionArgs a;
        if (app::CutsceneActive()) a.flags |= SceneMotionArgs::kCutscene;
        const bool real = !mv_started_ || ticks != mv_ticks_;
        const char* why = nullptr;  // the reset's reason
        if (real) {
            a.flags |= SceneMotionArgs::kReal;
            a.frame_ms = mv_started_ ? std::chrono::duration<double, std::milli>(now - mv_time_).count() : 0.0;
            a.frame_index = ++mv_frames_;
            // groups by draws, most first
            uint32_t order[24];
            for (uint32_t i = 0; i < scene.ngroups; i++) order[i] = i;
            std::sort(order, order + scene.ngroups, [&](uint32_t x, uint32_t y) { return scene.groups[x].draws > scene.groups[y].draws; });
            const MvGroup* cur = scene.ngroups ? &scene.groups[order[0]] : nullptr;
            const MvGroup* prev = nullptr;
            for (uint32_t i = 0; i < std::min(scene.ngroups, 4u) && !prev; i++) {
                const MvGroup& g = scene.groups[order[i]];
                for (uint32_t j = 0; j < mv_prev_count_ && !prev; j++) {
                    const MvGroup& p = mv_prev_[j];
                    for (uint32_t k = 0; k < g.nkeys && !prev; k++)
                        for (uint32_t l = 0; l < p.nkeys; l++)
                            if (g.keys[k] == p.keys[l]) {
                                cur = &g, prev = &p;
                                break;
                            }
                }
            }
            if (cur) {
                std::memcpy(a.m, cur->m, sizeof a.m);
                std::memcpy(a.vp, cur->vp, sizeof a.vp);
            }
            float angle = 0, step = 0;
            if (cur && prev) {
                std::memcpy(a.pm, prev->m, sizeof a.pm);
                std::memcpy(a.pvp, prev->vp, sizeof a.pvp);
                a.flags |= SceneMotionArgs::kHavePrev;
                const MvCam c = MvCamera(cur->m), p = MvCamera(prev->m);
                if (c.ok && p.ok) {
                    const float d = std::clamp(c.fwd[0] * p.fwd[0] + c.fwd[1] * p.fwd[1] + c.fwd[2] * p.fwd[2], -1.0f, 1.0f);
                    angle = std::acos(d) * 57.29578f;
                    const float dx = c.pos[0] - p.pos[0], dy = c.pos[1] - p.pos[1], dz = c.pos[2] - p.pos[2];
                    step = std::sqrt(dx * dx + dy * dy + dz * dz);
                }
            }
            // a cut: a turn no camera makes in one tick, or a jump far past the steps of the last second
            float typical = 0;
            if (mv_steps_n_) {
                float sorted[32];
                std::copy(mv_steps_, mv_steps_ + mv_steps_n_, sorted);
                std::sort(sorted, sorted + mv_steps_n_);
                typical = sorted[mv_steps_n_ / 2];
            }
            if (!mv_started_) why = "first frame";
            else if (!cur) why = "no camera matrix";
            else if (!prev) why = "no shared draw with the last frame (level load or new view)";
            else if (a.frame_ms > 250.0) why = "gap (pause, menu or load)";
            else if (angle > kMvCutDegrees) why = "turn too large (cut)";
            else if (step > kMvCutStep * std::max(typical, mv_step_floor_)) why = "jump too large (cut)";
            if (why) a.flags |= SceneMotionArgs::kReset;
            if (!why || mv_steps_n_ == 0) {  // a cut's own jump is not a typical step
                mv_steps_[mv_steps_i_] = step;
                mv_steps_i_ = (mv_steps_i_ + 1) % 30;
                mv_steps_n_ = std::min(mv_steps_n_ + 1, 30u);
            }
            if (why && std::strncmp(why, "jump", 4) != 0) mv_steps_n_ = 0, mv_steps_i_ = 0;
            // the floor under the typical step: a camera that was standing still may start to move
            if (cur) {
                const MvCam c = MvCamera(cur->m);
                // a hundredth of the distance from the eye to the anchor space's origin is never a cut on its own
                if (c.ok) mv_step_floor_ = 0.01f * std::sqrt(c.pos[0] * c.pos[0] + c.pos[1] * c.pos[1] + c.pos[2] * c.pos[2]) + 1e-3f;
            }
            if (MvLog() && (why || mv_frames_ % 30 == 0)) {
                LOGI("mvlog: frame %llu ticks %llu ms %.1f groups %u top %u/%u/%u anchor %u draws %s angle %.2f step %.3f typical %.3f floor %.3f%s%s",
                     (unsigned long long)mv_frames_, (unsigned long long)ticks, a.frame_ms, scene.ngroups,
                     scene.ngroups > 0 ? scene.groups[order[0]].draws : 0, scene.ngroups > 1 ? scene.groups[order[1]].draws : 0,
                     scene.ngroups > 2 ? scene.groups[order[2]].draws : 0, cur ? cur->draws : 0, prev ? "matched" : "unmatched", angle, step,
                     typical, mv_step_floor_, why ? " RESET: " : "", why ? why : "");
                if (cur)
                    LOGI("mvlog:  m x %.5f %.5f %.5f %.3f | y %.5f %.5f %.5f %.3f | z %.5f %.5f %.5f %.3f | w %.5f %.5f %.5f %.3f | c-96 %.3f %.3f %.3f %.3f c-95 %.3f %.3f %.3f %.3f",
                         a.m[0][0], a.m[0][1], a.m[0][2], a.m[0][3], a.m[1][0], a.m[1][1], a.m[1][2], a.m[1][3], a.m[2][0], a.m[2][1],
                         a.m[2][2], a.m[2][3], a.m[3][0], a.m[3][1], a.m[3][2], a.m[3][3], a.vp[0][0], a.vp[0][1], a.vp[0][2],
                         a.vp[0][3], a.vp[1][0], a.vp[1][1], a.vp[1][2], a.vp[1][3]);
            }
            mv_prev_count_ = scene.ngroups;
            std::copy(scene.groups.begin(), scene.groups.begin() + scene.ngroups, mv_prev_.begin());
            mv_started_ = true;
            mv_ticks_ = ticks;
            mv_time_ = now;
        }
        Cmd c{Op::SceneMotion};
        c.s1 = rt;
        c.s1.header = Header(rt.header);
        if (scene.zs.header) {
            c.s2 = scene.zs;
            c.s2.header = Header(scene.zs.header);
        }
        c.data = Put(&a, sizeof a);
        c.size = sizeof a;
        cur_->cmds.push_back(c);
    }
    static constexpr float kMvCutDegrees = 40.0f, kMvCutStep = 12.0f;
    bool mv_started_ = false;
    uint64_t mv_ticks_ = 0, mv_frames_ = 0;
    Clock::time_point mv_time_{};
    std::array<MvGroup, 24> mv_prev_{};
    uint32_t mv_prev_count_ = 0;
    float mv_steps_[32] = {};
    uint32_t mv_steps_n_ = 0, mv_steps_i_ = 0;
    float mv_step_floor_ = 1e-3f;

    // how far the orbit camera turned since the last frame, as a blur length; false when there is nothing to blur.
    // Game addresses: research\free_movement.md.
    bool CameraTurn(float& dx, float& dy) {
        if (app::PreviewBlur()) {  // LOCAL (PON): launcher previews: the blur of a quick turn to the right, on a held picture
            dx = 0.009f, dy = 0.0f;
            return true;
        }
        auto f32 = [](uint32_t va) {
            float f;
            std::memcpy(&f, kernel::HostPtr(va), 4);
            return f;
        };
        const bool had = blur_have_ && blur_frame_ + 1 == presents_;
        blur_have_ = false;
        const uint32_t level = kernel::R32(0x376FD0), game = kernel::R32(0x376EF0), camera = kernel::R32(0x376D30);
        if (!level || !game || !camera) return false;
        // on foot, no cutscene, the normal third person camera
        if (kernel::R32(level + 0xF8) != 0 || kernel::R32(game + 0x170) != 0 || kernel::R32(camera + 0x2D4) != 2)
            return false;
        const uint32_t player = kernel::R32(game + 0x3C);
        const uint32_t character = player ? kernel::R32(player + 0x188) : 0;
        if (!character) return false;
        const float x = f32(character + 0x70) - f32(camera + 0x1E0), y = f32(camera + 0x1E4) - f32(character + 0x74),
                    z = f32(character + 0x78) - f32(camera + 0x1E8);
        const float flat = std::sqrt(x * x + z * z);
        if (!(flat > 1.0f)) return false;
        const float yaw = std::atan2(x, z), pitch = std::atan2(y, flat);
        const float turn_x = std::remainder(yaw - blur_yaw_, 6.2831853f), turn_y = pitch - blur_pitch_;
        blur_yaw_ = yaw;
        blur_pitch_ = pitch;
        blur_have_ = true;
        blur_frame_ = presents_;
        constexpr float kStill = 0.006f, kCut = 0.2f;  // radians a frame: about 20 and 700 degrees a second
        const float turn = std::sqrt(turn_x * turn_x + turn_y * turn_y);
        if (!had || !(turn > kStill) || turn > kCut) return false;
        // picture fraction per radian at the centre (a guessed 75 degree view), times a 0.35 shutter
        constexpr float kPerRadian = 0.65f * 0.35f, kMost = 0.012f;
        const float scale = std::min(kPerRadian * (turn - kStill) / turn, kMost / turn);
        dx = turn_x * scale;
        dy = turn_y * scale * 1.78f;
        return true;
    }

    // the render thread
    State state_;
    uint64_t render_frame_ns_ = 0;   // LOCAL (ETM): executing since the last present
    bool render_presented_ = false;  // LOCAL (ETM)

    std::mutex m_;
    std::condition_variable cv_, done_cv_;
    std::deque<Batch*> queue_;
    std::vector<Batch*> free_;
    std::atomic<uint64_t> done_{0};
    bool stop_ = false, exited_ = false;
};

}  // namespace

std::unique_ptr<Backend> CreateThreadedBackend(std::unique_ptr<Backend> inner) {
    return std::make_unique<Threaded>(std::move(inner), false, app::Renderer::D3D12);
}

std::unique_ptr<Backend> CreateThreadedBackend(std::unique_ptr<Backend> inner, app::Renderer renderer) {
    return std::make_unique<Threaded>(std::move(inner), true, renderer);
}

}  // namespace gpu
