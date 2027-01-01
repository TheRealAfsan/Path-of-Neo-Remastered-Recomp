#pragma once
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace input {
struct Pad;
}

// the host side: window, settings
namespace app {

// LOCAL (ETM): the port's version, set here only
inline constexpr const char* kVersion = "1.0.0";  // LOCAL (PON)
// LOCAL (ETM): the game's presents so far, for the FPS in the window title (title_stats.cpp)
inline std::atomic<uint64_t> g_frames_presented{0};
inline std::atomic<uint64_t> g_game_ticks{0};   // LOCAL (PON): game logic ticks run (the title's own, 30 a second on the console)
inline std::atomic<uint64_t> g_frames_shown{0};  // LOCAL (ETM): pictures on the screen, the generated ones too (gpu\framegen.cpp)
// LOCAL (PON) agent/pace60: distinct pictures of the game's state: a logic tick, or (smooth_60) a new place between two ticks.
// The motion vectors (agent/mv, objmv) and FSR count real frames by it (src/common/smooth60.cpp).
inline std::atomic<uint64_t> g_visual_ticks{0};
inline std::atomic<uint32_t> g_title_blanks{0};  // LOCAL (PON) agent/pace60: vertical blanks the title's last frame took (hooks.cpp 0x161208)
// LOCAL (PON): the console's language setting (XC_LANGUAGE), set from the settings file (common/features.cpp)
inline std::atomic<uint32_t> g_xbox_language{1};
// LOCAL (PON): the start-up logo films are reported missing, so the game goes past them (kernel/files.cpp)
inline std::atomic<bool> g_skip_logos{false};
// LOCAL (PON): a saved game's data file was opened this run (a Load Game, or a save): kernel/files.cpp, src/game/checkpoint.cpp
inline std::atomic<bool> g_save_data_opened{false};
// LOCAL (ETM): XBE_BACKGROUND=1 for self tests while someone uses the PC: no splash, the windows open without
// activation at the bottom of the z-order and never take the foreground
// LOCAL (PON): any sign of a self test counts too (a test started the FIFA-minimising focus grab on 2026-12-23 without
// XBE_BACKGROUND set): a test run must never take the foreground, change the display or fake a key
bool Background();  // main.cpp

enum class DisplayMode : uint32_t { Fullscreen, Borderless, Windowed };
inline constexpr uint32_t kFpsCapRefresh = 1;  // fps_cap: the monitor's refresh rate

// what draws the frame
enum class Renderer : uint32_t { D3D11, D3D12, Vulkan };
inline const char* RendererName(Renderer r) {
    if (r == Renderer::D3D11) return "Direct3D 11";
    return r == Renderer::Vulkan ? "Vulkan" : "Direct3D 12";
}
Renderer DefaultRenderer();  // Vulkan on Wine and Proton, Direct3D 12 where it runs, else Direct3D 11

// LOCAL (ETM): the built-in colour grades, fx_colour_grade
enum class ColourGrade : uint32_t { Original, Matrix, Contrast };

struct Settings {
    DisplayMode display_mode = DisplayMode::Fullscreen;  // LOCAL (PON): the default for everybody
    uint32_t width = 0, height = 0;  // 0 is the desktop mode
    uint32_t render_percent = 100;   // of the output height
    uint32_t aspect_mode = 0;        // LOCAL (PON): 0 Auto (the window), 1 4:3, 2 16:9, 3 16:10, 4 21:9, 5 32:9
    uint32_t fps_cap = 60;           // 0 unlimited, kFpsCapRefresh the monitor's refresh rate
    bool vsync = true;
    bool smooth_60 = true;           // LOCAL (PON) agent/pace60: blend the drawn state between the 30 Hz logic ticks (src/common/smooth60.cpp)
    bool engine_smooth = true;       // LOCAL (PON) agent/objsmooth: the in-between pictures made inside the engine (src/game/objsmooth.cpp) instead of by smooth_60; on test
    bool late_frame_start = true;    // LOCAL (PON) agent/smooth: start each frame (and read the pad) as late as it can still be on time (src/game/hooks.cpp)
    uint32_t aniso = 16;  // LOCAL (ETM): 0 as the game asks
    Renderer renderer = DefaultRenderer();  // one that fails to start, or loses the GPU, gives way to the others
    bool custom_textures = true;     // images in textures\replacement\ beside the exe replace the game's
    bool dump_textures = false;      // each texture once into textures\dumps\ beside the exe
    uint32_t texture_dump_format = 0;  // 0 PNG, 1 DDS
    uint32_t vol_master = 100, vol_effects = 100, vol_streams = 100;  // LOCAL (ETM): percent, audio::SetVolumes
    uint32_t audio_output = 0;         // audio::kOutputAuto, Stereo, Surround or Mono
    std::string join_ip;                   // co-op: a host past the LAN the system link search also asks
    bool title_stats = true;                // LOCAL (ETM): statistics in the window title
    bool launcher_music = true;             // LOCAL (ETM): launcher_music.cpp
    bool launcher_intro = true;             // LOCAL (PON): the launcher's entrance animation
    std::string launcher_music_file;        // LOCAL (PON): a track in launcher_music\ (empty: the first one found)
    uint32_t stats_overlay = 0;             // LOCAL (ETM): on the picture, F4: 0 off, 1 frame rate, 2 everything
    bool frame_generation = false;          // LOCAL (ETM): F3 (Direct3D 12 only), gpu\framegen.h
    // LOCAL (PON): which frame generation F3 switches on (settings key frame_generation_mode): 2..6 NVIDIA DLSS Frame
    // Generation 2x..6x, 7 DLSS dynamic (gpu\streamline.h), 8 AMD FSR (gpu\fsr_backend.h). 0 = our own optical-flow
    // frame generation (gpu\framegen.h): no longer offered, only the internal fallback when neither DLSS-G nor FSR starts.
    uint32_t fg_kind = 8;
    // LOCAL (PON): settings key upscaler: 0 off, 1 DLAA, 2..5 DLSS quality / balanced / performance / ultra performance,
    // 6..9 FSR native AA / quality / balanced / performance (see DlssMode / FsrMode below)
    uint32_t upscaler = 0;
    uint32_t reflex = 1;    // LOCAL (PON): NVIDIA Reflex low latency: 0 off, 1 on, 2 on + boost
    uint32_t fsr_sharpness = 20;  // LOCAL (PON): FSR RCAS 0..100
    bool motion_blur = false;               // LOCAL (ETM): camera motion blur, F2 (Direct3D 12 only)
    // LOCAL (ETM): post effects on the 3D scene, under the HUD (Direct3D 12 only); ETM_FX_* override them
    bool fx_antialiasing = false;                        // FXAA
    ColourGrade fx_colour_grade = ColourGrade::Original;
    uint32_t fx_sharpen = 0, fx_bloom = 0;               // 0 to 100
    uint32_t fx_ssao = 0;                                // LOCAL (ETM): ambient occlusion, 0 to 100
    bool light_shafts = false;                           // LOCAL (PON): light shafts from bright lights (screen space)
    uint32_t light_shafts_strength = 60;                 // LOCAL (PON): 0 to 100
    bool light_beams = false;                            // LOCAL (PON): beams from the light panels themselves
    bool depth_haze = false;                             // LOCAL (PON): depth haze (distance fog from scene depth, research\fx_audit.md)
    uint32_t depth_haze_strength = 50;                   // LOCAL (PON): 0 to 100
};

Settings& Get();
// LOCAL (PON): the upscaler split by vendor: DLSS mode 0 none, 1 DLAA, 2..5 quality..ultra performance; FSR mode -1 none,
// 0 native AA, 1 quality, 2 balanced, 3 performance (gpu::fsr::Upscale)
// LOCAL (PON) agent/split60: local co-op split screen is on for this session (src/game/split.cpp sets it every frame, also in
// menus and cutscenes, so it does not flap). The temporal upscalers (DLSS / FSR) and frame generation are off then: both views
// went through ONE history (the joined picture: one half new, the other a copy, with one camera's motion vectors), which made
// the walls flicker and blur, and frame generation held the game at 30 (each half at 15-30). PON_SPLIT_UPSCALE=1 keeps them.
inline std::atomic<bool> g_split_session{false};
inline bool SplitSession() {
    static const bool keep = [] { const char* v = std::getenv("PON_SPLIT_UPSCALE"); return v && *v == '1'; }();
    return !keep && g_split_session.load(std::memory_order_relaxed);
}
inline uint32_t DlssMode() { const uint32_t u = Get().upscaler; return u >= 1 && u <= 5 && !SplitSession() ? u : 0; }
inline int FsrMode() { const uint32_t u = Get().upscaler; return u >= 6 && u <= 9 && !SplitSession() ? int(u) - 6 : -1; }
inline bool DlssFgKind() { return Get().fg_kind >= 2 && Get().fg_kind <= 7; }
inline bool FsrFgKind() { return Get().fg_kind == 8; }
// LOCAL (PON) agent/int: an on-screen note (the H menu's toast, src/common/shortcuts.cpp sets it); null: none. Any thread.
extern void (*g_toast)(const char* text);
std::string FgKindName(uint32_t kind);  // "DLSS 4x", "DLSS Dynamic", "AMD FSR"
void Load();
void ApplyAutoDefaults();  // LOCAL (PON): upscaler, Reflex, frame generation for this card (DLSS Quality / Boost / 4x on an RTX 40+)
void Save();
// LOCAL (PON): saved graphics setups (profiles.toml, slots 1..3): the look of the game, not display / controls / audio
bool ProfileExists(uint32_t slot);
std::string ProfileSaved(uint32_t slot);  // "23 Dec 13:40", empty if none
bool SaveProfile(uint32_t slot);
bool LoadProfile(uint32_t slot);  // false if the slot is empty; the launcher's rows update at once, nothing is written to settings.toml
void SaveFlag(const char* key, bool value);  // LOCAL (ETM): this one key in the settings file, the rest as it is there
void LogSettings();  // every setting, as the settings file has them
void LogSystem();    // the machine and the settings, at a run's start
void ApplyDisplay();  // any thread
struct Mode {
    uint32_t width, height;
};
Mode Desktop();
// LOCAL (PON): the size the picture is drawn at on this screen. No width / height chosen (Auto): the screen's own size, 1440 lines
// at most. A size chosen for fullscreen / borderless sets the lines only: the screen's shape is kept (no letterbox).
Mode OutputFor(Mode screen, uint32_t width, uint32_t height, DisplayMode mode);
Mode Output();
float RenderScale(uint32_t guest_height);
// the output is 3:2 or wider: the console reports a widescreen TV and the frame is shown 16:9, else 4:3 as on a 4:3 TV
bool Widescreen();
bool ConsoleLook();           // UWP PORT: no keyboard or PC words on screen (always on the Xbox; PON_CONSOLE_LOOK=1 tests it on a PC)
std::filesystem::path HdRoot(int pack);  // UWP PORT: the folder a HD pack is under, 0 textures 1 films (src/common/hd_place.cpp)
uint32_t HdRootVersion();                // UWP PORT: another number when one of them moved
bool OpenLauncherOverGame();  // LOCAL (ETM): F1 in game; false if it could not be started
bool LauncherOverGame();      // LOCAL (ETM): it is open (the game ignores the pad meanwhile)
extern bool g_quit_game;       // LOCAL (PON): the launcher over the game chose Quit game
uint32_t ScreenRefreshRate();  // LOCAL (ETM): the game window's monitor's, 0 unknown
// LOCAL (ETM): the last second's figures, for the overlay (title_stats.cpp)
struct LiveStats {
    double fps = 0, shown = 0, ms = 0, low = 0, worst_ms = 0, cpu = 0, gpu = -1, ram_gb = 0, vram_gb = 0;
    double tick = 0;  // LOCAL (PON): the game's logic ticks a second (0 before the game runs)
    uint32_t width = 0, height = 0;
    std::string gpu_name;
};
LiveStats ReadLiveStats();
// LOCAL (PON): the last n frame times in ms, oldest first, for the overlay's graph; returns how many were written
uint32_t ReadFrameTimes(float* ms, uint32_t n);

std::filesystem::path ExeDir();
// the game in assets (game_files.cpp): its folder and this executable's xbe, from the extracted files or a disc
// image (.iso), which it mounts as D:; false after telling the player what is missing
struct GameFiles {
    std::filesystem::path dir;
    std::vector<uint8_t> xbe;
};
bool FindGame(GameFiles& game);
// LOCAL (ETM): the launcher's game file check. state: 0 not usable, 1 this game, 2 another release of it
struct GameProbe {
    int state = 0;
    std::string name;    // file name
    std::string detail;  // one or two sentences for the player
    std::string title, found;  // LOCAL (PON): the launcher's wrong-disc screen: a headline, and what the file is
    std::filesystem::path path;
};
bool IsGameFolder(const std::filesystem::path& path);                     // an extracted copy, not an image
std::filesystem::path GameFolderOf(const std::filesystem::path& path);
bool ReadGame(const std::filesystem::path& path, GameFiles& game);        // its xbe, whichever release
std::string PathText(const std::filesystem::path& path);                  // UTF-8
GameProbe CheckGamePath(const std::filesystem::path& path);  // one image, folder or default.xbe
GameProbe ProbeGame();                                       // what would start now
bool RememberGamePath(const std::filesystem::path& path);    // game_path.txt beside the exe
std::filesystem::path RememberedGamePath();
std::string Sha1(const std::vector<uint8_t>& data);  // lower case hex
// the recompiled code, <exe>.dll, built from the game in assets when missing or out of date (game_code.cpp) and
// loaded; false after telling the player why the game cannot start, or when they chose not to start it yet
bool PrepareGameCode(const GameFiles& game);
// LOCAL (ETM): the same build without its window, for the launcher's game file window (game_setup.cpp)
bool GameCodeCurrent(const GameFiles& game);                    // nothing to build
bool BuildGameCode(const GameFiles& game, std::string& error);  // blocks; error is empty when cancelled
void CancelGameCode(bool cancel = true);  // false: arms it again before a build
bool GameCodeProgress(std::string& text, float& fraction);      // false while no build runs
int Instance();  // --instance N on the command line, 0 without: a second copy on this PC for system link tests
void* Window();  // HWND
// boot splash: GameInfo::splash .bmp or .png beside the exe, up before the game window
bool OpenSplash();        // window thread, at launch; false without one, and the game window opens at once
void SplashFirstFrame();  // the game's first Swap: waits out the splash's minimum, then opens the game window
void CloseSplash();       // window thread
void OpenGameWindow(bool apply = true);  // any thread but the window thread's; returns once the window is up
// relaunched: the previous instance keeps its window up until this one has shown its first frames (handover.cpp)
bool StartHandover();   // window thread, at launch; true: the game window starts hidden
bool HandingOver();
void FinishHandover();  // any thread but the window thread's: opens the game window, lets the old instance go

// LOCAL (ETM): the launcher (launcher.cpp), before the game starts; false: the player closed it
bool RunLauncher();
// LOCAL (ETM): once, the game window up and the settings loaded
void StartTitleStats();

// held around ImGui: the window thread's messages and the renderer's frame
std::recursive_mutex& UiLock();

// what the game repo defines once
struct Option {  // a setting in the settings file, flag or value
    const char* key;
    bool* flag;
    uint32_t* value;
};
struct GameInfo {
    const wchar_t* title;        // window and splash
    const wchar_t* short_title;  // message boxes
    const wchar_t* name;         // window classes, crash dumps, handover event
    const char* log;             // log prefix
    const char* settings;        // settings file beside the exe
    const wchar_t* splash;       // .bmp or .png beside the exe
    const wchar_t* missing;      // message when neither the game files nor a disc image are found
    std::vector<std::pair<const char*, const char*>> images;  // xbe file name, executable name
    std::vector<Option> options;
    // the settings file's toml::table, for what options cannot hold
    void (*load)(const void* table);
    void (*save)(void* table);
    void (*init)();                // after the settings load, before the window and boot
    void (*loaded)();              // image in memory, before its entry runs
    void (*window)(void* hwnd);    // the game window is up, before boot
    // window thread, each message after ImGui's; true returns result instead of the host's handling
    bool (*message)(void* hwnd, uint32_t msg, uintptr_t wp, intptr_t lp, intptr_t* result);
    void (*ui)(double fps);        // each frame inside the ImGui frame, UiLock held
    void (*pad)(int port, input::Pad& pad);  // a polled pad before the game gets it
    void (*rumble)(int port, uint16_t& left, uint16_t& right);
    // xbe file name, SHA-1: other releases the executable runs, each from its own [xbe] named config
    std::vector<std::pair<const char*, const char*>> releases;
};
extern const GameInfo kGame;

// sleeps out the rest of the frame for the fps cap
void Pace();

// LOCAL (PON): the rate the game's frames run at (fps_cap, the monitor's rate for kFpsCapRefresh and 0), 30 at least.
// The vertical blank runs at twice this: the title's frame ends after two blanks. SetFrameRateHold30 pins it to 30
// (films, which advance one picture per frame).
double GameFps();
bool Deterministic();
inline std::atomic<uint32_t> g_net_game_tid{0};  // LOCAL (PON): netplay: the game thread's OS id (deterministic clocks apply to it only)
inline std::atomic<uint32_t> g_net_frame{0};  // LOCAL (PON): netplay: game frames started (src/game/netplay.cpp), the clock of deterministic mode  // LOCAL (PON): netplay / determinism mode (main.cpp): 30 fps, fixed seeds, frame-based input
void SetFrameRateHold30(bool hold);
void NoteFilmPicture();
inline std::atomic<int64_t> g_film_period_ns{41666667};  // LOCAL (PON) agent/cutcomposite: time of one picture of the running film (src/game/films.cpp)
inline std::atomic<uint32_t> g_film_tex[2]{};  // LOCAL (PON): physical addresses of the playing film's two pictures (src/game/films.cpp)
void NoteLetterbox();  // LOCAL (PON): an in-engine cutscene's letterbox bars were drawn (xdk/d3d8.cpp PonBarCheck)
// LOCAL (PON): a film or an in-engine cutscene is playing, with hysteresis: on at the first film picture, or bars on 3
// presents in a row; off 1.5 s after the last of either. Frame generation shows only the game's own pictures then
// (gpu/framegen.cpp) and the game holds 30 (GameFps). NotePresent: once per game present (xdk/d3d8.cpp D3DDevice_Swap).
bool CutsceneActive();
int64_t FilmFreshMs();  // LOCAL (PON) cutscene: ms since a film picture was last written (film pacing)
bool FilmIsOn();  // LOCAL (PON) agent/skip: a full screen film is being shown (netplay: counted in game frames)
// LOCAL (PON) agent/skip: > 0: a skipped cutscene is being run through (src/game/skip.cpp): the game's frame rate target; draws
// are dropped, the sound follows the game's ticks and is silent
inline std::atomic<int> g_skip_turbo{0};
int64_t CutsceneFreshMs();  // LOCAL (PON): ms since a film picture / letterbox bars were last drawn (levelselect skip)
void NotePresent();
// LOCAL (PON): launcher art from the player's own game (app/main.cpp). NoteLevel: a Levels\<name>.lvl file was opened
// (kernel/files.cpp). ArtTick: once per present (gpu), returns the file stem to save this frame as ("bg_21x9", ...) or
// nullptr; the frame's width / height pick the shape. ArtHideHud: the HUD is left out for the frames before a save.
void NoteLevel(const std::string& xbox_path);
const char* ArtTick(uint32_t w, uint32_t h);
bool ArtHideHud();
void NoteHudDrawn();
int64_t HudFreshMs();  // LOCAL (PON): ms since the HUD was last drawn (level play)
void NoteLightPanel();  // LOCAL (PON): a ceiling light panel was drawn (main.cpp)  // LOCAL (PON): the health bar was drawn (main.cpp)
// LOCAL (PON): launcher previews (main.cpp, --make-previews): the game's logic held (src/game/hooks.cpp), motion blur as
// for a turning camera (gpu/render_thread.cpp), and whether this run makes them
bool PreviewFreeze();
void PvSetHide(bool hide);  // LOCAL (PON): hide the HUD for test frames
bool PreviewBlur();
bool MakingPreviews();
void PreviewsFinish();  // LOCAL (PON): after the last scene run, main.cpp
void NoteLevelPlay();  // the player is in a level's play (src/game/checkpoint.cpp: a checkpoint is set)
// LOCAL (PON): src/common/prof.cpp (PON_PROF=1), called at the start and end of the title's frame end
void ProfFrame(bool enter, uint32_t blanks);
// LOCAL (PON): src/common/pad_latch.cpp: what the frame did about the logic tick, and the pad the game may see
void NoteFrameTick(bool ticked, bool next_ticks);
void SetNextTick(bool next_ticks);  // LOCAL (PON) fr60: exact decision for the next frame, set at the frame end
void LatchPad(int port, input::Pad& pad);
// LOCAL (PON) agent/pace60: smooth_60 (src/common/smooth60.cpp). NoteFrame: the frame's tick decision (hooks.cpp 0x40D80),
// alpha its place between the last two ticks. FrameActive: at each draw (opens the frame at its first). BeforeDraw blends
// the draw's 192 vertex constants in place and returns nonzero when AfterDraw must put them back. EndFrame: at the swap.
bool SmoothSetting();
void SmoothNoteFrame(bool ticked, float alpha);
bool SmoothFrameActive();
// LOCAL (PON) agent/objsmooth: interpolation inside the engine (src/game/objsmooth.cpp), PON_ENGINE_SMOOTH: 0 off, 1 camera,
// 2 + Neo, 3 + characters, 4 + props. While on, the vertex constant blend of smooth_60 is off. SmoothNoted: the frame's tick decision
int EngineSmoothMode();  // the setting engine_smooth (all), or PON_ENGINE_SMOOTH. Not tied to smooth_60
void EngineSmoothHold(bool off);  // this frame it is off (netplay, split screen, no level): smooth_60 does it if that is on
bool EngineSmoothHeld();
bool SmoothNoted(float& alpha);
int SmoothBeforeDraw(float (*vsc)[4], uint64_t key);
void SmoothAfterDraw(float (*vsc)[4]);
uint64_t SmoothSavedPieces();  // LOCAL (PON) agent/smooth: the vsc pieces (4 registers a bit) the blend changed for this draw
void SmoothEndFrame();
// LOCAL (PON) agent/smooth: telemetry for the pacing log: the camera rows as drawn (each draw), the frame's first pad poll,
// the game's swap
void SmoothNoteDrawn(const float (*vsc)[4]);
void SmoothNotePoll();
void SmoothNoteSwap();
// LOCAL (PON) agent/smooth: late frame start (src/game/hooks.cpp): on (setting late_frame_start, PON_LATE_START=0/1)
bool LateStartSetting();
// LOCAL (PON) agent/pace60: PON_PACELOG=1 pacing log (logs\pace.csv): each real present on the render thread
bool PaceLogOn();
// LOCAL (PON) agent/pace60: src/common/display_clock.cpp. DisplayClockWait: the title's next vertical blank on the screen's clock
// (vsync on, blank rate a whole multiple or fraction of the refresh); false: not locked, the caller uses its timer.
bool DisplayClockWait(double blank_rate);
void PreciseWaitUntil(std::chrono::steady_clock::time_point t);
void PaceLogPresent(long long present_us, uint32_t present_count, uint32_t refresh_count, uint32_t flags);

}  // namespace app
