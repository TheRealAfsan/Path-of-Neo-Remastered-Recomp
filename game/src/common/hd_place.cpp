// UWP PORT: see hd_place.h. hd_place.txt beside the settings holds "textures usb" / "movies usb" for what is on a USB drive; the
// drive is found by its folder, so its letter may change.
//   PON_HD_USB=<folder>   tests on a PC: stands for the folder on the USB drive
#include "common/hd_place.h"

#ifdef PON_UWP
#include <fileapifromapp.h>
#endif

#include <atomic>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <string>

#include "app/app.h"
#include "core/log.h"

namespace hd_place {
namespace {
constexpr int kPacks = 2;
constexpr const char* kName[kPacks] = {"textures", "movies"};
constexpr const wchar_t* kFolder[kPacks] = {L"textures\\replacement", L"hd_movies"};
std::mutex g_mu;
bool g_usb[kPacks] = {};
fs::path g_at[kPacks];  // the USB folder, empty: not found
std::atomic<uint32_t> g_version{1};

fs::path Note() { return Inside() / "hd_place.txt"; }
}  // namespace

fs::path Inside() {
    const char* v = std::getenv("PON_HD_PACK_ROOT");
    return v && *v ? app::ExeDir() / v : app::ExeDir();
}

std::vector<fs::path> UsbFolders() {
    std::vector<fs::path> out;
    if (const char* v = std::getenv("PON_HD_USB"); v && *v) out.push_back(v);
#ifdef PON_UWP
    const wchar_t own = towupper(app::ExeDir().c_str()[0]);
    auto add = [&](wchar_t d) {
        d = towupper(d);
        if (d < L'D' || d > L'Z' || d == own) return;
        const fs::path root = std::wstring(1, d) + L":\\";
        for (const fs::path& p : out)
            if (towupper(p.c_str()[0]) == d) return;
        if (Exists(root)) out.push_back(root / L"Path of Neo HD");
    };
    std::ifstream f(app::ExeDir() / "game_path.txt");  // the drive with the game's disc image is there whenever the game runs
    std::string line;
    if (std::getline(f, line) && line.size() > 2 && line[1] == ':') add(wchar_t(line[0]));
    for (wchar_t d = L'D'; d <= L'Z'; d++) add(d);
#endif
    return out;
}

void Load() {
    std::lock_guard l(g_mu);
    std::ifstream f(Note());
    for (std::string line; std::getline(f, line);)
        for (int k = 0; k < kPacks; k++)
            if (line.rfind(std::string(kName[k]) + " usb", 0) == 0) g_usb[k] = true;
    if (!g_usb[0] && !g_usb[1]) return;
    const auto folders = UsbFolders();
    for (int k = 0; k < kPacks; k++) {
        if (!g_usb[k]) continue;
        for (const fs::path& p : folders)
            if (Exists(p / kFolder[k])) { g_at[k] = p; break; }
        LOGR("hd place: %s: %s", kName[k], g_at[k].empty() ? "the USB drive is not there" : g_at[k].string().c_str());
    }
}

fs::path Root(int pack) {
    std::lock_guard l(g_mu);
    return g_usb[pack] && !g_at[pack].empty() ? g_at[pack] : Inside();
}
bool OnUsb(int pack) {
    std::lock_guard l(g_mu);
    return g_usb[pack];
}
bool Away(int pack) {
    std::lock_guard l(g_mu);
    return g_usb[pack] && g_at[pack].empty();
}
void Set(int pack, const fs::path& usb) {
    std::lock_guard l(g_mu);
    g_usb[pack] = !usb.empty();
    g_at[pack] = usb;
    std::ofstream f(Note(), std::ios::trunc);
    for (int k = 0; k < kPacks; k++)
        if (g_usb[k]) f << kName[k] << " usb\n";
    f.close();
    g_version++;
    LOGR("hd place: %s now in %s", kName[pack], (usb.empty() ? Inside() : usb).string().c_str());
}

bool File::Read(const fs::path& p) {
    Close();
    h = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    return h != INVALID_HANDLE_VALUE;
}
bool File::Write(const fs::path& p, bool keep) {
    Close();
    h = CreateFileW(p.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, keep ? OPEN_ALWAYS : CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    LARGE_INTEGER zero{};
    return h != INVALID_HANDLE_VALUE && (!keep || SetFilePointerEx(h, zero, nullptr, FILE_END));
}
bool File::Put(const void* data, size_t n) {
    DWORD did = 0;
    return WriteFile(h, data, DWORD(n), &did, nullptr) && did == n;
}
size_t File::Get(void* data, size_t n) {
    DWORD did = 0;
    return ReadFile(h, data, DWORD(n), &did, nullptr) ? did : 0;
}

bool Exists(const fs::path& p) {
    WIN32_FILE_ATTRIBUTE_DATA d;
    return GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &d) != 0;
}
bool MakeDirs(const fs::path& p) {
    if (Exists(p)) return true;
    if (p.has_parent_path() && p.parent_path() != p && !Exists(p.parent_path()) && !MakeDirs(p.parent_path())) return false;
    if (CreateDirectoryW(p.c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS) return true;
#ifdef PON_UWP
    if (CreateDirectoryFromAppW(p.c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS) return true;
#endif
    return false;
}
bool Remove(const fs::path& p) {
    if (DeleteFileW(p.c_str())) return true;
#ifdef PON_UWP
    if (DeleteFileFromAppW(p.c_str())) return true;
#endif
    return false;
}
bool Replace(const fs::path& from, const fs::path& to) {
    if (MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING)) return true;
#ifdef PON_UWP
    if (MoveFileFromAppW(from.c_str(), to.c_str())) return true;
    if (Exists(to) && Exists(from) && DeleteFileFromAppW(to.c_str()) && MoveFileFromAppW(from.c_str(), to.c_str())) return true;
#endif
    return false;
}
}  // namespace hd_place

namespace app {
std::filesystem::path HdRoot(int pack) { return hd_place::Root(pack); }
uint32_t HdRootVersion() { return hd_place::g_version; }
}  // namespace app