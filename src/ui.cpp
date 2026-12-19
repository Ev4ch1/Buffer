// TON 618 Event-Horizon toolkit: see ui.h.
#include "ui.h"
#include <dwmapi.h>
#include <wincodec.h>
#include <algorithm>
#include <cmath>

namespace ui {

namespace { std::atomic<bool> g_mono{ false }; }
void SetMono(bool mono) { g_mono = mono; }
bool Mono() { return g_mono; }
uint32_t Base() { return g_mono ? 0x000000 : 0x07080C; }
uint32_t Card() { return g_mono ? 0x0B0B0D : 0x10121A; }
uint32_t CardHi() { return g_mono ? 0x151518 : 0x161A26; }
uint32_t Edge() { return g_mono ? 0x26262B : 0x1F2433; }
uint32_t TrackC() { return g_mono ? 0x1C1C20 : 0x1A1E2B; }

D2D1_COLOR_F Hex(uint32_t rgb, float a) {
    return D2D1::ColorF(((rgb >> 16) & 255) / 255.0f, ((rgb >> 8) & 255) / 255.0f, (rgb & 255) / 255.0f, a);
}
D2D1_COLOR_F Ref(COLORREF c, float a) { return D2D1::ColorF(GetRValue(c) / 255.0f, GetGValue(c) / 255.0f, GetBValue(c) / 255.0f, a); }
D2D1_COLOR_F Mix(D2D1_COLOR_F a, D2D1_COLOR_F b, float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    return D2D1::ColorF(a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t, a.a + (b.a - a.a) * t);
}
D2D1_COLOR_F Alpha(D2D1_COLOR_F c, float a) { c.a = a; return c; }
D2D1_COLOR_F OnColor(D2D1_COLOR_F c) {
    return 0.299f * c.r + 0.587f * c.g + 0.114f * c.b > 0.58f ? Hex(0x06121F) : Hex(0xFFFFFF);
}
RECT ToPx(D2D1_RECT_F r, UINT dpi) {
    const float k = dpi / 96.0f;
    return { (LONG)std::floor(r.left * k), (LONG)std::floor(r.top * k), (LONG)std::ceil(r.right * k), (LONG)std::ceil(r.bottom * k) };
}
double Now() {
    static LARGE_INTEGER f{};
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart / (double)f.QuadPart;
}

// ---------------------------------------------------------------- themed palette (hub, gallery)
int ThemeIndex(const Config& c) { return c.theme == L"mono" ? 2 : c.theme == L"light" || !c.dark_mode ? 1 : 0; }
Pal Palette(int theme) {
    if (theme == 1)   // Light: warm "Braun white", the same values as the Settings window
        return { Hex(0xE9E7E1), Hex(0xF5F4F0), Hex(0xFFFFFF), Hex(0xB9B5AB), Hex(0xC9C5BC), Hex(0x1C1C1A), Hex(0x585650), Hex(0x6A6760), Hex(0x000000), 1.0f };
    if (theme == 2)   // Singularity Mono
        return { Hex(0x000000), Hex(0x0B0B0D), Hex(0x151518), Hex(0x26262B), Hex(0x1C1C20), Hex(0xF2F2F4), Hex(0x8E8E95), Hex(0x5E5E66), Hex(0xFFFFFF), 0.0f };
    return { Hex(0x07080C), Hex(0x10121A), Hex(0x161A26), Hex(0x1F2433), Hex(0x1A1E2B), Hex(kText), Hex(kSub), Hex(kMuted), Hex(0xFFFFFF), 0.0f };
}
Pal MixPal(const Pal& a, const Pal& b, float t) {
    return { Mix(a.base, b.base, t), Mix(a.card, b.card, t), Mix(a.cardHi, b.cardHi, t), Mix(a.edge, b.edge, t), Mix(a.track, b.track, t),
             Mix(a.text, b.text, t), Mix(a.sub, b.sub, t), Mix(a.muted, b.muted, t), Mix(a.wash, b.wash, t), a.light + (b.light - a.light) * t };
}
bool ThemeFade::Set(int th, bool animate) {
    if (th == theme) return false;
    const Pal target = Palette(th);
    from = theme < 0 || !animate ? target : Now();
    to = target;
    theme = th;
    t0 = animate ? ui::Now() : -1;
    return true;
}
bool ThemeFade::Moving() const { return t0 >= 0 && ui::Now() - t0 < dur; }
Pal ThemeFade::Now() const {
    if (t0 < 0) return to;
    const double t = std::clamp((ui::Now() - t0) / dur, 0.0, 1.0);
    return MixPal(from, to, (float)(t * t * (3 - 2 * t)));
}
// ---------------------------------------------------------------- animation
bool AnimFloat::Set(float target, double seconds) {
    if (target == to) return cur != to;
    from = cur;
    to = target;
    t0 = Now();
    dur = seconds;
    return true;
}
void AnimFloat::Tick(double now) {
    if (cur == to) return;
    const double t = dur > 0 ? (now - t0) / dur : 1.0;
    if (t >= 1.0) { cur = to; return; }
    const double e = 1.0 - std::pow(1.0 - t, 3.0);   // cubic ease-out
    cur = (float)(from + (to - from) * e);
}

UINT FramePeriodMs() {
    DWM_TIMING_INFO ti{};
    ti.cbSize = sizeof ti;
    if (SUCCEEDED(DwmGetCompositionTimingInfo(nullptr, &ti)) && ti.rateRefresh.uiNumerator && ti.rateRefresh.uiDenominator)
        return std::clamp((UINT)std::lround(1000.0 * ti.rateRefresh.uiDenominator / ti.rateRefresh.uiNumerator), 8u, 33u);
    return 16;
}
void Animator::Arm(UINT ms) {
    if (running_ && period_ == ms) return;
    SetTimer(w_, id_, ms, nullptr);   // same id: replaces the period
    period_ = ms;
    running_ = true;
}
void Animator::Kick() {
    if (!w_) return;
    bool moving = false;
    for (auto* a : list_) moving |= a->Moving();
    if (moving) Arm(FramePeriodMs());
    else if (continuous_) Arm(contMs_);
}
void Animator::SetContinuous(bool on, UINT ms) {
    if (on == continuous_ && ms == contMs_) return;
    continuous_ = on;
    contMs_ = ms;
    if (on) Kick();
}
bool Animator::OnTimer(UINT_PTR id) {
    if (id != id_ || !w_) return false;
    const double now = Now();
    bool moving = false;
    for (auto* a : list_) { a->Tick(now); moving |= a->Moving(); }
    InvalidateRect(w_, nullptr, FALSE);
    if (moving) Arm(FramePeriodMs());
    else if (continuous_) Arm(contMs_);  // a slow pulse needs only ~20 fps
    else Stop();                         // settled: no timer, no frames, 0 % until the next input
    return true;
}
void Animator::Stop() {
    if (running_ && w_) KillTimer(w_, id_);
    running_ = false;
    period_ = 0;
}

// ---------------------------------------------------------------- DirectWrite
bool Gfx::Init() {
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d.GetAddressOf()))) return false;
    // Isolated: its font cache is ours alone and goes away with the window.
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_ISOLATED, __uuidof(IDWriteFactory), (IUnknown**)dw.GetAddressOf()))) return false;
    ComPtr<IDWriteFontCollection> fc;
    dw->GetSystemFontCollection(&fc);
    auto has = [&](const wchar_t* name) { UINT32 i = 0; BOOL e = FALSE; return fc && SUCCEEDED(fc->FindFamilyName(name, &i, &e)) && e; };
    text = has(L"Segoe UI Variable Text") ? L"Segoe UI Variable Text" : L"Segoe UI";
    display = has(L"Segoe UI Variable Display") ? L"Segoe UI Variable Display" : L"Segoe UI";
    mono = has(L"Cascadia Mono") ? L"Cascadia Mono" : L"Consolas";
    return true;
}
ComPtr<IDWriteTextFormat> Gfx::Format(const std::wstring& family, float size, DWRITE_FONT_WEIGHT weight, DWRITE_TEXT_ALIGNMENT align) {
    ComPtr<IDWriteTextFormat> f;
    if (!dw || FAILED(dw->CreateTextFormat(family.c_str(), nullptr, weight, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                           size, L"en-us", &f))) return f;
    f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    f->SetTextAlignment(align);
    DWRITE_TRIMMING trim{ DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
    ComPtr<IDWriteInlineObject> ellipsis;
    if (SUCCEEDED(dw->CreateEllipsisTrimmingSign(f.Get(), &ellipsis))) f->SetTrimming(&trim, ellipsis.Get());
    return f;
}
float Gfx::Width(IDWriteTextFormat* f, const std::wstring& s) {
    ComPtr<IDWriteTextLayout> l;
    if (!f || FAILED(dw->CreateTextLayout(s.c_str(), (UINT32)s.size(), f, 4096, 256, &l))) return 0;
    DWRITE_TEXT_METRICS m{};
    l->GetMetrics(&m);
    return m.widthIncludingTrailingWhitespace;
}
void Gfx::Text(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* b, IDWriteTextFormat* f, const std::wstring& s, D2D1_RECT_F r,
               D2D1_COLOR_F c, bool tabular) {
    if (!f || s.empty() || r.right <= r.left) return;
    b->SetColor(c);
    ComPtr<IDWriteTextLayout> l;
    if (FAILED(dw->CreateTextLayout(s.c_str(), (UINT32)s.size(), f, r.right - r.left, r.bottom - r.top, &l))) return;
    if (tabular) {
        ComPtr<IDWriteTypography> t;
        if (SUCCEEDED(dw->CreateTypography(&t))) {
            t->AddFontFeature({ DWRITE_FONT_FEATURE_TAG_TABULAR_FIGURES, 1 });
            l->SetTypography(t.Get(), { 0, (UINT32)s.size() });
        }
    }
    rt->DrawTextLayout({ r.left, r.top }, l.Get(), b, D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

// ---------------------------------------------------------------- shapes
void Painter::Fill(D2D1_RECT_F r, float rad, D2D1_COLOR_F c) {
    if (rad > 0) rt->FillRoundedRectangle(D2D1::RoundedRect(r, rad, rad), Brush(c));
    else rt->FillRectangle(r, Brush(c));
}
void Painter::Stroke(D2D1_RECT_F r, float rad, D2D1_COLOR_F c, float w) {
    const float h = w / 2;
    r = { r.left + h, r.top + h, r.right - h, r.bottom - h };
    if (rad > 0) rt->DrawRoundedRectangle(D2D1::RoundedRect(r, rad - h, rad - h), Brush(c), w);
    else rt->DrawRectangle(r, Brush(c), w);
}
namespace {
ComPtr<ID2D1LinearGradientBrush> Vertical(ID2D1RenderTarget* rt, float y0, float y1, D2D1_COLOR_F top, D2D1_COLOR_F bottom) {
    D2D1_GRADIENT_STOP st[2] = { { 0.0f, top }, { 1.0f, bottom } };
    ComPtr<ID2D1GradientStopCollection> sc;
    ComPtr<ID2D1LinearGradientBrush> br;
    if (SUCCEEDED(rt->CreateGradientStopCollection(st, 2, &sc)))
        rt->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties({ 0, y0 }, { 0, y1 }), sc.Get(), &br);
    return br;
}
}  // namespace
void Painter::FillV(D2D1_RECT_F r, float rad, D2D1_COLOR_F top, D2D1_COLOR_F bottom) {
    auto br = Vertical(rt, r.top, r.bottom, top, bottom);
    if (!br) return Fill(r, rad, top);
    if (rad > 0) rt->FillRoundedRectangle(D2D1::RoundedRect(r, rad, rad), br.Get());
    else rt->FillRectangle(r, br.Get());
}
void Painter::StrokeV(D2D1_RECT_F r, float rad, D2D1_COLOR_F top, D2D1_COLOR_F bottom, float w) {
    auto br = Vertical(rt, r.top, r.bottom, top, bottom);
    if (!br) return Stroke(r, rad, top, w);
    const float h = w / 2;
    r = { r.left + h, r.top + h, r.right - h, r.bottom - h };
    if (rad > 0) rt->DrawRoundedRectangle(D2D1::RoundedRect(r, rad - h, rad - h), br.Get(), w);
    else rt->DrawRectangle(r, br.Get(), w);
}
void Painter::Circle(D2D1_POINT_2F c, float r, D2D1_COLOR_F col) { rt->FillEllipse(D2D1::Ellipse(c, r, r), Brush(col)); }
void Painter::Line(D2D1_POINT_2F a, D2D1_POINT_2F bb, D2D1_COLOR_F c, float w) { rt->DrawLine(a, bb, Brush(c), w); }

void Painter::Ring(D2D1_POINT_2F c, float r, D2D1_COLOR_F col, float w) { rt->DrawEllipse(D2D1::Ellipse(c, r, r), Brush(col), w); }

void Painter::Glass(D2D1_RECT_F r, float rad, float hover, float press, D2D1_COLOR_F accent) {
    D2D1_COLOR_F fill = Mix(Hex(Card(), 0.94f), Hex(CardHi(), 0.96f), hover);
    if (press > 0) fill = Mix(fill, Hex(Base(), 0.96f), press * 0.6f);
    Fill(r, rad, fill);
    D2D1_COLOR_F edge = Hex(Edge());
    if (accent.a > 0) edge = Mix(edge, accent, 0.55f * hover);
    Stroke(r, rad, edge, 1.0f);
    Line({ r.left + rad, r.top + 1.5f }, { r.right - rad, r.top + 1.5f }, Hex(0xFFFFFF, 0.025f + 0.03f * hover), 1.0f);   // hairline sheen
}
void Painter::Glow(D2D1_RECT_F r, float rad, D2D1_COLOR_F c, float strength, float spread) {
    if (strength <= 0) return;
    constexpr int kRings = 5;
    for (int i = kRings; i >= 1; i--) {
        const float d = spread * i / kRings;
        Fill(Inflate(r, d), rad + d, Alpha(c, strength * (1.0f - (float)i / (kRings + 1)) / 2.2f));
    }
}

// ---------------------------------------------------------------- backdrop, logo, keycaps
namespace {
void RadialGlow(ID2D1RenderTarget* rt, D2D1_POINT_2F c, float rx, float ry, D2D1_COLOR_F col, float w, float h) {
    D2D1_GRADIENT_STOP st[3] = { { 0.0f, col }, { 0.45f, Alpha(col, col.a * 0.35f) }, { 1.0f, Alpha(col, 0.0f) } };
    ComPtr<ID2D1GradientStopCollection> sc;
    ComPtr<ID2D1RadialGradientBrush> br;
    if (SUCCEEDED(rt->CreateGradientStopCollection(st, 3, &sc)) &&
        SUCCEEDED(rt->CreateRadialGradientBrush(D2D1::RadialGradientBrushProperties(c, { 0, 0 }, rx, ry), sc.Get(), &br)))
        rt->FillRectangle({ std::max(0.0f, c.x - rx), std::max(0.0f, c.y - ry), std::min(w, c.x + rx), std::min(h, c.y + ry) }, br.Get());
}
// TON 618 blue: one halo around the well (the header) and a long, flat one hugging the bottom edge.
void Ton618Glow(ID2D1RenderTarget* rt, float w, float h, float wx, float wy, float k, uint32_t rgb, float a) {
    RadialGlow(rt, { wx, wy + 18 * k }, 150 * k, 96 * k, Hex(rgb, a), w, h);
    RadialGlow(rt, { w * 0.30f, h + 20 }, w * 0.75f, 70, Hex(rgb, a * 0.55f), w, h);
}
void GridWell(ID2D1RenderTarget* rt, float w, float h, float wx, float wy, float k, uint32_t ink, float strength);
}

void Backdrop(ID2D1RenderTarget* rt, ID2D1Factory* f, float w, float h, float wx, float wy, float k, float glow) {
    rt->Clear(Hex(Base()));
    {   // faint cool light from the top-left
        D2D1_GRADIENT_STOP st[2] = { { 0.0f, Hex(g_mono ? 0x121214 : 0x111624, 0.9f) }, { 1.0f, Hex(Base(), 0.0f) } };
        ComPtr<ID2D1GradientStopCollection> sc;
        ComPtr<ID2D1RadialGradientBrush> br;
        if (SUCCEEDED(rt->CreateGradientStopCollection(st, 2, &sc)) &&
            SUCCEEDED(rt->CreateRadialGradientBrush(D2D1::RadialGradientBrushProperties({ w * 0.10f, h * 0.0f }, { 0, 0 }, w * 0.85f, h * 0.75f), sc.Get(), &br)))
            rt->FillRectangle({ 0, 0, w, h }, br.Get());
    }
    if (glow > 0) Ton618Glow(rt, w, h, wx, wy, k, g_mono ? 0xB8BCC6 : 0x3D7BFF, (g_mono ? 0.05f : 0.10f) * glow);
    if (k > 0) GridWell(rt, w, h, wx, wy, k, 0xC9D4EA, 1.0f);
    (void)f;
}
ComPtr<ID2D1Bitmap> CacheLightGrid(ID2D1RenderTarget* rt, float w, float h, float wx, float wy, float k) {
    ComPtr<ID2D1BitmapRenderTarget> brt;
    ComPtr<ID2D1Bitmap> bmp;
    if (FAILED(rt->CreateCompatibleRenderTarget(D2D1::SizeF(w, h), &brt))) return bmp;
    brt->BeginDraw();
    brt->Clear(D2D1::ColorF(0, 0, 0, 0));   // offscreen overlay only; the window target itself stays opaque
    Ton618Glow(brt.Get(), w, h, wx, wy, k, 0x2F6BE0, 0.07f);
    GridWell(brt.Get(), w, h, wx, wy, k, 0x34405A, 0.85f);
    if (SUCCEEDED(brt->EndDraw())) brt->GetBitmap(&bmp);
    return bmp;
}

namespace {
void GridWell(ID2D1RenderTarget* rt, float w, float h, float wx, float wy, float k, uint32_t ink, float strength) {
    // Spacetime gravity well: a flat grid seen at a low angle, pulled down into a funnel around (wx, wy).
    ComPtr<ID2D1SolidColorBrush> b;
    rt->CreateSolidColorBrush(Hex(ink), &b);
    if (!b) return;
    const int N = 11;
    const float cell = 21.0f * k, sigma = 46.0f * k, depth = 64.0f * k, reach = N * cell;
    auto proj = [&](float X, float Z) {
        const float r2 = X * X + Z * Z;
        const float dip = depth * std::exp(-r2 / (2 * sigma * sigma)) + 10.0f * k * std::exp(-r2 / (2 * (sigma * 0.35f) * (sigma * 0.35f)));
        return D2D1_POINT_2F{ wx + X, wy + Z * 0.40f + dip };
    };
    auto alphaAt = [&](float X, float Z) {
        const float r = std::sqrt(X * X + Z * Z) / reach;
        const float fade = std::clamp(1.0f - r, 0.0f, 1.0f);
        return 0.075f * strength * std::pow(fade, 0.7f);
    };
    const int steps = 4;   // segments per cell
    for (int line = 0; line < 2; line++) {
        for (int i = -N; i <= N; i++) {
            for (int j = -N * steps; j < N * steps; j++) {
                const float a0 = (float)j / steps * cell, a1 = (float)(j + 1) / steps * cell, fixed = i * cell;
                const float X0 = line ? a0 : fixed, Z0 = line ? fixed : a0, X1 = line ? a1 : fixed, Z1 = line ? fixed : a1;
                const float a = alphaAt((X0 + X1) / 2, (Z0 + Z1) / 2);
                if (a < 0.004f) continue;
                const D2D1_POINT_2F p0 = proj(X0, Z0), p1 = proj(X1, Z1);
                if (std::max(p0.x, p1.x) < 0 || std::min(p0.x, p1.x) > w || std::max(p0.y, p1.y) < 0 || std::min(p0.y, p1.y) > h) continue;
                b->SetColor(Hex(ink, a));
                rt->DrawLine(p0, p1, b.Get(), 0.8f);
            }
        }
    }
}
}
ComPtr<ID2D1Bitmap> CacheBackdrop(ID2D1RenderTarget* rt, ID2D1Factory* f, float w, float h, float wx, float wy, float k, float glow) {
    ComPtr<ID2D1BitmapRenderTarget> brt;
    ComPtr<ID2D1Bitmap> bmp;
    if (FAILED(rt->CreateCompatibleRenderTarget(D2D1::SizeF(w, h), &brt))) return bmp;
    brt->BeginDraw();
    Backdrop(brt.Get(), f, w, h, wx, wy, k, glow);
    if (SUCCEEDED(brt->EndDraw())) brt->GetBitmap(&bmp);
    return bmp;
}
ComPtr<ID2D1Bitmap> LogoBitmap(ID2D1RenderTarget* rt, const std::wstring& customIcon, int px, COLORREF accent, float phase) {
    ComPtr<ID2D1Bitmap> bmp;
    std::vector<uint32_t> p;
    if (px <= 0 || !LoadBrandPixels(customIcon, px, p, phase, accent)) return bmp;
    for (auto& v : p) {   // straight -> premultiplied alpha
        const uint32_t a = v >> 24;
        if (a == 255) continue;
        const uint32_t r = ((v >> 16) & 255) * a / 255, g = ((v >> 8) & 255) * a / 255, bl = (v & 255) * a / 255;
        v = (a << 24) | (r << 16) | (g << 8) | bl;
    }
    rt->CreateBitmap(D2D1::SizeU(px, px), p.data(), px * 4,
                     D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED)), &bmp);
    return bmp;
}
void DrawLogo(Painter& p, ID2D1Bitmap* logo, D2D1_POINT_2F c, float size, D2D1_COLOR_F accent, float glow, float scale) {
    auto* rt = p.rt;
    if (glow > 0) {
        D2D1_GRADIENT_STOP st[2] = { { 0.0f, Alpha(accent, 0.16f * glow) }, { 1.0f, Alpha(accent, 0.0f) } };
        ComPtr<ID2D1GradientStopCollection> sc;
        ComPtr<ID2D1RadialGradientBrush> br;
        const float rr = size * 0.85f;
        if (SUCCEEDED(rt->CreateGradientStopCollection(st, 2, &sc)) &&
            SUCCEEDED(rt->CreateRadialGradientBrush(D2D1::RadialGradientBrushProperties(c, { 0, 0 }, rr, rr), sc.Get(), &br)))
            rt->FillEllipse(D2D1::Ellipse(c, rr, rr), br.Get());
    }
    const float hs = size / 2 * scale;
    if (logo && hs > 0.5f) rt->DrawBitmap(logo, { c.x - hs, c.y - hs, c.x + hs, c.y + hs }, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
}
float Keycaps(Gfx& g, Painter& p, IDWriteTextFormat* f, const std::wstring& hotkey, float x, float y, float h,
              D2D1_COLOR_F ink, D2D1_COLOR_F fill, D2D1_COLOR_F edge, bool measureOnly) {
    const float x0 = x;
    size_t s = 0;
    while (s <= hotkey.size()) {
        size_t e = hotkey.find(L'+', s);
        if (e == std::wstring::npos) e = hotkey.size();
        std::wstring part = hotkey.substr(s, e - s);
        while (!part.empty() && part.front() == L' ') part.erase(0, 1);
        while (!part.empty() && part.back() == L' ') part.pop_back();
        if (!part.empty()) {
            const float kw = std::max(h, g.Width(f, part) + 10);
            if (!measureOnly) {
                const D2D1_RECT_F r{ x, y, x + kw, y + h };
                p.Fill({ r.left, r.top + 1, r.right, r.bottom + 1 }, 4, Alpha(edge, edge.a * 0.9f));   // keycap depth
                p.Fill(r, 4, fill);
                p.Stroke(r, 4, edge, 1.0f);
                g.Text(p.rt, p.b, f, part, { r.left, r.top, r.right, r.bottom }, ink);
            }
            x += kw + 3;
        }
        s = e + 1;
    }
    return x > x0 ? x - x0 - 3 : 0;
}
// ---------------------------------------------------------------- chrome
void ApplyChrome(HWND w) {
    BOOL dark = TRUE;
    DwmSetWindowAttribute(w, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof dark);
    int corner = 2 /*DWMWCP_ROUND*/;
    DwmSetWindowAttribute(w, 33 /*DWMWA_WINDOW_CORNER_PREFERENCE*/, &corner, sizeof corner);
    const uint32_t e = Edge();
    COLORREF border = RGB(e >> 16, (e >> 8) & 255, e & 255);
    DwmSetWindowAttribute(w, 34 /*DWMWA_BORDER_COLOR*/, &border, sizeof border);
    MARGINS m{ 0, 0, 1, 0 };   // keeps the DWM shadow on a frameless window
    DwmExtendFrameIntoClientArea(w, &m);
}
void ApplyChrome(HWND w, const Pal& p) {
    BOOL dark = p.light < 0.5f;
    DwmSetWindowAttribute(w, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof dark);
    int corner = 2 /*DWMWCP_ROUND*/;
    DwmSetWindowAttribute(w, 33 /*DWMWA_WINDOW_CORNER_PREFERENCE*/, &corner, sizeof corner);
    COLORREF border = RGB((int)(p.edge.r * 255 + 0.5f), (int)(p.edge.g * 255 + 0.5f), (int)(p.edge.b * 255 + 0.5f));
    DwmSetWindowAttribute(w, 34 /*DWMWA_BORDER_COLOR*/, &border, sizeof border);
    MARGINS m{ 0, 0, 1, 0 };
    DwmExtendFrameIntoClientArea(w, &m);
}void ChromeButton(Painter& p, D2D1_RECT_F r, Chrome kind, float hover, float press) {
    const float rad = (r.bottom - r.top) / 2;
    D2D1_COLOR_F fill = Hex(0xFFFFFF, 0.03f + 0.07f * hover);
    if (kind == Chrome::Close) fill = Mix(fill, Hex(kBad, 0.85f), hover);
    if (press > 0) fill = Mix(fill, Hex(0x000000, 0.4f), press * 0.5f);
    p.Fill(r, rad, fill);
    p.Stroke(r, rad, Hex(Edge(), 0.9f - 0.5f * hover));
    const D2D1_POINT_2F c{ (r.left + r.right) / 2, (r.top + r.bottom) / 2 };
    const D2D1_COLOR_F ink = Mix(Hex(kSub), Hex(0xFFFFFF), hover);
    if (kind == Chrome::Minimize) {
        p.Line({ c.x - 4.5f, c.y + 0.5f }, { c.x + 4.5f, c.y + 0.5f }, ink, 1.3f);
    } else {
        p.Line({ c.x - 3.6f, c.y - 3.6f }, { c.x + 3.6f, c.y + 3.6f }, ink, 1.3f);
        p.Line({ c.x - 3.6f, c.y + 3.6f }, { c.x + 3.6f, c.y - 3.6f }, ink, 1.3f);
    }
}

bool SavePng(const wchar_t* path, int w, int h, const void* pbgra) {
    ComPtr<IWICImagingFactory> f;
    ComPtr<IWICBitmap> bmp;
    ComPtr<IWICStream> st;
    ComPtr<IWICBitmapEncoder> enc;
    ComPtr<IWICBitmapFrameEncode> fr;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f)))) return false;
    if (FAILED(f->CreateBitmapFromMemory(w, h, GUID_WICPixelFormat32bppPBGRA, w * 4, w * h * 4, (BYTE*)pbgra, &bmp))) return false;
    if (FAILED(f->CreateStream(&st)) || FAILED(st->InitializeFromFilename(path, GENERIC_WRITE))) return false;
    if (FAILED(f->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) || FAILED(enc->Initialize(st.Get(), WICBitmapEncoderNoCache))) return false;
    if (FAILED(enc->CreateNewFrame(&fr, nullptr)) || FAILED(fr->Initialize(nullptr))) return false;
    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    fr->SetSize(w, h);
    fr->SetPixelFormat(&fmt);
    if (FAILED(fr->WriteSource(bmp.Get(), nullptr)) || FAILED(fr->Commit())) return false;
    return SUCCEEDED(enc->Commit());
}

}  // namespace ui
