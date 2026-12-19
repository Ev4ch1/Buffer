// Tray and window icons, drawn at runtime: the TON 618 logo (ton618.h) in the accent colour, or a custom
// icon if one is set, plus the anti-aliased saved / failed flash badges. No image resources needed.
#include "replay.h"
#include "ton618.h"
#include <wincodec.h>
#include <shlwapi.h>
#include <cmath>
#include <algorithm>

namespace {

struct Px { float r, g, b, a; };  // premultiplied

void Over(Px& d, COLORREF c, float cov) {
    if (cov <= 0) return;
    cov = std::min(cov, 1.0f);
    const float r = GetRValue(c) / 255.0f, g = GetGValue(c) / 255.0f, b = GetBValue(c) / 255.0f;
    d.r = r * cov + d.r * (1 - cov);
    d.g = g * cov + d.g * (1 - cov);
    d.b = b * cov + d.b * (1 - cov);
    d.a = cov + d.a * (1 - cov);
}

float Clamp01(float v) { return v < 0 ? 0 : v > 1 ? 1 : v; }

// Distance from p to segment ab.
float Seg(float px, float py, float ax, float ay, float bx, float by) {
    float vx = bx - ax, vy = by - ay, wx = px - ax, wy = py - ay;
    float t = Clamp01((wx * vx + wy * vy) / (vx * vx + vy * vy));
    float dx = wx - vx * t, dy = wy - vy * t;
    return std::sqrt(dx * dx + dy * dy);
}

}  // namespace

// ---------------------------------------------------------------- app / custom icon
namespace {
std::mutex g_iconMutex;
std::wstring g_customIcon;   // from config.json "custom_icon"
COLORREF g_tint = RGB(0x38, 0xBD, 0xF8);   // theme colour of the TON 618 logo's accretion disk

uint32_t Rgb(COLORREF c) { return ((uint32_t)GetRValue(c) << 16) | ((uint32_t)GetGValue(c) << 8) | GetBValue(c); }

// Decode a custom icon with WIC: the largest frame (ICOs hold several sizes), scaled to fit size x size,
// centred, straight-alpha BGRA.
bool DecodeImage(const std::wstring& path, int size, std::vector<uint32_t>& out) {
    if (path.empty()) return false;
    ComPtr<IWICImagingFactory> f;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f)))) return false;
    ComPtr<IWICBitmapDecoder> dec;
    if (FAILED(f->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad, &dec))) return false;
    UINT frames = 0, bestW = 0;
    ComPtr<IWICBitmapFrameDecode> frame;
    dec->GetFrameCount(&frames);
    for (UINT i = 0; i < frames; i++) {
        ComPtr<IWICBitmapFrameDecode> fr;
        UINT w = 0, h = 0;
        if (SUCCEEDED(dec->GetFrame(i, &fr)) && SUCCEEDED(fr->GetSize(&w, &h)) && w > bestW) { bestW = w; frame = fr; }
    }
    if (!frame) return false;
    UINT w = 0, h = 0;
    frame->GetSize(&w, &h);
    if (!w || !h) return false;
    // premultiplied while scaling (no dark halos), straight alpha at the end (what icons want)
    ComPtr<IWICFormatConverter> pre, straight;
    ComPtr<IWICBitmapScaler> sc;
    const double k = std::min((double)size / w, (double)size / h);
    const UINT sw = std::max(1u, (UINT)std::lround(w * k)), sh = std::max(1u, (UINT)std::lround(h * k));
    if (FAILED(f->CreateFormatConverter(&pre)) || FAILED(pre->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)) ||
        FAILED(f->CreateBitmapScaler(&sc)) || FAILED(sc->Initialize(pre.Get(), sw, sh, WICBitmapInterpolationModeHighQualityCubic)) ||
        FAILED(f->CreateFormatConverter(&straight)) || FAILED(straight->Initialize(sc.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)))
        return false;
    std::vector<uint32_t> px((size_t)sw * sh);
    if (FAILED(straight->CopyPixels(nullptr, sw * 4, (UINT)px.size() * 4, (BYTE*)px.data()))) return false;
    out.assign((size_t)size * size, 0);
    const int ox = (size - (int)sw) / 2, oy = (size - (int)sh) / 2;
    for (UINT y = 0; y < sh; y++) memcpy(&out[(size_t)(oy + y) * size + ox], &px[(size_t)y * sw], sw * 4);
    return true;
}

HICON IconFromPixels(const std::vector<uint32_t>& px, int s) {
    BITMAPINFO bi{};
    bi.bmiHeader = { sizeof(BITMAPINFOHEADER), s, -s, 1, 32, BI_RGB };
    void* bits = nullptr;
    HBITMAP color = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!color) return nullptr;
    memcpy(bits, px.data(), px.size() * 4);
    std::vector<uint8_t> zeros((size_t)((s + 15) / 16 * 2) * s, 0);
    HBITMAP mask = CreateBitmap(s, s, 1, 1, zeros.data());
    ICONINFO ii{ TRUE, 0, 0, mask, color };
    HICON icon = CreateIconIndirect(&ii);
    DeleteObject(color);
    DeleteObject(mask);
    return icon;
}
}  // namespace

void SetCustomIcon(const std::wstring& path) { std::lock_guard<std::mutex> l(g_iconMutex); g_customIcon = path; }
std::wstring CustomIcon() { std::lock_guard<std::mutex> l(g_iconMutex); return g_customIcon; }

void SetIconTint(COLORREF accent) { std::lock_guard<std::mutex> l(g_iconMutex); g_tint = accent; }

bool LoadBrandPixels(const std::wstring& path, int size, std::vector<uint32_t>& bgra, float phase, COLORREF tint) {
    if (!path.empty() && DecodeImage(path, size, bgra)) return true;
    if (tint == CLR_INVALID) { std::lock_guard<std::mutex> l(g_iconMutex); tint = g_tint; }
    ton618::Render(bgra, size, Rgb(tint), phase);   // the built-in TON 618 logo, disk in the theme colour
    return true;
}

HICON LoadAppIconFrom(const std::wstring& path, int size, COLORREF tint) {
    std::vector<uint32_t> px;
    if (!path.empty()) {
        if (DecodeImage(path, size, px)) if (HICON h = IconFromPixels(px, size)) return h;
        Log("Custom icon \"%s\" could not be read; using the built-in icon", Narrow(path).c_str());
    }
    LoadBrandPixels(L"", size, px, 0.0f, tint);
    if (HICON h = IconFromPixels(px, size)) return h;
    return (HICON)LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1), IMAGE_ICON, size, size, LR_DEFAULTCOLOR);
}

bool IsReadableImage(const std::wstring& path) { std::vector<uint32_t> px; return DecodeImage(path, 32, px); }

HICON LoadAppIcon(int size) { return LoadAppIconFrom(CustomIcon(), size); }
HICON MakeDimIcon(HICON base) {
    if (!base) return nullptr;
    ICONINFO ii{};
    if (!GetIconInfo(base, &ii)) return nullptr;
    BITMAP bm{};
    GetObjectW(ii.hbmColor, sizeof bm, &bm);
    const int w = bm.bmWidth, h = bm.bmHeight;
    BITMAPINFO bi{};
    bi.bmiHeader = { sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB };
    std::vector<uint32_t> px((size_t)w * h);
    HDC dc = GetDC(nullptr);
    GetDIBits(dc, ii.hbmColor, 0, h, px.data(), &bi, DIB_RGB_COLORS);
    for (auto& p : px) {  // greyscale at ~45 % opacity (straight alpha)
        uint32_t a = p >> 24, r = (p >> 16) & 255, g = (p >> 8) & 255, b = p & 255;
        uint32_t y = (r * 30 + g * 59 + b * 11) / 100;
        y = 90 + y * 120 / 255;
        p = ((a * 45 / 100) << 24) | (y << 16) | (y << 8) | y;
    }
    void* bits = nullptr;
    HBITMAP color = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, dc);
    if (color) memcpy(bits, px.data(), px.size() * 4);
    ICONINFO ni{ TRUE, 0, 0, ii.hbmMask, color };
    HICON r = color ? CreateIconIndirect(&ni) : nullptr;
    if (color) DeleteObject(color);
    DeleteObject(ii.hbmColor);
    DeleteObject(ii.hbmMask);
    return r;
}

HICON MakeTrayIcon(COLORREF accent, int state, int s) {
    if (s < 8) s = 16;
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = s;
    bi.bmiHeader.biHeight = -s;  // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP color = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!color) return nullptr;
    std::vector<uint8_t> zeros((size_t)((s + 15) / 16 * 2) * s, 0);
    HBITMAP mask = CreateBitmap(s, s, 1, 1, zeros.data());

    const COLORREF white = RGB(255, 255, 255), gray = RGB(150, 150, 150), red = RGB(229, 57, 53);
    const float c = s / 2.0f, R = s * 0.46f, ring = std::max(1.6f, s * 0.11f);
    const float u = (float)s;  // normalized -> pixels
    uint32_t* out = (uint32_t*)bits;
    for (int y = 0; y < s; y++) {
        for (int x = 0; x < s; x++) {
            const float px = x + 0.5f, py = y + 0.5f;
            const float r = std::hypot(px - c, py - c);
            const float disc = Clamp01(R - r + 0.5f);
            const float ringCov = disc * Clamp01(r - (R - ring) + 0.5f);
            Px p{};
            switch (state) {
                case 0:   // recording: accent ring + dot
                    Over(p, accent, ringCov);
                    Over(p, accent, Clamp01(s * 0.2f - r + 0.5f));
                    break;
                case 1: { // saved: solid accent disc + white check
                    Over(p, accent, disc);
                    float d = std::min(Seg(px, py, 0.29f * u, 0.52f * u, 0.44f * u, 0.67f * u),
                                       Seg(px, py, 0.44f * u, 0.67f * u, 0.72f * u, 0.36f * u));
                    Over(p, white, Clamp01(std::max(1.0f, s * 0.075f) - d + 0.5f) * disc);
                    break;
                }
                case 2: { // paused: grey ring + pause bars
                    Over(p, gray, ringCov);
                    const float hw = std::max(0.9f, s * 0.055f), top = 0.33f * u, bot = 0.67f * u;
                    for (float bx : { 0.41f * u, 0.59f * u }) {
                        float dx = std::fabs(px - bx) - hw, dy = std::max(top - py, py - bot);
                        Over(p, gray, Clamp01(0.5f - std::max(dx, dy)));
                    }
                    break;
                }
                default: { // save failed: red disc + white cross
                    Over(p, red, disc);
                    float d = std::min(Seg(px, py, 0.34f * u, 0.34f * u, 0.66f * u, 0.66f * u),
                                       Seg(px, py, 0.66f * u, 0.34f * u, 0.34f * u, 0.66f * u));
                    Over(p, white, Clamp01(std::max(1.0f, s * 0.075f) - d + 0.5f) * disc);
                    break;
                }
            }
            // Icons take straight (non-premultiplied) alpha, BGRA in memory.
            uint8_t a = (uint8_t)std::lround(p.a * 255);
            uint8_t rr = 0, gg = 0, bb = 0;
            if (p.a > 0) {
                rr = (uint8_t)std::lround(Clamp01(p.r / p.a) * 255);
                gg = (uint8_t)std::lround(Clamp01(p.g / p.a) * 255);
                bb = (uint8_t)std::lround(Clamp01(p.b / p.a) * 255);
            }
            out[y * s + x] = ((uint32_t)a << 24) | ((uint32_t)rr << 16) | ((uint32_t)gg << 8) | bb;
        }
    }
    ICONINFO ii{};
    ii.fIcon = TRUE;
    ii.hbmColor = color;
    ii.hbmMask = mask;
    HICON icon = CreateIconIndirect(&ii);
    DeleteObject(color);
    DeleteObject(mask);
    return icon;
}
