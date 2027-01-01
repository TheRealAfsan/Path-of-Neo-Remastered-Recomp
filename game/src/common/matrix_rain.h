// UWP PORT: the falling green code, drawn with lines (no font or picture needed). Shown while a scene is skipped.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

#include <imgui.h>

namespace pon_rain {
// strokes on a 4 x 6 grid, "x y x y ..." with '|' between lines: mirrored kana-like signs and digits
inline constexpr const char* kSigns[] = {
    "0040|2026|2204", "0040|4023|2306", "0242|0046|2026", "0141|4146|2006", "0040|0343|2026", "0044|4006", "4044|0006|0243",
    "0040|0024|0246", "0141|2006|2446", "1016|3035|0343", "0040|4046|0242|0646", "2026|0242|0545", "0141|4115|1516|2446",
    "0006|0641|2024", "0040|0444|2016|3036", "0242|2006|2246", "0040|0006|0646|4640", "0040|0003|0343|4346|4606",
    "0040|4016", "0040|0006|4046|0646|0343", "4000|0003|0343|4046", "2026|0121", "0424|2006|2446", "1036|0343|0141",
};

inline uint32_t Hash(uint32_t x) {
    x ^= x >> 16, x *= 0x7FEB352Du, x ^= x >> 15, x *= 0x846CA68Bu;
    return x ^ x >> 16;
}

inline void Sign(ImDrawList* dl, uint32_t n, float x, float y, float s, ImU32 col, float thick) {
    const char* p = kSigns[n % (sizeof(kSigns) / sizeof(kSigns[0]))];
    const float u = s / 6.5f;
    while (*p) {
        while (p[0] && p[0] != '|' && p[1] && p[2] && p[2] != '|' && p[3]) {
            dl->AddLine(ImVec2(x + float(p[0] - '0') * u, y + float(p[1] - '0') * u), ImVec2(x + float(p[2] - '0') * u, y + float(p[3] - '0') * u), col, thick);
            p += 2;
        }
        while (*p && *p != '|') p++;
        if (*p) p++;
    }
}

// the whole screen, t in seconds, alpha 0..1
inline void Draw(ImDrawList* dl, float w, float h, double t, float alpha) {
    const int a255 = int(255 * alpha);
    dl->AddRectFilled(ImVec2(0, 0), ImVec2(w, h), IM_COL32(0, 4, 1, a255));
    const float s = h / 27.0f;               // a sign's height
    const float cw = s * 0.86f;              // a column's width
    const int cols = int(w / cw) + 1, rows = int(h / s) + 1;
    const ImDrawListFlags keep = dl->Flags;
    dl->Flags &= ~ImDrawListFlags_AntiAliasedLinesUseTex;
    for (int c = 0; c < cols; c++)  // the faint code that is always there, behind the falling one
        for (int row = 0; row < rows; row++) {
            const uint32_t at = Hash(uint32_t(c * 8192 + row) + 99u);
            if (at % 3) Sign(dl, at >> 4, float(c) * cw, float(row) * s, s, IM_COL32(8, 58, 18, a255), std::max(1.0f, s * 0.09f));
        }
    for (int c = 0; c < cols; c++) {
        const uint32_t r = Hash(uint32_t(c) * 7919u + 17u);
        const float speed = 9.0f + float(r % 1000) * 0.016f;           // signs a second
        const int tail = 9 + int(r >> 10) % 16, gap = 2 + int(r >> 18) % 9, loop = rows + tail + gap;
        const double run = t * speed + double(r % 977);
        const int pass = int(run / loop), head = int(run - double(pass) * loop);
        for (int k = 0; k < tail; k++) {
            const int row = head - k;
            if (row < 0 || row >= rows) continue;
            // a sign stays where it fell; now and then one changes
            const uint32_t at = Hash(uint32_t(c * 4096 + row) ^ uint32_t(pass) * 2654435761u);
            const uint32_t n = at + (at % 5 == 0 ? uint32_t(t * 6.0 + double(at % 64)) : 0u);
            const float f = 1.0f - float(k) / float(tail);
            const ImU32 col = k == 0 ? IM_COL32(215, 255, 225, a255)
                                     : IM_COL32(int(60 * f), int(90 + 165 * f), int(25 + 60 * f), int(a255 * (0.35f + 0.65f * f)));
            const float x = float(c) * cw, y = float(row) * s;
            if (k == 0) Sign(dl, n, x, y, s, IM_COL32(80, 255, 130, a255 / 4), s * 0.30f);  // the head's glow
            Sign(dl, n, x, y, s, col, std::max(1.5f, s * 0.13f));
        }
    }
    dl->Flags = keep;
}
}  // namespace pon_rain
