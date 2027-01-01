// UWP PORT: where the HD packs are: the app's own folder, or "Path of Neo HD" on a USB drive. And the file calls that reach a
// USB drive from an app (the C library's do not). src/common/hd_place.cpp.
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cstdint>
#include <filesystem>
#include <vector>

namespace hd_place {
namespace fs = std::filesystem;
void Load();                         // hd_place.txt, and looks for the drive
fs::path Inside();                   // the app's own folder
fs::path Root(int pack);             // where a pack is now
bool OnUsb(int pack);
bool Away(int pack);                 // it is on a drive that is not there
void Set(int pack, const fs::path& usb);  // empty: the app's own folder
std::vector<fs::path> UsbFolders();  // where the packs could go, the best first

struct File {
    HANDLE h = INVALID_HANDLE_VALUE;
    ~File() { Close(); }
    bool Read(const fs::path& p);
    bool Write(const fs::path& p, bool keep);  // keep: goes on at its end
    bool Put(const void* data, size_t n);
    size_t Get(void* data, size_t n);  // 0 at the end
    void Close() { if (h != INVALID_HANDLE_VALUE) CloseHandle(h), h = INVALID_HANDLE_VALUE; }
};
bool MakeDirs(const fs::path& p);
bool Remove(const fs::path& p);
bool Replace(const fs::path& from, const fs::path& to);  // on one drive
bool Exists(const fs::path& p);
}  // namespace hd_place