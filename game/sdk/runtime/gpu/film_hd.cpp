// LOCAL (PON) agent/cutcomposite: HD films, see film_hd.h. Windows Media Foundation decodes on a thread of its own (no sound, NV12), a few
// pictures ahead of the game. Its DLLs are loaded when a film with an HD file opens: a Windows without them still starts the game.
#include "gpu/film_hd.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

#include "app/app.h"
#include "core/log.h"
#include "gpu/backend.h"

#pragma comment(lib, "mfuuid.lib")  // only identifiers, no DLL

using Microsoft::WRL::ComPtr;

namespace gpu::filmhd {
namespace {

constexpr size_t kAhead = 8;        // pictures kept ready, a third of a second
constexpr uint32_t kMaxSide = 4096;

struct Mf {
    HRESULT(WINAPI* startup)(ULONG, DWORD) = nullptr;
    HRESULT(WINAPI* type)(IMFMediaType**) = nullptr;
    HRESULT(WINAPI* reader)(IMFByteStream*, IMFAttributes*, IMFSourceReader**) = nullptr;
    HRESULT(WINAPI* stream)(IStream*, IMFByteStream**) = nullptr;
    bool ok = false;
};
const Mf& MfApi() {
    static const Mf mf = [] {
        Mf m;
        HMODULE plat = LoadLibraryExW(L"mfplat.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        HMODULE rw = LoadLibraryExW(L"mfreadwrite.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (plat && rw) {
            m.startup = reinterpret_cast<decltype(m.startup)>(GetProcAddress(plat, "MFStartup"));
            m.type = reinterpret_cast<decltype(m.type)>(GetProcAddress(plat, "MFCreateMediaType"));
            m.reader = reinterpret_cast<decltype(m.reader)>(GetProcAddress(rw, "MFCreateSourceReaderFromByteStream"));
            m.stream = reinterpret_cast<decltype(m.stream)>(GetProcAddress(plat, "MFCreateMFByteStreamOnStream"));
        }
        m.ok = m.startup && m.type && m.reader && m.stream && SUCCEEDED(m.startup(MF_VERSION, MFSTARTUP_LITE));
        if (!m.ok) LOGW("hd films: Windows Media Foundation is not there, the disc's pictures are shown");
        return m;
    }();
    return mf;
}

// UWP PORT: a file as a stream, opened by us: Media Foundation may not open files on a USB drive for an app
struct FileStream final : IStream {
    HANDLE h;
    LARGE_INTEGER size{}, at{};
    std::atomic<ULONG> refs{1};
    std::mutex m;
    explicit FileStream(HANDLE file) : h(file) { GetFileSizeEx(h, &size); }
    ~FileStream() { CloseHandle(h); }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
        if (id == __uuidof(IUnknown) || id == __uuidof(ISequentialStream) || id == __uuidof(IStream)) return *out = static_cast<IStream*>(this), AddRef(), S_OK;
        return *out = nullptr, E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = --refs;
        if (!n) delete this;
        return n;
    }
    HRESULT STDMETHODCALLTYPE Read(void* p, ULONG n, ULONG* did) override {
        std::lock_guard l(m);
        OVERLAPPED o{};
        o.Offset = at.LowPart, o.OffsetHigh = DWORD(at.HighPart);
        DWORD got = 0;
        const bool ok = at.QuadPart >= size.QuadPart || ReadFile(h, p, n, &got, &o) || GetLastError() == ERROR_HANDLE_EOF;
        at.QuadPart += got;
        if (did) *did = got;
        return !ok ? STG_E_READFAULT : got < n ? S_FALSE : S_OK;
    }
    HRESULT STDMETHODCALLTYPE Seek(LARGE_INTEGER by, DWORD from, ULARGE_INTEGER* now) override {
        std::lock_guard l(m);
        const LONGLONG to = by.QuadPart + (from == STREAM_SEEK_CUR ? at.QuadPart : from == STREAM_SEEK_END ? size.QuadPart : 0);
        if (to < 0) return STG_E_INVALIDFUNCTION;
        at.QuadPart = to;
        if (now) now->QuadPart = ULONGLONG(to);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Stat(STATSTG* s, DWORD) override {
        *s = {};
        s->type = STGTY_STREAM;
        s->cbSize.QuadPart = ULONGLONG(size.QuadPart);
        s->grfMode = STGM_READ;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Write(const void*, ULONG, ULONG*) override { return STG_E_ACCESSDENIED; }
    HRESULT STDMETHODCALLTYPE SetSize(ULARGE_INTEGER) override { return STG_E_ACCESSDENIED; }
    HRESULT STDMETHODCALLTYPE CopyTo(IStream*, ULARGE_INTEGER, ULARGE_INTEGER*, ULARGE_INTEGER*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Commit(DWORD) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE Revert() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE LockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE UnlockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Clone(IStream**) override { return E_NOTIMPL; }
};

struct Film {
    std::string name;
    std::filesystem::path file;
    uint32_t id = 0;
    // under g_m
    struct Picture { uint32_t n; std::vector<uint8_t> px; };
    std::deque<Picture> ready;               // rising n
    std::vector<std::vector<uint8_t>> spare;
    uint32_t wanted = 0;                     // the game is at this picture: older ones are of no use
    bool rewind = false;                     // the game began the film again
    bool stop = false, dead = false;         // dead: could not be opened, or a decoder error
    uint32_t width = 0, height = 0;
    uint32_t hd = 0, disc = 0;               // pictures drawn (render thread)
    std::condition_variable work, first;     // first: picture 0 is ready, or there will be none
};

std::mutex g_m;
std::shared_ptr<Film> g_next;                // opened by the game, no picture yet
std::shared_ptr<Film> g_film;                // running
uint32_t g_last = 0;                         // the last picture handed out
struct Slot { uint32_t data = 0; uint64_t id = 0; };
Slot g_slots[2];                             // the game's two film textures
std::atomic<bool> g_any{false};              // a film with an HD file runs

std::string Lower(std::string s) {
    for (char& c : s) c = char(std::tolower(uint8_t(c)));
    return s;
}

// any case: the disc says B7_trns_b8_023, the game B7_Trns_B8_023
std::filesystem::path FindFile(const std::string& stem) {
    namespace fs = std::filesystem;
    const char* env = std::getenv("PON_HD_MOVIES_DIR");
    const fs::path dir = env && *env ? fs::path(env) : app::HdRoot(1) / "hd_movies";
    std::error_code ec;
    const fs::path straight = dir / (stem + ".mp4");
    if (fs::is_regular_file(straight, ec)) return straight;
    return {};  // Windows' file names have no case
}

// BT.709, 16..235, to 8 bit B G R A; 13 bit fractions
void ToBgra(const uint8_t* y, const uint8_t* uv, ptrdiff_t pitch, uint32_t w, uint32_t h, uint8_t* out) {
    for (uint32_t r = 0; r < h; r++) {
        const uint8_t* yr = y + pitch * ptrdiff_t(r);
        const uint8_t* c = uv + pitch * ptrdiff_t(r / 2);
        uint8_t* o = out + size_t(r) * w * 4;
        for (uint32_t x = 0; x < w / 2; x++) {
            const int u = int(c[x * 2]) - 128, v = int(c[x * 2 + 1]) - 128;
            const int rd = 14686 * v, gd = -1747 * u - 4366 * v, bd = 17305 * u;
            for (uint32_t k = 0; k < 2; k++) {
                const int l = 9539 * (int(yr[x * 2 + k]) - 16) + 4096;
                o[x * 8 + k * 4 + 0] = uint8_t(std::clamp((l + bd) >> 13, 0, 255));
                o[x * 8 + k * 4 + 1] = uint8_t(std::clamp((l + gd) >> 13, 0, 255));
                o[x * 8 + k * 4 + 2] = uint8_t(std::clamp((l + rd) >> 13, 0, 255));
                o[x * 8 + k * 4 + 3] = 255;
            }
        }
    }
}

struct Decoder {
    ComPtr<IMFSourceReader> reader;
    uint32_t w = 0, h = 0;       // shown
    uint32_t rows = 0;           // of the decoder's buffer
    LONG pitch = 0;

    bool Format() {
        ComPtr<IMFMediaType> now;
        if (FAILED(reader->GetCurrentMediaType(DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM), &now))) return false;
        UINT64 size = 0;
        if (FAILED(now->GetUINT64(MF_MT_FRAME_SIZE, &size))) return false;
        w = uint32_t(size >> 32);
        h = rows = uint32_t(size);
        MFVideoArea area{};
        if (SUCCEEDED(now->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, reinterpret_cast<UINT8*>(&area), sizeof area, nullptr)) && area.Area.cx > 0 && area.Area.cy > 0)
            w = std::min(w, uint32_t(area.Area.cx)), h = std::min(h, uint32_t(area.Area.cy));
        UINT32 stride = 0;
        pitch = SUCCEEDED(now->GetUINT32(MF_MT_DEFAULT_STRIDE, &stride)) && LONG(stride) > 0 ? LONG(stride) : LONG(uint32_t(size >> 32));
        return w >= 2 && h >= 2 && w <= kMaxSide && h <= kMaxSide && !(w & 1) && !(h & 1);
    }
    bool Open(const std::filesystem::path& file) {
        const Mf& mf = MfApi();
        if (!mf.ok) return false;
        const HANDLE h = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        ComPtr<IStream> stream;
        stream.Attach(new FileStream(h));
        ComPtr<IMFByteStream> bytes;
        if (FAILED(mf.stream(stream.Get(), &bytes)) || FAILED(mf.reader(bytes.Get(), nullptr, &reader))) return false;
        reader->SetStreamSelection(DWORD(MF_SOURCE_READER_ALL_STREAMS), FALSE);
        reader->SetStreamSelection(DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM), TRUE);
        ComPtr<IMFMediaType> want;
        if (FAILED(mf.type(&want))) return false;
        want->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        want->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        return SUCCEEDED(reader->SetCurrentMediaType(DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM), nullptr, want.Get())) && Format();
    }
    bool Copy(IMFSample* sample, std::vector<uint8_t>& px) {
        ComPtr<IMFMediaBuffer> buffer;
        if (FAILED(sample->ConvertToContiguousBuffer(&buffer))) return false;
        BYTE* data = nullptr;
        DWORD most = 0, bytes = 0;
        if (FAILED(buffer->Lock(&data, &most, &bytes))) return false;
        const size_t need = size_t(pitch) * rows * 3 / 2;
        const bool ok = bytes >= need;
        if (ok) {
            px.resize(size_t(w) * h * 4);
            ToBgra(data, data + size_t(pitch) * rows, pitch, w, h, px.data());
        }
        buffer->Unlock();
        return ok;
    }
};

void DecodeThread(std::shared_ptr<Film> f) {
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    {
        Decoder d;
        const ULONGLONG t0 = GetTickCount64();
        bool ok = d.Open(f->file);
        if (ok) LOGR("hd films: %s: %ux%u, open after %llu ms", f->name.c_str(), d.w, d.h, (unsigned long long)(GetTickCount64() - t0));
        else LOGW("hd films: %s could not be opened (H.264 in .mp4 is needed), the disc's pictures are shown", f->file.string().c_str());
        uint32_t n = 0;
        bool ended = false;
        while (ok) {
            bool rewind = false;
            uint32_t wanted;
            std::vector<uint8_t> px;
            {
                std::unique_lock l(g_m);
                f->width = d.w;
                f->height = d.h;
                f->work.wait(l, [&] { return f->stop || f->rewind || (!ended && f->ready.size() < kAhead); });
                if (f->stop) break;
                rewind = std::exchange(f->rewind, false);
                wanted = f->wanted;
                if (!f->spare.empty()) {
                    px.swap(f->spare.back());
                    f->spare.pop_back();
                }
            }
            if (rewind) {
                PROPVARIANT at;
                PropVariantInit(&at);
                at.vt = VT_I8;
                at.hVal.QuadPart = 0;
                if (FAILED(d.reader->SetCurrentPosition(GUID_NULL, at))) { ok = false; break; }
                n = 0;
                ended = false;
            }
            DWORD stream = 0, flags = 0;
            LONGLONG time = 0;
            ComPtr<IMFSample> sample;
            if (FAILED(d.reader->ReadSample(DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0, &stream, &flags, &time, &sample)) || (flags & MF_SOURCE_READERF_ERROR)) {
                ok = false;
                break;
            }
            if ((flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) && !d.Format()) { ok = false; break; }
            if (sample) {
                const uint32_t at = n++;
                if (at >= wanted) {  // behind the game: catch up without the colour work
                    if (!d.Copy(sample.Get(), px)) { ok = false; break; }
                    std::lock_guard l(g_m);
                    if (!f->rewind) f->ready.push_back({at, std::move(px)});
                    if (!at) f->first.notify_all();
                }
            }
            if (flags & MF_SOURCE_READERF_ENDOFSTREAM) ended = true;
        }
        std::lock_guard l(g_m);
        if (!ok && !f->dead) {
            f->dead = true;
            f->ready.clear();
            LOGW("hd films: %s: no more HD pictures after number %u", f->name.c_str(), n);
        }
        f->first.notify_all();
    }
    if (SUCCEEDED(com)) CoUninitialize();
}

// under g_m
void Stop(std::shared_ptr<Film>& f) {
    if (!f) return;
    if (f->hd + f->disc) LOGR("hd films: %s: %u pictures drawn in HD, %u from the disc", f->name.c_str(), f->hd, f->disc);
    f->stop = true;
    f->work.notify_all();
    f.reset();
}

}  // namespace

void Open(const std::string& path) {
    if (!g_hd_movies) return;
    const size_t cut = path.find_last_of("\\/");
    std::string stem = path.substr(cut == std::string::npos ? 0 : cut + 1);
    stem = stem.substr(0, stem.find_last_of('.'));
    const std::filesystem::path file = FindFile(stem);
    std::unique_lock l(g_m);
    Stop(g_next);
    static uint32_t ids = 0;
    auto f = std::make_shared<Film>();  // also without a file: the film before it ends when this one's first picture comes
    f->name = Lower(stem);
    f->id = ++ids;
    f->file = file;
    f->dead = file.empty();
    g_next = f;
    if (f->dead) return;
    std::thread(DecodeThread, f).detach();
    // the game opens the file here, before the film's clock starts: wait for the first HD picture (80 to 200 ms), else the film begins with a
    // few of the disc's and then turns sharp
    const ULONGLONG t0 = GetTickCount64();
    const bool there = f->first.wait_for(l, std::chrono::milliseconds(500), [&] { return f->dead || f->stop || !f->ready.empty(); });
    LOGI("hd films: %s: waited %llu ms for the first picture%s", f->name.c_str(), (unsigned long long)(GetTickCount64() - t0), there ? "" : ", it is late");
}

void Got(uint32_t n) {
    std::lock_guard l(g_m);
    if (g_next && (n < 2 || n < g_last || !g_film)) {
        Stop(g_film);
        g_film = std::move(g_next);
        g_next.reset();
        g_any = !g_film->dead;
        g_slots[0] = g_slots[1] = {};
    } else if (g_film && !g_film->dead && n < g_last) {  // the same file from the start again
        g_film->ready.clear();
        g_film->wanted = n;
        g_film->rewind = true;
        g_film->work.notify_all();
    }
    g_last = n;
    if (g_film && !g_film->dead) g_film->wanted = n;
}

void Wrote(uint32_t data) {
    if (!g_any.load(std::memory_order_relaxed)) return;
    data &= 0x7FFFFFFFu;
    std::lock_guard l(g_m);
    if (!g_film) return;
    Slot& s = g_slots[0].data == data || !g_slots[0].data ? g_slots[0] : g_slots[1];
    s = {data, uint64_t(g_film->id) << 32 | g_last};
}

uint64_t PictureAt(uint32_t data) {
    if (!g_any.load(std::memory_order_relaxed) || !g_hd_movies) return 0;
    data &= 0x7FFFFFFFu;
    std::lock_guard l(g_m);
    if (!g_film || g_film->dead) return 0;
    for (const Slot& s : g_slots)
        if (s.data == data) return s.id;
    return 0;
}

bool Take(uint64_t id, std::vector<uint8_t>& px, uint32_t& width, uint32_t& height) {
    std::lock_guard l(g_m);
    Film* f = g_film.get();
    if (!f || f->dead || f->id != uint32_t(id >> 32)) return false;
    const uint32_t n = uint32_t(id);
    bool got = false, freed = false;
    while (!f->ready.empty() && f->ready.front().n <= n) {
        got = f->ready.front().n == n;
        px.swap(f->ready.front().px);
        if (f->ready.front().px.capacity() && f->spare.size() < 3) f->spare.push_back(std::move(f->ready.front().px));
        f->ready.pop_front();
        freed = true;
    }
    if (freed) f->work.notify_all();
    width = f->width;
    height = f->height;
    return got && px.size() == size_t(width) * height * 4;
}

void Drawn(bool hd) {
    std::lock_guard l(g_m);
    if (g_film) (hd ? g_film->hd : g_film->disc)++;
}

}  // namespace gpu::filmhd
