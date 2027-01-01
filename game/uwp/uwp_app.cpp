// UWP PORT: the app: CoreWindow, start-up, screen size, pads. The game's own wWinMain runs on a second thread.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cwctype>
#include <fstream>
#include <mutex>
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
#include <winrt/Windows.ApplicationModel.h>
#include <winrt/Windows.ApplicationModel.Activation.h>
#include <winrt/Windows.ApplicationModel.Core.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Gaming.Input.h>
#include <winrt/Windows.Graphics.Display.Core.h>
#include <winrt/Windows.Storage.h>
#include <winrt/Windows.UI.Core.h>
#include <winrt/Windows.UI.Popups.h>
#include <winrt/Windows.UI.ViewManagement.h>

#include "uwp.h"

namespace fs = std::filesystem;
namespace wac = winrt::Windows::ApplicationModel::Core;
namespace wuc = winrt::Windows::UI::Core;
namespace wgi = winrt::Windows::Gaming::Input;

namespace uwp {
namespace {
wuc::CoreWindow g_window{nullptr};
Screen g_screen;

struct Pad {
    uint32_t id;
    wgi::Gamepad pad;
};
std::mutex g_pad_lock;
std::vector<Pad> g_pads;
uint32_t g_next_id = 1;

// runs fn on the window's thread and waits
template <class F>
void OnWindowThread(F fn) {
    if (g_window.Dispatcher().HasThreadAccess()) return fn();
    HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_window.Dispatcher().RunAsync(wuc::CoreDispatcherPriority::High, [&] {
        fn();
        SetEvent(done);
    });
    WaitForSingleObject(done, INFINITE);
    CloseHandle(done);
}

void FirstStart() {
    std::error_code ec;
    const fs::path to = LocalState(), from = PackageDir();
    fs::create_directories(to / "logs", ec);
    fs::copy_file(from / "pon_shaders.manifest", to / "pon_shaders.manifest", fs::copy_options::overwrite_existing, ec);
    if (ec) Note("pon_shaders.manifest: %s", ec.message().c_str());
    if (!fs::exists(to / "settings.toml", ec)) fs::copy_file(from / "settings.toml", to / "settings.toml", ec);
    // test switches: NAME=value lines
    std::ifstream env(to / "env.txt");
    for (std::string line; std::getline(env, line);) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (line.empty() || line[0] == '#' || line.find('=') == std::string::npos) continue;
        _putenv(line.c_str());
        Note("env: %s", line.c_str());
    }
}

// the disc image on a USB drive or in the app's own folder, so nothing has to be typed on the console
void FindDisc() {
    std::error_code ec;
    const fs::path file = LocalState() / "game_path.txt";
    {
        std::ifstream f(file);
        std::string line;
        if (f && std::getline(f, line)) {
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
            if (fs::exists(fs::u8path(line), ec)) return;
            Note("game_path.txt: %s is not there (%s)", line.c_str(), ec.message().c_str());
        }
    }
    auto is_it = [](const fs::path& p) {
        std::wstring n = p.filename().wstring();
        for (wchar_t& c : n) c = wchar_t(std::towlower(c));
        return n.size() > 4 && n.substr(n.size() - 4) == L".iso" && n.find(L"path of neo") != std::wstring::npos;
    };
    const wchar_t* folders[] = {L"", L"roms", L"roms\\xbox og", L"roms\\xbox", L"roms\\ogxbox", L"games", L"xbox og", L"xbox"};
    for (wchar_t drive = L'D'; drive <= L'Z'; drive++)
        for (const wchar_t* folder : folders) {
            const fs::path dir = std::wstring(1, drive) + L":\\" + folder;
            for (fs::directory_iterator i(dir, ec), end; !ec && i != end; i.increment(ec))
                if (is_it(i->path())) {
                    std::ofstream(file, std::ios::binary | std::ios::trunc) << reinterpret_cast<const char*>(i->path().u8string().c_str()) << "\n";
                    Note("disc image: %s", reinterpret_cast<const char*>(i->path().u8string().c_str()));
                    return;
                }
        }
    Note("no disc image found on the drives");
}

void ReadScreen() {
    using winrt::Windows::Graphics::Display::Core::HdmiDisplayInformation;
    try {
        if (auto hdmi = HdmiDisplayInformation::GetForCurrentView()) {
            auto mode = hdmi.GetCurrentDisplayMode();
            Note("tv: %ux%u %.2f Hz", mode.ResolutionWidthInRawPixels(), mode.ResolutionHeightInRawPixels(), mode.RefreshRate());
            g_screen.hz = uint32_t(mode.RefreshRate() + 0.5);
        }
    } catch (const winrt::hresult_error& e) {
        Note("tv: no HDMI information (%08X)", unsigned(e.code()));
    }
    if (const char* v = std::getenv("PON_UWP_SCREEN")) std::sscanf(v, "%ux%u@%u", &g_screen.width, &g_screen.height, &g_screen.hz);
    Note("screen: %ux%u %u Hz", g_screen.width, g_screen.height, g_screen.hz);
}

struct App : winrt::implements<App, wac::IFrameworkViewSource, wac::IFrameworkView> {
    wac::IFrameworkView CreateView() { return *this; }
    void Initialize(const wac::CoreApplicationView& view) {
        view.Activated([](auto&&, auto&&) { wuc::CoreWindow::GetForCurrentThread().Activate(); });
    }
    void SetWindow(const wuc::CoreWindow& window) {
        g_window = window;
        // B is a game button, not "leave the app"
        wuc::SystemNavigationManager::GetForCurrentView().BackRequested([](auto&&, const wuc::BackRequestedEventArgs& a) { a.Handled(true); });
    }
    void Load(const winrt::hstring&) {}
    void Uninitialize() {}
    void Run() {
        g_window.Activate();
        try {
            auto view = winrt::Windows::UI::ViewManagement::ApplicationView::GetForCurrentView();
            view.SetDesiredBoundsMode(winrt::Windows::UI::ViewManagement::ApplicationViewBoundsMode::UseCoreWindow);
            view.TryEnterFullScreenMode();
        } catch (const winrt::hresult_error& e) {
            Note("view: %08X", unsigned(e.code()));
        }
        FirstStart();
        ReadScreen();
        std::thread([] {
            winrt::init_apartment();
            FindDisc();
            Note("game thread starts");
            const int code = PonGameMain();
            Note("game thread ended with %d", code);
            wac::CoreApplication::Exit();
        }).detach();
        g_window.Dispatcher().ProcessEvents(wuc::CoreProcessEventsOption::ProcessUntilQuit);
    }
};
}  // namespace

Screen GetScreen() { return g_screen; }

fs::path LocalState() {
    static const fs::path p = std::wstring(winrt::Windows::Storage::ApplicationData::Current().LocalFolder().Path());
    return p;
}

fs::path PackageDir() {
    wchar_t p[MAX_PATH];
    GetModuleFileNameW(nullptr, p, MAX_PATH);
    return fs::path(p).parent_path();
}

void Note(const char* format, ...) {
    static std::mutex lock;
    static bool first = true;
    std::lock_guard<std::mutex> guard(lock);
    CreateDirectoryW((LocalState() / "logs").c_str(), nullptr);
    if (FILE* f = _wfopen((LocalState() / "logs" / "uwp.txt").c_str(), first ? L"w" : L"a")) {
        first = false;
        std::fprintf(f, "[%8.3f] ", double(GetTickCount64() % 1000000000) / 1000.0);
        va_list a;
        va_start(a, format);
        std::vfprintf(f, format, a);
        va_end(a);
        std::fputc('\n', f);
        std::fclose(f);
    }
}

long CreateSwapChain(IDXGIFactory2* factory, ID3D12CommandQueue* queue, const DXGI_SWAP_CHAIN_DESC1* desc, IDXGISwapChain1** out) {
    HRESULT hr = E_FAIL;
    OnWindowThread([&] {
        hr = factory->CreateSwapChainForCoreWindow(queue, reinterpret_cast<IUnknown*>(winrt::get_abi(g_window)), desc, nullptr, out);
    });
    Note("swap chain %ux%u: %08X", desc->Width, desc->Height, unsigned(hr));
    return hr;
}

void ShowMessage(const wchar_t* title, const wchar_t* text) {
    Note("message: %ls", text ? text : L"");
    HANDLE closed = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    OnWindowThread([&] {
        try {
            winrt::Windows::UI::Popups::MessageDialog d(text ? text : L"", title ? title : L"");
            d.ShowAsync().Completed([closed](auto&&, auto&&) { SetEvent(closed); });
        } catch (const winrt::hresult_error&) {
            SetEvent(closed);
        }
    });
    WaitForSingleObject(closed, INFINITE);
    CloseHandle(closed);
}

uint32_t PadIds(uint32_t (&ids)[kMaxPads]) {
    std::lock_guard<std::mutex> guard(g_pad_lock);
    auto now = wgi::Gamepad::Gamepads();
    std::vector<Pad> keep;
    for (const wgi::Gamepad& g : now) {
        uint32_t id = 0;
        for (const Pad& p : g_pads)
            if (p.pad == g) id = p.id;
        keep.push_back({id ? id : g_next_id++, g});
        if (keep.size() == kMaxPads) break;
    }
    g_pads = std::move(keep);
    for (size_t i = 0; i < g_pads.size(); i++) ids[i] = g_pads[i].id;
    return uint32_t(g_pads.size());
}

bool ReadPad(uint32_t id, PadState& out) {
    std::lock_guard<std::mutex> guard(g_pad_lock);
    for (const Pad& p : g_pads) {
        if (p.id != id) continue;
        const wgi::GamepadReading r = p.pad.GetCurrentReading();
        // SDL_GamepadButton order: south east west north back guide start lstick rstick lshoulder rshoulder up down left right
        // misc1 rpaddle1 lpaddle1 rpaddle2 lpaddle2
        using B = wgi::GamepadButtons;
        static constexpr B kMap[] = {B::A, B::B, B::X, B::Y, B::View, B::None, B::Menu, B::LeftThumbstick, B::RightThumbstick,
                                     B::LeftShoulder, B::RightShoulder, B::DPadUp, B::DPadDown, B::DPadLeft, B::DPadRight, B::None,
                                     B::Paddle1, B::Paddle3, B::Paddle2, B::Paddle4};
        out = {};
        for (size_t i = 0; i < std::size(kMap); i++)
            if ((r.Buttons & kMap[i]) != B::None) out.buttons |= 1u << i;
        auto stick = [](double v) { return int16_t(std::min(1.0, std::max(-1.0, v)) * 32767.0); };
        out.axis[0] = stick(r.LeftThumbstickX);
        out.axis[1] = stick(-r.LeftThumbstickY);  // SDL: down is positive
        out.axis[2] = stick(r.RightThumbstickX);
        out.axis[3] = stick(-r.RightThumbstickY);
        out.axis[4] = stick(r.LeftTrigger);
        out.axis[5] = stick(r.RightTrigger);
        return true;
    }
    return false;
}

void VibratePad(uint32_t id, float low, float high, float left_trigger, float right_trigger) {
    std::lock_guard<std::mutex> guard(g_pad_lock);
    for (const Pad& p : g_pads)
        if (p.id == id) p.pad.Vibration({low, high, left_trigger, right_trigger});
}

}  // namespace uwp

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    winrt::init_apartment();
    wac::CoreApplication::Run(winrt::make<uwp::App>());
    return 0;
}
