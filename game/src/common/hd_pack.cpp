// UWP PORT: see hd_pack.h.
// The packs are plain zips whose files are stored, not compressed. So the list at a zip's end says where every file's bytes
// are, and only what is missing is asked for (HTTP Range). A file is written to hd_download\<name>.part, checked (CRC-32)
// and then moved to its place, so a half file is never used and a stopped download goes on where it was.
//   PON_HD_PACK_URL=<address>/   tests: another place with the same file names
//   PON_HD_PACK_ROOT=<folder>    tests: another folder than the game's
//   PON_HD_PACK_START=0|1|2      tests: start the textures, the films or both at once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <winrt/base.h>
// clang looks this name up when the headers' templates are read, before they declare it
namespace winrt::Windows::Foundation {
enum class AsyncStatus : int32_t;
}
namespace winrt::impl {
template <typename Async>
Windows::Foundation::AsyncStatus wait_for(Async const& async, Windows::Foundation::TimeSpan const& timeout);
}
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Storage.h>
#include <winrt/Windows.Storage.FileProperties.h>
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/Windows.Web.Http.h>
#include <winrt/Windows.Web.Http.Filters.h>
#include <winrt/Windows.Web.Http.Headers.h>

#include "app/app.h"
#include "common/hd_pack.h"
#include "common/hd_place.h"
#include "core/log.h"

#pragma comment(lib, "windowsapp.lib")

namespace gpu::texturedumper { extern std::atomic<bool> g_pack_busy; }  // the pack is not listed while it is written

namespace hd_pack {
namespace {
namespace fs = std::filesystem;
namespace http = winrt::Windows::Web::Http;
namespace streams = winrt::Windows::Storage::Streams;
using winrt::Windows::Foundation::AsyncStatus;

constexpr const char* kHome = "https://github.com/TheRealAfsan/Path-of-Neo-HD-Pack/releases/download/hd-pack-v2/";
struct Info {
    const char* name;
    const char* folder;  // in the zips and in the game's folder
    const char* ext;
    uint32_t files;
    const char* size;
    std::vector<const char*> zips;
};
const Info kInfo[kPacks] = {
    {"HD textures", "textures/replacement/", ".png", 8720, "6.9 GB",
     {"PoN-HD-Textures-part1of4.zip", "PoN-HD-Textures-part2of4.zip", "PoN-HD-Textures-part3of4.zip", "PoN-HD-Textures-part4of4.zip"}},
    {"HD movies", "hd_movies/", ".mp4", 43, "5.1 GB",
     {"PoN-HD-Movies-part1of3.zip", "PoN-HD-Movies-part2of3.zip", "PoN-HD-Movies-part3of3.zip"}},
};

enum State : int { kLooking, kNone, kPart, kWaiting, kRunning, kPausing, kDone, kFailed, kAway };
struct Live {
    std::atomic<int> state{kLooking};
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> done{0}, total{0};
    std::atomic<double> speed{0};  // bytes a second
    std::string error;             // under g_mu
};
Live g_live[kPacks];
std::mutex g_mu;    // error, notice
std::mutex g_work;  // one download at a time
std::string g_notice;
double g_notice_until = 0, g_bar_until = 0;

struct Stopped {};
struct Fatal : std::runtime_error { using std::runtime_error::runtime_error; };  // trying again does not help

double Now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }


void Say(const std::string& s) {
    std::lock_guard l(g_mu);
    g_notice = s;
    g_notice_until = Now() + 10;
}

uint32_t Crc(uint32_t crc, const uint8_t* p, size_t n) {
    static const auto table = [] {
        std::array<std::array<uint32_t, 256>, 8> t{};
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            t[0][i] = c;
        }
        for (uint32_t i = 0; i < 256; i++)
            for (int k = 1; k < 8; k++) t[k][i] = (t[k - 1][i] >> 8) ^ t[0][t[k - 1][i] & 255];
        return t;
    }();
    crc = ~crc;
    for (; n >= 8; n -= 8, p += 8) {
        uint32_t a, b;
        std::memcpy(&a, p, 4), std::memcpy(&b, p + 4, 4);
        a ^= crc;
        crc = table[7][a & 255] ^ table[6][(a >> 8) & 255] ^ table[5][(a >> 16) & 255] ^ table[4][a >> 24] ^
              table[3][b & 255] ^ table[2][(b >> 8) & 255] ^ table[1][(b >> 16) & 255] ^ table[0][b >> 24];
    }
    for (; n; n--) crc = (crc >> 8) ^ table[0][(crc ^ *p++) & 255];
    return ~crc;
}

// ---- the network ----------------------------------------------------------------------------------------------------
template <class Op>
auto Wait(Op op) {
    std::shared_ptr<void> done(CreateEventW(nullptr, TRUE, FALSE, nullptr), CloseHandle);  // the handler may outlive a timeout
    op.Completed([done](auto&&, auto&&) { SetEvent(done.get()); });
    if (WaitForSingleObject(done.get(), 30000) != WAIT_OBJECT_0) {
        op.Cancel();
        throw std::runtime_error("no answer for 30 seconds");
    }
    return op.GetResults();
}
struct Web {
    http::HttpClient client{nullptr};
    std::string base;
    Web() {
        http::Filters::HttpBaseProtocolFilter filter;
        filter.CacheControl().ReadBehavior(http::Filters::HttpCacheReadBehavior::NoCache);
        filter.CacheControl().WriteBehavior(http::Filters::HttpCacheWriteBehavior::NoCache);  // gigabytes: not into the cache
        filter.AllowUI(false);
        client = http::HttpClient(filter);
        const char* v = std::getenv("PON_HD_PACK_URL");
        base = v && *v ? v : kHome;
    }
    // bytes from..to (to included) of a file; use(data, size) gets them as they come; returns the whole file's length
    template <class Use>
    uint64_t Get(const char* file, uint64_t from, uint64_t to, Use use) {
        http::HttpRequestMessage ask(http::HttpMethod::Get(), winrt::Windows::Foundation::Uri(winrt::to_hstring(base + file)));
        ask.Headers().TryAppendWithoutValidation(L"Range", winrt::to_hstring("bytes=" + std::to_string(from) + "-" + std::to_string(to)));
        ask.Headers().TryAppendWithoutValidation(L"User-Agent", L"PathOfNeoRemastered/1");
        auto answer = Wait(client.SendRequestAsync(ask, http::HttpCompletionOption::ResponseHeadersRead));
        const int code = int(answer.StatusCode());
        if (code == 404 || code == 410) throw Fatal("The download page has moved.");
        if (code != 206) throw std::runtime_error("answer " + std::to_string(code));
        const auto range = answer.Content().Headers().ContentRange();
        if (!range || !range.FirstBytePosition() || range.FirstBytePosition().Value() != from || !range.Length())
            throw std::runtime_error("another part than asked for");
        const uint64_t length = range.Length().Value();
        auto in = Wait(answer.Content().ReadAsInputStreamAsync());
        constexpr uint32_t kChunk = 1 << 20;
        streams::Buffer buffer(kChunk);
        uint64_t left = std::min(to, length - 1) - from + 1;
        while (left) {
            auto got = Wait(in.ReadAsync(buffer, uint32_t(std::min<uint64_t>(kChunk, left)), streams::InputStreamOptions::Partial));
            const uint32_t n = got.Length();
            if (!n) throw std::runtime_error("the connection ended early");
            use(got.data(), size_t(n));
            left -= std::min<uint64_t>(left, n);
        }
        return length;
    }
};

// ---- the zip's list -------------------------------------------------------------------------------------------------
struct Entry {
    std::string name;  // without the folder
    uint64_t at = 0;   // its first byte in the zip
    uint64_t size = 0;
    uint32_t crc = 0;
    bool have = false;
};

uint32_t U16(const uint8_t* p) { return p[0] | p[1] << 8; }
uint32_t U32(const uint8_t* p) { return U16(p) | U16(p + 2) << 16; }

std::vector<Entry> List(Web& web, const Info& info, const char* zip) {
    const uint64_t length = web.Get(zip, 0, 0, [](const uint8_t*, size_t) {});
    std::vector<uint8_t> end;
    auto fetch = [&](uint64_t from) {
        end.clear();
        web.Get(zip, from, length - 1, [&](const uint8_t* p, size_t n) { end.insert(end.end(), p, p + n); });
    };
    uint64_t start = length > (1u << 20) ? length - (1u << 20) : 0;
    fetch(start);
    auto bad = [&]() -> Fatal { return Fatal("The download is not in the expected form."); };
    auto find_end = [&]() -> const uint8_t* {
        for (size_t i = end.size() >= 22 ? end.size() - 22 : 0;; i--) {
            if (end.size() >= 22 && U32(&end[i]) == 0x06054b50) return &end[i];
            if (!i) return nullptr;
        }
    };
    const uint8_t* e = find_end();
    if (!e) throw bad();
    const uint32_t count = U16(e + 10), dir_size = U32(e + 12), dir_at = U32(e + 16);
    if (count == 0xFFFF || dir_at == 0xFFFFFFFFu || uint64_t(dir_at) + dir_size > length) throw bad();
    if (dir_at < start) start = dir_at, fetch(start);

    struct Raw { uint64_t header; Entry e; };
    std::vector<Raw> raw;
    const uint8_t *p = end.data() + (dir_at - start), *stop = p + dir_size;
    for (uint32_t i = 0; i < count; i++) {
        if (stop - p < 46 || U32(p) != 0x02014b50) throw bad();
        const uint32_t flags = U16(p + 8), method = U16(p + 10), packed = U32(p + 20), size = U32(p + 24), n = U16(p + 28);
        const uint32_t skip = 46 + n + U16(p + 30) + U16(p + 32);
        if (uint64_t(stop - p) < skip) throw bad();
        const std::string full(reinterpret_cast<const char*>(p + 46), n);
        Raw r{U32(p + 42), {}};
        // every entry counts for the offsets; only files of this pack's own folder and kind are taken
        const size_t f = std::strlen(info.folder), x = std::strlen(info.ext);
        if (full.size() > f + x && !full.compare(0, f, info.folder) && !full.compare(full.size() - x, x, info.ext) &&
            full.find_first_of("/\\:*?\"<>|", f) == std::string::npos) {
            if (method || (flags & 9) || packed != size) throw bad();
            r.e.name = full.substr(f);
        }
        r.e.size = packed, r.e.crc = U32(p + 16);
        raw.push_back(std::move(r));
        p += skip;
    }
    std::sort(raw.begin(), raw.end(), [](const Raw& a, const Raw& b) { return a.header < b.header; });
    std::vector<Entry> out;
    for (size_t i = 0; i < raw.size(); i++) {
        const uint64_t next = i + 1 < raw.size() ? raw[i + 1].header : dir_at;
        if (next < raw[i].header + 30 + raw[i].e.size) throw bad();
        raw[i].e.at = next - raw[i].e.size;  // stored right before the next one
        if (!raw[i].e.name.empty()) out.push_back(std::move(raw[i].e));
    }
    return out;
}

std::map<std::string, uint64_t> Files(const fs::path& dir) {
    std::map<std::string, uint64_t> have;
    WIN32_FIND_DATAW d;
    HANDLE h = FindFirstFileExW((dir / L"*").c_str(), FindExInfoBasic, &d, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) return have;
    do {
        if (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        have[winrt::to_string(d.cFileName)] = uint64_t(d.nFileSizeHigh) << 32 | d.nFileSizeLow;
    } while (FindNextFileW(h, &d));
    FindClose(h);
    return have;
}

// ---- one file being written -----------------------------------------------------------------------------------------
struct Out {
    hd_place::File f;
    fs::path part;
    uint64_t size = 0;
    uint32_t crc = 0;
    void Close() { f.Close(); }
    void Write(const uint8_t* p, size_t n) {
        if (!f.Put(p, n)) throw Fatal("Could not save the files. Is there enough free space?");
        crc = Crc(crc, p, n), size += n;
    }
    // what an earlier try left is kept
    void Open(const fs::path& path, uint64_t whole) {
        Close();
        part = path, size = 0, crc = 0;
        if (hd_place::File old; old.Read(path)) {
            std::vector<uint8_t> b(1 << 20);
            for (size_t n; (n = old.Get(b.data(), b.size())) > 0;) crc = Crc(crc, b.data(), n), size += n;
        }
        const bool keep = size <= whole;
        if (!keep) size = 0, crc = 0;
        if (!f.Write(path, keep)) throw Fatal("Could not save the files.");
    }
};

// free bytes at a folder; false: not known
bool Free(const fs::path& p, uint64_t& bytes) {
    ULARGE_INTEGER n{};
    if (GetDiskFreeSpaceExW(p.c_str(), &n, nullptr, nullptr)) return bytes = n.QuadPart, true;
    try {  // a USB drive, for an app
        auto folder = Wait(winrt::Windows::Storage::StorageFolder::GetFolderFromPathAsync(p.root_path().c_str()));
        auto found = Wait(folder.Properties().RetrievePropertiesAsync(winrt::single_threaded_vector<winrt::hstring>({L"System.FreeSpace"})));
        if (auto v = found.TryLookup(L"System.FreeSpace")) return bytes = winrt::unbox_value<uint64_t>(v), true;
    } catch (...) {
    }
    return false;
}
struct Job {
    Live& live;
    const Info& info;
    Web web;
    fs::path to, tmp;
    double at = Now();
    uint64_t since = 0;

    void Count(uint64_t n) {
        live.done += n, since += n;
        const double t = Now();
        if (t - at >= 1.0) {
            const double now = double(since) / (t - at), was = live.speed;
            live.speed = was > 0 ? was * 0.8 + now * 0.2 : now;
            at = t, since = 0;
        }
    }
    void Finish(Out& out, Entry& e) {
        out.Close();
        if (out.size != e.size || out.crc != e.crc) {
            hd_place::Remove(out.part);
            live.done -= std::min<uint64_t>(live.done, out.size);
            throw std::runtime_error(e.name + " came damaged");
        }
        if (!hd_place::Replace(out.part, to / winrt::to_hstring(e.name).c_str()))
            throw Fatal("Could not save the files.");
        e.have = true;
    }
    // list[a..b) are all missing: one request for them, the first one from where it stopped
    void Run(const char* zip, std::vector<Entry>& list, size_t a, size_t b) {
        Out out;
        auto part = [&](const Entry& e) { return tmp / (winrt::to_hstring(e.name) + L".part").c_str(); };
        out.Open(part(list[a]), list[a].size);
        size_t i = a;
        auto close_full = [&] {
            while (i < b && out.size == list[i].size) {
                Finish(out, list[i]);
                if (++i < b) out.Open(part(list[i]), 0);  // never a rest: those come from their own request
            }
        };
        close_full();
        if (i == b) return;
        uint64_t pos = list[i].at + out.size;
        web.Get(zip, pos, list[b - 1].at + list[b - 1].size - 1, [&](const uint8_t* p, size_t n) {
            while (n && i < b) {
                const uint64_t want = list[i].at + out.size;
                if (pos < want) {  // the header between two files
                    const size_t skip = size_t(std::min<uint64_t>(want - pos, n));
                    pos += skip, p += skip, n -= skip;
                    continue;
                }
                const size_t take = size_t(std::min<uint64_t>(list[i].size - out.size, n));
                out.Write(p, take);
                Count(take);
                pos += take, p += take, n -= take;
                close_full();
            }
            if (live.stop) throw Stopped{};
        });
        if (i != b) throw std::runtime_error("the connection ended early");
    }
    void All() {
        if (!hd_place::MakeDirs(to) || !hd_place::MakeDirs(tmp)) throw Fatal("Could not save the files.");
        std::vector<std::vector<Entry>> lists;
        for (const char* zip : info.zips) {
            lists.push_back(List(web, info, zip));
            if (live.stop) throw Stopped{};
        }
        const auto have = Files(to), parts = Files(tmp);
        uint64_t total = 0, done = 0;
        for (auto& list : lists)
            for (Entry& e : list) {
                total += e.size;
                const auto h = have.find(e.name), p = parts.find(e.name + ".part");
                e.have = h != have.end() && h->second == e.size;
                if (e.have) done += e.size;
                else if (p != parts.end() && p->second <= e.size) done += p->second;
            }
        live.total = total, live.done = done, live.speed = 0;
        uint64_t free = 0;
        if (Free(to, free) && free < total - done + (512ull << 20)) {
            char s[96];
            std::snprintf(s, sizeof s, "Not enough free space: %.1f GB more is needed.", double(total - done + (512ull << 20) - free) / (1 << 30) + 0.05);
            throw Fatal(s);
        }
        LOGR("hd pack: %s: %.0f of %.0f MB there", info.name, double(done) / 1e6, double(total) / 1e6);
        at = Now(), since = 0;
        for (size_t z = 0; z < lists.size(); z++) {
            auto& list = lists[z];
            for (size_t a = 0; a < list.size();) {
                if (list[a].have) { a++; continue; }
                size_t b = a + 1;
                while (b < list.size() && !list[b].have && !parts.count(list[b].name + ".part")) b++;
                Run(info.zips[z], list, a, b);
                a = b;
            }
        }
    }
};

void Work(int pack) {
    Live& live = g_live[pack];
    const Info& info = kInfo[pack];
    std::unique_lock turn(g_work);
    winrt::init_apartment();
    std::string error;
    bool stopped = live.stop;
    if (!stopped) live.state = kRunning;
    if (pack == kTextures) gpu::texturedumper::g_pack_busy = true;
    uint64_t last = ~0ull;
    for (int tries = 0; !stopped;) {
        try {
            const fs::path root = hd_place::Root(pack);
            Job job{live, info, {}, root / fs::path(info.folder), root / "hd_download"};
            job.All();
            error.clear();
            break;
        } catch (const Stopped&) {
            stopped = true;
            break;
        } catch (const Fatal& e) {
            error = e.what();
            LOGE("hd pack: %s: %s", info.name, e.what());
            break;
        } catch (const std::exception& e) {
            error = e.what();
        } catch (const winrt::hresult_error& e) {
            char s[32];
            std::snprintf(s, sizeof s, "%08X", unsigned(e.code()));
            error = s;
        }
        // the net went away, or the console slept: again from where it was, for as long as it gets on
        tries = live.done == last ? tries + 1 : 0;
        last = live.done;
        live.speed = 0;
        LOGW("hd pack: %s: %s, again (%d)", info.name, error.c_str(), tries);
        if (tries >= 6) {
            error = "The internet connection stopped.";
            break;
        }
        for (int i = 0; i < 10 + tries * 10 && !live.stop; i++) std::this_thread::sleep_for(std::chrono::milliseconds(200));
        stopped = live.stop;
    }
    if (pack == kTextures) gpu::texturedumper::g_pack_busy = false;
    live.speed = 0;
    {
        std::lock_guard l(g_mu);
        live.error = error;
    }
    live.state = stopped ? kPart : error.empty() ? kDone : kFailed;
    LOGR("hd pack: %s: %s", info.name, stopped ? "paused" : error.empty() ? "complete" : error.c_str());
    if (!stopped) Say(error.empty() ? std::string(info.name) + " are ready." : std::string(info.name) + ": " + error);
    winrt::uninit_apartment();
}

// ---- moving the packs between the app's folder and a USB drive ------------------------------------------------------
// Everything is copied and read back first. Only then the game is pointed to the new place and the old copy goes.
Live g_move;
std::atomic<int> g_phase{0};  // 0 copying, 1 checking

struct Moving {
    fs::path from, to;
    uint64_t size;
    uint32_t crc;
};

void MovePacks(const fs::path& usb, const std::vector<int>& packs) {
    Live& live = g_move;
    std::vector<std::vector<Moving>> all;
    uint64_t total = 0, more = 0;
    for (int k : packs) {
        const fs::path from = hd_place::Root(k), to = usb.empty() ? hd_place::Inside() : usb;
        std::vector<Moving> list;
        for (const std::string& folder : {std::string(kInfo[k].folder), std::string("hd_download/")}) {
            const std::string ext = std::string(kInfo[k].ext) + (folder == "hd_download/" ? ".part" : "");
            const fs::path f = from / fs::path(folder), t = to / fs::path(folder);
            if (!hd_place::MakeDirs(t)) throw Fatal(usb.empty() ? "Could not write to the Xbox." : "Could not write to the USB drive.");
            const auto there = Files(t);
            for (const auto& [name, size] : Files(f)) {
                if (name.size() <= ext.size() || name.compare(name.size() - ext.size(), ext.size(), ext)) continue;
                const fs::path file = winrt::to_hstring(name).c_str();
                list.push_back({f / file, t / file, size, 0});
                total += size * 2;
                const auto h = there.find(name);
                if (h == there.end() || h->second != size) more += size;
            }
        }
        all.push_back(std::move(list));
    }
    live.total = total, live.done = 0, live.speed = 0;
    uint64_t free = 0;
    const bool known = Free(usb.empty() ? hd_place::Inside() : usb, free);
    LOGR("hd move: %.0f MB to copy, %s", double(more) / 1e6, known ? (std::to_string(free / 1000000) + " MB free").c_str() : "free space not known");
    if (known && free < more + (512ull << 20)) {
        char s[96];
        std::snprintf(s, sizeof s, "Not enough free space: %.1f GB more is needed.", double(more + (512ull << 20) - free) / (1 << 30) + 0.05);
        throw Fatal(s);
    }
    double at = Now();
    uint64_t since = 0;
    auto count = [&](uint64_t n) {
        live.done += n, since += n;
        if (const double t = Now(); t - at >= 1.0) {
            const double now = double(since) / (t - at), was = live.speed;
            live.speed = was > 0 ? was * 0.8 + now * 0.2 : now;
            at = t, since = 0;
        }
        if (live.stop) throw Stopped{};
    };
    std::vector<uint8_t> b(1 << 20);
    auto read = [&](const fs::path& p, uint64_t size, auto use) {
        hd_place::File f;
        if (!f.Read(p)) throw std::runtime_error("cannot read " + p.filename().string());
        uint32_t crc = 0;
        uint64_t sum = 0;
        for (size_t n; (n = f.Get(b.data(), b.size())) > 0;) crc = Crc(crc, b.data(), n), sum += n, use(n), count(n);
        if (sum != size) throw std::runtime_error("cut short: " + p.filename().string());
        return crc;
    };
    for (size_t i = 0; i < packs.size(); i++) {
        g_phase = 0;
        for (Moving& m : all[i]) {
            WIN32_FILE_ATTRIBUTE_DATA d;
            if (GetFileAttributesExW(m.to.c_str(), GetFileExInfoStandard, &d) && (uint64_t(d.nFileSizeHigh) << 32 | d.nFileSizeLow) == m.size) {
                m.crc = read(m.from, m.size, [](size_t) {});  // from an earlier try
                continue;
            }
            fs::path part = m.to;
            part += L".new";
            hd_place::File out;
            if (!out.Write(part, false)) throw Fatal("Could not save the files.");
            m.crc = read(m.from, m.size, [&](size_t n) {
                if (!out.Put(b.data(), n)) throw Fatal("Could not save the files. Is there enough free space?");
            });
            out.Close();
            if (!hd_place::Replace(part, m.to)) throw Fatal("Could not save the files.");
        }
        g_phase = 1;
        for (const Moving& m : all[i])
            if (read(m.to, m.size, [](size_t) {}) != m.crc) {
                hd_place::Remove(m.to);
                throw std::runtime_error("bad copy: " + m.to.filename().string());
            }
        hd_place::Set(packs[i], usb);
        std::this_thread::sleep_for(std::chrono::seconds(4));  // the game lists the new place
        size_t left = 0;
        for (const Moving& m : all[i]) left += !hd_place::Remove(m.from);
        LOGR("hd move: %s: %zu files moved and checked, %zu old ones could not be removed", kInfo[packs[i]].name, all[i].size(), left);
    }
}

void MoveWork() {
    Live& live = g_move;
    std::unique_lock turn(g_work);
    winrt::init_apartment();
    std::string error;
    bool stopped = live.stop;
    if (!stopped) {
        live.state = kRunning;
        // both to where the first one is not
        const bool to_usb = !hd_place::OnUsb(kTextures) || !hd_place::OnUsb(kMovies);
        std::vector<int> packs;
        for (int k = 0; k < kPacks; k++)
            if (hd_place::OnUsb(k) != to_usb && !hd_place::Away(k)) packs.push_back(k);
        std::vector<fs::path> places{fs::path()};
        if (to_usb) {
            places = hd_place::UsbFolders();
            if (places.empty()) error = "No USB drive found.";
        }
        for (const fs::path& usb : places) {
            for (int tries = 0; tries < 3; tries++) {
                error.clear();
                try {
                    MovePacks(usb, packs);
                } catch (const Stopped&) {
                    stopped = true;
                } catch (const Fatal& e) {
                    error = e.what();
                    break;  // the next drive
                } catch (const std::exception& e) {
                    error = e.what();
                    LOGE("hd move: %s", e.what());
                    continue;
                }
                break;
            }
            if (error.empty() || stopped) break;
            LOGE("hd move: %s: %s", usb.string().c_str(), error.c_str());
        }
    }
    live.speed = 0;
    {
        std::lock_guard l(g_mu);
        live.error = error;
    }
    live.state = stopped ? kPart : error.empty() ? kNone : kFailed;
    if (!stopped) Say(error.empty() ? std::string("HD files are now on the ") + (hd_place::OnUsb(kTextures) ? "USB drive." : "Xbox.") : "HD files: " + error);
    LOGR("hd move: %s", stopped ? "paused" : error.empty() ? "done" : error.c_str());
    winrt::uninit_apartment();
}
void Start(int pack) {
    Live& live = g_live[pack];
    live.stop = false;
    live.state = kWaiting;
    std::thread(Work, pack).detach();
}

std::string Gb(uint64_t b) {
    char s[32];
    std::snprintf(s, sizeof s, "%.1f", double(b) / (1ull << 30));
    return s;
}
}  // namespace

void Init() {
    hd_place::Load();
    std::thread([] {
        for (int k = 0; k < kPacks; k++) {
            uint32_t n = 0;
            const std::string ext = kInfo[k].ext;
            for (const auto& [name, size] : Files(hd_place::Root(k) / fs::path(kInfo[k].folder)))
                n += size && name.size() > ext.size() && !name.compare(name.size() - ext.size(), ext.size(), ext);
            bool part = n > 0;
            for (const auto& [name, size] : Files(hd_place::Root(k) / "hd_download")) part |= name.find(ext + ".part") != std::string::npos;
            g_live[k].state = n >= kInfo[k].files ? kDone : part ? kPart : kNone;
            if (hd_place::Away(k)) g_live[k].state = kAway;
            LOGR("hd pack: %s: %u of %u files there", kInfo[k].name, n, kInfo[k].files);
        }
        g_move.state = kNone;
        if (hd_place::Away(kTextures) || hd_place::Away(kMovies)) Say("The USB drive with the HD files is not there.");
        else if (!Installed(kTextures) || !Installed(kMovies)) Say("Hold View and Menu for settings and HD downloads.");
        if (const char* v = std::getenv("PON_HD_PACK_START"))
            for (int k = 0; k < kPacks; k++)
                if ((std::atoi(v) == k || std::atoi(v) == 2) && !Installed(k)) Start(k);
    }).detach();
}

void Press(int pack) {
    Live& live = g_live[pack];
    switch (live.state) {
        case kNone: case kPart: case kFailed: Start(pack); break;
        case kWaiting: case kRunning: live.stop = true, live.state = kPausing; break;
        default: break;
    }
}

bool Installed(int pack) { return g_live[pack].state == kDone; }
bool Busy(int pack) {
    const int s = g_live[pack].state;
    return s == kWaiting || s == kRunning || s == kPausing;
}

float Progress(int pack) {
    const Live& l = g_live[pack];
    if (l.state == kDone || !l.total) return -1;
    return float(std::min(1.0, double(l.done) / double(l.total)));
}

std::string Status(int pack) {
    const Live& l = g_live[pack];
    const float p = Progress(pack);
    const std::string pc = p >= 0 ? std::to_string(int(p * 100)) + " %" : "";
    switch (l.state) {
        case kLooking: return "...";
        case kNone: return kInfo[pack].size;
        case kPart: return p >= 0 ? "Paused  " + pc : "Continue";
        case kWaiting: return "Waiting";
        case kRunning: return p >= 0 ? pc : "Starting";
        case kPausing: return "Pausing";
        case kDone: return "Installed";
        case kAway: return "No USB drive";
        default: return "Try again";
    }
}

std::string Help(int pack) {
    Live& l = g_live[pack];
    switch (l.state) {
        case kNone: return std::string("A: download ") + kInfo[pack].size + " from the author's page. You can keep playing.";
        case kPart: return "A: go on from where it stopped.";
        case kWaiting: return "Starts when the other download is finished. A: pause.";
        case kRunning: {
            std::string s = Gb(l.done) + " of " + Gb(l.total) + " GB";
            const double v = l.speed;
            if (!l.total || v <= 0) return "Connecting. A: pause.";
            char t[64];
            const int min = int(double(l.total - std::min<uint64_t>(l.done, l.total)) / v / 60);
            if (min >= 60) std::snprintf(t, sizeof t, ", %.1f MB/s, about %d h %d min left. A: pause.", v / 1e6, min / 60, min % 60);
            else std::snprintf(t, sizeof t, ", %.1f MB/s, about %d min left. A: pause.", v / 1e6, min + 1);
            return s + t;
        }
        case kPausing: return "Stopping. What is there is kept.";
        case kDone: return "Everything is there.";
        case kAway: return "They are on a USB drive that is not plugged in. Plug it in and start the game again.";
        case kFailed: {
            std::lock_guard lock(g_mu);
            return l.error + " A: try again.";
        }
        default: return "Looking at what is there.";
    }
}

void MovePress() {
    switch (g_move.state) {
        case kNone: case kPart: case kFailed:
            if (hd_place::Away(kTextures) || hd_place::Away(kMovies)) return;
            g_move.stop = false;
            g_move.state = kWaiting;
            std::thread(MoveWork).detach();
            break;
        case kWaiting: case kRunning: g_move.stop = true, g_move.state = kPausing; break;
        default: break;
    }
}
float MoveProgress() {
    const int s = g_move.state;
    if (!g_move.total || (s != kRunning && s != kPausing && s != kPart)) return -1;
    return float(std::min(1.0, double(g_move.done) / double(g_move.total)));
}
std::string MoveStatus() {
    const float p = MoveProgress();
    switch (g_move.state) {
        case kLooking: return "...";
        case kWaiting: return "Waiting";
        case kRunning: return p >= 0 ? std::to_string(int(p * 100)) + " %" : "Starting";
        case kPausing: return "Pausing";
        case kPart: return "Paused";
        case kFailed: return "Try again";
        default: {
            const bool t = hd_place::OnUsb(kTextures), m = hd_place::OnUsb(kMovies);
            return t && m ? "USB drive" : t || m ? "Both" : "Xbox";
        }
    }
}
std::string MoveHelp() {
    switch (g_move.state) {
        case kWaiting: return "Starts when the download is finished. A: pause.";
        case kRunning: {
            const double v = g_move.speed;
            if (!g_move.total || v <= 0) return "Looking at the drives.";
            char t[128];
            std::snprintf(t, sizeof t, "%s, %.0f MB/s, about %d min left. Keep the drive plugged in. A: pause.", g_phase ? "Checking the copy" : "Copying", v / 1e6,
                          int(double(g_move.total - std::min<uint64_t>(g_move.done, g_move.total)) / v / 60) + 1);
            return t;
        }
        case kPausing: return "Stopping. What is there is kept.";
        case kPart: return "A: go on moving. Nothing is lost.";
        case kFailed: {
            std::lock_guard l(g_mu);
            return g_move.error + " A: try again.";
        }
        default:
            return hd_place::OnUsb(kTextures) && hd_place::OnUsb(kMovies) ? "A: move them back to the Xbox."
                                                                         : "A: move them to the USB drive, to free space on the Xbox. You can keep playing.";
    }
}

void MenuClosed() {
    std::lock_guard l(g_mu);
    g_bar_until = Now() + 8;
}

std::string Notice(float& bar) {
    bar = -1;
    std::lock_guard l(g_mu);
    if (Now() < g_notice_until) return g_notice;
    if (Now() < g_bar_until && g_move.state == kRunning) {
        bar = std::max(0.0f, float(g_move.total ? double(g_move.done) / double(g_move.total) : 0.0));
        return "Moving HD files  " + std::to_string(int(bar * 100)) + " %";
    }
    if (Now() < g_bar_until)
        for (int k = 0; k < kPacks; k++)
            if (g_live[k].state == kRunning) {
                bar = std::max(0.0f, Progress(k));
                return std::string(kInfo[k].name) + "  " + Status(k);
            }
    return {};
}
}  // namespace hd_pack
