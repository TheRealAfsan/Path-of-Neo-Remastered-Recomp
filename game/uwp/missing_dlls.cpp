// UWP PORT: functions whose DLLs may not be on the console (performance counters, HID, input method, winmm, registry). The import
// slots are defined here, so the app never asks for those DLLs.
#include <windows.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <shellapi.h>
#include <imm.h>
#include <timeapi.h>
extern "C" {
#include <hidsdi.h>
}

#define SLOT(name, ...)                                              \
    extern "C" {                                                     \
    extern decltype(&name) const imp_##name __asm__("__imp_" #name); \
    decltype(&name) const imp_##name = __VA_ARGS__;                  \
    }

extern "C" PDH_STATUS __stdcall PdhOpenQueryW(LPCWSTR, DWORD_PTR, PDH_HQUERY*) { return PDH_NO_DATA; }
extern "C" PDH_STATUS __stdcall PdhAddEnglishCounterW(PDH_HQUERY, LPCWSTR, DWORD_PTR, PDH_HCOUNTER*) { return PDH_NO_DATA; }
extern "C" PDH_STATUS __stdcall PdhCollectQueryData(PDH_HQUERY) { return PDH_NO_DATA; }
extern "C" PDH_STATUS __stdcall PdhGetFormattedCounterArrayW(PDH_HCOUNTER, DWORD, LPDWORD, LPDWORD, PPDH_FMT_COUNTERVALUE_ITEM_W) { return PDH_NO_DATA; }
extern "C" void __stdcall HidD_GetHidGuid(LPGUID g) { *g = GUID{}; }
extern "C" BOOLEAN __stdcall HidD_GetAttributes(HANDLE, PHIDD_ATTRIBUTES) { return FALSE; }
extern "C" BOOLEAN __stdcall HidD_GetPreparsedData(HANDLE, PHIDP_PREPARSED_DATA*) { return FALSE; }
extern "C" BOOLEAN __stdcall HidD_FreePreparsedData(PHIDP_PREPARSED_DATA) { return TRUE; }
extern "C" NTSTATUS __stdcall HidP_GetCaps(PHIDP_PREPARSED_DATA, PHIDP_CAPS) { return HIDP_STATUS_INVALID_PREPARSED_DATA; }
extern "C" HIMC __stdcall ImmGetContext(HWND) { return nullptr; }
extern "C" BOOL __stdcall ImmReleaseContext(HWND, HIMC) { return TRUE; }
extern "C" BOOL __stdcall ImmSetCandidateWindow(HIMC, LPCANDIDATEFORM) { return FALSE; }
extern "C" BOOL __stdcall ImmSetCompositionWindow(HIMC, LPCOMPOSITIONFORM) { return FALSE; }
SLOT(timeBeginPeriod, [](UINT) -> MMRESULT { return TIMERR_NOERROR; })
SLOT(CommandLineToArgvW, [](LPCWSTR, int* n) -> LPWSTR* { *n = 0; return nullptr; })
SLOT(GlobalLock, [](HGLOBAL) -> LPVOID { return nullptr; })
SLOT(GlobalUnlock, [](HGLOBAL) -> BOOL { return TRUE; })
SLOT(RegOpenKeyExA, [](HKEY, LPCSTR, DWORD, REGSAM, PHKEY) -> LSTATUS { return ERROR_FILE_NOT_FOUND; })
SLOT(RegQueryValueExA, [](HKEY, LPCSTR, LPDWORD, LPDWORD, LPBYTE, LPDWORD) -> LSTATUS { return ERROR_FILE_NOT_FOUND; })
SLOT(RegCloseKey, [](HKEY) -> LSTATUS { return ERROR_SUCCESS; })
SLOT(GetProcessAffinityMask, [](HANDLE, PDWORD_PTR mine, PDWORD_PTR all) -> BOOL {
    SYSTEM_INFO i;
    GetNativeSystemInfo(&i);
    *mine = *all = i.dwActiveProcessorMask;
    return TRUE;
})
