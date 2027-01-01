// UWP PORT: a small stand-in for the desktop functions an app may not call. One window, a message queue, one monitor.
// The linker binds the game's imports of these names to the definitions here.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <windows.h>
#include <dbghelp.h>
#include <setupapi.h>
#include <fileapifromapp.h>
#include <shellapi.h>

#include <condition_variable>
#include <cstring>
#include <cwchar>
#include <deque>
#include <mutex>
#include <string>

#include "uwp.h"

namespace {
struct Message {
    MSG msg;
    HANDLE done = nullptr;
    LRESULT* result = nullptr;
};
std::mutex g_lock;
std::condition_variable g_more;
std::deque<Message> g_queue;
WNDPROC g_proc = nullptr;
DWORD g_owner = 0;
LONG_PTR g_style = 0;
bool g_visible = false;
const HWND kWindow = reinterpret_cast<HWND>(uintptr_t(0x4E454F));
const HMONITOR kMonitor = reinterpret_cast<HMONITOR>(uintptr_t(0x5456));

RECT Whole() {
    const uwp::Screen s = uwp::GetScreen();
    return {0, 0, LONG(s.width), LONG(s.height)};
}
void Push(Message m) {
    {
        std::lock_guard<std::mutex> guard(g_lock);
        g_queue.push_back(m);
    }
    g_more.notify_one();
}

template <class F>
F Real(const char* name) {
    static const HMODULE m = [] {
        MEMORY_BASIC_INFORMATION info{};  // kernelbase, whose functions the app's own imports lead to
        VirtualQuery(reinterpret_cast<void*>(&VirtualQuery), &info, sizeof info);
        HMODULE k = GetModuleHandleW(L"kernelbase.dll");
        return k ? k : static_cast<HMODULE>(info.AllocationBase);
    }();
    return reinterpret_cast<F>(reinterpret_cast<void*>(GetProcAddress(m, name)));
}

// files outside the app's own folders (a USB drive) go through the broker
bool Refused() {
    const DWORD e = GetLastError();
    return e == ERROR_ACCESS_DENIED || e == ERROR_PATH_NOT_FOUND || e == ERROR_FILE_NOT_FOUND || e == ERROR_NOT_READY;
}
bool OnDrive(const wchar_t* p) { return p && p[0] && p[1] == L':' && std::wcsncmp(p, uwp::LocalState().c_str(), 3) != 0; }

HANDLE WINAPI MyCreateFileW(LPCWSTR path, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD how, DWORD flags, HANDLE like) {
    static const auto real = Real<decltype(&CreateFileW)>("CreateFileW");
    HANDLE h = real(path, access, share, sa, how, flags, like);
    if (h == INVALID_HANDLE_VALUE && Refused() && OnDrive(path)) h = CreateFileFromAppW(path, access, share, sa, how, flags, like);
    return h;
}
BOOL WINAPI MyGetFileAttributesExW(LPCWSTR path, GET_FILEEX_INFO_LEVELS level, LPVOID out) {
    static const auto real = Real<decltype(&GetFileAttributesExW)>("GetFileAttributesExW");
    if (real(path, level, out)) return TRUE;
    return Refused() && OnDrive(path) && GetFileAttributesExFromAppW(path, level, out);
}
HANDLE WINAPI MyFindFirstFileExW(LPCWSTR path, FINDEX_INFO_LEVELS level, LPVOID out, FINDEX_SEARCH_OPS op, LPVOID filter, DWORD flags) {
    static const auto real = Real<decltype(&FindFirstFileExW)>("FindFirstFileExW");
    HANDLE h = real(path, level, out, op, filter, flags);
    if (h == INVALID_HANDLE_VALUE && Refused() && OnDrive(path)) h = FindFirstFileExFromAppW(path, level, out, op, filter, flags);
    return h;
}
}  // namespace

// these exist in the app libraries too: the import slots themselves are defined, which wins over a library
extern "C" {
extern decltype(&CreateFileW) const imp_CreateFileW __asm__("__imp_CreateFileW");
decltype(&CreateFileW) const imp_CreateFileW = MyCreateFileW;
extern decltype(&GetFileAttributesExW) const imp_GetFileAttributesExW __asm__("__imp_GetFileAttributesExW");
decltype(&GetFileAttributesExW) const imp_GetFileAttributesExW = MyGetFileAttributesExW;
extern decltype(&FindFirstFileExW) const imp_FindFirstFileExW __asm__("__imp_FindFirstFileExW");
decltype(&FindFirstFileExW) const imp_FindFirstFileExW = MyFindFirstFileExW;

// --- the window and its queue
ATOM WINAPI RegisterClassExW(const WNDCLASSEXW* c) {
    g_proc = c->lpfnWndProc;
    return 1;
}
HWND WINAPI CreateWindowExW(DWORD, LPCWSTR, LPCWSTR, DWORD style, int, int, int, int, HWND, HMENU, HINSTANCE, LPVOID) {
    g_owner = GetCurrentThreadId();
    g_style = LONG_PTR(style);
    return kWindow;
}
BOOL WINAPI DestroyWindow(HWND h) {
    if (g_proc) g_proc(h, WM_DESTROY, 0, 0);
    return TRUE;
}
LRESULT WINAPI DefWindowProcW(HWND, UINT, WPARAM, LPARAM) { return 0; }
BOOL WINAPI GetMessageW(LPMSG out, HWND, UINT, UINT) {
    for (;;) {
        Message m;
        {
            std::unique_lock<std::mutex> guard(g_lock);
            g_more.wait(guard, [] { return !g_queue.empty(); });
            m = g_queue.front();
            g_queue.pop_front();
        }
        if (m.done) {  // sent, not posted: answered here
            const LRESULT r = g_proc ? g_proc(m.msg.hwnd, m.msg.message, m.msg.wParam, m.msg.lParam) : 0;
            if (m.result) *m.result = r;
            SetEvent(m.done);
            continue;
        }
        *out = m.msg;
        return m.msg.message != WM_QUIT;
    }
}
BOOL WINAPI TranslateMessage(const MSG*) { return FALSE; }
LRESULT WINAPI DispatchMessageW(const MSG* m) { return g_proc ? g_proc(m->hwnd, m->message, m->wParam, m->lParam) : 0; }
BOOL WINAPI PostMessageW(HWND h, UINT msg, WPARAM w, LPARAM l) {
    Push({MSG{h, msg, w, l, GetTickCount(), {}}});
    return TRUE;
}
void WINAPI PostQuitMessage(int code) { Push({MSG{nullptr, WM_QUIT, WPARAM(code), 0, 0, {}}}); }
LRESULT WINAPI SendMessageW(HWND h, UINT msg, WPARAM w, LPARAM l) {
    if (GetCurrentThreadId() == g_owner) return g_proc ? g_proc(h, msg, w, l) : 0;
    LRESULT r = 0;
    HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    Push({MSG{h, msg, w, l, 0, {}}, done, &r});
    WaitForSingleObject(done, INFINITE);
    CloseHandle(done);
    return r;
}
LRESULT WINAPI SendMessageTimeoutW(HWND, UINT, WPARAM, LPARAM, UINT, UINT, PDWORD_PTR r) {  // used for the window title only
    if (r) *r = 0;
    return 1;
}
BOOL WINAPI ShowWindow(HWND, int how) {
    const BOOL was = g_visible;
    g_visible = how != SW_HIDE;
    return was;
}
BOOL WINAPI IsWindow(HWND h) { return h == kWindow; }
BOOL WINAPI IsWindowVisible(HWND) { return g_visible; }
BOOL WINAPI IsIconic(HWND) { return FALSE; }
BOOL WINAPI GetClientRect(HWND, LPRECT r) { *r = Whole(); return TRUE; }
BOOL WINAPI GetWindowRect(HWND, LPRECT r) { *r = Whole(); return TRUE; }
BOOL WINAPI SetWindowPos(HWND, HWND, int, int, int, int, UINT) { return TRUE; }
BOOL WINAPI SetWindowTextW(HWND, LPCWSTR) { return TRUE; }
BOOL WINAPI SetForegroundWindow(HWND) { return TRUE; }
BOOL WINAPI AllowSetForegroundWindow(DWORD) { return TRUE; }
HWND WINAPI GetForegroundWindow() { return kWindow; }
HWND WINAPI GetWindow(HWND, UINT) { return nullptr; }
BOOL WINAPI EnumWindows(WNDENUMPROC, LPARAM) { return TRUE; }
DWORD WINAPI GetWindowThreadProcessId(HWND, LPDWORD pid) {
    if (pid) *pid = GetCurrentProcessId();
    return g_owner;
}
LONG_PTR WINAPI GetWindowLongPtrW(HWND, int i) { return i == GWL_STYLE ? g_style : 0; }
LONG_PTR WINAPI SetWindowLongPtrW(HWND, int i, LONG_PTR v) {
    const LONG_PTR was = i == GWL_STYLE ? g_style : 0;
    if (i == GWL_STYLE) g_style = v;
    return was;
}
BOOL WINAPI AdjustWindowRect(LPRECT, DWORD, BOOL) { return TRUE; }
int WINAPI MapWindowPoints(HWND, HWND, LPPOINT, UINT) { return 0; }
BOOL WINAPI FlashWindow(HWND, BOOL) { return FALSE; }
int WINAPI MessageBoxW(HWND, LPCWSTR text, LPCWSTR title, UINT type) {
    uwp::ShowMessage(title, text);
    const UINT buttons = type & MB_TYPEMASK;
    return buttons == MB_YESNO || buttons == MB_YESNOCANCEL ? IDNO : buttons == MB_OKCANCEL ? IDCANCEL : IDOK;
}
HICON WINAPI LoadIconW(HINSTANCE, LPCWSTR) { return nullptr; }
HCURSOR WINAPI LoadCursorW(HINSTANCE, LPCWSTR) { return nullptr; }
HGDIOBJ WINAPI GetStockObject(int) { return nullptr; }
BOOL WINAPI SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT) { return TRUE; }

// --- the TV
HMONITOR WINAPI MonitorFromWindow(HWND, DWORD) { return kMonitor; }
BOOL WINAPI MyGetMonitorInfoW(HMONITOR, LPMONITORINFO i) {
    i->rcMonitor = i->rcWork = Whole();
    i->dwFlags = MONITORINFOF_PRIMARY;
    if (i->cbSize >= sizeof(MONITORINFOEXW)) wcscpy_s(reinterpret_cast<MONITORINFOEXW*>(i)->szDevice, L"TV");
    return TRUE;
}
BOOL WINAPI EnumDisplaySettingsW(LPCWSTR, DWORD, DEVMODEW* m) {
    const uwp::Screen s = uwp::GetScreen();
    m->dmPelsWidth = s.width;
    m->dmPelsHeight = s.height;
    m->dmDisplayFrequency = s.hz;
    m->dmBitsPerPel = 32;
    return TRUE;
}
extern decltype(&GetMonitorInfoW) const imp_GetMonitorInfoW __asm__("__imp_GetMonitorInfoW");
decltype(&GetMonitorInfoW) const imp_GetMonitorInfoW = MyGetMonitorInfoW;
LONG WINAPI ChangeDisplaySettingsExW(LPCWSTR, DEVMODEW*, HWND, DWORD, LPVOID) { return DISP_CHANGE_FAILED; }
LONG WINAPI ChangeDisplaySettingsW(DEVMODEW*, DWORD) { return DISP_CHANGE_FAILED; }
BOOL WINAPI EnumDisplayDevicesA(LPCSTR, DWORD, PDISPLAY_DEVICEA, DWORD) { return FALSE; }
int WINAPI MyGetSystemMetrics(int i) {
    const uwp::Screen s = uwp::GetScreen();
    return i == SM_CXSCREEN ? int(s.width) : i == SM_CYSCREEN ? int(s.height) : 0;
}
extern decltype(&GetSystemMetrics) const imp_GetSystemMetrics __asm__("__imp_GetSystemMetrics");
decltype(&GetSystemMetrics) const imp_GetSystemMetrics = MyGetSystemMetrics;
LONG WINAPI GetDisplayConfigBufferSizes(UINT32, UINT32*, UINT32*) { return ERROR_NOT_SUPPORTED; }
LONG WINAPI QueryDisplayConfig(UINT32, UINT32*, DISPLAYCONFIG_PATH_INFO*, UINT32*, DISPLAYCONFIG_MODE_INFO*, DISPLAYCONFIG_TOPOLOGY_ID*) { return ERROR_NOT_SUPPORTED; }
LONG WINAPI DisplayConfigGetDeviceInfo(DISPLAYCONFIG_DEVICE_INFO_HEADER*) { return ERROR_NOT_SUPPORTED; }

// --- keyboard and mouse: none
SHORT WINAPI GetKeyState(int) { return 0; }
SHORT WINAPI GetAsyncKeyState(int) { return 0; }
BOOL WINAPI ClipCursor(const RECT*) { return TRUE; }
HCURSOR WINAPI SetCursor(HCURSOR) { return nullptr; }
BOOL WINAPI RegisterRawInputDevices(PCRAWINPUTDEVICE, UINT, UINT) { return FALSE; }
UINT WINAPI GetRawInputData(HRAWINPUT, UINT, LPVOID, PUINT, UINT) { return UINT(-1); }
BOOL WINAPI OpenClipboard(HWND) { return FALSE; }
BOOL WINAPI CloseClipboard() { return TRUE; }
BOOL WINAPI EmptyClipboard() { return FALSE; }
HANDLE WINAPI GetClipboardData(UINT) { return nullptr; }
HANDLE WINAPI SetClipboardData(UINT, HANDLE) { return nullptr; }

// --- the rest
HINSTANCE WINAPI ShellExecuteA(HWND, LPCSTR, LPCSTR, LPCSTR, LPCSTR, INT) { return nullptr; }
DWORD WINAPI GetActiveProcessorCount(WORD) {
    SYSTEM_INFO i;
    GetNativeSystemInfo(&i);
    return i.dwNumberOfProcessors;
}
BOOL WINAPI IsBadReadPtr(const VOID* p, UINT_PTR) {
    MEMORY_BASIC_INFORMATION i{};
    return !VirtualQuery(p, &i, sizeof i) || i.State != MEM_COMMIT || (i.Protect & (PAGE_NOACCESS | PAGE_GUARD));
}
HDEVINFO WINAPI SetupDiGetClassDevsW(const GUID*, PCWSTR, HWND, DWORD) { return INVALID_HANDLE_VALUE; }
BOOL WINAPI SetupDiEnumDeviceInterfaces(HDEVINFO, PSP_DEVINFO_DATA, const GUID*, DWORD, PSP_DEVICE_INTERFACE_DATA) { return FALSE; }
BOOL WINAPI SetupDiGetDeviceInterfaceDetailW(HDEVINFO, PSP_DEVICE_INTERFACE_DATA, PSP_DEVICE_INTERFACE_DETAIL_DATA_W, DWORD, PDWORD, PSP_DEVINFO_DATA) { return FALSE; }
BOOL WINAPI SetupDiDestroyDeviceInfoList(HDEVINFO) { return TRUE; }
BOOL WINAPI SymInitialize(HANDLE, PCSTR, BOOL) { return FALSE; }
BOOL WINAPI SymInitializeW(HANDLE, PCWSTR, BOOL) { return FALSE; }
BOOL WINAPI SymFromAddr(HANDLE, DWORD64, PDWORD64, PSYMBOL_INFO) { return FALSE; }
BOOL WINAPI SymGetModuleInfo64(HANDLE, DWORD64, PIMAGEHLP_MODULE64) { return FALSE; }
BOOL WINAPI SymRefreshModuleList(HANDLE) { return FALSE; }
DWORD WINAPI SymSetOptions(DWORD o) { return o; }
BOOL WINAPI MiniDumpWriteDump(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE, PMINIDUMP_EXCEPTION_INFORMATION, PMINIDUMP_USER_STREAM_INFORMATION, PMINIDUMP_CALLBACK_INFORMATION) { return FALSE; }
}
