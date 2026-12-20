#include "quickmenu.hpp"
#include "overlay_font.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace quickmenu {
namespace {

constexpr int kEntries = 14;
constexpr Command kCommands[kEntries] = {
    Command::resume,   Command::save,       Command::load,        Command::look,
    Command::renderer, Command::scale,      Command::sharp_2d,    Command::overscan,
    Command::widescreen, Command::fullscreen, Command::theme,     Command::keys,
    Command::change_keys, Command::quit};
// the program's key for the same thing, shown as a keycap badge at the right end of the entry
constexpr const char *kKeys[kEntries] = {"F1", "F5", "F8", "F2", "", "", "", "", "", "F11", "", "", "", ""};
constexpr int kVisibleRows = 10;

constexpr std::uint32_t rgba(int r, int g, int b, int a) {
    return static_cast<std::uint32_t>(std::clamp(r, 0, 255)) |
           (static_cast<std::uint32_t>(std::clamp(g, 0, 255)) << 8) |
           (static_cast<std::uint32_t>(std::clamp(b, 0, 255)) << 16) |
           (static_cast<std::uint32_t>(std::clamp(a, 0, 255)) << 24);
}


constexpr ThemePalette kThemes[11] = {
    // 0: Dark (PlayStation Glass, default reference template)
    {
        // Main Glass Panel
        .panel_top      = rgba(16, 22, 34, 234),
        .panel_bot      = rgba(10, 14, 23, 242),
        .border         = rgba(96, 118, 154, 155),
        .sheen          = rgba(210, 228, 255, 58),
        .divider        = rgba(84, 102, 134, 95),
        // Typography
        .title          = rgba(248, 250, 255, 255),
        .text           = rgba(226, 232, 244, 255),
        .dim            = rgba(146, 160, 184, 255),
        // Active Selection Pill
        .pill_bg_l      = rgba(44, 96, 188, 185),
        .pill_bg_r      = rgba(32, 46, 72, 175),
        .pill_border_l  = rgba(96, 164, 255, 235),
        .pill_border_r  = rgba(246, 198, 104, 235),
        .pill_text      = rgba(255, 255, 255, 255),
        .pill_dim       = rgba(206, 222, 248, 255),
        // Inner Cards
        .card_bg        = rgba(22, 30, 44, 210),
        .card_border    = rgba(78, 96, 128, 140),
        // Shortcut Keycap Badges
        .keycap_bg      = rgba(32, 40, 56, 230),
        .keycap_border  = rgba(96, 114, 146, 175),
        .keycap_text    = rgba(206, 218, 238, 255),
        // Key-Capture Countdown Pill
        .capture_bg     = rgba(156, 72, 28, 210),
        .capture_border = rgba(244, 156, 68, 240),
        .capture_text   = rgba(255, 234, 200, 255),
        // Modal Popups & Backdrop Scrim
        .scrim          = rgba(4, 6, 12, 182),
        .popup_top      = rgba(20, 26, 40, 248),
        .popup_bot      = rgba(12, 16, 26, 252),
        .popup_border   = rgba(112, 152, 224, 215),
        // Progress Bar
        .prog_track     = rgba(28, 36, 52, 230),
        .prog_fill_l    = rgba(72, 148, 252, 255),
        .prog_fill_r    = rgba(248, 202, 98, 255),
    },
    // 1: Light
    {rgba(246, 248, 252, 242), rgba(228, 234, 244, 246), rgba(140, 156, 184, 195), rgba(255, 255, 255, 220), rgba(176, 188, 210, 165),
     rgba(18, 28, 48, 255), rgba(26, 36, 56, 255), rgba(90, 104, 128, 255),
     rgba(36, 102, 212, 225), rgba(22, 72, 168, 220), rgba(24, 84, 196, 245), rgba(14, 52, 128, 245), rgba(255, 255, 255, 255), rgba(218, 232, 255, 255),
     rgba(232, 238, 248, 230), rgba(164, 180, 208, 190),
     rgba(214, 224, 238, 235), rgba(154, 170, 198, 210), rgba(36, 48, 72, 255),
     rgba(206, 86, 32, 235), rgba(156, 56, 18, 240), rgba(255, 255, 255, 255),
     rgba(18, 26, 40, 140), rgba(248, 250, 254, 252), rgba(232, 238, 248, 252), rgba(36, 102, 212, 220),
     rgba(196, 208, 228, 235), rgba(36, 102, 212, 255), rgba(218, 154, 34, 255)},
    // 2: Blue
    {rgba(10, 24, 52, 236), rgba(6, 14, 34, 244), rgba(76, 168, 226, 175), rgba(170, 232, 255, 68), rgba(56, 124, 178, 110),
     rgba(232, 246, 255, 255), rgba(218, 238, 255, 255), rgba(132, 174, 208, 255),
     rgba(20, 104, 186, 205), rgba(16, 48, 92, 195), rgba(94, 226, 255, 240), rgba(132, 204, 255, 235), rgba(255, 255, 255, 255), rgba(198, 238, 255, 255),
     rgba(14, 34, 68, 215), rgba(68, 142, 204, 155),
     rgba(18, 42, 82, 230), rgba(72, 146, 204, 180), rgba(176, 224, 252, 255),
     rgba(156, 72, 28, 210), rgba(244, 156, 68, 240), rgba(255, 234, 200, 255),
     rgba(4, 10, 22, 182), rgba(14, 32, 68, 248), rgba(8, 18, 42, 252), rgba(94, 226, 255, 215),
     rgba(18, 42, 78, 230), rgba(64, 184, 255, 255), rgba(132, 242, 255, 255)},
    // 3: Green
    {rgba(10, 26, 22, 236), rgba(6, 16, 14, 244), rgba(78, 178, 138, 175), rgba(180, 252, 222, 64), rgba(56, 128, 98, 110),
     rgba(232, 250, 242, 255), rgba(220, 242, 234, 255), rgba(134, 176, 158, 255),
     rgba(22, 118, 82, 205), rgba(16, 52, 40, 195), rgba(110, 242, 186, 240), rgba(180, 236, 120, 230), rgba(255, 255, 255, 255), rgba(204, 248, 228, 255),
     rgba(14, 38, 30, 215), rgba(68, 152, 118, 155),
     rgba(18, 46, 38, 230), rgba(72, 152, 118, 180), rgba(178, 232, 208, 255),
     rgba(156, 72, 28, 210), rgba(244, 156, 68, 240), rgba(255, 234, 200, 255),
     rgba(4, 12, 10, 182), rgba(14, 36, 30, 248), rgba(8, 22, 18, 252), rgba(110, 242, 186, 215),
     rgba(18, 46, 38, 230), rgba(56, 208, 146, 255), rgba(174, 244, 134, 255)},
    // 4: Red
    {rgba(28, 12, 16, 236), rgba(16, 7, 10, 244), rgba(194, 86, 104, 175), rgba(255, 196, 204, 64), rgba(138, 62, 76, 110),
     rgba(252, 236, 240, 255), rgba(244, 226, 232, 255), rgba(182, 138, 148, 255),
     rgba(156, 34, 54, 205), rgba(68, 22, 32, 195), rgba(255, 120, 138, 240), rgba(252, 196, 108, 230), rgba(255, 255, 255, 255), rgba(252, 210, 218, 255),
     rgba(42, 18, 26, 215), rgba(162, 74, 92, 155),
     rgba(48, 22, 30, 230), rgba(162, 74, 92, 180), rgba(236, 186, 196, 255),
     rgba(156, 72, 28, 210), rgba(244, 156, 68, 240), rgba(255, 234, 200, 255),
     rgba(12, 4, 6, 182), rgba(38, 16, 22, 248), rgba(22, 10, 14, 252), rgba(255, 134, 148, 215),
     rgba(48, 20, 28, 230), rgba(238, 82, 104, 255), rgba(252, 194, 102, 255)},
    // 5: Purple
    {rgba(22, 14, 34, 236), rgba(13, 8, 22, 244), rgba(154, 112, 214, 175), rgba(226, 204, 255, 64), rgba(112, 80, 158, 110),
     rgba(244, 236, 254, 255), rgba(234, 224, 248, 255), rgba(164, 144, 192, 255),
     rgba(104, 52, 178, 205), rgba(44, 24, 72, 195), rgba(206, 164, 255, 240), rgba(252, 176, 226, 230), rgba(255, 255, 255, 255), rgba(232, 214, 255, 255),
     rgba(32, 20, 50, 215), rgba(134, 96, 188, 155),
     rgba(38, 24, 58, 230), rgba(134, 96, 188, 180), rgba(214, 192, 242, 255),
     rgba(156, 72, 28, 210), rgba(244, 156, 68, 240), rgba(255, 234, 200, 255),
     rgba(8, 4, 14, 182), rgba(30, 20, 48, 248), rgba(18, 12, 30, 252), rgba(206, 164, 255, 215),
     rgba(38, 24, 58, 230), rgba(174, 112, 252, 255), rgba(252, 168, 220, 255)},
    // 6: PS2
    {rgba(8, 16, 44, 238), rgba(4, 8, 24, 246), rgba(74, 152, 234, 185), rgba(156, 224, 255, 72), rgba(56, 114, 186, 115),
     rgba(228, 242, 255, 255), rgba(220, 234, 252, 255), rgba(132, 162, 204, 255),
     rgba(18, 86, 182, 215), rgba(14, 34, 78, 205), rgba(82, 218, 255, 245), rgba(246, 196, 94, 240), rgba(255, 255, 255, 255), rgba(204, 234, 255, 255),
     rgba(12, 26, 62, 215), rgba(66, 134, 204, 160),
     rgba(16, 34, 78, 230), rgba(72, 142, 216, 185), rgba(174, 218, 252, 255),
     rgba(156, 72, 28, 210), rgba(244, 156, 68, 240), rgba(255, 234, 200, 255),
     rgba(2, 6, 18, 186), rgba(12, 24, 62, 248), rgba(6, 14, 38, 252), rgba(82, 218, 255, 220),
     rgba(16, 32, 74, 230), rgba(72, 198, 255, 255), rgba(246, 196, 94, 255)},
    // 7: PS3
    {rgba(22, 24, 28, 238), rgba(12, 13, 16, 246), rgba(156, 164, 178, 175), rgba(255, 255, 255, 84), rgba(110, 118, 132, 110),
     rgba(250, 252, 255, 255), rgba(226, 230, 238, 255), rgba(150, 158, 172, 255),
     rgba(82, 92, 110, 205), rgba(38, 42, 52, 195), rgba(220, 230, 246, 240), rgba(146, 192, 252, 230), rgba(255, 255, 255, 255), rgba(214, 222, 236, 255),
     rgba(30, 34, 42, 215), rgba(128, 136, 152, 150),
     rgba(38, 42, 50, 230), rgba(132, 140, 156, 180), rgba(216, 222, 232, 255),
     rgba(156, 72, 28, 210), rgba(244, 156, 68, 240), rgba(255, 234, 200, 255),
     rgba(6, 7, 10, 182), rgba(26, 28, 34, 248), rgba(16, 18, 22, 252), rgba(216, 226, 242, 215),
     rgba(36, 40, 48, 230), rgba(206, 218, 236, 255), rgba(132, 186, 252, 255)},
    // 8: PS4
    {rgba(10, 46, 116, 236), rgba(6, 24, 68, 244), rgba(112, 168, 242, 185), rgba(214, 236, 255, 78), rgba(78, 128, 198, 120),
     rgba(255, 255, 255, 255), rgba(232, 242, 255, 255), rgba(162, 192, 232, 255),
     rgba(28, 98, 214, 215), rgba(18, 56, 132, 205), rgba(255, 255, 255, 240), rgba(248, 208, 104, 240), rgba(255, 255, 255, 255), rgba(218, 234, 255, 255),
     rgba(16, 54, 128, 215), rgba(96, 152, 226, 160),
     rgba(20, 62, 144, 230), rgba(108, 164, 238, 185), rgba(224, 238, 255, 255),
     rgba(156, 72, 28, 210), rgba(244, 156, 68, 240), rgba(255, 234, 200, 255),
     rgba(4, 14, 42, 182), rgba(14, 52, 124, 248), rgba(8, 30, 80, 252), rgba(248, 208, 104, 220),
     rgba(16, 52, 122, 230), rgba(146, 202, 255, 255), rgba(248, 208, 104, 255)},
    // 9: Xbox
    {rgba(20, 24, 22, 238), rgba(12, 15, 14, 246), rgba(76, 178, 86, 175), rgba(190, 248, 194, 60), rgba(62, 118, 68, 110),
     rgba(242, 250, 242, 255), rgba(226, 238, 228, 255), rgba(144, 168, 148, 255),
     rgba(18, 128, 38, 215), rgba(20, 56, 26, 205), rgba(96, 232, 108, 240), rgba(188, 250, 146, 235), rgba(255, 255, 255, 255), rgba(212, 246, 214, 255),
     rgba(24, 34, 26, 215), rgba(68, 146, 76, 150),
     rgba(30, 42, 32, 230), rgba(72, 152, 80, 180), rgba(196, 232, 198, 255),
     rgba(156, 72, 28, 210), rgba(244, 156, 68, 240), rgba(255, 234, 200, 255),
     rgba(6, 10, 6, 182), rgba(22, 28, 24, 248), rgba(14, 18, 16, 252), rgba(96, 232, 108, 215),
     rgba(26, 36, 28, 230), rgba(20, 178, 48, 255), rgba(132, 244, 124, 255)},
    // 10: Steam
    {rgba(23, 30, 40, 238), rgba(14, 19, 26, 246), rgba(90, 134, 174, 175), rgba(192, 224, 252, 62), rgba(66, 98, 128, 110),
     rgba(242, 248, 254, 255), rgba(218, 228, 238, 255), rgba(142, 162, 182, 255),
     rgba(26, 116, 188, 215), rgba(22, 52, 82, 205), rgba(102, 192, 244, 240), rgba(188, 232, 255, 230), rgba(255, 255, 255, 255), rgba(208, 234, 250, 255),
     rgba(26, 36, 48, 215), rgba(78, 120, 158, 150),
     rgba(32, 44, 58, 230), rgba(84, 128, 166, 180), rgba(192, 216, 236, 255),
     rgba(156, 72, 28, 210), rgba(244, 156, 68, 240), rgba(255, 234, 200, 255),
     rgba(6, 10, 16, 182), rgba(26, 36, 48, 248), rgba(16, 22, 30, 252), rgba(102, 192, 244, 215),
     rgba(28, 38, 52, 230), rgba(56, 148, 222, 255), rgba(102, 192, 244, 255)},
};

const ThemePalette &palette(int theme) { return kThemes[std::clamp(theme, 0, 10)]; }

std::uint32_t lerp_color(std::uint32_t a, std::uint32_t b, float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    auto ch = [&](int s) {
        const float ca = static_cast<float>((a >> s) & 0xFFu);
        const float cb = static_cast<float>((b >> s) & 0xFFu);
        return static_cast<int>(ca + (cb - ca) * t + 0.5f);
    };
    return rgba(ch(0), ch(8), ch(16), ch(24));
}

void blend_pixel(Picture &pic, int x, int y, std::uint32_t color, float alpha_mul = 1.0f) {
    if (x < 0 || y < 0 || x >= pic.width || y >= pic.height) return;
    const float sa = (static_cast<float>((color >> 24) & 0xFFu) / 255.0f) * alpha_mul;
    if (sa <= 0.001f) return;
    std::uint32_t &dst = pic.rgba[static_cast<std::size_t>(y) * pic.width + x];
    const float da = static_cast<float>((dst >> 24) & 0xFFu) / 255.0f;
    const float oa = sa + da * (1.0f - sa);
    if (oa <= 0.001f) return;
    auto ch = [&](int s) {
        const float sc = static_cast<float>((color >> s) & 0xFFu);
        const float dc = static_cast<float>((dst >> s) & 0xFFu);
        return static_cast<std::uint32_t>(std::clamp((sc * sa + dc * da * (1.0f - sa)) / oa, 0.0f, 255.0f));
    };
    dst = ch(0) | (ch(8) << 8) | (ch(16) << 16) | (static_cast<std::uint32_t>(std::clamp(oa * 255.0f, 0.0f, 255.0f)) << 24);
}

float rounded_sdf(float px, float py, float x, float y, float w, float h, float r) {
    const float cx = x + w * 0.5f, cy = y + h * 0.5f;
    const float qx = std::fabs(px - cx) - (w * 0.5f - r);
    const float qy = std::fabs(py - cy) - (h * 0.5f - r);
    const float ox = std::max(qx, 0.0f), oy = std::max(qy, 0.0f);
    return std::sqrt(ox * ox + oy * oy) + std::min(std::max(qx, qy), 0.0f) - r;
}

void fill_rounded_rect(Picture &pic, int x, int y, int w, int h, float r, std::uint32_t color) {
    r = std::min(r, std::min(w, h) * 0.5f);
    for (int py = std::max(0, y - 1); py < std::min(pic.height, y + h + 1); ++py) {
        for (int px = std::max(0, x - 1); px < std::min(pic.width, x + w + 1); ++px) {
            const float d = rounded_sdf(px + 0.5f, py + 0.5f, static_cast<float>(x), static_cast<float>(y),
                                        static_cast<float>(w), static_cast<float>(h), r);
            if (d < 0.5f) blend_pixel(pic, px, py, color, std::clamp(0.5f - d, 0.0f, 1.0f));
        }
    }
}

void fill_hgradient_rounded_rect(Picture &pic, int x, int y, int w, int h, float r, std::uint32_t c_left, std::uint32_t c_right) {
    r = std::min(r, std::min(w, h) * 0.5f);
    const float inv_w = w > 1 ? 1.0f / static_cast<float>(w - 1) : 0.0f;
    for (int py = std::max(0, y - 1); py < std::min(pic.height, y + h + 1); ++py) {
        for (int px = std::max(0, x - 1); px < std::min(pic.width, x + w + 1); ++px) {
            const float d = rounded_sdf(px + 0.5f, py + 0.5f, static_cast<float>(x), static_cast<float>(y),
                                        static_cast<float>(w), static_cast<float>(h), r);
            if (d < 0.5f) {
                const float t = static_cast<float>(px - x) * inv_w;
                blend_pixel(pic, px, py, lerp_color(c_left, c_right, t), std::clamp(0.5f - d, 0.0f, 1.0f));
            }
        }
    }
}

void fill_vgradient_rounded_rect(Picture &pic, int x, int y, int w, int h, float r, std::uint32_t c_top, std::uint32_t c_bot) {
    r = std::min(r, std::min(w, h) * 0.5f);
    const float inv_h = h > 1 ? 1.0f / static_cast<float>(h - 1) : 0.0f;
    for (int py = std::max(0, y - 1); py < std::min(pic.height, y + h + 1); ++py) {
        const std::uint32_t row_c = lerp_color(c_top, c_bot, static_cast<float>(py - y) * inv_h);
        for (int px = std::max(0, x - 1); px < std::min(pic.width, x + w + 1); ++px) {
            const float d = rounded_sdf(px + 0.5f, py + 0.5f, static_cast<float>(x), static_cast<float>(y),
                                        static_cast<float>(w), static_cast<float>(h), r);
            if (d < 0.5f) blend_pixel(pic, px, py, row_c, std::clamp(0.5f - d, 0.0f, 1.0f));
        }
    }
}

void stroke_rounded_rect(Picture &pic, int x, int y, int w, int h, float r, std::uint32_t c_left, std::uint32_t c_right, float thickness = 1.2f) {
    r = std::min(r, std::min(w, h) * 0.5f);
    const float inv_w = w > 1 ? 1.0f / static_cast<float>(w - 1) : 0.0f;
    for (int py = std::max(0, y - 2); py < std::min(pic.height, y + h + 2); ++py) {
        for (int px = std::max(0, x - 2); px < std::min(pic.width, x + w + 2); ++px) {
            const float d = rounded_sdf(px + 0.5f, py + 0.5f, static_cast<float>(x), static_cast<float>(y),
                                        static_cast<float>(w), static_cast<float>(h), r);
            const float a = std::clamp(thickness * 0.5f + 0.5f - std::fabs(d), 0.0f, 1.0f);
            if (a > 0.01f) {
                const float t = static_cast<float>(px - x) * inv_w;
                blend_pixel(pic, px, py, lerp_color(c_left, c_right, t), a);
            }
        }
    }
}

void hline(Picture &pic, int x, int y, int w, std::uint32_t color) {
    for (int i = 0; i < w; ++i) blend_pixel(pic, x + i, y, color);
}

void draw_glass_panel(Picture &pic, int x, int y, int w, int h, float r, const ThemePalette &th) {
    fill_vgradient_rounded_rect(pic, x, y, w, h, r, th.panel_top, th.panel_bot);
    stroke_rounded_rect(pic, x, y, w, h, r, th.border, th.border, 1.2f);
    hline(pic, x + static_cast<int>(r), y + 1, std::max(0, w - static_cast<int>(r) * 2), th.sheen);
}

void draw_active_pill(Picture &pic, int x, int y, int w, int h, float r, const ThemePalette &th) {
    fill_hgradient_rounded_rect(pic, x, y, w, h, r, th.pill_bg_l, th.pill_bg_r);
    stroke_rounded_rect(pic, x, y, w, h, r, th.pill_border_l, th.pill_border_r, 1.5f);
}

// --- Smooth anti-aliased Segoe UI font (Win32 GDI glyph cache, 5x8 fallback elsewhere) ---
#ifdef _WIN32
struct Glyph {
    int w = 0, h = 0, advance = 0;
    std::vector<std::uint8_t> alpha;
};

struct FontCache {
    std::unordered_map<std::uint64_t, Glyph> glyphs;
    HDC hdc = nullptr;
    HBITMAP bmp = nullptr;
    void *bits = nullptr;
    int bw = 64, bh = 64;
    std::unordered_map<std::uint32_t, HFONT> fonts;

    FontCache() {
        HDC screen = GetDC(nullptr);
        hdc = CreateCompatibleDC(screen);
        ReleaseDC(nullptr, screen);
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = bw;
        bi.bmiHeader.biHeight = -bh;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        bmp = CreateDIBSection(hdc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        SelectObject(hdc, bmp);
        SetBkMode(hdc, OPAQUE);
        SetBkColor(hdc, RGB(0, 0, 0));
        SetTextColor(hdc, RGB(255, 255, 255));
    }
    ~FontCache() {
        for (auto &kv : fonts) DeleteObject(kv.second);
        if (bmp) DeleteObject(bmp);
        if (hdc) DeleteDC(hdc);
    }
    HFONT get_font(int size_px, bool bold) {
        const std::uint32_t key = (static_cast<std::uint32_t>(size_px) << 1) | (bold ? 1u : 0u);
        auto it = fonts.find(key);
        if (it != fonts.end()) return it->second;
        HFONT f = CreateFontA(-size_px, 0, 0, 0, bold ? FW_SEMIBOLD : FW_NORMAL, FALSE, FALSE, FALSE,
                              DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                              DEFAULT_PITCH | FF_SWISS, "Segoe UI");
        fonts[key] = f;
        return f;
    }
    const Glyph &get(int size_px, bool bold, char ch) {
        const std::uint64_t key = (static_cast<std::uint64_t>(size_px) << 16) | (bold ? 0x100u : 0u) | static_cast<unsigned char>(ch);
        auto it = glyphs.find(key);
        if (it != glyphs.end()) return it->second;
        Glyph g;
        HFONT f = get_font(size_px, bold);
        SelectObject(hdc, f);
        SIZE sz{};
        const char s[2] = {ch, '\0'};
        GetTextExtentPoint32A(hdc, s, 1, &sz);
        g.advance = std::max(1, static_cast<int>(sz.cx));
        g.w = std::min(bw, g.advance + 2);
        g.h = std::min(bh, std::max(1, static_cast<int>(sz.cy)));
        std::memset(bits, 0, static_cast<std::size_t>(bw) * bh * 4);
        TextOutA(hdc, 0, 0, s, 1);
        GdiFlush();
        g.alpha.resize(static_cast<std::size_t>(g.w) * g.h);
        const auto *src = static_cast<const std::uint32_t *>(bits);
        for (int y = 0; y < g.h; ++y) {
            for (int x = 0; x < g.w; ++x) {
                const std::uint32_t p = src[static_cast<std::size_t>(y) * bw + x];
                g.alpha[static_cast<std::size_t>(y) * g.w + x] = static_cast<std::uint8_t>(p & 0xFFu);
            }
        }
        return glyphs.emplace(key, std::move(g)).first->second;
    }
};

FontCache &font_cache() {
    static FontCache fc;
    return fc;
}

int text_width_px(const std::string &s, int size_px, bool bold = false) {
    auto &fc = font_cache();
    int w = 0;
    for (char ch : s) {
        if (static_cast<unsigned char>(ch) < 32) continue;
        w += fc.get(size_px, bold, ch).advance;
    }
    return w;
}

void draw_text_px(Picture &pic, int x, int y, const std::string &s, int size_px, std::uint32_t color, bool bold = false) {
    auto &fc = font_cache();
    int cx = x;
    for (char ch : s) {
        if (static_cast<unsigned char>(ch) < 32) continue;
        const Glyph &g = fc.get(size_px, bold, ch);
        for (int gy = 0; gy < g.h; ++gy) {
            for (int gx = 0; gx < g.w; ++gx) {
                const std::uint8_t a = g.alpha[static_cast<std::size_t>(gy) * g.w + gx];
                if (a > 0) blend_pixel(pic, cx + gx, y + gy, color, static_cast<float>(a) / 255.0f);
            }
        }
        cx += g.advance;
    }
}
#else
int text_width_px(const std::string &s, int size_px, bool = false) {
    const int scale = std::max(1, size_px / 8);
    return static_cast<int>(s.size()) * 6 * scale;
}
void draw_text_px(Picture &pic, int x, int y, const std::string &s, int size_px, std::uint32_t color, bool = false) {
    const int scale = std::max(1, size_px / 8);
    overlay_font::draw_text(pic, x, y, s, color, scale);
}
#endif

std::string clip_text(const std::string &s, int max_w, int size_px, bool bold = false) {
    if (text_width_px(s, size_px, bold) <= max_w) return s;
    std::string out = s;
    while (!out.empty() && text_width_px(out + "...", size_px, bold) > max_w) out.pop_back();
    return out + "...";
}

void draw_keycap(Picture &pic, int x, int y, const std::string &label, int size_px, const ThemePalette &th) {
    const int tw = text_width_px(label, size_px, false);
    const int kw = tw + 12, kh = size_px + 6;
    fill_rounded_rect(pic, x, y, kw, kh, 4.0f, th.keycap_bg);
    stroke_rounded_rect(pic, x, y, kw, kh, 4.0f, th.keycap_border, th.keycap_border, 1.0f);
    draw_text_px(pic, x + 6, y + 2, label, size_px, th.keycap_text, false);
}

void draw_footer_pill(Picture &pic, int center_x, int y,
                      const std::string &k1, const std::string &l1,
                      const std::string &k2, const std::string &l2,
                      const ThemePalette &th, int *r1 = nullptr, int *r2 = nullptr) {
    int w = 24;
    if (!k1.empty()) w += text_width_px(k1, 11) + 12 + 6 + text_width_px(l1, 12);
    if (!k2.empty()) w += 18 + text_width_px(k2, 11) + 12 + 6 + text_width_px(l2, 12);
    const int h = 28;
    const int x = center_x - w / 2;
    fill_rounded_rect(pic, x, y, w, h, h * 0.5f, th.panel_bot);
    stroke_rounded_rect(pic, x, y, w, h, h * 0.5f, th.border, th.border, 1.0f);
    int cx = x + 12;
    if (!k1.empty()) {
        const int seg_x = cx - 6;
        draw_keycap(pic, cx, y + 5, k1, 11, th);
        cx += text_width_px(k1, 11) + 18;
        draw_text_px(pic, cx, y + 6, l1, 12, th.dim);
        cx += text_width_px(l1, 12);
        if (r1) { r1[0] = seg_x; r1[1] = y; r1[2] = cx - seg_x + 6; r1[3] = h; }
        cx += 18;
    }
    if (!k2.empty()) {
        const int seg_x = cx - 6;
        draw_keycap(pic, cx, y + 5, k2, 11, th);
        cx += text_width_px(k2, 11) + 18;
        draw_text_px(pic, cx, y + 6, l2, 12, th.dim);
        cx += text_width_px(l2, 12);
        if (r2) { r2[0] = seg_x; r2[1] = y; r2[2] = cx - seg_x + 6; r2[3] = h; }
    }
}

// --- Crisp 16x16 vector row icons ---
void draw_icon(Picture &pic, int x, int y, Command cmd, std::uint32_t color) {
    auto px = [&](int dx, int dy, int w = 1, int h = 1) {
        for (int yy = 0; yy < h; ++yy)
            for (int xx = 0; xx < w; ++xx) blend_pixel(pic, x + dx + xx, y + dy + yy, color);
    };
    switch (cmd) {
    case Command::resume:
        for (int i = 0; i < 6; ++i) px(4 + i, 3 + i, 1, 10 - i * 2);
        break;
    case Command::save:
        px(7, 2, 2, 7); px(5, 7, 6, 1); px(6, 8, 4, 1); px(7, 9, 2, 1);
        px(2, 11, 12, 2); px(2, 9, 2, 2); px(12, 9, 2, 2);
        break;
    case Command::load:
        px(7, 4, 2, 7); px(5, 5, 6, 1); px(6, 4, 4, 1); px(7, 3, 2, 1);
        px(2, 11, 12, 2); px(2, 9, 2, 2); px(12, 9, 2, 2);
        break;
    case Command::look:
        stroke_rounded_rect(pic, x + 1, y + 2, 14, 12, 2.0f, color, color, 1.2f);
        px(4, 9, 3, 2); px(6, 7, 3, 4); px(9, 8, 3, 3); px(10, 5, 2, 2);
        break;
    case Command::renderer:
        // Chip/GPU icon for Classic vs PCSX2 renderer
        stroke_rounded_rect(pic, x + 3, y + 3, 10, 10, 1.5f, color, color, 1.2f);
        px(6, 6, 4, 4);
        px(5, 1, 1, 2); px(8, 1, 1, 2); px(11, 1, 1, 2);
        px(5, 13, 1, 2); px(8, 13, 1, 2); px(11, 13, 1, 2);
        break;
    case Command::scale:
    case Command::fullscreen:
        stroke_rounded_rect(pic, x + 1, y + 2, 14, 9, 1.5f, color, color, 1.2f);
        px(6, 11, 4, 2); px(4, 13, 8, 1);
        break;
    case Command::sharp_2d:
        px(3, 3, 10, 2); px(7, 5, 2, 8);
        break;
    case Command::overscan:
        px(1, 1, 4, 2); px(1, 1, 2, 4);
        px(11, 1, 4, 2); px(13, 1, 2, 4);
        px(1, 13, 4, 2); px(1, 11, 2, 4);
        px(11, 13, 4, 2); px(13, 11, 2, 4);
        break;
    case Command::widescreen:
        stroke_rounded_rect(pic, x + 1, y + 3, 14, 10, 1.5f, color, color, 1.2f);
        px(4, 7, 2, 2); px(10, 7, 2, 2);
        break;
    case Command::theme:
        stroke_rounded_rect(pic, x + 2, y + 2, 12, 12, 6.0f, color, color, 1.3f);
        px(6, 5, 2, 2); px(9, 7, 2, 2); px(6, 9, 2, 2);
        break;
    case Command::keys:
        stroke_rounded_rect(pic, x + 1, y + 4, 14, 8, 2.0f, color, color, 1.2f);
        px(3, 6, 2, 1); px(6, 6, 2, 1); px(9, 6, 2, 1); px(12, 6, 1, 1);
        px(4, 9, 8, 1);
        break;
    case Command::change_keys:
        stroke_rounded_rect(pic, x + 1, y + 4, 14, 8, 3.0f, color, color, 1.2f);
        px(4, 7, 4, 1); px(5, 6, 1, 3); px(10, 6, 2, 1); px(11, 8, 2, 1);
        break;
    case Command::quit:
        stroke_rounded_rect(pic, x + 2, y + 2, 8, 12, 1.5f, color, color, 1.2f);
        px(7, 7, 7, 2); px(11, 5, 2, 6);
        break;
    default:
        stroke_rounded_rect(pic, x + 2, y + 2, 12, 12, 2.0f, color, color, 1.2f);
        break;
    }
}

bool of_the_picture(Command c) { return c == Command::look || c == Command::sharp_2d || c == Command::overscan; }

std::string entry_label(int i, bool quit_armed, bool usable) {
    if (!usable && kCommands[i] == Command::renderer) return "Renderer";
    switch (kCommands[i]) {
    case Command::resume: return "Resume";
    case Command::save: return "Quick save";
    case Command::load: return "Quick load";
    case Command::look: return "Picture look";
    case Command::renderer: return "Renderer";
    case Command::scale: return "Resolution";
    case Command::sharp_2d: return "Text and menus";
    case Command::overscan: return "Overscan crop";
    case Command::widescreen: return "Widescreen";
    case Command::fullscreen: return "Full screen";
    case Command::theme: return "Menu theme";
    case Command::keys: return "Show keys";
    case Command::change_keys: return "Change keys";
    case Command::quit: return quit_armed ? "Really quit? Enter again" : "Quit the game";
    default: return "";
    }
}

std::string entry_value(int i, const Values &v, bool usable) {
    if (kCommands[i] == Command::renderer) return usable ? "< " + v.renderer + " >" : "only one";
    if (!usable) return "not with this renderer";
    switch (kCommands[i]) {
    case Command::look: return "< " + v.look + " >";
    case Command::scale: {
        static const char *const kSize[] = {" (480p)", " (720p)", " (1080p)", " (4K)"};
        const int n = std::max(v.scale_next, 1);
        return "< " + std::to_string(n) + "x" + (n <= 4 ? kSize[n - 1] : "") + " >";
    }
    case Command::sharp_2d: {
        static const char *const kNames[] = {"soft", "sharp", "sharpest"};
        const auto name = [](int n) { return kNames[n >= 0 && n <= 2 ? n : 1]; };
        if (v.sharp_locked) return std::string(name(v.sharp_now)) + " (PS2_SHARP_2D)";
        return std::string("< ") + name(v.sharp_next) + " >" + (v.sharp_next != v.sharp_now ? " *" : "");
    }
    case Command::overscan: {
        static const char *const kCrop[] = {"off", "3%", "5%", "7%", "10%"};
        return std::string("< ") + kCrop[v.overscan >= 0 && v.overscan <= 4 ? v.overscan : 0] + " >";
    }
    case Command::widescreen:
        if (v.widescreen_built) return "16:9 (built in)";
        return std::string("< ") + (v.widescreen ? "16:9" : "4:3") + " >";
    case Command::fullscreen: return v.fullscreen ? "on" : "off";
    case Command::theme: {
        const std::string tname = v.menu_theme_name.empty() ? std::string("Dark") : v.menu_theme_name;
        return "< " + tname + " >";
    }
    default: return "";
    }
}

}  // namespace

const ThemePalette &theme_palette(int theme) { return kThemes[std::clamp(theme, 0, 10)]; }

void draw_ui_text(Picture &pic, int x, int y, int px_size, bool bold, const std::string &text, std::uint32_t col, int max_w) {
    const std::string s = max_w > 0 ? clip_text(text, max_w, px_size, bold) : text;
    draw_text_px(pic, x, y, s, px_size, col, bold);
}

int measure_ui_text(int px_size, bool bold, const std::string &text) {
    return text_width_px(text, px_size, bold);
}

bool Menu::usable(int entry) const { return kCommands[entry] == Command::renderer ? renderer_entry_ : picture_entries_ || !of_the_picture(kCommands[entry]); }

int Menu::count() const {
    if (page_ != Page::keys) return kEntries;
    return header_rows() + table_rows() + footer_rows();
}

void Menu::set_input_mode(int mode) {
    input_mode_ = std::clamp(mode, 0, 2);
    if (input_mode_ == 1) active_col_ = CaptureColumn::Controller;
    else if (input_mode_ == 0) active_col_ = CaptureColumn::KeyboardMouse;
    const int n = count();
    if (selected_ >= n) selected_ = std::max(0, n - 1);
    fit();
}

int Menu::key_row() const {
    if (page_ != Page::keys) return -1;
    const int h = header_rows(), t = table_rows();
    if (selected_ >= h && selected_ < h + t) return selected_ - h;
    return -1;
}

void Menu::start_capture(CaptureColumn col, int action_row, std::uint32_t now_ms) {
    capture_.column = col;
    capture_.row = action_row;
    capture_.deadline_ms = now_ms + 3000u;
    capture_.last_shown_sec = 3;
}

void Menu::stop_capture() {
    capture_ = CaptureState{};
}

bool Menu::tick_capture(std::uint32_t now_ms, bool &timed_out) {
    timed_out = false;
    if (!capturing()) return false;
    const std::int32_t rem_ms = static_cast<std::int32_t>(capture_.deadline_ms - now_ms);
    if (rem_ms <= 0) {
        stop_capture();
        timed_out = true;
        return true;
    }
    const int sec = std::clamp((rem_ms + 999) / 1000, 1, 3);
    if (sec != capture_.last_shown_sec) {
        capture_.last_shown_sec = sec;
        return true;
    }
    return false;
}

bool Menu::is_in_capture_cell(int x, int y) const {
    return capturing() && cap_w_ > 0 && cap_h_ > 0 &&
           x >= cap_x_ && x < cap_x_ + cap_w_ && y >= cap_y_ && y < cap_y_ + cap_h_;
}

void Menu::defaults_popup_cancel() {
    defaults_popup_ = false;
    defaults_popup_choice_ = 1;
}

int Menu::defaults_popup_hit(int x, int y) const {
    if (!defaults_popup_) return -1;
    if (x >= popup_yes_x_ && x < popup_yes_x_ + popup_yes_w_ && y >= popup_yes_y_ && y < popup_yes_y_ + popup_yes_h_) return 0;
    if (x >= popup_cancel_x_ && x < popup_cancel_x_ + popup_cancel_w_ && y >= popup_cancel_y_ && y < popup_cancel_y_ + popup_cancel_h_) return 1;
    return -1;
}

void Menu::fit() {
    const int t = table_rows();
    const int shown = std::min(t, kVisibleRows);
    const int row = key_row();
    if (row >= 0) {
        if (row < top_) top_ = row;
        if (row >= top_ + shown) top_ = row - shown + 1;
    }
    top_ = std::clamp(top_, 0, std::max(0, t - shown));
}

void Menu::show_keys_page() {
    main_selected_ = selected_;
    page_ = Page::show_keys;
}

bool Menu::back() {
    if (page_ == Page::main) return false;
    if (page_ == Page::keys && defaults_popup_) {
        defaults_popup_cancel();
        return true;
    }
    page_ = Page::main;
    selected_ = main_selected_;
    stop_capture();
    defaults_popup_ = false;
    return true;
}

void Menu::open() {
    open_ = true;
    quit_armed_ = false;
    page_ = Page::main;
    stop_capture();
    defaults_popup_ = false;
    defaults_popup_choice_ = 1;
    top_ = 0;
    selected_ = 0;  // always starts on Resume, so a second press of the key that opened it gives the game back
}

void Menu::move(int delta) {
    if (page_ == Page::show_keys) return;
    if (defaults_popup_) {
        defaults_popup_choice_ = (defaults_popup_choice_ + (delta != 0 ? 1 : 0)) % 2;
        return;
    }
    quit_armed_ = false;
    const int n = count();
    if (n <= 0) return;
    selected_ = (selected_ + delta % n + n) % n;
    while (page_ == Page::main && !usable(selected_)) selected_ = (selected_ + (delta < 0 ? n - 1 : 1)) % n;
    if (page_ == Page::keys) fit();
}

Command Menu::choose() {
    if (page_ == Page::show_keys) {
        back();
        return Command::none;
    }
    if (page_ == Page::keys) {
        if (defaults_popup_) {
            const bool yes = defaults_popup_choice_ == 0;
            defaults_popup_cancel();
            return yes ? Command::key_defaults : Command::none;
        }
        if (selected_ == 0) return Command::input_mode;
        if (input_mode_ == 1 && selected_ == 1) return Command::controller_device;
        const int h = header_rows(), t = table_rows();
        if (selected_ >= h && selected_ < h + t) return Command::key_edit;
        const int f_idx = selected_ - (h + t);
        if (input_mode_ != 2 && f_idx == 0) {
            defaults_popup_ = true;
            defaults_popup_choice_ = 1;  // default to Cancel for safety
            return Command::none;
        }
        back();
        return Command::none;
    }
    const Command c = kCommands[selected_];
    if (c == Command::change_keys) {
        main_selected_ = selected_;
        page_ = Page::keys;
        selected_ = 0;
        top_ = 0;
        stop_capture();
        defaults_popup_ = false;
        return c;
    }
    if (c != Command::quit) return c;
    if (quit_armed_) return c;
    quit_armed_ = true;
    return Command::none;
}

Command Menu::side(int delta) {
    if (page_ == Page::show_keys) return Command::none;
    if (page_ == Page::keys) {
        if (defaults_popup_) {
            if (delta != 0) defaults_popup_choice_ = (defaults_popup_choice_ + 1) % 2;
            return Command::none;
        }
        if (selected_ == 0) return Command::input_mode;
        if (input_mode_ == 1 && selected_ == 1) return Command::controller_device;
        if (key_row() >= 0 && delta != 0) {
            active_col_ = active_col_ == CaptureColumn::KeyboardMouse ? CaptureColumn::Controller : CaptureColumn::KeyboardMouse;
            return Command::none;
        }
        return Command::none;
    }
    const Command c = kCommands[selected_];
    return c == Command::look || c == Command::renderer || c == Command::scale || c == Command::sharp_2d ||
                   c == Command::overscan || c == Command::widescreen || c == Command::fullscreen || c == Command::theme
               ? c
               : Command::none;
}

bool Menu::select_at(int x, int y) {
    if (page_ == Page::show_keys) return false;
    if (page_ == Page::keys) {
        if (defaults_popup_) {
            const int hit = defaults_popup_hit(x, y);
            if (hit < 0) return false;
            defaults_popup_choice_ = hit;
            return true;
        }
        if (capturing() || entry_h_ <= 0 || x < entry_x_ || x >= entry_x_ + entry_w_) return false;
        const int h = header_rows(), t = table_rows(), f = footer_rows();
        int now = -1;
        if (y >= header_y_ && y < header_y_ + h * entry_h_) {
            now = (y - header_y_) / entry_h_;
        } else if (t > 0 && y >= rows_y_ && y < rows_y_ + keys_shown_ * entry_h_) {
            now = h + top_ + (y - rows_y_) / entry_h_;
            if (x >= pad_col_x_ && x < pad_col_x_ + pad_col_w_) active_col_ = CaptureColumn::Controller;
            else if (x >= km_col_x_ && x < km_col_x_ + km_col_w_) active_col_ = CaptureColumn::KeyboardMouse;
        } else if (y >= footer_y_ && y < footer_y_ + f * entry_h_) {
            now = h + t + (y - footer_y_) / entry_h_;
        }
        if (now < 0) return false;
        selected_ = now;
        return true;
    }
    if (entry_h_ <= 0 || x < entry_x_ || x >= entry_x_ + entry_w_) return false;
    int now = -1;
    for (int i = 0; i < kEntries; ++i) {
        if (y >= main_row_y_[i] && y < main_row_y_[i] + entry_h_) { now = i; break; }
    }
    if (now < 0 || !usable(now)) return false;
    if (now != selected_) quit_armed_ = false;
    selected_ = now;
    return true;
}

int Menu::click_delta(int x, int y) const {
    if (page_ != Page::main || entry_h_ <= 0) return 1;
    int row = -1;
    for (int i = 0; i < kEntries; ++i) {
        if (y >= main_row_y_[i] && y < main_row_y_[i] + entry_h_) { row = i; break; }
    }
    if (row < 0 || main_val_w_[row] <= 0) return 1;
    if (x >= main_val_x_[row] - 6 && x < main_val_x_[row] + main_val_w_[row] / 2) return -1;
    return 1;
}

int Menu::footer_pill_hit(int x, int y) const {
    if (pill1_w_ > 0 && x >= pill1_x_ && x < pill1_x_ + pill1_w_ && y >= pill1_y_ && y < pill1_y_ + pill1_h_) return 1;
    if (pill2_w_ > 0 && x >= pill2_x_ && x < pill2_x_ + pill2_w_ && y >= pill2_y_ && y < pill2_y_ + pill2_h_) return 2;
    return 0;
}

bool Menu::scrollbar_drag(int y) {
    if (!sb_dragging_ || page_ != Page::keys || input_mode_ == 2 || sb_h_ <= 0) return false;
    const int t_rows = table_rows();
    const int shown = keys_shown_ > 0 ? keys_shown_ : std::min(t_rows, kVisibleRows);
    if (t_rows <= shown) return false;
    const int max_top = t_rows - shown;
    const int rel_y = std::clamp(y - sb_y_, 0, sb_h_ - 1);
    const int new_top = std::clamp(rel_y * max_top / std::max(1, sb_h_ - 1), 0, max_top);
    if (new_top == top_) return false;
    top_ = new_top;
    return true;
}

bool Menu::scrollbar_hit(int x, int y) {
    if (page_ != Page::keys || input_mode_ == 2 || sb_w_ <= 0 || sb_h_ <= 0) return false;
    if (x < sb_x_ || x >= sb_x_ + sb_w_ || y < sb_y_ || y >= sb_y_ + sb_h_) return false;
    sb_dragging_ = true;
    scrollbar_drag(y);
    return true;
}

bool Menu::scroll_wheel(int delta) {
    if (page_ != Page::keys || input_mode_ == 2 || delta == 0) return false;
    const int t_rows = table_rows();
    const int shown = keys_shown_ > 0 ? keys_shown_ : std::min(t_rows, kVisibleRows);
    if (t_rows <= shown) return false;
    const int max_top = t_rows - shown;
    const int new_top = std::clamp(top_ + delta, 0, max_top);
    if (new_top == top_) return false;
    top_ = new_top;
    return true;
}

void Menu::draw_keys(int window_width, int window_height, const Values &values, Picture &out) {
    const ThemePalette &th = palette(values.menu_theme);
    input_mode_ = std::clamp(values.input_mode, 0, 2);
    key_rows_ = static_cast<int>(values.key_rows.size());
    fit();
    const int h_rows = header_rows();
    const int t_rows = table_rows();
    const int f_rows = footer_rows();
    const int shown = std::min(t_rows, kVisibleRows);
    keys_shown_ = shown;

    const int panel_w = std::clamp(window_width - 60, 560, 740);
    const int pad_x = 22;
    const int row_h = 30;
    const int header_h = 54;
    const int sel_h = h_rows * row_h + 8;
    const int body_h = input_mode_ == 2 ? (5 * row_h + 12) : (row_h + shown * row_h + 4);
    const int footer_rows_h = f_rows * row_h + 8;
    const int note_h = 44;
    const int panel_h = header_h + sel_h + body_h + footer_rows_h + note_h + 16;
    const int total_h = panel_h + 42;

    out.width = panel_w;
    out.height = total_h;
    out.x = std::max(0, (window_width - panel_w) / 2);
    out.y = std::max(8, (window_height - total_h) / 2);
    out.rgba.assign(static_cast<std::size_t>(out.width) * out.height, 0u);

    draw_glass_panel(out, 0, 0, panel_w, panel_h, 14.0f, th);
    const std::string title = "CONTROLS";
    draw_text_px(out, pad_x, 16, title, 18, th.title, true);
    if (t_rows > shown) {
        const std::string where = std::to_string(top_ + 1) + "-" + std::to_string(top_ + shown) + " of " + std::to_string(t_rows);
        draw_text_px(out, panel_w - pad_x - text_width_px(where, 12), 20, where, 12, th.dim);
    }
    hline(out, pad_x, 48, panel_w - pad_x * 2, th.divider);

    const int inner_w = panel_w - pad_x * 2;
    const int label_w = 180;
    const int km_x_rel = pad_x + label_w;
    const int km_w_px = (inner_w - label_w) / 2;
    const int pad_x_rel = km_x_rel + km_w_px;
    const int pad_w_px = panel_w - pad_x - pad_x_rel;
    km_col_x_ = out.x + km_x_rel;
    km_col_w_ = km_w_px;
    pad_col_x_ = out.x + pad_x_rel;
    pad_col_w_ = pad_w_px;
    cap_x_ = cap_y_ = cap_w_ = cap_h_ = 0;

    int y = header_h;
    entry_x_ = out.x + pad_x;
    entry_w_ = inner_w;
    entry_h_ = row_h;
    header_y_ = out.y + y;

    auto draw_full_row = [&](int index, const std::string &left, const std::string &right) {
        const bool lit = !defaults_popup_ && index == selected_;
        if (lit) draw_active_pill(out, pad_x, y + 2, inner_w, row_h - 4, 8.0f, th);
        draw_text_px(out, pad_x + 12, y + 6, left, 13, lit ? th.pill_text : th.text, lit);
        if (!right.empty()) {
            const std::string clipped = clip_text(right, inner_w / 2, 12, false);
            const int rw = text_width_px(clipped, 12);
            draw_text_px(out, panel_w - pad_x - 12 - rw, y + 7, clipped, 12, lit ? th.pill_dim : th.dim);
        }
        y += row_h;
    };

    draw_full_row(0, "Input mode", "<  " + values.input_mode_name + "  >");
    if (input_mode_ == 1) {
        const std::string ctrl = values.controller_label.empty() ? "None detected" : values.controller_label;
        draw_full_row(1, "Controller", "<  " + ctrl + "  >");
    }
    y += 8;

    if (input_mode_ == 2) {
        rows_y_ = out.y + y;
        const int card_h = 5 * row_h;
        fill_rounded_rect(out, pad_x, y, inner_w, card_h, 10.0f, th.card_bg);
        stroke_rounded_rect(out, pad_x, y, inner_w, card_h, 10.0f, th.card_border, th.card_border, 1.0f);
        draw_text_px(out, pad_x + 16, y + 18, "K+M Passthrough (PS2 USB HID)", 14, th.title, true);
        draw_text_px(out, pad_x + 16, y + 48, "Keyboard and Mouse are passed directly to the PS2 USB ports.", 12, th.text);
        draw_text_px(out, pad_x + 16, y + 72, "Configure controls inside the game.", 12, th.text);
        draw_text_px(out, pad_x + 16, y + 102, "Press F1 at any time to release the mouse and open this menu.", 12, th.dim);
        y += card_h + 12;
    } else {
        draw_text_px(out, pad_x + 12, y + 5, "Action", 12, th.dim, true);
        draw_text_px(out, km_x_rel + 8, y + 5, "Keyboard / Mouse", 12, th.dim, true);
        draw_text_px(out, pad_x_rel + 8, y + 5, "Controller", 12, th.dim, true);
        y += row_h;
        rows_y_ = out.y + y;
        const int list_top_y = y;

        for (int r = 0; r < shown; ++r) {
            const int action = top_ + r;
            const int idx = h_rows + action;
            const Values::KeyRow &row = values.key_rows[action];
            const bool row_lit = !defaults_popup_ && idx == selected_;
            if (row_lit) fill_rounded_rect(out, pad_x, y + 2, inner_w - (t_rows > shown ? 10 : 0), row_h - 4, 8.0f, th.card_bg);

            const bool cap_km = capturing() && capture_.row == action && capture_.column == CaptureColumn::KeyboardMouse;
            const bool cap_pad = capturing() && capture_.row == action && capture_.column == CaptureColumn::Controller;
            const bool lit_km = row_lit && active_col_ == CaptureColumn::KeyboardMouse;
            const bool lit_pad = row_lit && active_col_ == CaptureColumn::Controller;

            draw_text_px(out, pad_x + 12, y + 6, clip_text(row.label, label_w - 18, 13, row_lit), 13, row_lit ? th.title : th.text, row_lit);

            const int pad_cell_w = pad_w_px - (t_rows > shown ? 10 : 0);
            if (cap_km) {
                fill_rounded_rect(out, km_x_rel + 2, y + 2, km_w_px - 4, row_h - 4, 7.0f, th.capture_bg);
                stroke_rounded_rect(out, km_x_rel + 2, y + 2, km_w_px - 4, row_h - 4, 7.0f, th.capture_border, th.capture_border, 1.4f);
                cap_x_ = out.x + km_x_rel + 2; cap_y_ = out.y + y + 2; cap_w_ = km_w_px - 4; cap_h_ = row_h - 4;
                const std::string prompt = "Press input... (" + std::to_string(capture_.last_shown_sec) + ")";
                draw_text_px(out, km_x_rel + 10, y + 7, clip_text(prompt, km_w_px - 20, 12, true), 12, th.capture_text, true);
            } else {
                if (lit_km) draw_active_pill(out, km_x_rel + 2, y + 2, km_w_px - 4, row_h - 4, 7.0f, th);
                draw_text_px(out, km_x_rel + 10, y + 7, clip_text(row.keys, km_w_px - 20, 12), 12, lit_km ? th.pill_text : th.text);
            }

            if (cap_pad) {
                fill_rounded_rect(out, pad_x_rel + 2, y + 2, pad_cell_w - 4, row_h - 4, 7.0f, th.capture_bg);
                stroke_rounded_rect(out, pad_x_rel + 2, y + 2, pad_cell_w - 4, row_h - 4, 7.0f, th.capture_border, th.capture_border, 1.4f);
                cap_x_ = out.x + pad_x_rel + 2; cap_y_ = out.y + y + 2; cap_w_ = pad_cell_w - 4; cap_h_ = row_h - 4;
                const std::string prompt = "Press input... (" + std::to_string(capture_.last_shown_sec) + ")";
                draw_text_px(out, pad_x_rel + 10, y + 7, clip_text(prompt, pad_cell_w - 20, 12, true), 12, th.capture_text, true);
            } else {
                if (lit_pad) draw_active_pill(out, pad_x_rel + 2, y + 2, pad_cell_w - 4, row_h - 4, 7.0f, th);
                draw_text_px(out, pad_x_rel + 10, y + 7, clip_text(row.pad, pad_cell_w - 20, 12), 12, lit_pad ? th.pill_text : th.text);
            }
            y += row_h;
        }
        sb_x_ = sb_y_ = sb_w_ = sb_h_ = 0;
        if (t_rows > shown) {
            const int track_w = 5;
            const int track_x = panel_w - pad_x - track_w;
            const int track_y = list_top_y + 2;
            const int track_h = std::max(1, shown * row_h - 4);
            const int max_top = t_rows - shown;
            const int thumb_h = std::max(18, track_h * shown / t_rows);
            const int thumb_y = track_y + (max_top > 0 ? (track_h - thumb_h) * top_ / max_top : 0);
            fill_rounded_rect(out, track_x, track_y, track_w, track_h, 2.5f, th.prog_track);
            fill_rounded_rect(out, track_x, thumb_y, track_w, thumb_h, 2.5f, th.pill_bg_l);
            sb_x_ = out.x + track_x - 3;
            sb_y_ = out.y + track_y;
            sb_w_ = track_w + 6;
            sb_h_ = track_h;
        }
        y += 4;
    }

    y += 8;
    footer_y_ = out.y + y;
    if (input_mode_ != 2) {
        draw_full_row(h_rows + t_rows, "Restore Defaults", "");
        draw_full_row(h_rows + t_rows + 1, "Back", "");
    } else {
        draw_full_row(h_rows + t_rows, "Back", "");
    }

    y += 8;
    hline(out, pad_x, y, inner_w, th.divider);
    y += 10;
    if (!values.key_note.empty()) {
        draw_text_px(out, pad_x, y, clip_text(values.key_note, inner_w, 12), 12, th.title);
    } else {
        draw_text_px(out, pad_x, y, "Reserved: F1 F2 F5 F8 F9 F11  |  Left/Right: mode/col", 12, th.dim);
    }

    int r1[4] = {}, r2[4] = {};
    draw_footer_pill(out, panel_w / 2, panel_h + 8, "Enter", "Change", "Esc", "Back", th, r1, r2);
    pill1_x_ = out.x + r1[0]; pill1_y_ = out.y + r1[1]; pill1_w_ = r1[2]; pill1_h_ = r1[3];
    pill2_x_ = out.x + r2[0]; pill2_y_ = out.y + r2[1]; pill2_w_ = r2[2]; pill2_h_ = r2[3];

    popup_yes_x_ = popup_yes_y_ = popup_yes_w_ = popup_yes_h_ = 0;
    popup_cancel_x_ = popup_cancel_y_ = popup_cancel_w_ = popup_cancel_h_ = 0;
    if (defaults_popup_) {
        fill_rounded_rect(out, 0, 0, panel_w, panel_h, 14.0f, th.scrim);
        const int pw = std::min(panel_w - 60, 440);
        const int ph = 148;
        const int px = (panel_w - pw) / 2;
        const int py = (panel_h - ph) / 2;
        fill_rounded_rect(out, px, py, pw, ph, 12.0f, th.popup_top);
        stroke_rounded_rect(out, px, py, pw, ph, 12.0f, th.popup_border, th.popup_border, 1.5f);

        draw_text_px(out, px + 22, py + 20, "Restore Defaults", 16, th.title, true);
        draw_text_px(out, px + 22, py + 52, "Restore default bindings for the current mode?", 13, th.text);

        const int btn_w = 110, btn_h = 32, btn_gap = 18;
        const int btn_y = py + ph - btn_h - 20;
        const int yes_x = px + (pw - (2 * btn_w + btn_gap)) / 2;
        const int cancel_x = yes_x + btn_w + btn_gap;
        const bool yes_lit = defaults_popup_choice_ == 0;
        const bool cancel_lit = defaults_popup_choice_ == 1;

        if (yes_lit) draw_active_pill(out, yes_x, btn_y, btn_w, btn_h, 8.0f, th);
        else { fill_rounded_rect(out, yes_x, btn_y, btn_w, btn_h, 8.0f, th.card_bg); stroke_rounded_rect(out, yes_x, btn_y, btn_w, btn_h, 8.0f, th.card_border, th.card_border, 1.0f); }
        draw_text_px(out, yes_x + (btn_w - text_width_px("Yes", 13, yes_lit)) / 2, btn_y + 7, "Yes", 13, yes_lit ? th.pill_text : th.text, yes_lit);

        if (cancel_lit) draw_active_pill(out, cancel_x, btn_y, btn_w, btn_h, 8.0f, th);
        else { fill_rounded_rect(out, cancel_x, btn_y, btn_w, btn_h, 8.0f, th.card_bg); stroke_rounded_rect(out, cancel_x, btn_y, btn_w, btn_h, 8.0f, th.card_border, th.card_border, 1.0f); }
        draw_text_px(out, cancel_x + (btn_w - text_width_px("Cancel", 13, cancel_lit)) / 2, btn_y + 7, "Cancel", 13, cancel_lit ? th.pill_text : th.text, cancel_lit);

        popup_yes_x_ = out.x + yes_x; popup_yes_y_ = out.y + btn_y; popup_yes_w_ = btn_w; popup_yes_h_ = btn_h;
        popup_cancel_x_ = out.x + cancel_x; popup_cancel_y_ = out.y + btn_y; popup_cancel_w_ = btn_w; popup_cancel_h_ = btn_h;
    }
}

void Menu::draw_show_keys(int window_width, int window_height, const Values &values, Picture &out) {
    const ThemePalette &th = palette(values.menu_theme);
    const int panel_w = std::clamp(window_width - 60, 620, 760);
    const int panel_h = 410;
    const int total_h = panel_h + 44;
    const int pad_x = 22;

    out.width = panel_w;
    out.height = total_h;
    out.x = std::max(0, (window_width - panel_w) / 2);
    out.y = std::max(8, (window_height - total_h) / 2);
    out.rgba.assign(static_cast<std::size_t>(out.width) * out.height, 0u);

    draw_glass_panel(out, 0, 0, panel_w, panel_h, 14.0f, th);
    const std::string title = "CONTROLS";
    draw_text_px(out, (panel_w - text_width_px(title, 20, true)) / 2, 14, title, 20, th.title, true);
    hline(out, pad_x, 48, panel_w - pad_x * 2, th.divider);

    const bool use_pad = (values.input_mode == 1);
    auto find_bind = [&](const std::string &needle, const char *fallback) -> std::string {
        for (const auto &r : values.key_rows) {
            if (r.label.find(needle) != std::string::npos) {
                const std::string &src = use_pad ? r.pad : r.keys;
                return src.empty() ? std::string("None") : src;
            }
        }
        return fallback;
    };

    auto draw_bind_row = [&](int rx, int ry, const std::string &key, const std::string &label) {
        const std::string k = clip_text(key, 66, 11, false);
        draw_keycap(out, rx, ry, k, 11, th);
        draw_text_px(out, rx + text_width_px(k, 11) + 20, ry + 1, label, 12, th.text);
    };

    const int col_gap = 20;
    const int col_w = (panel_w - pad_x * 2 - col_gap * 2) / 3;
    const int c1x = pad_x;
    const int c2x = c1x + col_w + col_gap;
    const int c3x = c2x + col_w + col_gap;

    auto draw_cluster = [&](int cx, int top_y, const std::string &up, const std::string &left,
                            const std::string &down, const std::string &right, const std::string &caption) {
        const std::string ku = clip_text(up, 52, 11, false);
        const std::string kl = clip_text(left, 52, 11, false);
        const std::string kd = clip_text(down, 52, 11, false);
        const std::string kr = clip_text(right, 52, 11, false);
        const int wu = text_width_px(ku, 11) + 12;
        const int wl = text_width_px(kl, 11) + 12;
        const int wd = text_width_px(kd, 11) + 12;
        const int wr = text_width_px(kr, 11) + 12;
        const int mid_x = cx + col_w / 2;
        draw_keycap(out, mid_x - wu / 2, top_y, ku, 11, th);
        const int row2_w = wl + 6 + wd + 6 + wr;
        int rx = mid_x - row2_w / 2;
        draw_keycap(out, rx, top_y + 26, kl, 11, th); rx += wl + 6;
        draw_keycap(out, rx, top_y + 26, kd, 11, th); rx += wd + 6;
        draw_keycap(out, rx, top_y + 26, kr, 11, th);
        const int cw = text_width_px(caption, 11);
        draw_text_px(out, mid_x - cw / 2, top_y + 54, caption, 11, th.dim);
    };

    const std::string h1 = "Movement";
    draw_text_px(out, c1x + (col_w - text_width_px(h1, 13, true)) / 2, 70, h1, 13, th.title, true);
    draw_cluster(c1x, 94, find_bind("Left stick Up", "W"), find_bind("Left stick Left", "A"),
                 find_bind("Left stick Down", "S"), find_bind("Left stick Right", "D"), "Left Stick");

    const std::string h2 = "Camera";
    draw_text_px(out, c2x + (col_w - text_width_px(h2, 13, true)) / 2, 70, h2, 13, th.title, true);
    draw_cluster(c2x, 94, find_bind("Right stick Up", "I"), find_bind("Right stick Left", "J"),
                 find_bind("Right stick Down", "K"), find_bind("Right stick Right", "L"), "Right Stick");

    int y3 = 70;
    draw_text_px(out, c3x, y3, "Actions", 13, th.title, true);
    y3 += 24;
    draw_bind_row(c3x, y3, find_bind("Cross", "Space"), "Cross"); y3 += 27;
    draw_bind_row(c3x, y3, find_bind("Square", "LMouse"), "Square"); y3 += 27;
    draw_bind_row(c3x, y3, find_bind("Triangle", "RMouse"), "Triangle"); y3 += 27;
    draw_bind_row(c3x, y3, find_bind("Circle", "E"), "Circle");

    const int bottom_y = 204;
    int y1 = bottom_y;
    draw_text_px(out, c1x + 16, y1, "Modifiers & System", 13, th.title, true); y1 += 24;
    draw_bind_row(c1x + 16, y1, find_bind("L1", "LShift"), "L1"); y1 += 27;
    draw_bind_row(c1x + 16, y1, find_bind("R1", "F"), "R1"); y1 += 27;
    draw_bind_row(c1x + 16, y1, find_bind("L2", "Q"), "L2"); y1 += 27;
    draw_bind_row(c1x + 16, y1, find_bind("R2", "R"), "R2"); y1 += 27;
    draw_bind_row(c1x + 16, y1, find_bind("Start", "Esc"), "Start"); y1 += 27;
    draw_bind_row(c1x + 16, y1, find_bind("Select", "Tab"), "Select");

    int y2 = bottom_y;
    draw_text_px(out, c2x + 16, y2, "D-Pad & Sticks", 13, th.title, true); y2 += 24;
    draw_bind_row(c2x + 16, y2, find_bind("D-pad Up", "Up"), "D-Pad Up"); y2 += 27;
    draw_bind_row(c2x + 16, y2, find_bind("D-pad Down", "Down"), "D-Pad Down"); y2 += 27;
    draw_bind_row(c2x + 16, y2, find_bind("D-pad Left", "Left"), "D-Pad Left"); y2 += 27;
    draw_bind_row(c2x + 16, y2, find_bind("D-pad Right", "Right"), "D-Pad Right"); y2 += 27;
    draw_bind_row(c2x + 16, y2, find_bind("L3", "X"), "L3"); y2 += 27;
    draw_bind_row(c2x + 16, y2, find_bind("R3", "C"), "R3");

    y3 = bottom_y;
    draw_text_px(out, c3x, y3, "Fast Shortcuts", 13, th.title, true); y3 += 24;
    draw_bind_row(c3x, y3, "F1", "Quick Menu"); y3 += 27;
    draw_bind_row(c3x, y3, "F2", "Picture Look"); y3 += 27;
    draw_bind_row(c3x, y3, "F5", "Quick Save"); y3 += 27;
    draw_bind_row(c3x, y3, "F8", "Quick Load"); y3 += 27;
    draw_bind_row(c3x, y3, "F11", "Full Screen");

    int r2[4] = {};
    draw_footer_pill(out, panel_w / 2, panel_h + 10, "Esc", "Back to Menu", "", "", th, r2, nullptr);
    pill1_x_ = pill1_y_ = pill1_w_ = pill1_h_ = 0;
    pill2_x_ = out.x + r2[0]; pill2_y_ = out.y + r2[1]; pill2_w_ = r2[2]; pill2_h_ = r2[3];
}

void Menu::draw(int window_width, int window_height, const Values &values, Picture &out) {
    if (page_ == Page::keys) {
        draw_keys(window_width, window_height, values, out);
        return;
    }
    if (page_ == Page::show_keys) {
        draw_show_keys(window_width, window_height, values, out);
        return;
    }
    const ThemePalette &th = palette(values.menu_theme);
    const int panel_w = std::clamp(window_width - 80, 440, 560);
    const int pad_x = 22;
    const int row_h = 30;
    const int sep_h = 10;
    const int header_h = 54;
    const int footer_info_h = 36;
    const int panel_h = header_h + kEntries * row_h + 2 * sep_h + 14 + footer_info_h;
    const int total_h = panel_h + 40;

    out.width = panel_w;
    out.height = total_h;
    out.x = std::max(0, (window_width - panel_w) / 2);
    out.y = std::max(8, (window_height - total_h) / 2);
    out.rgba.assign(static_cast<std::size_t>(out.width) * out.height, 0u);

    draw_glass_panel(out, 0, 0, panel_w, panel_h, 14.0f, th);
    const std::string title = "QUICK MENU";
    draw_text_px(out, (panel_w - text_width_px(title, 20, true)) / 2, 14, title, 20, th.title, true);
    hline(out, pad_x, 48, panel_w - pad_x * 2, th.divider);

    int y = header_h;
    entry_x_ = out.x + pad_x;
    entry_y_ = out.y + y;
    entry_w_ = panel_w - pad_x * 2;
    entry_h_ = row_h;

    for (int i = 0; i < kEntries; ++i) {
        main_row_y_[i] = out.y + y;
        const bool lit = (i == selected_);
        const bool can = usable(i);
        if (lit) draw_active_pill(out, pad_x, y + 2, panel_w - pad_x * 2, row_h - 4, 8.0f, th);
        const std::uint32_t fg = lit ? th.pill_text : (can ? th.text : th.dim);
        draw_icon(out, pad_x + 12, y + 7, kCommands[i], fg);
        const std::string label = entry_label(i, quit_armed_, can);
        draw_text_px(out, pad_x + 36, y + 6, label, 13, fg, lit);

        const std::string val = entry_value(i, values, can);
        int right_edge = panel_w - pad_x - 14;
        if (kKeys[i][0] != '\0') {
            const int kw = text_width_px(kKeys[i], 11) + 12;
            draw_keycap(out, right_edge - kw, y + 6, kKeys[i], 11, th);
            right_edge -= kw + 10;
        }
        if (!val.empty()) {
            const std::string clipped = clip_text(val, panel_w / 2, 12, false);
            const int vw = text_width_px(clipped, 12);
            main_val_x_[i] = out.x + right_edge - vw;
            main_val_w_[i] = vw;
            draw_text_px(out, right_edge - vw, y + 7, clipped, 12, lit ? th.pill_dim : th.dim);
        } else {
            main_val_x_[i] = main_val_w_[i] = 0;
        }
        y += row_h;
        if (i == 2 || i == 10) {
            hline(out, pad_x + 6, y + sep_h / 2, panel_w - pad_x * 2 - 12, th.divider);
            y += sep_h;
        }
    }

    y += 6;
    hline(out, pad_x, y, panel_w - pad_x * 2, th.divider);
    y += 8;
    const std::string lic = "GPL-3.0-or-later  -  github.com/exoteric33/ps2-native-recomp";
    draw_text_px(out, (panel_w - text_width_px(lic, 11)) / 2, y, lic, 11, th.dim);

    int r1[4] = {}, r2[4] = {};
    draw_footer_pill(out, panel_w / 2, panel_h + 8, "Enter", "Select", "Esc", "Resume", th, r1, r2);
    pill1_x_ = out.x + r1[0]; pill1_y_ = out.y + r1[1]; pill1_w_ = r1[2]; pill1_h_ = r1[3];
    pill2_x_ = out.x + r2[0]; pill2_y_ = out.y + r2[1]; pill2_w_ = r2[2]; pill2_h_ = r2[3];
}

void Menu::draw_note(int window_width, int window_height, const std::string &text, Picture &out, int theme) {
    (void)window_height;
    const ThemePalette &th = palette(theme);
    const int tw = text_width_px(text, 13, true);
    out.width = tw + 28;
    out.height = 30;
    out.x = (window_width - out.width) / 2;
    out.y = 14;
    out.rgba.assign(static_cast<std::size_t>(out.width) * out.height, 0u);
    draw_glass_panel(out, 0, 0, out.width, out.height, 10.0f, th);
    draw_text_px(out, 14, 6, text, 13, th.text, true);
}

}  // namespace quickmenu
