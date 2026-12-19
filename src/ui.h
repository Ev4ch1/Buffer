// Shared "TON 618 Event-Horizon" toolkit for the on-demand windows (Control Hub, Quick Trim, save popup):
// Direct2D + DirectWrite drawing helpers, an event-driven animation clock, the cached backdrop (pitch black
// with a faint spacetime gravity-well grid) and borderless DWM chrome. Every object here belongs to one
// window and is released with it.
#pragma once
#include "replay.h"
#include <d2d1.h>
#include <dwrite.h>

namespace ui {

// ---- palette: pitch-black base, dark-matter cards with 1 px edges, crisp high-contrast text.
// Singularity Mono (theme "mono") swaps the base, cards and edges for pure black and neutral greys.
constexpr uint32_t kText = 0xEDEFF5, kSub = 0x8B92A6, kMuted = 0x596074;
constexpr uint32_t kGood = 0x34D399, kWarn = 0xFBBF24, kBad = 0xF43F5E;
void SetMono(bool mono);                 // process-wide (config theme == "mono")
bool Mono();
uint32_t Base();                         // #07080C   (mono #000000)
uint32_t Card();                         // #10121A   (mono #0B0B0D)
uint32_t CardHi();                       // hovered card
uint32_t Edge();                         // #1F2433   (mono #26262B)
uint32_t TrackC();                       // meter / timeline track

D2D1_COLOR_F Hex(uint32_t rgb, float a = 1.0f);
D2D1_COLOR_F Ref(COLORREF c, float a = 1.0f);
D2D1_COLOR_F Mix(D2D1_COLOR_F a, D2D1_COLOR_F b, float t);
D2D1_COLOR_F Alpha(D2D1_COLOR_F c, float a);
D2D1_COLOR_F OnColor(D2D1_COLOR_F c);              // dark or white text, whichever reads on c
inline D2D1_RECT_F Inflate(D2D1_RECT_F r, float d) { return { r.left - d, r.top - d, r.right + d, r.bottom + d }; }
inline bool Inside(D2D1_RECT_F r, D2D1_POINT_2F p) { return p.x >= r.left && p.x < r.right && p.y >= r.top && p.y < r.bottom; }
RECT ToPx(D2D1_RECT_F r, UINT dpi);
double Now();                                       // seconds (QueryPerformanceCounter)

// ---- animation: a value eases to its target (cubic ease-out); the Animator runs a timer only while
// something is moving (or while a window asks for a continuous effect), then kills it.
struct AnimFloat {
    float cur = 0, from = 0, to = 0;
    double t0 = 0, dur = 0.18;
    void Snap(float v) { cur = from = to = v; }
    bool Set(float target, double seconds = 0.18);
    bool Moving() const { return cur != to; }
    void Tick(double now);
};
class Animator {
public:
    void Attach(HWND w, UINT_PTR id) { w_ = w; id_ = id; }
    void Track(AnimFloat* a) { list_.push_back(a); }
    void Kick();                         // call after Set(): starts the timer if it isn't running
    void SetContinuous(bool on, UINT ms = 50);   // e.g. the recording halo (~20 fps), only while its window is open
    bool OnTimer(UINT_PTR id);           // ticks everything; true if the id was ours
    void Stop();
    bool Running() const { return running_; }
private:
    void Arm(UINT ms);
    HWND w_ = nullptr;
    UINT_PTR id_ = 0;
    UINT period_ = 0, contMs_ = 50;
    bool running_ = false, continuous_ = false;
    std::vector<AnimFloat*> list_;
};
UINT FramePeriodMs();                    // the display's refresh period (DWM), clamped to 8..33 ms

// ---- per-window Direct2D / DirectWrite
struct Gfx {
    ComPtr<ID2D1Factory> d2d;
    ComPtr<IDWriteFactory> dw;
    std::wstring text, display, mono;    // Segoe UI Variable Text/Display (else Segoe UI), Cascadia Mono (else Consolas)
    bool Init();
    void Reset() { dw.Reset(); d2d.Reset(); }
    ComPtr<IDWriteTextFormat> Format(const std::wstring& family, float size, DWRITE_FONT_WEIGHT weight,
                                     DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING);
    float Width(IDWriteTextFormat* f, const std::wstring& s);
    // Single line, vertically centred in r, ellipsis when it doesn't fit. tabular = fixed-width digits.
    void Text(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* b, IDWriteTextFormat* f, const std::wstring& s,
              D2D1_RECT_F r, D2D1_COLOR_F c, bool tabular = false);
};

struct Painter {
    ID2D1RenderTarget* rt;
    ID2D1Factory* f;
    ID2D1SolidColorBrush* b;
    ID2D1SolidColorBrush* Brush(D2D1_COLOR_F c) { b->SetColor(c); return b; }
    void Fill(D2D1_RECT_F r, float rad, D2D1_COLOR_F c);
    void Stroke(D2D1_RECT_F r, float rad, D2D1_COLOR_F c, float w = 1.0f);
    void FillV(D2D1_RECT_F r, float rad, D2D1_COLOR_F top, D2D1_COLOR_F bottom);
    void StrokeV(D2D1_RECT_F r, float rad, D2D1_COLOR_F top, D2D1_COLOR_F bottom, float w = 1.0f);
    void Circle(D2D1_POINT_2F c, float r, D2D1_COLOR_F col);
    void Ring(D2D1_POINT_2F c, float r, D2D1_COLOR_F col, float w = 1.0f);
    void Line(D2D1_POINT_2F a, D2D1_POINT_2F b, D2D1_COLOR_F c, float w = 1.0f);
    // Dark-matter card: #10121A with a crisp 1 px #1F2433 edge (accent-tinted on hover).
    void Glass(D2D1_RECT_F r, float rad, float hover = 0, float press = 0, D2D1_COLOR_F accent = { 0, 0, 0, 0 });
    // Soft glow from a few stacked translucent shapes (no blur effect: cheap on integrated GPUs).
    void Glow(D2D1_RECT_F r, float rad, D2D1_COLOR_F c, float strength, float spread);
};

// Backdrop: pitch black, a faint cool light from the top-left, and an ultra-subtle (~7 % alpha) warped
// spacetime grid dipping into a gravity well centred at (wellX, wellY) dip. Rendered once into a bitmap
// (rebuilt on resize / DPI / device change only), so it costs nothing per frame.
// glow > 0 adds a very low-alpha TON 618 blue halo around the well and along the bottom edge.
void Backdrop(ID2D1RenderTarget* rt, ID2D1Factory* f, float w, float h, float wellX, float wellY, float wellScale, float glow = 0);
ComPtr<ID2D1Bitmap> CacheBackdrop(ID2D1RenderTarget* rt, ID2D1Factory* f, float w, float h, float wellX, float wellY, float wellScale, float glow = 0);
// The same grid + glow in dark ink on a transparent bitmap, for the Light theme (drawn over the light base).
ComPtr<ID2D1Bitmap> CacheLightGrid(ID2D1RenderTarget* rt, float w, float h, float wellX, float wellY, float wellScale);
// The logo (TON 618 in `accent`, or the custom icon) as a premultiplied bitmap, px x px. phase turns the disk.
ComPtr<ID2D1Bitmap> LogoBitmap(ID2D1RenderTarget* rt, const std::wstring& customIcon, int px, COLORREF accent, float phase = 0.0f);
// The logo centred at c, size dip wide, with a soft accent halo behind it (glow 0..1).
void DrawLogo(Painter& p, ID2D1Bitmap* logo, D2D1_POINT_2F c, float size, D2D1_COLOR_F accent, float glow = 0.5f, float scale = 1.0f);
// Keycap badges for a hotkey ("Alt+F10" -> [Alt] [F10]) starting at (x, y), h dip tall. Returns the width used.
float Keycaps(Gfx& g, Painter& p, IDWriteTextFormat* f, const std::wstring& hotkey, float x, float y, float h,
              D2D1_COLOR_F ink, D2D1_COLOR_F fill, D2D1_COLOR_F edge, bool measureOnly = false);

// ---- themed palette for the Control Hub and the Clip Gallery: Dark, Light or Mono, and any blend of two
// (theme changes cross-fade by mixing the old and new palettes over ~180 ms).
struct Pal {
    D2D1_COLOR_F base, card, cardHi, edge, track, text, sub, muted;
    D2D1_COLOR_F wash;     // hover / press overlay ink: white on the dark themes, black on Light
    float light;           // 0 dark / mono, 1 light (blends during a fade)
};
int ThemeIndex(const Config& c);         // 0 dark, 1 light, 2 mono
Pal Palette(int theme);
Pal MixPal(const Pal& a, const Pal& b, float t);
struct ThemeFade {                       // owner calls Set() on a theme change and Now() while drawing
    Pal from{}, to{};
    int theme = -1;
    double t0 = -1, dur = 0.18;
    bool Set(int theme, bool animate);   // true if the theme changed
    bool Moving() const;
    Pal Now() const;
};

// ---- borderless chrome
void ApplyChrome(HWND w);                // dark mode, rounded corners, 1 px edge border, DWM shadow
void ApplyChrome(HWND w, const Pal& p);  // the same in a palette's colours (light frame for Light)
enum class Chrome { Minimize, Close };
void ChromeButton(Painter& p, D2D1_RECT_F r, Chrome kind, float hover, float press);

bool SavePng(const wchar_t* path, int w, int h, const void* pbgra);   // test dumps (premultiplied BGRA)

}  // namespace ui
