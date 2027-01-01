// Path of Neo Remastered's own options and the in-game settings overlay.
//
// The overlay opens with F10, or Back and Start held together for half a second. While it is open the game gets an
// untouched pad and its logic is held (src/game/hooks.cpp asks MenuOpen). Quit and Default ask first, with No
// selected, and are reached only by moving down to them.
#include "common/features.h"
#include "common/hd_pack.h"  // UWP PORT

#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>

#include <imgui.h>

#include "core/input.h"
#include "core/log.h"
#include "gpu/backend.h"  // UWP PORT: g_hd_movies
#include "app/coop_settings.h"  // LOCAL (PON) agent/netroom: gameplay rows locked in an online session

bool PonDevUnlockWanted();  // UWP PORT: levelselect_ui.cpp: what this run started with

namespace features {

Config& Cfg() {
    static Config c;
    return c;
}

std::vector<app::Option> Options() {
    return {{"keep_checkpoint", &Cfg().keep_checkpoint, nullptr},
            {"skip_intro", &Cfg().skip_intro, nullptr},
            {"language", nullptr, &Cfg().language},
            {"hud_opacity", nullptr, &Cfg().hud_opacity}};
}

namespace {

std::vector<Item>& Items() {
    static std::vector<Item> v;
    return v;
}

// a setting another file keeps in the settings file, found by its key
const app::Option* Find(const char* key) {
    for (const app::Option& o : app::kGame.options)
        if (!std::strcmp(o.key, key)) return &o;
    return nullptr;
}

std::mutex g_mu;
std::atomic<bool> g_open{false};
std::atomic<bool> g_toggle{false};  // F10
int g_row = 0;
int g_ask = 0;       // 0 nothing asked, 1 Default, 2 Quit
bool g_yes = false;  // the answer selected

enum : int { kBack = 0, kDefault = 1, kQuit = 2, kButtons = 3 };
int Rows() { return int(Items().size()) + kButtons; }

double Now() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

void Open() {
    if (g_open) return;
    g_row = 0;
    g_ask = 0;
    g_open = true;
    LOGR("menu: open");
    if (std::getenv("PON_MENU_LOG"))  // LOCAL (PON) agent/netroom: tests: the rows as shown
        for (const Item& i : Items()) LOGR("menu row: %s = %s", i.label.c_str(), i.show().c_str());
}

void Close() {
    if (!g_open) return;
    g_open = false;
    g_ask = 0;
    hd_pack::MenuClosed();
    app::Save();
    LOGR("menu: closed, settings saved");
}

void Answer(bool yes) {
    const int what = g_ask;
    g_ask = 0;
    if (!yes) return;
    if (what == 1) {
        for (Item& i : Items())
            if (i.reset) i.reset();
        app::Save();
        LOGR("menu: every setting shown back to its default");
    } else if (what == 2) {
        LOGR("menu: quit");
        app::Save();
        PostMessageW(static_cast<HWND>(app::Window()), WM_CLOSE, 0, 0);
    }
}

// accept on the selected row
void Accept() {
    if (g_ask) {
        Answer(g_yes);
        return;
    }
    const int button = g_row - int(Items().size());
    if (button < 0) Items()[g_row].step(+1);
    else if (button == kBack) Close();
    else {
        g_ask = button == kDefault ? 1 : 2;
        g_yes = false;
    }
}

enum Nav : uint32_t { kUp = 1, kDown = 2, kLeft = 4, kRight = 8, kA = 16, kB = 32 };

void Press(uint32_t n) {
    if (g_ask) {
        if (n & (kLeft | kRight | kUp | kDown)) g_yes = !g_yes;
        else if (n & kA) Answer(g_yes);
        else if (n & kB) g_ask = 0;
        return;
    }
    if (n & kUp) g_row = (g_row + Rows() - 1) % Rows();
    if (n & kDown) g_row = (g_row + 1) % Rows();
    if ((n & (kLeft | kRight)) && g_row < int(Items().size()) && !Items()[g_row].button) Items()[g_row].step(n & kLeft ? -1 : +1);
    if (n & kA) Accept();
    else if (n & kB) Close();
}

uint32_t NavOf(const input::Pad& p) {
    uint32_t n = 0;
    if ((p.buttons & 1) || p.ly > 20000) n |= kUp;
    if ((p.buttons & 2) || p.ly < -20000) n |= kDown;
    if ((p.buttons & 4) || p.lx < -20000) n |= kLeft;
    if ((p.buttons & 8) || p.lx > 20000) n |= kRight;
    if (p.analog[0] > 100) n |= kA;
    if (p.analog[1] > 100 || (p.buttons & 16)) n |= kB;  // B, or Start (Esc on the keyboard)
    return n;
}

bool Neutral(const input::Pad& p) {
    for (uint8_t a : p.analog)
        if (a > 40) return false;
    return !p.buttons && std::abs(int(p.lx)) < 16000 && std::abs(int(p.ly)) < 16000;
}

void Blank(input::Pad& p) {
    const bool connected = p.connected;
    p = input::Pad{};
    p.connected = connected;
}

uint32_t LanguageOfPc() {
    switch (PRIMARYLANGID(GetUserDefaultUILanguage())) {
        case LANG_FRENCH: return 4;
        case LANG_SPANISH: return 5;
        default: return 1;
    }
}

// LOCAL (PON) agent/netroom: a gameplay setting (part of the online room's check, coop::GameplayValues): while an online
// session runs it shows "(locked online)" and does not change, as in the H menu and the launcher over the game
Item Gameplay(Item i) {
    auto step = i.step;
    auto reset = i.reset;
    auto show = i.show;
    const std::string label = i.label;
    i.show = [show] { return show() + (app::coop::Armed() ? " (locked online)" : ""); };
    i.step = [step, label](int d) {
        if (app::coop::Armed()) { LOGR("menu: %s locked (online session)", label.c_str()); return; }
        step(d);
    };
    i.reset = [reset] { if (!app::coop::Armed()) reset(); };
    return i;
}

void AddOwnItems() {
    static uint32_t* fps = &app::Get().fps_cap;
    Add(Choice("Frame rate cap", "The game's own frames per second. 60 is its full pace.", fps, {{30, "30"}, {60, "60"}},
               app::Settings{}.fps_cap));
    // UWP PORT: the author's HD packs, on or off, and their download (hd_pack.cpp)
    Add(Toggle("HD textures", "Sharper walls, clothes and faces, when the pack is installed.", &app::Get().custom_textures, true));
    Add(Toggle("HD movies", "The cleaned-up movies, when they are installed. Counts from the next movie.", &gpu::g_hd_movies, true));
    for (int k = 0; k < hd_pack::kPacks; k++) {
        Item i{k == hd_pack::kTextures ? "Download HD textures" : "Download HD movies", "", [k] { return hd_pack::Status(k); },
               [k](int) { hd_pack::Press(k); }, nullptr};
        i.button = true;
        i.bar = [k] { return hd_pack::Progress(k); };
        i.note = [k] { return hd_pack::Help(k); };
        Add(std::move(i));
    }
    const bool pc = !app::ConsoleLook();  // UWP PORT: no keyboard and mouse rows on the Xbox
    if (const app::Option* o = pc ? Find("keyboard_mouse") : nullptr) Add(Toggle("Keyboard and mouse", "Play with keyboard and mouse.", o->flag, true));
    if (const app::Option* o = pc ? Find("mouse_look") : nullptr) Add(Toggle("Mouse look", "The mouse moves the camera. F9 switches it too.", o->flag, true));
    if (const app::Option* o = pc ? Find("mouse_sensitivity") : nullptr) {
        std::vector<std::pair<uint32_t, std::string>> c;
        for (uint32_t v : {10, 25, 50, 75, 100, 125, 150, 200, 300, 400}) c.emplace_back(v, std::to_string(v) + " %");
        Add(Choice("Mouse sensitivity", "How far the camera turns for a mouse movement.", o->value, std::move(c), 100));
    }
    if (const app::Option* o = pc ? Find("mouse_invert_y") : nullptr) Add(Toggle("Invert mouse Y", "Up and down swapped.", o->flag, false));
    if (app::ConsoleLook()) {
        Item i{"HD files are on", "", [] { return hd_pack::MoveStatus(); }, [](int) { hd_pack::MovePress(); }, nullptr};
        i.button = true;
        i.bar = [] { return hd_pack::MoveProgress(); };
        i.note = [] { return hd_pack::MoveHelp(); };
        Add(std::move(i));
    }
    Add(Gameplay(Toggle("Keep checkpoint", "Continuing a saved game goes back to your last checkpoint.", &Cfg().keep_checkpoint, true)));  // LOCAL (PON) agent/netroom: Gameplay
    Add(Gameplay(Toggle("Skip intro", "Goes past the start-up logos. Takes effect at the next start.", &Cfg().skip_intro, true)));  // LOCAL (PON) agent/netroom: Gameplay
    Add(Choice("Lighting", "PS2 mood: brighter shadows, a soft glow and a green mist. In between and Soft: brighter, with less colour.",  // UWP PORT
               &gpu::g_lighting, {{0, "Original"}, {1, "PS2 mood"}, {2, "In between"}, {3, "Soft"}}, app::ConsoleLook() ? 1 : 0));
    if (const app::Option* o = Find("menu_shape_fix"))  // UWP PORT
        Add(Toggle("Menu shape fix", "Menus, words and buttons in their right shape, health bars out to the sides. Off: stretched wide, as the game did it.", o->flag, true));
    if (const app::Option* o = app::ConsoleLook() ? Find("dev_unlock_all") : nullptr) {  // UWP PORT
        Item i = Toggle("Unlock everything", "", o->flag, true);
        i.show = [f = o->flag] { return std::string(*f ? "On" : "Off") + (*f != PonDevUnlockWanted() ? " (next start)" : ""); };
        i.note = [f = o->flag] {
            return std::string(*f ? "Every chapter, move, movie and extra is open." : "Chapters, moves and extras open as you play.") +
                   " On and Off each have their own saved games. Counts from the next start.";
        };
        Add(Gameplay(std::move(i)));
    }
    if (const app::Option* o = Find("unlimited_health"))  // UWP PORT
        Add(Gameplay(Toggle("Unlimited health", "Hits still land, but Neo's health stays full. A fall out of the level still counts.", o->flag, false)));
    {
        std::vector<std::pair<uint32_t, std::string>> c;
        for (uint32_t v = 0; v <= 100; v += 10) c.emplace_back(v, v ? std::to_string(v) + " %" : std::string("Hidden"));
        Add(Choice("HUD opacity", "Health, Focus, weapon selector, aim reticle and enemy health bars. Subtitles and menus stay.",
                   &Cfg().hud_opacity, std::move(c), 100));
    }
    Add(Gameplay(Choice("Language", "Text and subtitles (voices are English). Takes effect at the next start.", &Cfg().language,
               {{0, "Automatic"}, {1, "English"}, {4, "French"}, {5, "Spanish"}}, 0)));  // LOCAL (PON) agent/netroom: Gameplay
}

}  // namespace

void Add(Item item) { Items().push_back(std::move(item)); }

Item Toggle(const char* label, const char* help, bool* value, bool def) {
    return {label, help, [value] { return std::string(*value ? "On" : "Off"); }, [value](int) { *value = !*value; },
            [value, def] { *value = def; }};
}

Item Choice(const char* label, const char* help, uint32_t* value, std::vector<std::pair<uint32_t, std::string>> choices, uint32_t def) {
    auto at = [value, choices] {
        for (size_t i = 0; i < choices.size(); i++)
            if (choices[i].first == *value) return int(i);
        return -1;
    };
    return {label, help, [value, choices, at] { return at() >= 0 ? choices[at()].second : std::to_string(*value); },
            [value, choices, at](int dir) {
                const int n = int(choices.size()), i = at();
                *value = choices[i < 0 ? 0 : (i + n + dir) % n].first;
            },
            [value, def] { *value = def; }};
}

void Init() {
    AddOwnItems();
    hd_pack::Init();
    app::g_skip_logos = Cfg().skip_intro;
    app::g_xbox_language = Cfg().language ? Cfg().language : LanguageOfPc();
    LOGR("language: the console setting is %u", uint32_t(app::g_xbox_language));
}

bool MenuOpen() { return g_open; }

void Pad(int port, input::Pad& p) {
    if (port != 0) return;
    std::lock_guard lock(g_mu);
    static double chord_since = 0, repeat_at = 0;
    static bool chord_done = false, swallow = false;
    static uint32_t held = 0;
    const bool back = (p.buttons & 32) != 0, start = (p.buttons & 16) != 0, chord = back && start;
    const double now = Now();
    bool toggle = g_toggle.exchange(false);
    if (chord) {
        if (!chord_since) chord_since = now;
        if (!chord_done && now - chord_since >= 0.5) { chord_done = true; toggle = true; }
    } else {
        chord_since = 0;
        if (!back && !start) chord_done = false;
    }
    if (app::LauncherOverGame()) return;
    if (toggle) {
        if (g_open) Close();
        else Open();
        swallow = true;
        held = ~0u;  // what is down now is not a press in the menu
    }
    if (g_open) {
        const uint32_t n = chord || chord_done ? 0 : NavOf(p);
        uint32_t pressed = n & ~held;
        if (pressed) repeat_at = now + 0.45;
        else if ((n & (kUp | kDown | kLeft | kRight)) && now >= repeat_at) {
            pressed = n & (kUp | kDown | kLeft | kRight);
            repeat_at = now + 0.12;
        }
        held = n;
        if (pressed) Press(pressed);
        swallow = true;
        Blank(p);
        return;
    }
    // after closing, nothing reaches the game until everything is released
    if (swallow) {
        if (Neutral(p)) swallow = false;
        else Blank(p);
    }
    if (chord) p.buttons &= uint16_t(~48);
}

bool Message(void*, uint32_t msg, uintptr_t wp, intptr_t lp, intptr_t* result) {
    // F10 is a system key
    if ((msg == WM_SYSKEYDOWN || msg == WM_KEYDOWN || msg == WM_SYSKEYUP) && wp == VK_F10 && !(lp & (1 << 29))) {
        if (msg != WM_SYSKEYUP && !(lp & (1 << 30))) g_toggle = true;
        *result = 0;
        return true;
    }
    return false;
}

// UWP PORT: outside the menu: a word about the HD packs, top left, for some seconds
static void Notice() {
    float bar = -1;
    const std::string s = hd_pack::Notice(bar);
    if (s.empty()) return;
    const ImVec2 screen = ImGui::GetIO().DisplaySize;
    ImDrawList* d = ImGui::GetForegroundDrawList();
    ImFont* font = ImGui::GetFont();
    const float size = std::max(13.0f, screen.y / 32.0f), pad = size * 0.6f, edge = screen.y * 0.05f;
    const ImVec2 t = font->CalcTextSizeA(size, FLT_MAX, 0.0f, s.c_str());
    const float w = std::max(t.x, bar >= 0 ? size * 14 : 0.0f), h = t.y + (bar >= 0 ? size * 0.75f : 0.0f);
    d->AddRectFilled(ImVec2(edge, edge), ImVec2(edge + w + pad * 2, edge + h + pad * 1.4f), IM_COL32(6, 16, 9, 225), size * 0.4f);
    d->AddText(font, size, ImVec2(edge + pad, edge + pad * 0.7f), IM_COL32(235, 245, 235, 255), s.c_str());
    if (bar < 0) return;
    const ImVec2 p(edge + pad, edge + pad * 0.7f + t.y + size * 0.25f), q(p.x + w, p.y + size * 0.4f);
    d->AddRectFilled(p, q, IM_COL32(0, 0, 0, 190), size * 0.2f);
    d->AddRectFilled(p, ImVec2(p.x + std::max(size * 0.4f, w * bar), q.y), IM_COL32(90, 255, 130, 255), size * 0.2f);
}

void Ui(double) {
    if (!g_open) return Notice();
    std::lock_guard lock(g_mu);
    if (!g_open) return;
    const ImGuiIO& io = ImGui::GetIO();
    ImDrawList* d = ImGui::GetForegroundDrawList();
    ImFont* font = ImGui::GetFont();
    const ImVec2 screen = io.DisplaySize;
    const float size = std::max(13.0f, screen.y / 34.0f), line = size * 1.45f;
    const float width = std::min(screen.x * 0.9f, size * 30.0f);
    const float height = line * (float(Rows()) + 4.6f);
    const ImVec2 a((screen.x - width) * 0.5f, std::max(0.0f, (screen.y - height) * 0.5f));
    const ImU32 green = IM_COL32(90, 255, 130, 255), white = IM_COL32(220, 230, 220, 255), dim = IM_COL32(130, 160, 135, 255);
    d->AddRectFilled(ImVec2(0, 0), screen, IM_COL32(0, 0, 0, 120));
    d->AddRectFilled(a, ImVec2(a.x + width, a.y + height), IM_COL32(6, 16, 9, 240), size * 0.3f);
    d->AddRect(a, ImVec2(a.x + width, a.y + height), IM_COL32(60, 180, 90, 255), size * 0.3f);
    auto text = [&](float x, float y, ImU32 c, const std::string& s, float wrap = 0.0f) {
        d->AddText(font, size, ImVec2(x, y), c, s.c_str(), nullptr, wrap);
    };
    auto wide = [&](const std::string& s) { return font->CalcTextSizeA(size, FLT_MAX, 0.0f, s.c_str()).x; };
    text(a.x + size, a.y + line * 0.4f, green, "SETTINGS");
    static const char* kLabel[kButtons] = {"Back to the game", "Default", "Quit the game"};
    const int items = int(Items().size());
    const bool moved = io.MouseDelta.x != 0 || io.MouseDelta.y != 0, click = ImGui::IsMouseClicked(0);
    int clicked = -1;
    for (int i = 0; i < Rows(); i++) {
        const float y = a.y + line * (float(i) + 1.6f) + (i >= items ? line * 0.4f : 0.0f);
        const bool over = io.MousePos.x >= a.x && io.MousePos.x < a.x + width && io.MousePos.y >= y && io.MousePos.y < y + line;
        if (over && !g_ask && (moved || click)) g_row = i;
        if (over && !g_ask && click) clicked = i;
        const bool sel = i == g_row;
        if (sel) d->AddRectFilled(ImVec2(a.x + size * 0.4f, y), ImVec2(a.x + width - size * 0.4f, y + line), IM_COL32(30, 110, 55, 255), size * 0.2f);
        const float ty = y + (line - size) * 0.5f;
        if (i < items) {
            if (const float part = Items()[i].bar ? Items()[i].bar() : -1.0f; part >= 0) {  // UWP PORT
                const ImVec2 p(a.x + width * 0.5f, y + line * 0.22f), q(a.x + width - size * 6.2f, y + line * 0.78f);
                const float r = (q.y - p.y) * 0.5f;
                d->AddRectFilled(p, q, IM_COL32(0, 0, 0, 170), r);
                if (part > 0) d->AddRectFilled(p, ImVec2(p.x + std::max(r * 2, (q.x - p.x) * part), q.y), IM_COL32(90, 255, 130, 255), r);
                d->AddRect(p, q, IM_COL32(150, 220, 165, 255), r);
            }
            text(a.x + size, ty, sel ? IM_COL32_WHITE : white, Items()[i].label);
            const std::string v = sel && !Items()[i].button ? "<  " + Items()[i].show() + "  >" : Items()[i].show();
            text(a.x + width - size - wide(v), ty, sel ? IM_COL32_WHITE : green, v);
        } else {
            text(a.x + size, ty, sel ? IM_COL32_WHITE : white, kLabel[i - items]);
        }
    }
    const float help_y = a.y + height - line * 1.9f;
    const std::string help = g_row < items ? Items()[g_row].note ? Items()[g_row].note() : Items()[g_row].help : app::ConsoleLook() ? "Hold View and Menu: close this menu." : "F10, or hold Back and Start: close the menu.";
    text(a.x + size, help_y, dim, help, width - size * 2);
    if (g_ask) {
        const std::string q = g_ask == 1 ? "Put every setting shown here back to its default?" : "Quit the game? Unsaved progress is lost.";
        const ImVec2 b(a.x + size, a.y + height * 0.5f - line * 2);
        const ImVec2 e(a.x + width - size, b.y + line * 4);
        d->AddRectFilled(b, e, IM_COL32(10, 30, 16, 255), size * 0.3f);
        d->AddRect(b, e, green, size * 0.3f);
        text(b.x + size * 0.6f, b.y + line * 0.5f, IM_COL32_WHITE, q, e.x - b.x - size);
        for (int k = 0; k < 2; k++) {
            const bool yes = k == 1;
            const ImVec2 p(b.x + (e.x - b.x) * (yes ? 0.6f : 0.2f), b.y + line * 2.6f), q2(p.x + size * 4, p.y + line);
            const bool over = io.MousePos.x >= p.x && io.MousePos.x < q2.x && io.MousePos.y >= p.y && io.MousePos.y < q2.y;
            if (over && moved) g_yes = yes;
            if (yes == g_yes) d->AddRectFilled(p, q2, IM_COL32(30, 110, 55, 255), size * 0.2f);
            text(p.x + size, p.y + (line - size) * 0.5f, IM_COL32_WHITE, yes ? "Yes" : "No");
            if (over && click) { Answer(yes); break; }
        }
        return;
    }
    if (clicked >= 0) {
        if (clicked < items) Items()[clicked].step(io.MousePos.x < a.x + width * 0.75f ? -1 : +1);
        else Accept();
    }
}

}  // namespace features
