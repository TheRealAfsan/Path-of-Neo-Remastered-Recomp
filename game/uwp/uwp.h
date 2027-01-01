// UWP PORT: what the Win32 stand-ins (win32_shim.cpp), the pads (sdl_pad.cpp) and the app (uwp_app.cpp) share.
#pragma once
#include <cstdint>
#include <filesystem>
#include <string>

struct ID3D12CommandQueue;
struct IDXGIFactory2;
struct IDXGISwapChain1;
struct DXGI_SWAP_CHAIN_DESC1;

namespace uwp {
struct Screen {
    uint32_t width = 1920, height = 1080, hz = 60;
};
Screen GetScreen();
std::filesystem::path LocalState();
std::filesystem::path PackageDir();
long CreateSwapChain(IDXGIFactory2* factory, ID3D12CommandQueue* queue, const DXGI_SWAP_CHAIN_DESC1* desc, IDXGISwapChain1** out);
void ShowMessage(const wchar_t* title, const wchar_t* text);  // blocks until it is closed
void Note(const char* format, ...);                           // logs\uwp.txt, works before the game's own log

// pads (Windows.Gaming.Input)
struct PadState {
    uint32_t buttons = 0;  // bit = SDL_GamepadButton
    int16_t axis[6] = {};  // SDL_GamepadAxis order
};
constexpr int kMaxPads = 8;
uint32_t PadIds(uint32_t (&ids)[kMaxPads]);  // connected now, an id is never used twice
bool ReadPad(uint32_t id, PadState& out);
void VibratePad(uint32_t id, float low, float high, float left_trigger, float right_trigger);
}  // namespace uwp

int PonGameMain();  // main.cpp's wWinMain, on its own thread
