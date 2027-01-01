// UWP PORT: what the parts left out of the console build (launcher, build-on-this-PC, D3D11, Vulkan, splash) gave the rest.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <chrono>
#include <cstring>
#include <memory>

#include <imgui.h>

#include "app/app.h"
#include "app/coop_settings.h"
#include "app/launcher_api.h"
#include "core/log.h"
#include "gpu/backend.h"
#include "uwp.h"
#include "hook_exports.h"  // the hooks the game code DLL calls (game_code.cpp has this on the PC)

namespace dispatch {
bool Load(const std::filesystem::path& dll);
}

namespace app {
bool g_quit_game = false;
bool RunLauncher() {
    std::error_code ec;
    if (std::filesystem::exists(ExeDir() / kGame.settings, ec)) return true;
    // the first start: the launcher's Remastered look
    Settings& s = Get();
    s.render_percent = 100;
    s.aniso = 16;
    s.fx_bloom = 30;
    s.fx_ssao = 50;
    s.fx_sharpen = 30;
    s.fx_antialiasing = true;
    s.custom_textures = true;
    for (const Option& o : kGame.options)
        if (o.value && !std::strcmp(o.key, "depth_of_field")) *o.value = 0;
    Save();
    LOGR("first start: the Remastered look");
    LogSettings();
    return true;
}
bool OpenLauncherOverGame() { return false; }
bool LauncherOverGame() { return false; }
void NoteSettingDefaults() {}
bool OpenSplash() { return false; }
void CloseSplash() {}
void SplashFirstFrame() {}
void CancelGameCode(bool) {}
bool GameCodeCurrent(const GameFiles&) { return true; }
bool BuildGameCode(const GameFiles&, std::string&) { return true; }
bool GameCodeProgress(std::string&, float&) { return false; }
bool PrepareGameCode(const GameFiles&) {
    if (dispatch::Load(uwp::PackageDir() / L"PathOfNeoRemastered.dll")) return true;
    LOGE("game code: PathOfNeoRemastered.dll did not load (%lu)", GetLastError());
    uwp::ShowMessage(L"Path of Neo", L"The game's code could not be loaded.");
    return false;
}
namespace setup {
int RunPrepare() { return 1; }
}
namespace launcher {
Row Toggle(const char*, bool*, const char*) { return {}; }
Row ToggleKey(const char*, const char*, const char*) { return {}; }
Row StepsKey(const char*, const char*, std::vector<uint32_t>, std::function<std::string(uint32_t)>, const char*) { return {}; }
Row Steps(const char*, uint32_t*, std::vector<uint32_t>, std::function<std::string(uint32_t)>, const char*) { return {}; }
Row Choice(const char*, uint32_t*, std::vector<const char*>, const char*) { return {}; }
Row Slider(const char*, uint32_t*, uint32_t, uint32_t, uint32_t, const char*, const char*) { return {}; }
Row Info(const char*, std::function<std::string()>, const char*) { return {}; }
Row Action(const char*, const char*, std::function<void()>, const char*) { return {}; }
Row Bind(const char*, std::function<std::string()>, std::function<void(int)>, const char*) { return {}; }
Row Soon(const char*, const char*, const char*) { return {}; }
std::vector<uint32_t> Range(uint32_t from, uint32_t to, uint32_t by) {
    std::vector<uint32_t> v;
    for (uint32_t i = from; i <= to && by; i += by) v.push_back(i);
    return v;
}
std::string Percent(uint32_t v) { return std::to_string(v) + "%"; }
void AddRow(const char*, Row) {}
void AddValidator(std::function<void(bool, std::vector<std::string>&)>) {}
void AddResetter(std::function<void()>) {}
}  // namespace launcher
}  // namespace app

// online co-op is not in this build yet: no room, no lobby
namespace app::coop {
uint16_t DirectPort() { return kDirectPort; }
bool OnlineSessionShownOverGame() { return false; }
}  // namespace app::coop
namespace app::launcher::mp {
static const std::string kNone;
unsigned int RoomTheirDevice() { return 0; }
const std::string& RoomCode() { return kNone; }
const std::string& RoomTarget() { return kNone; }
int RoomTakeResult() { return 0; }
void RoomJoin(const std::string&) {}
}  // namespace app::launcher::mp
namespace app::launcher::online_ui {
void OpenOnline() {}
}
namespace gpu {
std::unique_ptr<Backend> CreateD3D11Backend() { return nullptr; }
std::unique_ptr<Backend> CreateVulkanBackend() { return nullptr; }
}  // namespace gpu

// Dear ImGui's Win32 platform part: size and time are all the overlays need
bool ImGui_ImplWin32_Init(void*) { return true; }
void ImGui_ImplWin32_Shutdown() {}
void ImGui_ImplWin32_NewFrame() {
    using clock = std::chrono::steady_clock;
    static clock::time_point last = clock::now() - std::chrono::milliseconds(16);
    const auto now = clock::now();
    ImGuiIO& io = ImGui::GetIO();
    const uwp::Screen s = uwp::GetScreen();
    io.DisplaySize = ImVec2(float(s.width), float(s.height));
    io.DeltaTime = std::max(1e-4f, std::chrono::duration<float>(now - last).count());
    last = now;
}
LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM) { return 0; }
