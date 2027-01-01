// Stand-ins for symbols the SDK copy takes from the game project (it carries launcher and presentation hooks that
// were first written for another title). Each is replaced by a real Path of Neo implementation when that feature is built.
#define NOMINMAX
#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include "app/app.h"
#include "app/game_setup.h"

namespace app {
}  // namespace app

bool etm_ps2_controls = false;
// LOCAL (PON): the frame is presented at the window's shape past 16:9 (the game builds its view for it, src/game/widescreen.cpp)
namespace pon_net { bool Online(); }  // netplay.cpp
static float WindowAspect() {
    static const char* const v = std::getenv("PON_ULTRAWIDE");  // LOCAL (PON) agent/perflow: cached, this runs many times a frame
    // LOCAL (PON) agent/opt: the result for 50 ms per thread (GetClientRect + IsIconic per call, many calls a frame)
    thread_local uint64_t at = 0;
    thread_local float cached = 16.0f / 9.0f;
    const uint64_t now = GetTickCount64();
    static const bool off = std::getenv("PON_OPT_OFF") != nullptr;  // A/B: the uncached calls
    if (at && now - at < 50 && !off) return cached;
    at = now;
    return cached = [&]() -> float {
    RECT r{};
    if ((v && std::strcmp(v, "0") == 0) || !GetClientRect(static_cast<HWND>(app::Window()), &r)) return 16.0f / 9.0f;
    if (r.bottom <= 0 || IsIconic(static_cast<HWND>(app::Window()))) {  // LOCAL (PON): a minimised test window: PON_BB_SIZE=WxH is the shape (launcher picture captures)
        int fw = 0, fh = 0;
        static const std::pair<int, int> bb = [] {
            int w = 0, h = 0;
            if (const char* b = std::getenv("PON_BB_SIZE")) std::sscanf(b, "%dx%d", &w, &h);
            return std::make_pair(w, h);
        }();
        fw = bb.first, fh = bb.second;
        if (fw <= 0 || fh <= 0) return 16.0f / 9.0f;
        r.right = fw, r.bottom = fh;
    }
    float a = float(r.right) / float(r.bottom);
    if (a < 1.80f) return 16.0f / 9.0f;
    return std::fmin(a, 32.0f / 9.0f + 0.1f);
    }();
}
float etm_present_aspect() {
    if (pon_net::Online()) return 16.0f / 9.0f;  // LOCAL (PON) agent/online: see widescreen.cpp Shape()
    // LOCAL (PON): the player's chosen shape (settings aspect_mode); the picture is fitted into the window with black bars
    static const float kShape[] = {0.0f, 4.0f / 3.0f, 16.0f / 9.0f, 16.0f / 10.0f, 21.0f / 9.0f, 32.0f / 9.0f};
    const uint32_t m = app::Get().aspect_mode;
    if (m == 0 || m > 5) return WindowAspect();
    // LOCAL (PON) agent/cutcomposite: "21:9" screens are 3440x1440 (2.389) or 2560x1080 (2.370), not 2.333: the player who chose 21:9 on
    // one had a black bar of 40 pixels left and right. A window within 4 % of the chosen shape is filled
    if (m == 4)
        if (const float w = WindowAspect(); std::fabs(w / kShape[m] - 1.0f) < 0.04f) return w;
    return kShape[m];
}
// UWP PORT: full screen films are shown in a frame of this shape, in hundredths (143 = 10:7), black at the sides; 0 = the whole
// width as before. Settings key film_aspect.
uint32_t pon_film_aspect = 0;
// UWP PORT: the menus, words and buttons are drawn for a 4:3 picture and the game's 16:9 mode only stretches them a third wider.
// On: d3d8.cpp PonSqueeze2D draws them in their own shape, in the middle. Settings key menu_shape_fix.
#ifdef PON_UWP
bool pon_menu_shape_fix = true;
#else
bool pon_menu_shape_fix = false;
#endif
bool etm_present_film(float*, float& aspect) {
    if (!pon_film_aspect || !app::FilmIsOn()) return false;
    aspect = std::clamp(float(pon_film_aspect) / 100.0f, 1.0f, 2.4f);
    return true;
}
bool etm_present_fill() { return false; }
