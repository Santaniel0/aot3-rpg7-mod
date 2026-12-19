#include "ads_overlay.h"
#include "camera_hook.h"
#include "hook_util.h"
#include "mod_config.h"
#include "mod_state.h"
#include "pause_menu.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

// PGO-7V optical sight overlay (research/controls_and_ads.md §5).
//
// Rendering model: one click-through WS_EX_LAYERED window over the game client area, filled with a
// premultiplied BGRA DIB and pushed with UpdateLayeredWindow. Everything is CPU-rasterised with
// analytic anti-aliasing (SDF lines/rings/rounded boxes, grayscale-AA GDI text). The overlay cannot
// read game pixels, so "lens" effects are tint / darkening / colour-fringe layers, not a real blur.
//
// Cost control:
//   * the reticle (lines + digits) is rasterised once per resolution/style into a small sprite;
//   * the eyepiece mask uses a per-frame 1-D radial LUT (no sqrt per pixel) and constant-fills rows
//     outside the eyepiece;
//   * when nothing changed since the last frame (scope fully in and steady, no fades), the frame is
//     neither re-rendered nor re-uploaded.

namespace rpg7 {

namespace {

HANDLE g_hThread = nullptr;
HANDLE g_hStopEvent = nullptr;
HANDLE g_hWakeEvent = nullptr;
HWND g_hOverlay = nullptr;
std::atomic<bool> g_running{false};

CRITICAL_SECTION g_textLock;
bool g_textLockInit = false;
std::wstring g_toastText;
std::wstring g_hintText;
std::atomic<float> g_toastTimer{0.0f};
std::atomic<float> g_toastDuration{2.0f};
std::atomic<float> g_hintTimer{0.0f};
std::atomic<float> g_hintDuration{3.5f};
std::atomic<int>   g_overlayBazookaState{static_cast<int>(BazookaState::Stowed)};

// Layered-window backbuffer (premultiplied 32-bit BGRA, top-down)
HDC g_memDC = nullptr;
HBITMAP g_dib = nullptr;
HBITMAP g_oldBmp = nullptr;
uint32_t* g_pixels = nullptr;
int g_bufW = 0;
int g_bufH = 0;

// Current raster target for all primitives (backbuffer, reticle sprite, or a preview buffer)
struct Surface {
    uint32_t* px = nullptr;
    int w = 0;
    int h = 0;
};
Surface g_t;

// ---------------------------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------------------------
inline float Clamp01(float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); }
inline float Smooth(float e0, float e1, float x) {
    const float t = Clamp01((x - e0) / (e1 - e0));
    return t * t * (3.0f - 2.0f * t);
}
inline float EaseOutCubic(float t) {
    t = Clamp01(t);
    const float u = 1.0f - t;
    return 1.0f - u * u * u;
}

HDC g_measureDC = nullptr;
HDC MeasureDC() {
    if (!g_measureDC) g_measureDC = CreateCompatibleDC(nullptr);
    return g_measureDC;
}

struct FontSlot {
    HFONT font = nullptr;
    int px = 0;
    int weight = 0;
};
FontSlot g_fonts[8];
int g_fontNext = 0;

HFONT GetFont(int px, int weight) {
    for (auto& s : g_fonts) {
        if (s.font && s.px == px && s.weight == weight) return s.font;
    }
    FontSlot& s = g_fonts[g_fontNext];
    g_fontNext = (g_fontNext + 1) % 8;
    if (s.font) DeleteObject(s.font);
    s.font = CreateFontW(-px, 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_TT_PRECIS,
                         CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    s.px = px;
    s.weight = weight;
    return s.font;
}

void DestroyFonts() {
    for (auto& s : g_fonts) {
        if (s.font) DeleteObject(s.font);
        s = FontSlot{};
    }
    if (g_measureDC) {
        DeleteDC(g_measureDC);
        g_measureDC = nullptr;
    }
}

// Find main visible, non-minimized AOT3.exe game window belonging to this process (cached HWND/PID)
HWND g_cachedGameHwnd = nullptr;
DWORD g_selfPid = 0;

HWND FindAot3Window(RECT* outRc = nullptr) {
    HWND fg = GetForegroundWindow();
    if (!fg || fg == g_hOverlay || !IsWindowVisible(fg) || IsIconic(fg)) return nullptr;
    if (fg != g_cachedGameHwnd) {
        if (g_selfPid == 0) g_selfPid = GetCurrentProcessId();
        DWORD pid = 0;
        GetWindowThreadProcessId(fg, &pid);
        if (pid != g_selfPid) return nullptr;
        g_cachedGameHwnd = fg;
    }
    RECT rc{};
    if (!GetClientRect(fg, &rc) || (rc.right - rc.left) < 320 || (rc.bottom - rc.top) < 200) {
        return nullptr;
    }
    if (outRc) *outRc = rc;
    return fg;
}

void EnsureBackbuffer(int w, int h) {
    if (w == g_bufW && h == g_bufH && g_pixels) return;
    if (g_memDC) {
        if (g_oldBmp) SelectObject(g_memDC, g_oldBmp);
        if (g_dib) DeleteObject(g_dib);
        DeleteDC(g_memDC);
        g_memDC = nullptr;
        g_dib = nullptr;
        g_oldBmp = nullptr;
        g_pixels = nullptr;
    }
    g_bufW = 0;
    g_bufH = 0;
    if (w <= 0 || h <= 0) return;

    HDC screenDC = GetDC(nullptr);
    g_memDC = CreateCompatibleDC(screenDC);
    ReleaseDC(nullptr, screenDC);
    if (!g_memDC) return;

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h; // top-down DIB
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    g_dib = CreateDIBSection(g_memDC, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!g_dib || !bits) {
        if (g_dib) DeleteObject(g_dib);
        g_dib = nullptr;
        DeleteDC(g_memDC);
        g_memDC = nullptr;
        return;
    }
    g_oldBmp = reinterpret_cast<HBITMAP>(SelectObject(g_memDC, g_dib));
    g_pixels = reinterpret_cast<uint32_t*>(bits);
    g_bufW = w;
    g_bufH = h;
}

// ---------------------------------------------------------------------------------------------
// Anti-aliased primitives (premultiplied "over" into g_t)
// ---------------------------------------------------------------------------------------------
inline void BlendPixel(int x, int y, uint8_t r, uint8_t g, uint8_t b, float alpha) {
    if (x < 0 || y < 0 || x >= g_t.w || y >= g_t.h || alpha <= 0.002f) return;
    if (alpha > 1.0f) alpha = 1.0f;
    uint32_t& dst = g_t.px[static_cast<size_t>(y) * g_t.w + x];
    const float inv = 1.0f - alpha;
    const uint32_t db = dst & 0xFF;
    const uint32_t dg = (dst >> 8) & 0xFF;
    const uint32_t dr = (dst >> 16) & 0xFF;
    const uint32_t da = (dst >> 24) & 0xFF;
    const uint32_t ob = static_cast<uint32_t>(std::min(255.0f, b * alpha + db * inv + 0.5f));
    const uint32_t og = static_cast<uint32_t>(std::min(255.0f, g * alpha + dg * inv + 0.5f));
    const uint32_t orr = static_cast<uint32_t>(std::min(255.0f, r * alpha + dr * inv + 0.5f));
    const uint32_t oa = static_cast<uint32_t>(std::min(255.0f, 255.0f * alpha + da * inv + 0.5f));
    dst = (oa << 24) | (orr << 16) | (og << 8) | ob;
}

// Capsule segment with ~1 px analytic AA edge
void DrawLineAA(float x0, float y0, float x1, float y1, float halfW, uint8_t r, uint8_t g, uint8_t b, float a) {
    const float pad = halfW + 2.0f;
    const int minX = std::max(0, static_cast<int>(std::floor(std::min(x0, x1) - pad)));
    const int maxX = std::min(g_t.w - 1, static_cast<int>(std::ceil(std::max(x0, x1) + pad)));
    const int minY = std::max(0, static_cast<int>(std::floor(std::min(y0, y1) - pad)));
    const int maxY = std::min(g_t.h - 1, static_cast<int>(std::ceil(std::max(y0, y1) + pad)));
    const float vx = x1 - x0;
    const float vy = y1 - y0;
    const float len2 = vx * vx + vy * vy + 1e-6f;
    for (int y = minY; y <= maxY; ++y) {
        for (int x = minX; x <= maxX; ++x) {
            const float px = x + 0.5f - x0;
            const float py = y + 0.5f - y0;
            const float t = std::clamp((px * vx + py * vy) / len2, 0.0f, 1.0f);
            const float dx = px - t * vx;
            const float dy = py - t * vy;
            const float cov = Clamp01(halfW + 0.5f - std::sqrt(dx * dx + dy * dy));
            if (cov > 0.0f) BlendPixel(x, y, r, g, b, a * cov);
        }
    }
}

[[maybe_unused]] void DrawRingAA(float cx, float cy, float radius, float halfW, uint8_t r, uint8_t g, uint8_t b, float a) {
    const float outer = radius + halfW + 2.0f;
    const int minX = std::max(0, static_cast<int>(std::floor(cx - outer)));
    const int maxX = std::min(g_t.w - 1, static_cast<int>(std::ceil(cx + outer)));
    const int minY = std::max(0, static_cast<int>(std::floor(cy - outer)));
    const int maxY = std::min(g_t.h - 1, static_cast<int>(std::ceil(cy + outer)));
    const float inner = std::max(0.0f, radius - halfW - 2.0f);
    const float inner2 = inner * inner;
    for (int y = minY; y <= maxY; ++y) {
        const float dy = (y + 0.5f) - cy;
        for (int x = minX; x <= maxX; ++x) {
            const float dx = (x + 0.5f) - cx;
            const float d2 = dx * dx + dy * dy;
            if (d2 < inner2) continue;
            const float cov = Clamp01(halfW + 0.5f - std::fabs(std::sqrt(d2) - radius));
            if (cov > 0.0f) BlendPixel(x, y, r, g, b, a * cov);
        }
    }
}

// Rounded rectangle: fill (strokeHalfW <= 0) or stroke, analytic SDF coverage
void RoundRectAA(float x0, float y0, float x1, float y1, float rad, float strokeHalfW,
                 uint8_t r, uint8_t g, uint8_t b, float a) {
    const float cx = (x0 + x1) * 0.5f;
    const float cy = (y0 + y1) * 0.5f;
    const float hw = (x1 - x0) * 0.5f;
    const float hh = (y1 - y0) * 0.5f;
    rad = std::min(rad, std::min(hw, hh));
    const int minX = std::max(0, static_cast<int>(std::floor(x0 - 2.0f)));
    const int maxX = std::min(g_t.w - 1, static_cast<int>(std::ceil(x1 + 2.0f)));
    const int minY = std::max(0, static_cast<int>(std::floor(y0 - 2.0f)));
    const int maxY = std::min(g_t.h - 1, static_cast<int>(std::ceil(y1 + 2.0f)));
    for (int y = minY; y <= maxY; ++y) {
        const float qy = std::max(std::fabs((y + 0.5f) - cy) - (hh - rad), 0.0f);
        for (int x = minX; x <= maxX; ++x) {
            const float qx = std::max(std::fabs((x + 0.5f) - cx) - (hw - rad), 0.0f);
            const float d = std::sqrt(qx * qx + qy * qy) - rad;
            const float cov = strokeHalfW > 0.0f ? Clamp01(strokeHalfW + 0.5f - std::fabs(d)) : Clamp01(0.5f - d);
            if (cov > 0.0f) BlendPixel(x, y, r, g, b, a * cov);
        }
    }
}

// ---------------------------------------------------------------------------------------------
// Text (grayscale-AA GDI glyphs used as coverage masks)
// ---------------------------------------------------------------------------------------------
struct TextMask {
    std::vector<uint8_t> cov;
    int w = 0;
    int h = 0;
    int margin = 2;
};

SIZE MeasureText(const std::wstring& s, int px, int weight) {
    SIZE sz{0, 0};
    HDC dc = MeasureDC();
    HFONT f = GetFont(px, weight);
    if (!dc || !f || s.empty()) return sz;
    HFONT old = reinterpret_cast<HFONT>(SelectObject(dc, f));
    GetTextExtentPoint32W(dc, s.c_str(), static_cast<int>(s.size()), &sz);
    SelectObject(dc, old);
    return sz;
}

bool RasterText(const std::wstring& s, int px, int weight, TextMask& out) {
    out.cov.clear();
    out.w = out.h = 0;
    if (s.empty()) return false;
    const SIZE sz = MeasureText(s, px, weight);
    if (sz.cx <= 0 || sz.cy <= 0) return false;
    const int m = out.margin;
    const int w = sz.cx + 2 * m;
    const int h = sz.cy + 2 * m;

    HDC tmpDC = CreateCompatibleDC(MeasureDC());
    if (!tmpDC) return false;
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(tmpDC, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bmp || !bits) {
        if (bmp) DeleteObject(bmp);
        DeleteDC(tmpDC);
        return false;
    }
    HBITMAP oldB = reinterpret_cast<HBITMAP>(SelectObject(tmpDC, bmp));
    std::memset(bits, 0, static_cast<size_t>(w) * h * 4);
    HFONT oldF = reinterpret_cast<HFONT>(SelectObject(tmpDC, GetFont(px, weight)));
    SetBkMode(tmpDC, TRANSPARENT);
    SetTextColor(tmpDC, RGB(255, 255, 255));
    TextOutW(tmpDC, m, m, s.c_str(), static_cast<int>(s.size()));
    GdiFlush();
    SelectObject(tmpDC, oldF);

    out.w = w;
    out.h = h;
    out.cov.resize(static_cast<size_t>(w) * h);
    const auto* src = reinterpret_cast<const uint32_t*>(bits);
    for (int i = 0; i < w * h; ++i) {
        const uint32_t p = src[i];
        const uint32_t mx = std::max({p & 0xFF, (p >> 8) & 0xFF, (p >> 16) & 0xFF});
        out.cov[i] = static_cast<uint8_t>(mx);
    }
    SelectObject(tmpDC, oldB);
    DeleteObject(bmp);
    DeleteDC(tmpDC);
    return true;
}

// Blit a text mask with its glyph box (excluding margin) at (x, y); optional 1-px halo
void BlitText(const TextMask& tm, int x, int y, uint8_t r, uint8_t g, uint8_t b, float a,
              float haloA = 0.0f, uint8_t hr = 0, uint8_t hg = 0, uint8_t hb = 0) {
    if (tm.cov.empty() || a <= 0.002f) return;
    const int ox = x - tm.margin;
    const int oy = y - tm.margin;
    if (haloA > 0.002f) {
        for (int py = 0; py < tm.h; ++py) {
            for (int px = 0; px < tm.w; ++px) {
                int mx = 0;
                for (int ky = -1; ky <= 1; ++ky) {
                    const int yy = py + ky;
                    if (yy < 0 || yy >= tm.h) continue;
                    for (int kx = -1; kx <= 1; ++kx) {
                        const int xx = px + kx;
                        if (xx < 0 || xx >= tm.w) continue;
                        mx = std::max(mx, static_cast<int>(tm.cov[static_cast<size_t>(yy) * tm.w + xx]));
                    }
                }
                if (mx > 3) BlendPixel(ox + px, oy + py, hr, hg, hb, haloA * (mx / 255.0f));
            }
        }
    }
    for (int py = 0; py < tm.h; ++py) {
        for (int px = 0; px < tm.w; ++px) {
            const uint8_t c = tm.cov[static_cast<size_t>(py) * tm.w + px];
            if (c > 3) BlendPixel(ox + px, oy + py, r, g, b, a * (c / 255.0f));
        }
    }
}

// anchorX: 0 = left, 1 = center, 2 = right. anchorY: 0 = top, 1 = middle, 2 = bottom
void DrawTextAt(float x, float y, const std::wstring& s, int px, int weight, int anchorX, int anchorY,
                uint8_t r, uint8_t g, uint8_t b, float a,
                float haloA = 0.0f, uint8_t hr = 0, uint8_t hg = 0, uint8_t hb = 0) {
    TextMask tm;
    if (!RasterText(s, px, weight, tm)) return;
    const int gw = tm.w - 2 * tm.margin;
    const int gh = tm.h - 2 * tm.margin;
    float tx = x;
    float ty = y;
    if (anchorX == 1) tx -= gw * 0.5f; else if (anchorX == 2) tx -= gw;
    if (anchorY == 1) ty -= gh * 0.5f; else if (anchorY == 2) ty -= gh;
    BlitText(tm, static_cast<int>(std::lround(tx)), static_cast<int>(std::lround(ty)), r, g, b, a, haloA, hr, hg, hb);
}

// "[Мышь4] прицел · [5] убрать" -> plain / key-cap segments
struct CapSeg {
    std::wstring text;
    bool key = false;
    int w = 0;
};

std::vector<CapSeg> ParseCaps(const std::wstring& s) {
    std::vector<CapSeg> out;
    std::wstring cur;
    bool inKey = false;
    for (wchar_t c : s) {
        if (c == L'[' && !inKey) {
            if (!cur.empty()) out.push_back({cur, false, 0});
            cur.clear();
            inKey = true;
        } else if (c == L']' && inKey) {
            out.push_back({cur, true, 0});
            cur.clear();
            inKey = false;
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) out.push_back({cur, inKey, 0});
    return out;
}

// One compact HUD line with key caps on a soft dark pill, centred at (centerX, centerY)
void DrawCapLine(float centerX, float centerY, const std::wstring& s, int fontPx, float alpha) {
    if (alpha <= 0.01f || s.empty()) return;
    std::vector<CapSeg> segs = ParseCaps(s);
    const int capPadX = std::max(4, static_cast<int>(std::lround(fontPx * 0.42f)));
    const int gap = std::max(2, static_cast<int>(std::lround(fontPx * 0.18f)));
    int total = 0;
    int textH = 0;
    for (auto& sg : segs) {
        const SIZE sz = MeasureText(sg.text, fontPx, sg.key ? FW_SEMIBOLD : FW_NORMAL);
        sg.w = sz.cx + (sg.key ? 2 * capPadX + 2 * gap : 0);
        total += sg.w;
        textH = std::max(textH, static_cast<int>(sz.cy));
    }
    if (total <= 0 || textH <= 0) return;

    const float pillPadX = fontPx * 0.95f;
    const float pillPadY = fontPx * 0.42f;
    const float x0 = centerX - total * 0.5f - pillPadX;
    const float x1 = centerX + total * 0.5f + pillPadX;
    const float y0 = centerY - textH * 0.5f - pillPadY;
    const float y1 = centerY + textH * 0.5f + pillPadY;
    RoundRectAA(x0, y0, x1, y1, (y1 - y0) * 0.5f, 0.0f, 10, 12, 14, 0.56f * alpha);

    float x = centerX - total * 0.5f;
    const float textTop = centerY - textH * 0.5f;
    for (const auto& sg : segs) {
        if (sg.key) {
            const float kx0 = x + gap;
            const float kx1 = x + sg.w - gap;
            const float ky0 = textTop - fontPx * 0.10f;
            const float ky1 = textTop + textH + fontPx * 0.06f;
            const float rad = fontPx * 0.26f;
            RoundRectAA(kx0, ky0, kx1, ky1, rad, 0.0f, 255, 255, 255, 0.10f * alpha);
            RoundRectAA(kx0, ky0, kx1, ky1, rad, 0.5f, 236, 230, 214, 0.55f * alpha);
            DrawTextAt(kx0 + capPadX, textTop, sg.text, fontPx, FW_SEMIBOLD, 0, 0, 255, 250, 238, 0.98f * alpha);
        } else {
            DrawTextAt(x, textTop, sg.text, fontPx, FW_NORMAL, 0, 0, 214, 210, 198, 0.92f * alpha);
        }
        x += sg.w;
    }
}

void DrawPausePanelAt(float alpha, bool on, float x0, float y0, float x1, float y1, float unit) {
    if (alpha <= 0.01f) return;
    const float rad = 4.0f * unit;
    const float cy = (y0 + y1) * 0.5f;

    RoundRectAA(x0 - 2.0f * unit, y0 - 1.0f * unit, x1 + 2.0f * unit, y1 + 3.0f * unit, rad + 2.0f * unit, 0.0f,
                0, 0, 0, 0.30f * alpha);                                      // soft drop shadow
    RoundRectAA(x0, y0, x1, y1, rad, 0.0f, 16, 18, 22, 0.86f * alpha);         // plate
    DrawLineAA(x0 + 10.0f * unit, y0 + 1.5f * unit, x1 - 10.0f * unit, y0 + 1.5f * unit, 0.55f * unit,
               226, 220, 204, 0.50f * alpha);                                 // top hairline
    DrawLineAA(x0 + 10.0f * unit, y1 - 1.5f * unit, x1 - 10.0f * unit, y1 - 1.5f * unit, 0.55f * unit,
               226, 220, 204, 0.22f * alpha);                                 // bottom hairline

    const float pipR = 4.5f * unit;
    const float pipX = x0 + 17.0f * unit;
    if (on) {
        RoundRectAA(pipX - pipR, cy - pipR, pipX + pipR, cy + pipR, pipR, 0.0f, 120, 206, 122, 0.95f * alpha);
    } else {
        RoundRectAA(pipX - pipR, cy - pipR, pipX + pipR, cy + pipR, pipR, 0.9f * unit, 160, 160, 160, 0.85f * alpha);
    }

    const int fontPx = std::max(13, static_cast<int>(std::lround(17.0f * unit)));
    const wchar_t* label = on ? L"Мод РПГ-7: ВКЛ" : L"Мод РПГ-7: ВЫКЛ";
    DrawTextAt(x0 + 31.0f * unit, cy, label, fontPx, FW_SEMIBOLD, 0, 1, 244, 240, 228,
               (on ? 0.97f : 0.80f) * alpha);

    const std::wstring key = FormatVkShortName(GetConfig().vkToggleMod);
    const int capPx = std::max(12, static_cast<int>(std::lround(14.0f * unit)));
    const SIZE ks = MeasureText(key, capPx, FW_SEMIBOLD);
    const float padX = capPx * 0.45f;
    const float kx1 = x1 - 12.0f * unit;
    const float kx0 = kx1 - ks.cx - 2.0f * padX;
    const float ky0 = cy - ks.cy * 0.5f - capPx * 0.16f;
    const float ky1 = cy + ks.cy * 0.5f + capPx * 0.12f;
    RoundRectAA(kx0, ky0, kx1, ky1, capPx * 0.26f, 0.0f, 255, 255, 255, 0.10f * alpha);
    RoundRectAA(kx0, ky0, kx1, ky1, capPx * 0.26f, 0.5f, 236, 230, 214, 0.55f * alpha);
    DrawTextAt((kx0 + kx1) * 0.5f, cy, key, capPx, FW_SEMIBOLD, 1, 1, 255, 250, 238, 0.98f * alpha);
}

// [PauseMenu] fallback panel: shown only while the pause menu is really open and has no native row.
// Dark slate plate with the menu's thin hairlines, a state pip, the label and the toggle key cap.
// Geometry comes from GetPausePanelRect() so the mouse hit test (input_wrap) matches pixel for pixel.
void DrawPausePanel(float alpha, bool on) {
    if (alpha <= 0.01f) return;
    float x0, y0, x1, y1;
    GetPausePanelRect(g_t.w, g_t.h, x0, y0, x1, y1);
    const float unit = std::min(static_cast<float>(g_t.w), static_cast<float>(g_t.h)) / 1080.0f;
    DrawPausePanelAt(alpha, on, x0, y0, x1, y1, unit);
}

void DrawHudBadgeAt(BazookaState bazState, float alpha, float bx, float by, float unit) {
    if (alpha <= 0.01f) return;
    const int fpx = std::max(12, static_cast<int>(std::lround(13.0f * unit)));
    uint8_t dr = 236, dg = 168, db = 64;
    if (bazState == BazookaState::Drawing) { dr = 200; dg = 200; db = 200; }
    if (bazState == BazookaState::Firing) { dr = 255; dg = 96; db = 48; }
    const SIZE sz = MeasureText(L"РПГ-7В", fpx, FW_SEMIBOLD);
    DrawTextAt(bx, by, L"РПГ-7В", fpx, FW_SEMIBOLD, 2, 2, 240, 236, 224, 0.78f * alpha, 0.35f * alpha, 0, 0, 0);
    const float dotX = bx - sz.cx - 9.0f * unit;
    const float dotY = by - sz.cy * 0.5f;
    RoundRectAA(dotX - 3.5f * unit, dotY - 3.5f * unit, dotX + 3.5f * unit, dotY + 3.5f * unit,
                3.5f * unit, 0.0f, dr, dg, db, 0.9f * alpha);
}

// ---------------------------------------------------------------------------------------------
// PGO-7V reticle sprite
// ---------------------------------------------------------------------------------------------
// Layout in thousandths ("тысячные", 1 mil ~ 1/1000 rad), origin = aim point (screen centre):
//   * main aiming chevron at the origin;
//   * horizontal lead scale +-42 mils, long ticks every 10 mils (labelled 10..40), short every 5;
//   * range ladder under the chevron: chevrons "3", "4", "5" (x100 m) with half-range dashes;
//   * stadiametric rangefinder bottom-left: baseline + 1/d curve for a 2.7 m target (2..8 x100 m).
struct ReticleSprite {
    std::vector<uint32_t> px;
    int w = 0;
    int h = 0;
    float ox = 0.0f; // aim point inside the sprite
    float oy = 0.0f;
    float mil = -1.0f;
    int style = -1;
};
ReticleSprite g_ret;

struct RetSeg {
    float x0, y0, x1, y1, wMul;
};

void BuildReticleSprite(float mil, float unit, int style) {
    if (!g_ret.px.empty() && std::fabs(g_ret.mil - mil) < 0.001f && g_ret.style == style) return;

    const float L = -54.0f, R = 54.0f, T = -9.0f, B = 47.0f;
    const float pad = 6.0f + 3.0f * unit;
    const int w = static_cast<int>(std::ceil((R - L) * mil + 2.0f * pad));
    const int h = static_cast<int>(std::ceil((B - T) * mil + 2.0f * pad));
    g_ret.px.assign(static_cast<size_t>(w) * h, 0u);
    g_ret.w = w;
    g_ret.h = h;
    g_ret.ox = pad - L * mil;
    g_ret.oy = pad - T * mil;
    g_ret.mil = mil;
    g_ret.style = style;

    const Surface saved = g_t;
    g_t = Surface{g_ret.px.data(), w, h};

    std::vector<RetSeg> segs;
    auto seg = [&](float x0, float y0, float x1, float y1, float wMul = 1.0f) {
        segs.push_back({x0, y0, x1, y1, wMul});
    };

    // 1. Main aiming chevron (apex = aim point)
    seg(-3.6f, 3.1f, 0.0f, 0.0f, 1.35f);
    seg(3.6f, 3.1f, 0.0f, 0.0f, 1.35f);

    // 2. Horizontal lead scale
    seg(-42.0f, 0.0f, -6.0f, 0.0f);
    seg(6.0f, 0.0f, 42.0f, 0.0f);
    for (int k = 5; k <= 40; k += 5) {
        const float len = (k % 10 == 0) ? 2.4f : 1.2f;
        seg(static_cast<float>(-k), 0.0f, static_cast<float>(-k), len, 0.9f);
        seg(static_cast<float>(k), 0.0f, static_cast<float>(k), len, 0.9f);
    }

    // 3. Range ladder (x100 m): chevrons 3 / 4 / 5, dashes at 350 / 450 m, thin stem
    const float rangeY[3] = {9.0f, 19.0f, 31.0f};
    seg(0.0f, 4.6f, 0.0f, 33.5f, 0.75f);
    for (float ry : rangeY) {
        seg(-2.5f, ry + 2.1f, 0.0f, ry, 1.1f);
        seg(2.5f, ry + 2.1f, 0.0f, ry, 1.1f);
    }
    seg(-1.2f, 14.0f, 1.2f, 14.0f, 0.8f);
    seg(-1.2f, 25.0f, 1.2f, 25.0f, 0.8f);

    // 4. Stadiametric rangefinder (2.7 m target): height = 2700 / d mils, d = 200..800 m
    const float rfBase = 40.0f;
    auto rfX = [](float d) { return -45.0f + (d - 200.0f) / 600.0f * 34.0f; };
    seg(-47.0f, rfBase, -8.0f, rfBase);
    seg(rfX(200.0f), rfBase, rfX(200.0f), rfBase - 2700.0f / 200.0f);
    float px0 = rfX(200.0f), py0 = rfBase - 2700.0f / 200.0f;
    for (int d = 225; d <= 800; d += 25) {
        const float px1 = rfX(static_cast<float>(d));
        const float py1 = rfBase - 2700.0f / static_cast<float>(d);
        seg(px0, py0, px1, py1);
        px0 = px1;
        py0 = py1;
    }
    for (int d = 200; d <= 800; d += 100) {
        const bool major = (d % 200 == 0);
        seg(rfX(static_cast<float>(d)), rfBase, rfX(static_cast<float>(d)), rfBase + (major ? 1.7f : 0.9f), 0.9f);
    }

    // Styles: 0 = etched black lines with a faint light halo (daylight optic), 1 = illuminated red
    const float lw = std::max(0.6f, 0.66f * unit);
    uint8_t cr, cg, cb, hr, hg, hb;
    float coreA, haloA, haloW, coreW, textHaloA;
    if (style == 1) {
        cr = 255; cg = 92; cb = 58;
        hr = 255; hg = 40; hb = 20;
        coreA = 0.97f; haloA = 0.26f; haloW = lw + 1.6f * unit; coreW = lw * 0.95f; textHaloA = 0.10f;
    } else {
        cr = 12; cg = 12; cb = 11;
        hr = 238; hg = 234; hb = 222;
        coreA = 0.95f; haloA = 0.20f; haloW = lw + 1.0f * unit; coreW = lw; textHaloA = 0.30f;
    }
    auto X = [&](float m) { return g_ret.ox + m * mil; };
    auto Y = [&](float m) { return g_ret.oy + m * mil; };
    for (const auto& s : segs) {
        DrawLineAA(X(s.x0), Y(s.y0), X(s.x1), Y(s.y1), haloW * s.wMul, hr, hg, hb, haloA);
    }
    for (const auto& s : segs) {
        DrawLineAA(X(s.x0), Y(s.y0), X(s.x1), Y(s.y1), coreW * s.wMul, cr, cg, cb, coreA);
    }

    // Digits
    const int fpx = std::max(11, static_cast<int>(std::lround(2.4f * mil)));
    const wchar_t* rangeTxt[3] = {L"3", L"4", L"5"};
    for (int i = 0; i < 3; ++i) {
        DrawTextAt(X(-4.0f), Y(rangeY[i] + 1.1f), rangeTxt[i], fpx, FW_SEMIBOLD, 2, 1, cr, cg, cb, coreA,
                   textHaloA, hr, hg, hb);
    }
    for (int k = 10; k <= 40; k += 10) {
        const std::wstring t = std::to_wstring(k);
        DrawTextAt(X(static_cast<float>(-k)), Y(-0.9f), t, fpx - 1, FW_NORMAL, 1, 2, cr, cg, cb, coreA * 0.9f,
                   textHaloA, hr, hg, hb);
        DrawTextAt(X(static_cast<float>(k)), Y(-0.9f), t, fpx - 1, FW_NORMAL, 1, 2, cr, cg, cb, coreA * 0.9f,
                   textHaloA, hr, hg, hb);
    }
    const wchar_t* rfTxt[4] = {L"2", L"4", L"6", L"8"};
    for (int i = 0; i < 4; ++i) {
        DrawTextAt(X(rfX(200.0f + 200.0f * i)), Y(rfBase + 2.2f), rfTxt[i], fpx - 1, FW_NORMAL, 1, 0,
                   cr, cg, cb, coreA * 0.9f, textHaloA, hr, hg, hb);
    }

    g_t = saved;
}

// ---------------------------------------------------------------------------------------------
// Eyepiece (aperture) mask + lens layers, written to EVERY pixel of g_t (acts as the clear)
// ---------------------------------------------------------------------------------------------
struct Rgba {
    float r, g, b, a; // premultiplied 0..1
};
inline void Over(Rgba& d, float r, float g, float b, float a) {
    if (a <= 0.0f) return;
    const float inv = 1.0f - a;
    d.r = r * a + d.r * inv;
    d.g = g * a + d.g * inv;
    d.b = b * a + d.b * inv;
    d.a = a + d.a * inv;
}
inline uint32_t PackPremul(const Rgba& c) {
    auto q = [](float v) { return static_cast<uint32_t>(std::clamp(v * 255.0f + 0.5f, 0.0f, 255.0f)); };
    return (q(c.a) << 24) | (q(c.r) << 16) | (q(c.g) << 8) | q(c.b);
}

void RenderAperture(float acx, float acy, float rap, float p, float surround, float tint) {
    constexpr int kLut = 2048;
    static uint32_t lut[kLut];
    static float s_lutRap = -1.0f, s_lutP = -1.0f, s_lutSurround = -1.0f, s_lutTint = -1.0f;
    static uint32_t s_outsidePx = 0;

    const float feather = std::max(1.5f, rap * 0.014f);
    const float rMax = rap + feather + 1.0f;
    const float maxR2 = rMax * rMax;
    const float lutScale = (kLut - 1) / maxR2;

    if (std::fabs(rap - s_lutRap) > 1e-4f || std::fabs(p - s_lutP) > 1e-4f ||
        std::fabs(surround - s_lutSurround) > 1e-4f || std::fabs(tint - s_lutTint) > 1e-4f) {
        const float fe = feather / rap;
        Rgba outside{0, 0, 0, 0};
        Over(outside, 0.0f, 0.0f, 0.0f, surround);
        s_outsidePx = PackPremul(outside);

        for (int i = 0; i < kLut; ++i) {
            const float rn = std::sqrt(i / lutScale) / rap;
            Rgba c{0, 0, 0, 0};
            // lens coating tint (warm yellow-green)
            Over(c, 0.80f, 0.84f, 0.48f, tint * p);
            // optical edge fall-off (vignetting inside the field stop)
            const float vig = Smooth(0.58f, 1.0f, rn);
            Over(c, 0.0f, 0.0f, 0.0f, 0.80f * std::pow(vig, 1.7f) * p);
            // lateral colour fringe at the field stop: warm inside, cool just at the rim
            const float gw = (rn - 0.972f) / 0.013f;
            Over(c, 1.0f, 0.58f, 0.24f, 0.06f * std::exp(-gw * gw) * p);
            const float gc = (rn - 0.994f) / 0.008f;
            Over(c, 0.36f, 0.56f, 1.0f, 0.08f * std::exp(-gc * gc) * p);
            // soft field stop -> eyecup darkness
            Over(c, 0.0f, 0.0f, 0.0f, surround * Smooth(1.0f - fe, 1.0f + fe, rn));
            lut[i] = PackPremul(c);
        }
        s_lutRap = rap;
        s_lutP = p;
        s_lutSurround = surround;
        s_lutTint = tint;
    }
    const uint32_t outsidePx = s_outsidePx;

    const int W = g_t.w;
    const int H = g_t.h;
    for (int y = 0; y < H; ++y) {
        uint32_t* row = g_t.px + static_cast<size_t>(y) * W;
        const float dy = (y + 0.5f) - acy;
        const float dy2 = dy * dy;
        if (dy2 >= maxR2) {
            std::fill(row, row + W, outsidePx);
            continue;
        }
        const float half = std::sqrt(maxR2 - dy2);
        const int xa = std::clamp(static_cast<int>(std::floor(acx - half)), 0, W);
        const int xb = std::clamp(static_cast<int>(std::ceil(acx + half)), 0, W);
        std::fill(row, row + xa, outsidePx);
        for (int x = xa; x < xb; ++x) {
            const float dx = (x + 0.5f) - acx;
            const float r2 = dx * dx + dy2;
            row[x] = (r2 >= maxR2) ? outsidePx : lut[static_cast<int>(r2 * lutScale)];
        }
        std::fill(row + xb, row + W, outsidePx);
    }
}

// Composite the reticle sprite (aim point at (ax, ay)), clipped to the eyepiece circle
void BlitReticle(float ax, float ay, float alpha, float acx, float acy, float rap) {
    if (g_ret.px.empty() || alpha <= 0.002f) return;
    const int sx0 = static_cast<int>(std::lround(ax - g_ret.ox));
    const int sy0 = static_cast<int>(std::lround(ay - g_ret.oy));
    const float clipR = rap * 0.985f;
    const float clipF = std::max(2.0f, rap * 0.02f);
    for (int sy = 0; sy < g_ret.h; ++sy) {
        const int y = sy0 + sy;
        if (y < 0 || y >= g_t.h) continue;
        const float dy = (y + 0.5f) - acy;
        const uint32_t* src = g_ret.px.data() + static_cast<size_t>(sy) * g_ret.w;
        uint32_t* dst = g_t.px + static_cast<size_t>(y) * g_t.w;
        for (int sx = 0; sx < g_ret.w; ++sx) {
            const uint32_t s = src[sx];
            if (s == 0) continue;
            const int x = sx0 + sx;
            if (x < 0 || x >= g_t.w) continue;
            const float dx = (x + 0.5f) - acx;
            const float k = alpha * Clamp01((clipR - std::sqrt(dx * dx + dy * dy)) / clipF);
            if (k <= 0.002f) continue;
            const float sa = ((s >> 24) & 0xFF) * k;
            const float inv = 1.0f - sa / 255.0f;
            const uint32_t d = dst[x];
            auto ch = [&](int sh) {
                const float v = ((s >> sh) & 0xFF) * k + ((d >> sh) & 0xFF) * inv;
                return static_cast<uint32_t>(std::min(255.0f, v + 0.5f)) << sh;
            };
            dst[x] = ch(24) | ch(16) | ch(8) | ch(0);
        }
    }
}

// ---------------------------------------------------------------------------------------------
// Frame
// ---------------------------------------------------------------------------------------------
bool InHand(BazookaState s) {
    return s == BazookaState::Drawing || s == BazookaState::Equipped || s == BazookaState::Aiming ||
           s == BazookaState::Firing;
}

float HintAlpha(float age, float duration, const CameraFxState& fx) {
    if (age < 0.0f || duration <= 0.0f) return 0.0f;
    const float remaining = duration - age;
    const float a = Smooth(0.0f, 0.25f, age) * Smooth(0.0f, 0.8f, remaining);
    return a * Clamp01(1.0f - std::max(fx.adsAlpha, fx.scopeAlpha) * 1.6f);
}

float ToastAlpha(float remaining, float duration) {
    if (remaining <= 0.0f) return 0.0f;
    const float age = duration - remaining;
    return Smooth(0.0f, 0.15f, age) * Smooth(0.0f, 0.45f, remaining);
}

// Full-screen premultiplied "over" fill with a soft centre-weighted falloff (detonation flash).
void FlashFill(float alpha, uint8_t r, uint8_t g, uint8_t b) {
    if (alpha <= 0.003f) return;
    const float W = static_cast<float>(g_t.w), H = static_cast<float>(g_t.h);
    const float ix = 2.0f / W, iy = 2.0f / H;
    for (int y = 0; y < g_t.h; ++y) {
        uint32_t* row = g_t.px + static_cast<size_t>(y) * g_t.w;
        const float ny = (y + 0.5f) * iy - 1.0f;
        for (int x = 0; x < g_t.w; ++x) {
            const float nx = (x + 0.5f) * ix - 1.0f;
            const float a = alpha * (1.0f - 0.30f * Clamp01(0.5f * (nx * nx + ny * ny)));
            const float ia = 1.0f - a;
            const uint32_t d = row[x];
            const float db = static_cast<float>(d & 0xFF), dg = static_cast<float>((d >> 8) & 0xFF),
                        dr = static_cast<float>((d >> 16) & 0xFF), da = static_cast<float>(d >> 24);
            const uint32_t ob = static_cast<uint32_t>(b * a + db * ia + 0.5f);
            const uint32_t og = static_cast<uint32_t>(g * a + dg * ia + 0.5f);
            const uint32_t orr = static_cast<uint32_t>(r * a + dr * ia + 0.5f);
            const uint32_t oa = static_cast<uint32_t>(255.0f * a + da * ia + 0.5f);
            row[x] = ob | (og << 8) | (orr << 16) | (oa << 24);
        }
    }
}

void RenderOverlayFrame(const CameraFxState& fx, BazookaState bazState, float badgeAlpha,
                        float toastAlpha, const std::wstring& toast, float hintAlpha, const std::wstring& hint,
                        float panelAlpha = 0.0f, bool panelOn = true) {
    if (!g_t.px || g_t.w <= 0 || g_t.h <= 0) return;
    const auto& cfg = GetConfig();
    const float W = static_cast<float>(g_t.w);
    const float H = static_cast<float>(g_t.h);
    const float unit = std::min(W, H) / 1080.0f;
    // Scope shake: recoil pitch-up + a lagged copy of the camera shake (the eyepiece bumps the eye).
    const float ss = cfg.scopeShake;
    const float shakePx = fx.shakeAmplitude * 0.25f * H * ss;
    const float st = fx.shakeTime;
    const float cx = W * 0.5f + shakePx * (0.6f * std::sin(st * 131.0f + 1.3f) + 0.4f * std::cos(st * 47.0f));
    const float cy = H * 0.5f - fx.recoilKick * 26.0f * unit * ss +
                     shakePx * (0.55f * std::cos(st * 113.0f + 0.4f) + 0.45f * std::sin(st * 61.0f));

    // 1. PGO-7V eyepiece + reticle (progress p drives the "eye to the eyecup" animation)
    const float p = Clamp01(fx.scopeAlpha);
    if (p > 0.004f) {
        const float e = EaseOutCubic(p);
        const float rFull = cfg.scopeRadius * H;
        const float rap = rFull * (0.60f + 0.40f * e);
        const float acx = cx;
        const float acy = cy + (1.0f - e) * 0.07f * rFull;
        const float surround = cfg.scopeSurroundOpacity * Smooth(0.0f, 0.85f, p);
        RenderAperture(acx, acy, rap, p, surround, cfg.scopeLensTint);

        const float mil = rFull / 80.0f;
        BuildReticleSprite(mil, unit, cfg.reticleStyle);
        BlitReticle(cx, cy, cfg.reticleOpacity * Smooth(0.30f, 1.0f, p), acx, acy, rap);
    } else {
        std::memset(g_t.px, 0, static_cast<size_t>(g_t.w) * g_t.h * 4);
    }

    // 2. Detonation flash: warm-white whiteout for close blasts (already distance-scaled by fx_events)
    if (fx.screenFlash > 0.004f && cfg.flashMaxAlpha > 0.0f) {
        const float f = fx.screenFlash;
        // colour cools from hot amber-white to neutral white as it fades
        FlashFill(f * cfg.flashMaxAlpha, 255, static_cast<uint8_t>(226 + 22 * (1.0f - f)),
                  static_cast<uint8_t>(178 + 60 * (1.0f - f)));
    }

    // 3. Optional tiny in-hand marker (off by default)
    if (badgeAlpha > 0.01f) {
        DrawHudBadgeAt(bazState, badgeAlpha, W - 30.0f * unit, H - 30.0f * unit, unit);
    }

    // 4. Status toast (top-center, small) and draw hint (bottom-center, small)
    const int hudPx = std::max(13, static_cast<int>(std::lround(15.0f * unit)));
    if (cfg.showToasts && toastAlpha > 0.01f && !toast.empty()) {
        DrawCapLine(cx, 92.0f * unit, toast, hudPx, toastAlpha);
    }
    if (hintAlpha > 0.01f && !hint.empty()) {
        DrawCapLine(cx, H * 0.80f, hint, hudPx, hintAlpha);
    }

    // 5. [PauseMenu] fallback toggle panel (pause menu open, no native row)
    DrawPausePanel(panelAlpha, panelOn);
}

LRESULT CALLBACK OverlayWndProc(HWND hw, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCHITTEST) return HTTRANSPARENT;
    if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    return DefWindowProcW(hw, msg, wp, lp);
}

DWORD WINAPI OverlayThreadProc(LPVOID) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = OverlayWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"AOT3_RPG7_PGO7_Overlay";
    RegisterClassExW(&wc);

    // Lazy window: create g_hOverlay only while something visible is drawn (scope, flash, pause fallback,
    // toast/hint, or sub-rect badge), and destroy it immediately on hide so no topmost layered window
    // sits over the DX12 swap chain during normal play.
    auto ensureOverlayWindow = [&]() -> bool {
        if (g_hOverlay) return true;
        g_hOverlay = CreateWindowExW(
            WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            wc.lpszClassName, L"",
            WS_POPUP,
            0, 0, 1, 1,
            nullptr, nullptr, wc.hInstance, nullptr);
        if (!g_hOverlay) {
            static bool s_loggedFail = false;
            if (!s_loggedFail) {
                s_loggedFail = true;
                Log("[Overlay] ERROR: CreateWindowExW failed (%u)", static_cast<unsigned>(GetLastError()));
            }
            return false;
        }
        return true;
    };

    auto destroyOverlayWindow = [&]() {
        if (g_hOverlay) {
            DestroyWindow(g_hOverlay);
            g_hOverlay = nullptr;
        }
        EnsureBackbuffer(0, 0);
    };

    Log("[Overlay] PGO-7V optical sight overlay initialized (lazy window mode)");

    const HANDLE waitHandles[2] = {g_hStopEvent, g_hWakeEvent};
    const DWORD waitCount = g_hWakeEvent ? 2u : 1u;

    bool wasVisible = false;
    bool wasIdle = true;
    float badgeAlpha = 0.0f;
    float panelAlpha = 0.0f;                         // [PauseMenu] fallback panel fade
    uint32_t lastModGen = ModStateGeneration();      // [PauseMenu] toasts may show while OFF right after a switch
    ULONGLONG modGenChangedMs = 0;
    ULONGLONG lastTick = GetTickCount64();
    uint64_t lastSig = 0;

    while (g_running.load(std::memory_order_relaxed)) {
        {
            // [Round 10 review] Drain the thread queue even with no window: MsgWaitForMultipleObjects(QS_ALLINPUT)
            // returns at once while unread messages stay in the queue, which would spin this thread at 100%.
            MSG msg{};
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            if (!g_running.load(std::memory_order_relaxed)) break;
        }

        const ULONGLONG now = GetTickCount64();
        const float dt = wasIdle ? 0.008f : std::clamp(static_cast<float>(now - lastTick) * 0.001f, 0.001f, 0.05f);
        lastTick = now;

        auto tickTimer = [dt](std::atomic<float>& t) {
            float v = t.load(std::memory_order_relaxed);
            if (v > 0.0f) {
                v = std::max(0.0f, v - dt);
                t.store(v, std::memory_order_relaxed);
            }
            return v;
        };
        const float toastRem = tickTimer(g_toastTimer);
        const float hintRem = tickTimer(g_hintTimer);

        const auto& cfg = GetConfig();
        const bool modOn = ModEnabled();
        // [PauseMenu] while the mod is OFF nothing of the sight/badge/hint is drawn (only toasts that follow
        // a state switch, and the pause-menu fallback panel).
        const CameraFxState fx = modOn ? GetCameraFxSnapshot() : CameraFxState{};
        const BazookaState bazState = static_cast<BazookaState>(
            g_overlayBazookaState.load(std::memory_order_acquire));

        const bool wantBadge = modOn && cfg.showHudBadge && InHand(bazState);
        const float targetBadge = wantBadge ? 1.0f : 0.0f;
        if (badgeAlpha != targetBadge) {
            badgeAlpha += (targetBadge - badgeAlpha) * (1.0f - std::exp(-12.0f * dt));
            if (std::fabs(targetBadge - badgeAlpha) < 0.004f) badgeAlpha = targetBadge;
        }
        const float badgeVis = badgeAlpha * Clamp01(1.0f - fx.adsAlpha * 1.3f);

        const uint32_t modGen = ModStateGeneration();
        if (modGen != lastModGen) {
            lastModGen = modGen;
            modGenChangedMs = now;
        }
        const bool toastAllowed = modOn || (modGenChangedMs != 0 && now - modGenChangedMs < 6000);
        const float toastAlpha =
            (cfg.showToasts && toastAllowed && toastRem > 0.0f) ? ToastAlpha(toastRem, g_toastDuration.load()) : 0.0f;
        const float hintDur = g_hintDuration.load();
        const float hintAlpha = (modOn && hintRem > 0.0f) ? HintAlpha(hintDur - hintRem, hintDur, fx) : 0.0f;

        const PausePanelInfo pausePanel = GetPausePanelInfo();
        const float targetPanel = pausePanel.wanted ? 1.0f : 0.0f;
        if (panelAlpha != targetPanel) {
            panelAlpha += (targetPanel - panelAlpha) * (1.0f - std::exp(-16.0f * dt));
            if (std::fabs(targetPanel - panelAlpha) < 0.01f) panelAlpha = targetPanel;
        }

        const bool needScope = modOn && fx.scopeAlpha > 0.004f;
        const bool needFlash = modOn && fx.screenFlash > 0.004f && cfg.flashMaxAlpha > 0.0f;
        const bool needToast = toastAlpha > 0.01f;
        const bool needHint = modOn && hintAlpha > 0.01f;
        const bool needBadge = modOn && badgeVis > 0.01f;
        const bool needPanel = panelAlpha > 0.01f;
        const bool wantShow = cfg.enableOverlay && (needScope || needFlash || needToast || needHint || needBadge || needPanel);

        if (!wantShow) {
            if (wasVisible || g_hOverlay) {
                destroyOverlayWindow();
                wasVisible = false;
            }
            lastSig = 0;
            const bool fading = (badgeAlpha > 0.0f || panelAlpha > 0.0f || toastRem > 0.0f || hintRem > 0.0f);
            wasIdle = !fading;
            const DWORD waitMs = fading ? 16u : 100u;
            const DWORD wr = MsgWaitForMultipleObjects(waitCount, waitHandles, FALSE, waitMs, QS_ALLINPUT);
            if (wr == WAIT_OBJECT_0) break;
            continue;
        }
        wasIdle = false;

        RECT rc{};
        HWND hGame = FindAot3Window(&rc);
        POINT tl{0, 0};
        int clientW = 0, clientH = 0;
        bool ok = (hGame != nullptr);
        if (ok) {
            tl = POINT{rc.left, rc.top};
            ClientToScreen(hGame, &tl);
            clientW = rc.right - rc.left;
            clientH = rc.bottom - rc.top;
            ok = (clientW >= 320 && clientH >= 200 && clientW <= 7680 && clientH <= 4320);
        }

        // Choose minimal window rect: full client only for scope / flash / toast / hint (or rare badge+panel);
        // pause-menu fallback panel and optional HUD badge each use a small sub-rect window.
        int renderMode = 0; // 0 = full client, 1 = pause panel sub-rect, 2 = badge sub-rect
        int rx0 = 0, ry0 = 0, rw = clientW, rh = clientH;
        float px0 = 0.0f, py0 = 0.0f, px1 = 0.0f, py1 = 0.0f;
        const float unit = ok ? (std::min(static_cast<float>(clientW), static_cast<float>(clientH)) / 1080.0f) : 1.0f;

        if (ok && !needScope && !needFlash && !needToast && !needHint) {
            if (needPanel && !needBadge) {
                renderMode = 1;
                GetPausePanelRect(clientW, clientH, px0, py0, px1, py1);
                const float pad = 8.0f * unit;
                rx0 = std::clamp(static_cast<int>(std::floor(px0 - pad)), 0, clientW - 1);
                ry0 = std::clamp(static_cast<int>(std::floor(py0 - pad)), 0, clientH - 1);
                const int rx1 = std::clamp(static_cast<int>(std::ceil(px1 + pad)), rx0 + 1, clientW);
                const int ry1 = std::clamp(static_cast<int>(std::ceil(py1 + pad)), ry0 + 1, clientH);
                rw = rx1 - rx0;
                rh = ry1 - ry0;
            } else if (needBadge && !needPanel) {
                renderMode = 2;
                const float bx = static_cast<float>(clientW) - 30.0f * unit;
                const float by = static_cast<float>(clientH) - 30.0f * unit;
                const int fpx = std::max(12, static_cast<int>(std::lround(13.0f * unit)));
                const SIZE sz = MeasureText(L"РПГ-7В", fpx, FW_SEMIBOLD);
                const float pad = 8.0f * unit;
                const float left = bx - sz.cx - 16.0f * unit - pad;
                const float top = by - std::max(static_cast<float>(sz.cy), 10.0f * unit) - pad;
                rx0 = std::clamp(static_cast<int>(std::floor(left)), 0, clientW - 1);
                ry0 = std::clamp(static_cast<int>(std::floor(top)), 0, clientH - 1);
                const int rx1 = std::clamp(static_cast<int>(std::ceil(bx + pad)), rx0 + 1, clientW);
                const int ry1 = std::clamp(static_cast<int>(std::ceil(by + pad)), ry0 + 1, clientH);
                rw = rx1 - rx0;
                rh = ry1 - ry0;
            }
        }

        if (ok) {
            ok = ensureOverlayWindow();
        }
        if (ok) {
            EnsureBackbuffer(rw, rh);
            ok = g_pixels && g_memDC;
        }
        if (!ok) {
            if (wasVisible || g_hOverlay) {
                destroyOverlayWindow();
                wasVisible = false;
            }
            lastSig = 0;
            const DWORD wr = MsgWaitForMultipleObjects(waitCount, waitHandles, FALSE, 33, QS_ALLINPUT);
            if (wr == WAIT_OBJECT_0) break;
            continue;
        }

        const POINT wndPos{tl.x + rx0, tl.y + ry0};

        // Skip render + upload when the visible result cannot have changed
        auto q = [](float v) { return static_cast<uint64_t>(std::lround(Clamp01(v) * 1023.0f)); };
        uint64_t sig = 1469598103934665603ull;
        auto mix = [&sig](uint64_t v) { sig = (sig ^ v) * 1099511628211ull; };
        mix(static_cast<uint64_t>(renderMode));
        mix(static_cast<uint64_t>(rw)); mix(static_cast<uint64_t>(rh));
        mix(static_cast<uint64_t>(wndPos.x) & 0xFFFFFFFFull); mix(static_cast<uint64_t>(wndPos.y) & 0xFFFFFFFFull);
        mix(q(fx.scopeAlpha)); mix(q(0.5f + 0.5f * fx.recoilKick)); mix(q(fx.screenFlash)); mix(q(badgeVis));
        if (needScope && fx.shakeAmplitude > 0.0002f) mix(q(fx.shakeTime * 0.25f) ^ q(fx.shakeAmplitude * 20.0f));
        mix(q(toastAlpha)); mix(q(hintAlpha)); mix(static_cast<uint64_t>(bazState));
        mix(q(panelAlpha)); mix(pausePanel.modOn ? 1u : 2u); mix(modOn ? 3u : 4u);
        if (needPanel) mix(static_cast<uint64_t>(cfg.vkToggleMod));
        mix(static_cast<uint64_t>(cfg.reticleStyle)); mix(q(cfg.scopeRadius)); mix(q(cfg.scopeSurroundOpacity));
        mix(q(cfg.reticleOpacity)); mix(q(cfg.scopeLensTint * 3.0f)); mix(q(fx.adsAlpha));
        if (needToast || needHint) mix(static_cast<uint64_t>(now / 250)); // text may change
        if (wasVisible && sig == lastSig) {
            const DWORD wr = MsgWaitForMultipleObjects(waitCount, waitHandles, FALSE, 16, QS_ALLINPUT);
            if (wr == WAIT_OBJECT_0) break;
            continue;
        }
        lastSig = sig;

        g_t = Surface{g_pixels, g_bufW, g_bufH};
        if (renderMode == 1) {
            std::memset(g_t.px, 0, static_cast<size_t>(g_t.w) * g_t.h * 4);
            DrawPausePanelAt(panelAlpha, pausePanel.modOn,
                             px0 - static_cast<float>(rx0), py0 - static_cast<float>(ry0),
                             px1 - static_cast<float>(rx0), py1 - static_cast<float>(ry0), unit);
        } else if (renderMode == 2) {
            std::memset(g_t.px, 0, static_cast<size_t>(g_t.w) * g_t.h * 4);
            const float bx = static_cast<float>(clientW) - 30.0f * unit - static_cast<float>(rx0);
            const float by = static_cast<float>(clientH) - 30.0f * unit - static_cast<float>(ry0);
            DrawHudBadgeAt(bazState, badgeVis, bx, by, unit);
        } else {
            std::wstring toastCopy, hintCopy;
            if (needToast || needHint) {
                EnterCriticalSection(&g_textLock);
                if (needToast) toastCopy = g_toastText;
                if (needHint) hintCopy = g_hintText;
                LeaveCriticalSection(&g_textLock);
            }
            RenderOverlayFrame(fx, bazState, badgeVis, toastAlpha, toastCopy, hintAlpha, hintCopy, panelAlpha,
                               pausePanel.modOn);
        }
        GdiFlush();

        POINT ptSrc{0, 0};
        SIZE szWnd{rw, rh};
        BLENDFUNCTION bf{};
        bf.BlendOp = AC_SRC_OVER;
        bf.SourceConstantAlpha = 255;
        bf.AlphaFormat = AC_SRC_ALPHA;
        UpdateLayeredWindow(g_hOverlay, nullptr, const_cast<POINT*>(&wndPos), &szWnd, g_memDC, &ptSrc, 0, &bf, ULW_ALPHA);
        if (!wasVisible) {
            ShowWindow(g_hOverlay, SW_SHOWNOACTIVATE);
            wasVisible = true;
        }

        const bool animating = (needScope && (fx.scopeAlpha < 0.996f || fx.shakeAmplitude > 0.0002f || std::fabs(fx.recoilKick) > 0.001f)) ||
                               needFlash || (badgeAlpha != targetBadge) || (panelAlpha != targetPanel);
        const DWORD wr = MsgWaitForMultipleObjects(waitCount, waitHandles, FALSE, animating ? 8u : 16u, QS_ALLINPUT);
        if (wr == WAIT_OBJECT_0) break;
    }

    DestroyFonts();
    destroyOverlayWindow();
    g_ret = ReticleSprite{};
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    return 0;
}

void EnsureTextLock() {
    if (!g_textLockInit) {
        InitializeCriticalSection(&g_textLock);
        g_textLockInit = true;
    }
}

} // namespace

// Short readable (Russian HUD) label for a Windows Virtual-Key code (e.g. 53 -> "5", 5 -> "Мышь4")
std::wstring FormatVkShortName(int vk) {
    if (vk <= 0) return L"—";
    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) {
        return std::wstring(1, static_cast<wchar_t>(vk));
    }
    if (vk >= VK_F1 && vk <= VK_F12) {
        return L"F" + std::to_wstring(vk - VK_F1 + 1);
    }
    switch (vk) {
        case VK_LBUTTON:  return L"ЛКМ";
        case VK_RBUTTON:  return L"ПКМ";
        case VK_MBUTTON:  return L"СКМ";
        case VK_XBUTTON1: return L"Мышь4";
        case VK_XBUTTON2: return L"Мышь5";
        case VK_SPACE:    return L"Пробел";
        case VK_TAB:      return L"Tab";
        case VK_CAPITAL:  return L"CapsLock";
        case VK_OEM_3:    return L"Ё/~";
        default: {
            UINT scan = MapVirtualKeyW(static_cast<UINT>(vk), MAPVK_VK_TO_VSC);
            wchar_t nameBuf[32]{};
            if (scan != 0 && GetKeyNameTextW(static_cast<LONG>(scan << 16), nameBuf, 32) > 0) {
                return std::wstring(nameBuf);
            }
            return L"?";
        }
    }
}

bool InitAdsOverlay() {
    EnsureTextLock();
    if (!GetConfig().enableOverlay) return true;
    if (!g_hStopEvent) {
        g_hStopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    } else {
        ResetEvent(g_hStopEvent);
    }
    if (!g_hWakeEvent) {
        g_hWakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }
    g_running.store(true, std::memory_order_relaxed);
    g_hThread = CreateThread(nullptr, 0, OverlayThreadProc, nullptr, 0, nullptr);
    return g_hThread != nullptr;
}

void ShutdownAdsOverlay() {
    g_running.store(false, std::memory_order_relaxed);
    if (g_hStopEvent) SetEvent(g_hStopEvent);
    if (g_hWakeEvent) SetEvent(g_hWakeEvent);
    if (g_hThread) {
        WaitForSingleObject(g_hThread, 400);
        CloseHandle(g_hThread);
        g_hThread = nullptr;
    }
    if (g_hWakeEvent) {
        CloseHandle(g_hWakeEvent);
        g_hWakeEvent = nullptr;
    }
    if (g_hStopEvent) {
        CloseHandle(g_hStopEvent);
        g_hStopEvent = nullptr;
    }
}

void WakeAdsOverlay() {
    if (g_hWakeEvent) SetEvent(g_hWakeEvent);
}

std::wstring BuildControlsHint(bool includeDrawVerb) {
    const auto& cfg = GetConfig();
    std::wstring aim = L"[" + FormatVkShortName(cfg.vkAimKey) + L"]";
    if (cfg.vkAimAltKey > 0 && cfg.vkAimAltKey != cfg.vkAimKey) aim += L"/[" + FormatVkShortName(cfg.vkAimAltKey) + L"]";
    aim += cfg.aimToggleMode ? L" Прицел (вкл/выкл)" : L" Прицел";

    std::wstring fire;
    if (cfg.lmbFiresWhenAiming) fire = L"[ЛКМ в прицеле]";
    if (cfg.vkFireKey > 0) fire += (fire.empty() ? L"[" : L"/[") + FormatVkShortName(cfg.vkFireKey) + L"]";
    if (cfg.vkFireAltKey > 0) fire += (fire.empty() ? L"[" : L"/[") + FormatVkShortName(cfg.vkFireAltKey) + L"]";
    if (fire.empty()) fire = L"[—]";
    fire += L" Огонь";

    const std::wstring draw = L"[" + FormatVkShortName(cfg.vkDrawToggleKey) + L"]" +
                              (includeDrawVerb ? L" Достать/убрать" : L" Убрать");
    return aim + L" • " + fire + L" • " + draw;
}

std::wstring BuildCompactHint() {
    const auto& cfg = GetConfig();
    const std::wstring sep = L"   ·   ";
    std::wstring aim = L"[" + FormatVkShortName(cfg.vkAimKey) + L"] прицел";
    std::wstring s;
    if (cfg.lmbFiresWhenAiming) {
        s = aim + L"  →  [ЛКМ] огонь";
    } else {
        s = aim;
        if (cfg.vkFireKey > 0) s += sep + L"[" + FormatVkShortName(cfg.vkFireKey) + L"] огонь";
    }
    s += sep + L"[" + FormatVkShortName(cfg.vkDrawToggleKey) + L"] убрать";
    return s;
}

void SetOverlayBazookaState(BazookaState state) {
    const int next = static_cast<int>(state);
    if (g_overlayBazookaState.exchange(next, std::memory_order_acq_rel) != next && GetConfig().showHudBadge) {
        WakeAdsOverlay();
    }
}

void ShowOverlayToast(const wchar_t* text, float durationSec) {
    if (!g_textLockInit || !text || !GetConfig().showToasts) return;
    EnterCriticalSection(&g_textLock);
    g_toastText = text;
    LeaveCriticalSection(&g_textLock);
    g_toastDuration.store(std::max(0.3f, durationSec), std::memory_order_relaxed);
    g_toastTimer.store(std::max(0.3f, durationSec), std::memory_order_relaxed);
    WakeAdsOverlay();
}

void ShowOverlayHint(const wchar_t* text, float durationSec) {
    if (!g_textLockInit || !text) return;
    EnterCriticalSection(&g_textLock);
    g_hintText = text;
    LeaveCriticalSection(&g_textLock);
    g_hintDuration.store(std::max(0.5f, durationSec), std::memory_order_relaxed);
    g_hintTimer.store(std::max(0.5f, durationSec), std::memory_order_relaxed);
    WakeAdsOverlay();
}

bool RenderOverlayPreview(int w, int h, const CameraFxState& fx, BazookaState st,
                          const wchar_t* hint, float hintAge, float hintDuration,
                          const wchar_t* toast, float toastRemaining,
                          uint32_t* outPremulBGRA) {
    if (!outPremulBGRA || w <= 0 || h <= 0) return false;
    const auto& cfg = GetConfig();
    const Surface saved = g_t;
    g_t = Surface{outPremulBGRA, w, h};
    const float badge = (cfg.showHudBadge && InHand(st)) ? Clamp01(1.0f - fx.adsAlpha * 1.3f) : 0.0f;
    const float hintA = (hint && hintAge >= 0.0f) ? HintAlpha(hintAge, hintDuration, fx) : 0.0f;
    const float toastA = (toast && toastRemaining > 0.0f) ? ToastAlpha(toastRemaining, 2.0f) : 0.0f;
    RenderOverlayFrame(fx, st, badge, toastA, toast ? std::wstring(toast) : std::wstring(),
                       hintA, hint ? std::wstring(hint) : std::wstring());
    g_t = saved;
    return true;
}

// [PauseMenu] Offline preview of the fallback panel alone (premultiplied BGRA, w*h pixels).
bool RenderPausePanelPreview(int w, int h, bool modOn, float alpha, uint32_t* outPremulBGRA) {
    if (!outPremulBGRA || w <= 0 || h <= 0) return false;
    const Surface saved = g_t;
    g_t = Surface{outPremulBGRA, w, h};
    DrawPausePanel(alpha, modOn);
    g_t = saved;
    return true;
}

} // namespace rpg7
