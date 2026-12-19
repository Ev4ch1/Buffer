// On-demand native Settings window: a left sidebar with four pages (General & Hotkeys, Video & Audio, Webcam &
// Appearance, Sharing & AI), secondary options folded away under "Advanced" / "AI Outputs". Custom-drawn in
// the Dark / Light / Mono theme and the accent colour; a change cross-fades (an opaque child window blends a
// snapshot of the old look into the new one: no layered window, no per-pixel alpha). Created from the tray
// menu, mini pad or Gallery and destroyed (fonts, brushes, GDI+, icons and all) when closed.
#include "replay.h"
#include <commctrl.h>
#include <commdlg.h>
#include <dwmapi.h>
#include <uxtheme.h>
#include <shellapi.h>
#include <objidl.h>
#include <gdiplus.h>
#include <algorithm>
#include <cstdio>
#include <iterator>
#include <map>
#include <thread>
#include <memory>
namespace ui { bool SavePng(const wchar_t* path, int w, int h, const void* pbgra); }
#pragma comment(linker, "/manifestdependency:\"type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

namespace {
namespace G = Gdiplus;

enum {
    IDC_RES = 200, IDC_FPS, IDC_BITRATE, IDC_GAMES,
    IDC_SYS, IDC_SYSVOL, IDC_MIC, IDC_MICVOL,
    IDC_CAM, IDC_CORNER, IDC_CAMSIZE, IDC_BORDER, IDC_ROUNDED,
    IDC_CUSTOMCOLOR, IDC_OPENAFTER, IDC_OPENFOLDER,
    IDC_AUTOTUNE, IDC_ICONPICK, IDC_ICONRESET, IDC_SEPAUDIO,
    IDC_RECHOTKEY = 240, IDC_HOTKEY, IDC_SHORTHOTKEY, IDC_CLIP3HOTKEY,   // Record, Clip 1..3
    IDC_CLIP1SEC = 250, IDC_CLIP2SEC, IDC_CLIP3SEC,
    IDC_SWATCH0 = 300,   // .. +kSwatches-1
    IDC_THEME0 = 340,    // Dark, Light, Mono
    IDC_AIENABLE = 360, IDC_AIPROVIDER, IDC_AIMODE, IDC_AIPROMPT, IDC_AIKEY, IDC_AIFORGET, IDC_AIPACK, IDC_AICHAPTERS, IDC_AITEST, IDC_AIDEPS,
    IDC_AIEXTRAS, IDC_ADVAUDIO, IDC_AIMODEL,
    IDC_INSTALL = 380, IDC_UNINSTALL,
    IDC_SHARETARGET = 390, IDC_WEBHOOK, IDC_WEBHOOKCLEAR,
    IDC_OUTDEV = 400, IDC_MICDEV, IDC_MONOMIC, IDC_BYGAME, IDC_STOPONEXIT,
    IDC_GALLERY = 410,
    IDC_NAV0 = 420,      // .. +kPages-1
};
constexpr int kPages = 4;
const wchar_t* const kPageNames[kPages] = { L"General & Hotkeys", L"Video & Audio", L"Webcam & Appearance", L"Sharing & AI" };
const wchar_t* const kPageGlyphs[kPages] = { L"\xE713", L"\xE714", L"\xE722", L"\xE72D" };
enum { kFoldAi = 1, kFoldAudio = 2, kFolds = 3 };

constexpr UINT_PTR kFadeTimer = 8, kCamTimer = 9;
constexpr UINT WM_AITESTED = WM_APP + 50;   // lParam: AiTestResult* from the test thread
const wchar_t* const kProviders[3] = { L"openrouter", L"gemini", L"ollama" };
const wchar_t* const kProviderLabels[3] = { L"OpenRouter", L"Google Gemini (Free Tier)", L"Local Ollama (Offline / No Key)" };
constexpr int kNumPresets = 5;
const wchar_t* const kModes[kNumPresets] = { L"general", L"youtube", L"geometry_dash", L"bug_report", L"custom" };
const wchar_t* const kModeLabels[kNumPresets] = { L"General Gaming (Any Game)", L"YouTube / Shorts Creator Mode", L"Geometry Dash (Level & % Tracking)",
                                                  L"Bug Report / Tutorial Notes", L"Custom Prompt" };
const wchar_t* const kShareTargets[3] = { L"litterbox", L"catbox", L"webhook" };
const wchar_t* const kShareLabels[3] = { L"Temporary link: 72 h, up to 1 GB", L"Long-term link: up to 200 MB", L"My Discord webhook" };
int IndexOf(const wchar_t* const* list, const std::wstring& v, int n = 3) { for (int i = 0; i < n; i++) if (v == list[i]) return i; return 0; }
// Quasar Cyan (default), Accretion Gold, Quasar Violet, then a few classics.
const uint32_t kSwatches[] = { 0x38BDF8, 0xF59E0B, 0xA855F7, 0x34D399, 0xFF4F1F, 0x2979FF, 0xFF4081 };
constexpr uint32_t kMonoAccent = 0xE2E8F0;   // Singularity Mono: silver accretion glow
const wchar_t* const kThemeNames[3] = { L"dark", L"light", L"mono" };
const wchar_t* const kThemeLabels[3] = { L"Dark", L"Light", L"Mono" };
constexpr int kNumSwatches = (int)std::size(kSwatches);

const wchar_t* const kFooterNote = L"Resolution, FPS and bitrate changes restart capture and clear the buffer. Everything else applies when you press Save.";
const int kHeights[] = { 0, 1440, 1080, 900, 720, 540, 480, 360 };
const int kFps[] = { 24, 30, 48, 60 };
const wchar_t* const kCornerLabels[4] = { L"Top left", L"Top right", L"Bottom left", L"Bottom right" };

// ---- layout (dip). Sidebar 0..200, pages in 216..884, footer at the bottom.
constexpr int kClientW = 900, kClientH = 640, kSideW = 204;
constexpr int kX0 = 216, kX1 = 884, kColA = 216, kColB = 558, kColW = 326;
constexpr RECT kPreview{ 232, 84, 552, 264 };          // Webcam: the 16:9 screen mock
constexpr RECT kPreviewCaption{ 232, 270, 560, 288 };
constexpr int kAppearIconX = 300, kAppearIconY = 438;   // Appearance > Icon preview (28 x 28)

struct Theme { COLORREF bg, card, border, text, sub, track, ctrl, ctrlBorder; };
// TON 618 Event-Horizon: pitch-black base, dark-matter cards, 1 px #1F2433 edges, crisp text.
const Theme kDark  = { RGB(0x07, 0x08, 0x0C), RGB(0x10, 0x12, 0x1A), RGB(0x1F, 0x24, 0x33), RGB(0xED, 0xEF, 0xF5), RGB(0x8B, 0x92, 0xA6), RGB(0x1F, 0x24, 0x33), RGB(0x0B, 0x0D, 0x13), RGB(0x2A, 0x30, 0x42) };
const Theme kMono  = { RGB(0x00, 0x00, 0x00), RGB(0x0B, 0x0B, 0x0D), RGB(0x26, 0x26, 0x2B), RGB(0xF2, 0xF2, 0xF4), RGB(0x8E, 0x8E, 0x95), RGB(0x26, 0x26, 0x2B), RGB(0x05, 0x05, 0x06), RGB(0x33, 0x33, 0x38) };
const Theme kLight = { RGB(0xE9, 0xE7, 0xE1), RGB(0xF5, 0xF4, 0xF0), RGB(0xB9, 0xB5, 0xAB), RGB(0x1C, 0x1C, 0x1A), RGB(0x58, 0x56, 0x50), RGB(0xB9, 0xB5, 0xAB), RGB(0xFC, 0xFB, 0xF8), RGB(0xA0, 0x9C, 0x92) };   // Braun white
const Theme& ThemeFor(const Config& c) { return c.theme == L"mono" ? kMono : c.dark_mode ? kDark : kLight; }

enum Role { Text, Sub, Header, Value };
struct Item { HWND h; RECT dip; int page; int fold; };            // page -1: always (sidebar, footer)
struct Label { RECT dip; std::wstring text; int role; int valueOf; int page; int fold; };
struct Card { RECT dip; std::wstring title; int page; int fold; int bottomOpen; };   // fold: grows to bottomOpen when that fold is open

struct State {
    Config cfg;            // working copy; theme changes preview live
    bool camRunning = false;   // the saved config has the webcam on (so the camera is running now)
    void (*onSave)(const Config&) = nullptr;
    void (*onClosed)() = nullptr;
    void (*onLook)(const Config&) = nullptr;
    std::vector<Item> items;
    std::vector<Label> labels;
    std::vector<Card> cards;
    std::map<int, bool> toggles;
    std::wstring recHotkey, hotkey, shortHotkey, clip3Hotkey;   // what the hotkey boxes show
    std::vector<std::wstring> outIds, micIds;          // device combo entries ("" = Windows default)
    bool webhookCleared = false;
    bool hotkeyCapturing = false;
    int page = 0, buildPage = -1, buildFold = 0;      // buildPage / buildFold: what Build() is adding to
    bool foldOpen[kFolds] = {};
    std::vector<int> resValues, fpsValues;
    std::wstring folder;
    UINT dpi = 96;
    HFONT font = nullptr, fontBold = nullptr, fontSmall = nullptr, fontIcon = nullptr, fontMono = nullptr, fontTitle = nullptr;
    Theme th = kDark;                      // the theme being drawn
    COLORREF acc = RGB(0x38, 0xBD, 0xF8);  // accent
    HBRUSH cardBrush = nullptr, ctrlBrush = nullptr, oldCard = nullptr, oldCtrl = nullptr;
    // cross-fade: an opaque child over the client area showing old-look-over-new-look, blended per frame
    HWND fadeOverlay = nullptr;
    HBITMAP fadeOld = nullptr, fadeNew = nullptr;
    BYTE fadeAlpha = 0;
    Theme fadeFrom{}, fadeTo{};
    ULONGLONG fadeT0 = 0;
    ULONG_PTR gdip = 0;
    HICON iconSmall = nullptr, iconBig = nullptr, iconPreview = nullptr;
    size_t footerLabel = 0;                 // index into labels: the footer note (auto-tune result goes here)
    size_t aiStatusLabel = 0, aiKeyLabel = 0, installLabel = 0;
    bool aiKeyCleared = false, aiTesting = false, needPython = false, needFfmpeg = false;
    std::vector<uint32_t> camPx;            // newest webcam thumbnail (BGRA) for the preview
    int camW = 0, camH = 0;
    bool camLive = false;
    HBITMAP ambient = nullptr;              // cached background: fills, sidebar, spacetime grid, TON 618 glow
    std::wstring ambientKey;
};

int S(int v, UINT dpi) { return MulDiv(v, (int)dpi, 96); }
RECT Px(const RECT& r, UINT dpi) { return { S(r.left, dpi), S(r.top, dpi), S(r.right, dpi), S(r.bottom, dpi) }; }
G::Color GC(COLORREF c, BYTE a = 255) { return G::Color(a, GetRValue(c), GetGValue(c), GetBValue(c)); }
COLORREF Mix(COLORREF a, COLORREF b, float t) {
    return RGB((int)(GetRValue(a) + (GetRValue(b) - GetRValue(a)) * t + 0.5f), (int)(GetGValue(a) + (GetGValue(b) - GetGValue(a)) * t + 0.5f),
               (int)(GetBValue(a) + (GetBValue(b) - GetBValue(a)) * t + 0.5f));
}
Theme MixTheme(const Theme& a, const Theme& b, float t) {
    return { Mix(a.bg, b.bg, t), Mix(a.card, b.card, t), Mix(a.border, b.border, t), Mix(a.text, b.text, t),
             Mix(a.sub, b.sub, t), Mix(a.track, b.track, t), Mix(a.ctrl, b.ctrl, t), Mix(a.ctrlBorder, b.ctrlBorder, t) };
}
COLORREF OnAccent(COLORREF a) {  // readable text on an accent fill
    return (GetRValue(a) * 299 + GetGValue(a) * 587 + GetBValue(a) * 114) / 1000 > 140 ? RGB(12, 16, 20) : RGB(255, 255, 255);
}
State* St(HWND w) { return (State*)GetWindowLongPtrW(w, GWLP_USERDATA); }
COLORREF Accent(State* st) { return st->acc; }
COLORREF SideBg(const Theme& t) { return Mix(t.bg, t.card, 0.55f); }
// A disabled control's accent: faded towards the card, less so on Light, where a pale tint would wash out.
COLORREF DisabledAccent(COLORREF acc, const Theme& t) { return Mix(acc, t.card, GetRValue(t.bg) > 128 ? 0.4f : 0.6f); }

void RoundRectPath(G::GraphicsPath& p, G::RectF r, float rad) {
    rad = std::min(rad, std::min(r.Width, r.Height) / 2);
    if (rad <= 0.5f) { p.AddRectangle(r); return; }
    float d = rad * 2;
    p.AddArc(r.X, r.Y, d, d, 180, 90);
    p.AddArc(r.X + r.Width - d, r.Y, d, d, 270, 90);
    p.AddArc(r.X + r.Width - d, r.Y + r.Height - d, d, d, 0, 90);
    p.AddArc(r.X, r.Y + r.Height - d, d, d, 90, 90);
    p.CloseFigure();
}
void FillRound(G::Graphics& g, G::RectF r, float rad, COLORREF c, BYTE a = 255) {
    G::GraphicsPath p; RoundRectPath(p, r, rad);
    G::SolidBrush b(GC(c, a)); g.FillPath(&b, &p);
}
void StrokeRound(G::Graphics& g, G::RectF r, float rad, COLORREF c, float width) {
    G::GraphicsPath p; RoundRectPath(p, r, rad);
    G::Pen pen(GC(c), width); g.DrawPath(&pen, &p);
}
void DrawText_(HDC dc, HFONT f, COLORREF c, const std::wstring& s, RECT r, UINT fmt) {
    HGDIOBJ old = SelectObject(dc, f);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, c);
    DrawTextW(dc, s.c_str(), (int)s.size(), &r, fmt | DT_NOPREFIX);
    SelectObject(dc, old);
}
// Off-screen buffers are 32-bit DIB sections: GDI+ draws into those directly, several times faster than into a
// device-dependent bitmap (which it has to read back for every anti-aliased shape).
HBITMAP Dib(int w, int h) {
    BITMAPINFO bi{};
    bi.bmiHeader = { sizeof(BITMAPINFOHEADER), std::max(1, w), -std::max(1, h), 1, 32, BI_RGB };
    void* bits = nullptr;
    return CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
}
bool KeyboardCues(HWND h) { return !(SendMessageW(h, WM_QUERYUISTATE, 0, 0) & UISF_HIDEFOCUS); }
bool FoldVisible(State* st, int fold) { return fold == 0 || st->foldOpen[fold]; }
bool OnPage(State* st, int page, int fold) { return (page < 0 || page == st->page) && FoldVisible(st, fold); }
RECT CardRect(State* st, const Card& c) { RECT r = c.dip; if (c.fold && st->foldOpen[c.fold]) r.bottom = c.bottomOpen; return r; }

// ---------------------------------------------------------------- slider (own control: no trackbar)
// Paints itself whole, double-buffered; while dragging, the thumb and fill follow the cursor exactly (the value
// still moves in steps), and on release the thumb glides to the step it settled on. It answers the trackbar
// messages Settings uses (TBM_SETRANGEMIN/MAX, TBM_SETPAGESIZE, TBM_SETPOS, TBM_GETPOS) and reports WM_HSCROLL.
struct SliderData {
    int lo = 0, hi = 100, pos = 0, page = 1;
    bool drag = false, hot = false, tracking = false;
    float dragX = 0, settleFrom = 0;
    ULONGLONG settle0 = 0;   // 0 = not settling
};
constexpr UINT_PTR kSettleTimer = 1;
constexpr double kSettleMs = 110;
float SliderMargin(HWND h) { return (float)MulDiv(11, (int)GetDpiForWindow(h), 96); }
float SliderXOf(HWND h, const SliderData* d, double pos) {
    RECT rc; GetClientRect(h, &rc);
    const float m = SliderMargin(h), span = std::max(1.0f, rc.right - 2 * m);
    return m + (d->hi > d->lo ? (float)((pos - d->lo) / (d->hi - d->lo)) : 0.0f) * span;
}
int SliderValueAt(HWND h, const SliderData* d, float x) {
    RECT rc; GetClientRect(h, &rc);
    const float m = SliderMargin(h), span = std::max(1.0f, rc.right - 2 * m);
    const float t = std::clamp((x - m) / span, 0.0f, 1.0f);
    return std::clamp(d->lo + (int)std::lround(t * (d->hi - d->lo)), d->lo, d->hi);
}
float SliderShownX(HWND h, const SliderData* d) {
    const float target = SliderXOf(h, d, d->pos);
    if (d->drag) return d->dragX;
    if (d->settle0) {
        const double t = std::min(1.0, (GetTickCount64() - d->settle0) / kSettleMs);
        const double e = 1 - (1 - t) * (1 - t) * (1 - t);   // ease-out
        return (float)(d->settleFrom + (target - d->settleFrom) * e);
    }
    return target;
}
void SliderSet(HWND h, SliderData* d, int v, int code) {
    v = std::clamp(v, d->lo, d->hi);
    const bool changed = v != d->pos;
    if (changed && !d->drag) {   // keyboard / wheel: glide from where the thumb is now
        d->settleFrom = SliderShownX(h, d);
        d->settle0 = GetTickCount64();
        SetTimer(h, kSettleTimer, 15, nullptr);
    }
    d->pos = v;
    InvalidateRect(h, nullptr, FALSE);
    if (changed || code == TB_ENDTRACK) SendMessageW(GetParent(h), WM_HSCROLL, MAKEWPARAM(code, d->pos), (LPARAM)h);
}
void PaintSlider(HWND h, SliderData* d, HDC dc) {
    State* st = St(GetParent(h));
    if (!st || !d) return;
    RECT rc; GetClientRect(h, &rc);
    HDC mem = CreateCompatibleDC(dc);
    HBITMAP bmp = Dib(rc.right, rc.bottom);
    HGDIOBJ ob = SelectObject(mem, bmp);
    const Theme& t = st->th;
    {
        G::Graphics g(mem);
        g.Clear(GC(t.card));
        g.SetSmoothingMode(G::SmoothingModeAntiAlias);
        g.SetPixelOffsetMode(G::PixelOffsetModeHalf);
        const bool enabled = IsWindowEnabled(h) != FALSE;
        const COLORREF acc = enabled ? Accent(st) : DisabledAccent(Accent(st), t);
        const float cy = rc.bottom / 2.0f, x0 = SliderMargin(h), x1 = SliderXOf(h, d, d->hi);
        const float tx = SliderShownX(h, d);
        const float th = (float)S(4, st->dpi);
        FillRound(g, G::RectF(x0, cy - th / 2, x1 - x0, th), th / 2, t.ctrl);
        StrokeRound(g, G::RectF(x0, cy - th / 2, x1 - x0, th), th / 2, t.track, 1.0f);
        if (tx > x0 + 0.5f) FillRound(g, G::RectF(x0, cy - th / 2, tx - x0, th), th / 2, acc);
        const float R = (float)S(9, st->dpi), r = (float)S(5, st->dpi);
        const float ir = d->drag ? r * 0.8f : d->hot && enabled ? r * 1.15f : r;
        G::SolidBrush outer(GC(t.ctrl)), inner(GC(acc));
        G::Pen ring(GC(d->drag || d->hot ? Mix(t.ctrlBorder, acc, 0.5f) : t.ctrlBorder), 1.0f);
        g.FillEllipse(&outer, tx - R, cy - R, 2 * R, 2 * R);
        g.DrawEllipse(&ring, tx - R, cy - R, 2 * R, 2 * R);
        g.FillEllipse(&inner, tx - ir, cy - ir, 2 * ir, 2 * ir);
        if (GetFocus() == h && KeyboardCues(h)) { G::Pen f(GC(t.text), 1.2f); g.DrawEllipse(&f, tx - R - 2, cy - R - 2, 2 * R + 4, 2 * R + 4); }
    }
    BitBlt(dc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
    SelectObject(mem, ob);
    DeleteObject(bmp);
    DeleteDC(mem);
}

LRESULT CALLBACK SliderProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    auto* d = (SliderData*)GetWindowLongPtrW(h, GWLP_USERDATA);
    switch (msg) {
        case WM_NCCREATE: SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)new SliderData()); break;
        case WM_NCDESTROY: KillTimer(h, kSettleTimer); delete d; SetWindowLongPtrW(h, GWLP_USERDATA, 0); break;
        case TBM_SETRANGEMIN: if (d) { d->lo = (int)lp; d->pos = std::max(d->pos, d->lo); if (wp) InvalidateRect(h, nullptr, FALSE); } return 0;
        case TBM_SETRANGEMAX: if (d) { d->hi = (int)lp; d->pos = std::min(d->pos, d->hi); if (wp) InvalidateRect(h, nullptr, FALSE); } return 0;
        case TBM_SETPAGESIZE: if (d) d->page = std::max(1, (int)lp); return 0;
        case TBM_GETPOS: return d ? d->pos : 0;
        case TBM_SETPOS:   // programmatic (auto-tune): no notification, glide there
            if (d) {
                const int v = std::clamp((int)lp, d->lo, d->hi);
                if (v != d->pos && IsWindowVisible(h)) { d->settleFrom = SliderShownX(h, d); d->settle0 = GetTickCount64(); SetTimer(h, kSettleTimer, 15, nullptr); }
                d->pos = v;
                InvalidateRect(h, nullptr, FALSE);
            }
            return 0;
        case WM_GETDLGCODE: return DLGC_WANTARROWS;
        case WM_ERASEBKGND: return 1;
        case WM_SETFOCUS: case WM_KILLFOCUS: case WM_ENABLE: case WM_UPDATEUISTATE:
            InvalidateRect(h, nullptr, FALSE);
            break;
        case WM_TIMER:
            if (wp == kSettleTimer && d) {
                if (!d->settle0 || GetTickCount64() - d->settle0 >= kSettleMs) { d->settle0 = 0; KillTimer(h, kSettleTimer); }
                InvalidateRect(h, nullptr, FALSE);
            }
            return 0;
        case WM_LBUTTONDOWN:
            if (!d) break;
            SetFocus(h);
            SetCapture(h);
            d->drag = true;
            d->settle0 = 0;
            d->dragX = std::clamp((float)(short)LOWORD(lp), SliderMargin(h), SliderXOf(h, d, d->hi));
            SliderSet(h, d, SliderValueAt(h, d, d->dragX), TB_THUMBTRACK);
            InvalidateRect(h, nullptr, FALSE);
            return 0;
        case WM_MOUSEMOVE:
            if (!d) break;
            if (!d->tracking) { TRACKMOUSEEVENT t{ sizeof t, TME_LEAVE, h, 0 }; TrackMouseEvent(&t); d->tracking = true; }
            if (!d->hot) { d->hot = true; InvalidateRect(h, nullptr, FALSE); }
            if (d->drag) {
                d->dragX = std::clamp((float)(short)LOWORD(lp), SliderMargin(h), SliderXOf(h, d, d->hi));
                SliderSet(h, d, SliderValueAt(h, d, d->dragX), TB_THUMBTRACK);
                InvalidateRect(h, nullptr, FALSE);
            }
            return 0;
        case WM_MOUSELEAVE: if (d) { d->tracking = false; d->hot = false; InvalidateRect(h, nullptr, FALSE); } return 0;
        case WM_LBUTTONUP: case WM_CAPTURECHANGED:
            if (d && d->drag) {
                d->drag = false;
                if (msg == WM_LBUTTONUP) ReleaseCapture();
                d->settleFrom = d->dragX;   // glide from the cursor to the step the value settled on
                d->settle0 = GetTickCount64();
                SetTimer(h, kSettleTimer, 15, nullptr);
                SliderSet(h, d, d->pos, TB_ENDTRACK);
            }
            return 0;
        case WM_KEYDOWN: {
            if (!d) break;
            int v = d->pos;
            switch (wp) {
                case VK_LEFT: case VK_DOWN: v--; break;
                case VK_RIGHT: case VK_UP: v++; break;
                case VK_PRIOR: v += d->page; break;
                case VK_NEXT: v -= d->page; break;
                case VK_HOME: v = d->lo; break;
                case VK_END: v = d->hi; break;
                default: return DefWindowProcW(h, msg, wp, lp);
            }
            SliderSet(h, d, v, TB_THUMBPOSITION);
            return 0;
        }
        case WM_MOUSEWHEEL:
            if (d && IsWindowEnabled(h)) SliderSet(h, d, d->pos + (GET_WHEEL_DELTA_WPARAM(wp) > 0 ? 1 : -1), TB_THUMBPOSITION);
            return 0;
        case WM_PRINTCLIENT: PaintSlider(h, d, (HDC)wp); return 0;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(h, &ps);
            PaintSlider(h, d, dc);
            EndPaint(h, &ps);
            return 0;
        }
    }
    return DefWindowProcW(h, msg, wp, lp);
}

// ---------------------------------------------------------------- building
HWND Add(HWND parent, State* st, const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h, int id) {
    // WS_CLIPSIBLINGS: the cross-fade overlay (a sibling on top) is never painted over by a control underneath.
    HWND c = CreateWindowExW(0, cls, text, WS_CHILD | WS_CLIPSIBLINGS | style, 0, 0, 0, 0, parent,
                             (HMENU)(INT_PTR)id, (HINSTANCE)GetWindowLongPtrW(parent, GWLP_HINSTANCE), nullptr);
    st->items.push_back({ c, { x, y, x + w, y + h }, st->buildPage, st->buildFold });
    return c;
}
void L(State* st, int x, int y, int w, const std::wstring& t, int role = Text, int valueOf = 0, int h = 20) {
    st->labels.push_back({ { x, y, x + w, y + h }, t, role, valueOf, st->buildPage, st->buildFold });
}
void C(State* st, int x0, int y0, int x1, int y1, const std::wstring& title, int bottomOpen = 0) {
    st->cards.push_back({ { x0, y0, x1, y1 }, title, st->buildPage, bottomOpen ? st->buildFold : 0, bottomOpen });
}
HWND Toggle(HWND p, State* st, int id, int x, int y, int w, const wchar_t* text, bool on) {
    st->toggles[id] = on;
    return Add(p, st, WC_BUTTONW, text, WS_TABSTOP | BS_OWNERDRAW, x, y, w, 24, id);
}
HWND Button(HWND p, State* st, int id, int x, int y, int w, int h, const wchar_t* text) {
    return Add(p, st, WC_BUTTONW, text, WS_TABSTOP | BS_OWNERDRAW, x, y, w, h, id);
}
HWND Slider(HWND p, State* st, int id, int x, int y, int w, int lo, int hi, int pos, int page) {
    HWND s = Add(p, st, L"BufferSlider", L"", WS_TABSTOP, x, y, w, 26, id);
    SendMessageW(s, TBM_SETRANGEMIN, FALSE, lo);
    SendMessageW(s, TBM_SETRANGEMAX, FALSE, hi);
    SendMessageW(s, TBM_SETPAGESIZE, 0, page);
    SendMessageW(s, TBM_SETPOS, TRUE, std::clamp(pos, lo, hi));
    return s;
}
HWND Combo(HWND p, State* st, int id, int x, int y, int w) {
    return Add(p, st, WC_COMBOBOXW, L"", WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST | CBS_OWNERDRAWFIXED | CBS_HASSTRINGS, x, y, w, 240, id);
}
HWND Seconds(HWND p, State* st, int id, int x, int y, int value) {   // clip length box: digits only, 5..600
    HWND e = Add(p, st, WC_EDITW, std::to_wstring(value).c_str(), WS_TABSTOP | ES_NUMBER | ES_CENTER, x, y, 40, 20, id);
    SendMessageW(e, EM_SETLIMITTEXT, 3, 0);
    return e;
}
int Pos(HWND w, int id) { return (int)SendDlgItemMessageW(w, id, TBM_GETPOS, 0, 0); }
bool On(State* st, int id) { return st->toggles[id]; }
bool IsEditBox(int id) {
    return id == IDC_AIPROMPT || id == IDC_AIMODEL || id == IDC_AIKEY || id == IDC_WEBHOOK || id == IDC_CLIP1SEC || id == IDC_CLIP2SEC || id == IDC_CLIP3SEC;
}

std::wstring ValueText(HWND w, int id) {
    wchar_t b[32];
    switch (id) {
        case IDC_BITRATE: swprintf_s(b, L"%d kbps", Pos(w, id) * 500); break;
        case IDC_BORDER:  if (Pos(w, id) == 0) wcscpy_s(b, L"None"); else swprintf_s(b, L"%d px", Pos(w, id)); break;
        default:          swprintf_s(b, L"%d%%", Pos(w, id)); break;
    }
    return b;
}

// ---------------------------------------------------------------- pages and folds
void ShowPage(HWND w, State* st, int page) {
    st->page = std::clamp(page, 0, kPages - 1);
    HWND focus = GetFocus();
    bool lostFocus = false;
    for (auto& it : st->items) {
        bool vis = OnPage(st, it.page, it.fold);
        const int id = GetDlgCtrlID(it.h);
        if (id == IDC_AIDEPS) vis = vis && (st->needPython || st->needFfmpeg);   // shown when Test Setup finds something missing
        if (!vis && it.h == focus) lostFocus = true;
        ShowWindow(it.h, vis ? SW_SHOWNA : SW_HIDE);
    }
    if (lostFocus) SetFocus(GetDlgItem(w, IDC_NAV0 + st->page));
    for (int i = 0; i < kPages; i++) InvalidateRect(GetDlgItem(w, IDC_NAV0 + i), nullptr, FALSE);
    InvalidateRect(w, nullptr, FALSE);
}
void SetFold(HWND w, State* st, int fold, bool open) {
    st->foldOpen[fold] = open;
    ShowPage(w, st, st->page);
}

// ---------------------------------------------------------------- theme (cross-fade without a layered window)
void SetCaptionColors(HWND w, const Theme& t) {
    COLORREF border = t.border, captionText = t.text, caption = t.bg;
    DwmSetWindowAttribute(w, 34 /*DWMWA_BORDER_COLOR*/, &border, sizeof border);
    DwmSetWindowAttribute(w, 36 /*DWMWA_TEXT_COLOR*/, &captionText, sizeof captionText);
    DwmSetWindowAttribute(w, 35 /*DWMWA_CAPTION_COLOR*/, &caption, sizeof caption);
}
void NewBrushes(State* st) {   // the previous pair is deleted on the next call, never while a child may still use it
    if (st->oldCard) DeleteObject(st->oldCard);
    if (st->oldCtrl) DeleteObject(st->oldCtrl);
    st->oldCard = st->cardBrush;
    st->oldCtrl = st->ctrlBrush;
    st->cardBrush = CreateSolidBrush(st->th.card);
    st->ctrlBrush = CreateSolidBrush(st->th.ctrl);
}
// The overlay: an opaque child window on top of every control. Each frame it shows the new look with the old
// look blended over it at a falling opacity (GdiAlphaBlend with a constant alpha: no per-pixel alpha, nothing of
// the desktop behind the window can show through). Only this window repaints during the fade.
LRESULT CALLBACK FadeOverlayProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_NCHITTEST: return HTTRANSPARENT;
        case WM_ERASEBKGND: return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(h, &ps);
            State* st = St(GetParent(h));
            if (st && st->fadeNew && st->fadeOld) {
                RECT rc; GetClientRect(h, &rc);
                HDC m = CreateCompatibleDC(dc);
                HDC frame = CreateCompatibleDC(dc);
                HBITMAP fb = Dib(rc.right, rc.bottom);
                HGDIOBJ of = SelectObject(frame, fb);
                HGDIOBJ o = SelectObject(m, st->fadeNew);
                BitBlt(frame, 0, 0, rc.right, rc.bottom, m, 0, 0, SRCCOPY);
                SelectObject(m, st->fadeOld);
                BLENDFUNCTION bf{ AC_SRC_OVER, 0, st->fadeAlpha, 0 };
                if (st->fadeAlpha) GdiAlphaBlend(frame, 0, 0, rc.right, rc.bottom, m, 0, 0, rc.right, rc.bottom, bf);
                BitBlt(dc, 0, 0, rc.right, rc.bottom, frame, 0, 0, SRCCOPY);
                SelectObject(m, o);
                SelectObject(frame, of);
                DeleteObject(fb);
                DeleteDC(frame);
                DeleteDC(m);
            }
            EndPaint(h, &ps);
            return 0;
        }
    }
    return DefWindowProcW(h, msg, wp, lp);
}
void EndFade(HWND w, State* st, bool repaint = true) {
    KillTimer(w, kFadeTimer);
    const bool had = st->fadeOverlay != nullptr;
    if (st->fadeOverlay) { if (IsWindow(st->fadeOverlay)) DestroyWindow(st->fadeOverlay); st->fadeOverlay = nullptr; }
    for (HBITMAP* b : { &st->fadeOld, &st->fadeNew }) if (*b) { DeleteObject(*b); *b = nullptr; }
    if (!IsWindow(w)) return;
    SetCaptionColors(w, st->th);
    if (had && repaint) {   // the real controls, already in the new look underneath, take over (looks identical)
        SetWindowLongPtrW(w, GWL_EXSTYLE, GetWindowLongPtrW(w, GWL_EXSTYLE) | WS_EX_COMPOSITED);
        RedrawWindow(w, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
    }
}
HBITMAP CaptureClient(HWND w, bool print) {   // print: render via WM_PRINT (the new look, before it is on screen)
    RECT rc; GetClientRect(w, &rc);
    HBITMAP b = Dib(rc.right, rc.bottom);
    HDC wdc = GetDC(w);
    HDC m = CreateCompatibleDC(wdc);
    HGDIOBJ o = SelectObject(m, b);
    if (print) {   // the window, then each visible control (bottom of the z-order first) printed at its own place
        SendMessageW(w, WM_PRINTCLIENT, (WPARAM)m, PRF_CLIENT);
        for (HWND c = GetWindow(GetWindow(w, GW_CHILD), GW_HWNDLAST); c; c = GetWindow(c, GW_HWNDPREV)) {
            if (!IsWindowVisible(c)) continue;
            RECT cr; GetWindowRect(c, &cr);
            MapWindowPoints(nullptr, w, (POINT*)&cr, 2);
            const int sdc = SaveDC(m);
            SetViewportOrgEx(m, cr.left, cr.top, nullptr);
            IntersectClipRect(m, 0, 0, cr.right - cr.left, cr.bottom - cr.top);
            SendMessageW(c, WM_PRINT, (WPARAM)m, PRF_CLIENT | PRF_NONCLIENT | PRF_ERASEBKGND | PRF_CHILDREN);
            RestoreDC(m, sdc);
        }
    }
    else BitBlt(m, 0, 0, rc.right, rc.bottom, wdc, 0, 0, SRCCOPY);
    SelectObject(m, o);
    DeleteDC(m);
    ReleaseDC(w, wdc);
    return b;
}

// The theme or accent in st->cfg changed (or the window is opening). The hub, Gallery and tray follow at once.
void ApplyTheme(HWND w, State* st, bool animate = true) {
    EndFade(w, st, false);   // a fade still running jumps to its end first
    const Theme target = ThemeFor(st->cfg);
    const COLORREF accT = AccentColorRef(st->cfg);
    const Theme from = st->th;
    animate = animate && IsWindowVisible(w) && !IsIconic(w) && (memcmp(&from, &target, sizeof target) || st->acc != accT);
    if (animate) st->fadeOld = CaptureClient(w, false);   // what is on screen now
    BOOL dark = st->cfg.dark_mode;
    DwmSetWindowAttribute(w, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof dark);
    for (auto& it : st->items) {
        wchar_t cls[32];
        GetClassNameW(it.h, cls, 32);
        if (!_wcsicmp(cls, WC_COMBOBOXW)) SetWindowTheme(it.h, dark ? L"DarkMode_CFD" : nullptr, nullptr);
    }
    for (HICON* i : { &st->iconSmall, &st->iconBig, &st->iconPreview }) if (*i) { DestroyIcon(*i); *i = nullptr; }
    st->iconSmall = LoadAppIconFrom(st->cfg.custom_icon, GetSystemMetricsForDpi(SM_CXSMICON, st->dpi), accT);   // the logo follows the swatch
    st->iconBig = LoadAppIconFrom(st->cfg.custom_icon, GetSystemMetricsForDpi(SM_CXICON, st->dpi), accT);
    st->iconPreview = LoadAppIconFrom(st->cfg.custom_icon, S(28, st->dpi), accT);
    SendMessageW(w, WM_SETICON, ICON_SMALL, (LPARAM)st->iconSmall);
    SendMessageW(w, WM_SETICON, ICON_BIG, (LPARAM)st->iconBig);
    if (st->onLook) st->onLook(st->cfg);
    st->th = target;
    st->acc = accT;
    NewBrushes(st);
    if (!animate) {
        SetCaptionColors(w, target);
        RedrawWindow(w, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
        return;
    }
    st->fadeNew = CaptureClient(w, true);   // the new look, rendered off screen
    RECT rc; GetClientRect(w, &rc);
#ifdef RB_TEST_INSTANCE
    {   // test hook: RB_FADE_DUMP=prefix writes the old and new frames of the cross-fade
        wchar_t pre[MAX_PATH];
        if (GetEnvironmentVariableW(L"RB_FADE_DUMP", pre, MAX_PATH)) {
            std::vector<uint32_t> px((size_t)rc.right * rc.bottom);
            BITMAPINFO bi{};
            bi.bmiHeader = { sizeof(BITMAPINFOHEADER), rc.right, -rc.bottom, 1, 32, BI_RGB };
            HDC sdc = GetDC(nullptr);
            int n = 0;
            for (HBITMAP b : { st->fadeOld, st->fadeNew }) {
                GetDIBits(sdc, b, 0, rc.bottom, px.data(), &bi, DIB_RGB_COLORS);
                for (auto& v : px) v |= 0xFF000000u;
                ui::SavePng((std::wstring(pre) + (n++ ? L"_new.png" : L"_old.png")).c_str(), rc.right, rc.bottom, px.data());
            }
            ReleaseDC(nullptr, sdc);
        }
    }
#endif
    // Plain painting while the overlay is up: with WS_EX_COMPOSITED every overlay frame would repaint the
    // whole window underneath it.
    SetWindowLongPtrW(w, GWL_EXSTYLE, GetWindowLongPtrW(w, GWL_EXSTYLE) & ~WS_EX_COMPOSITED);
    st->fadeAlpha = 255;
    st->fadeOverlay = CreateWindowExW(0, L"BufferFadeOverlay", L"", WS_CHILD | WS_CLIPSIBLINGS, 0, 0, rc.right, rc.bottom, w, nullptr,
                                      (HINSTANCE)GetWindowLongPtrW(w, GWLP_HINSTANCE), nullptr);
    if (!st->fadeOverlay) { EndFade(w, st); RedrawWindow(w, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN); return; }
    SetWindowPos(st->fadeOverlay, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW | SWP_NOACTIVATE);
    UpdateWindow(st->fadeOverlay);
    st->fadeFrom = from;
    st->fadeTo = target;
    SetCaptionColors(w, from);
    st->fadeT0 = GetTickCount64();
    SetTimer(w, kFadeTimer, 10, nullptr);
}
void FadeStep(HWND w, State* st) {
    const double t = std::min(1.0, (GetTickCount64() - st->fadeT0) / 180.0);
    const double e = t * t * (3 - 2 * t);   // smoothstep
    if (t >= 1) { EndFade(w, st); return; }
    st->fadeAlpha = (BYTE)(255 * (1 - e) + 0.5);
    if (st->fadeOverlay) { InvalidateRect(st->fadeOverlay, nullptr, FALSE); UpdateWindow(st->fadeOverlay); }
    SetCaptionColors(w, MixTheme(st->fadeFrom, st->fadeTo, (float)e));
}

void Layout(HWND wnd, State* st) {
    for (HFONT* f : { &st->font, &st->fontBold, &st->fontSmall, &st->fontIcon, &st->fontMono, &st->fontTitle }) if (*f) { DeleteObject(*f); *f = nullptr; }
    NONCLIENTMETRICSW ncm{ sizeof ncm };
    SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof ncm, &ncm, 0, st->dpi);
    LOGFONTW lf = ncm.lfMessageFont;
    st->font = CreateFontIndirectW(&lf);
    LOGFONTW b = lf; b.lfWeight = FW_SEMIBOLD; b.lfHeight = MulDiv(lf.lfHeight, 95, 100);   // engraved caps headings
    st->fontBold = CreateFontIndirectW(&b);
    LOGFONTW t = lf; t.lfWeight = FW_SEMIBOLD; t.lfHeight = MulDiv(lf.lfHeight, 135, 100);
    st->fontTitle = CreateFontIndirectW(&t);
    LOGFONTW s = lf; s.lfHeight = MulDiv(lf.lfHeight, 88, 100);
    st->fontSmall = CreateFontIndirectW(&s);
    LOGFONTW ic{}; ic.lfHeight = -S(14, st->dpi); ic.lfCharSet = DEFAULT_CHARSET; ic.lfQuality = CLEARTYPE_QUALITY;
    wcscpy_s(ic.lfFaceName, L"Segoe MDL2 Assets");
    st->fontIcon = CreateFontIndirectW(&ic);
    {   // tabular telemetry: Cascadia Mono (Windows 11), else Consolas
        LOGFONTW m{}; m.lfHeight = -S(12, st->dpi); m.lfCharSet = DEFAULT_CHARSET; m.lfQuality = CLEARTYPE_QUALITY;
        HDC sdc = GetDC(nullptr);
        bool found = false;
        LOGFONTW q{}; q.lfCharSet = DEFAULT_CHARSET; wcscpy_s(q.lfFaceName, L"Cascadia Mono");
        EnumFontFamiliesExW(sdc, &q, [](const LOGFONTW*, const TEXTMETRICW*, DWORD, LPARAM p) -> int { *(bool*)p = true; return 0; }, (LPARAM)&found, 0);
        ReleaseDC(nullptr, sdc);
        wcscpy_s(m.lfFaceName, found ? L"Cascadia Mono" : L"Consolas");
        st->fontMono = CreateFontIndirectW(&m);
    }
    for (auto& it : st->items) {
        SetWindowPos(it.h, nullptr, S(it.dip.left, st->dpi), S(it.dip.top, st->dpi),
                     S(it.dip.right - it.dip.left, st->dpi), S(it.dip.bottom - it.dip.top, st->dpi), SWP_NOZORDER | SWP_NOACTIVATE);
        const int id = GetDlgCtrlID(it.h);
        SendMessageW(it.h, WM_SETFONT, (WPARAM)(id >= IDC_CLIP1SEC && id <= IDC_CLIP3SEC ? st->fontMono : st->font), FALSE);
        wchar_t cls[32];
        GetClassNameW(it.h, cls, 32);
        if (!_wcsicmp(cls, WC_COMBOBOXW)) {
            SendMessageW(it.h, CB_SETITEMHEIGHT, (WPARAM)-1, S(22, st->dpi));
            SendMessageW(it.h, CB_SETITEMHEIGHT, 0, S(24, st->dpi));
        }
    }
    InvalidateRect(wnd, nullptr, TRUE);
}

// ---------------------------------------------------------------- hotkey box (custom, themable)
std::wstring* HotkeyValue(State* st, int id) {
    switch (id) {
        case IDC_RECHOTKEY: return &st->recHotkey;
        case IDC_SHORTHOTKEY: return &st->shortHotkey;
        case IDC_CLIP3HOTKEY: return &st->clip3Hotkey;
        default: return &st->hotkey;
    }
}
void PaintHotkeyBox(HWND h, State* st, std::wstring* value, HDC dc) {
    RECT rc; GetClientRect(h, &rc);
    HDC mem = CreateCompatibleDC(dc);
    HBITMAP bmp = Dib(rc.right, rc.bottom);
    HGDIOBJ ob = SelectObject(mem, bmp);
    const bool focus = GetFocus() == h;
    {
        G::Graphics g(mem);
        g.Clear(GC(st->th.card));
        g.SetSmoothingMode(G::SmoothingModeAntiAlias);
        G::RectF r(0.5f, 0.5f, rc.right - 1.0f, rc.bottom - 1.0f);
        float rad = (float)S(2, st->dpi);
        FillRound(g, r, rad, st->th.ctrl);
        StrokeRound(g, r, rad, focus ? Accent(st) : st->th.ctrlBorder, focus ? 1.6f : 1.0f);
    }
    RECT tr = rc; tr.left += S(10, st->dpi);
    std::wstring t = value->empty() ? L"None" : *value;
    for (size_t p = 0; (p = t.find(L'+', p)) != std::wstring::npos; p += 3) t.replace(p, 1, L" + ");
    DrawText_(mem, st->fontMono, value->empty() ? st->th.sub : st->th.text, t, tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    if (focus) {
        RECT hr = rc; hr.right -= S(8, st->dpi);
        DrawText_(mem, st->fontSmall, Accent(st), L"press keys\x2026", hr, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
    }
    BitBlt(dc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
    SelectObject(mem, ob);
    DeleteObject(bmp);
    DeleteDC(mem);
}
LRESULT CALLBACK HotkeyBoxProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    HWND parent = GetParent(h);
    State* st = parent ? St(parent) : nullptr;
    const int boxId = GetDlgCtrlID(h);
    std::wstring* value = st ? HotkeyValue(st, boxId) : nullptr;
    switch (msg) {
        case WM_GETDLGCODE: return DLGC_WANTALLKEYS;
        case WM_LBUTTONDOWN: SetFocus(h); return 0;
        case WM_SETFOCUS: case WM_KILLFOCUS:
            if (st) st->hotkeyCapturing = msg == WM_SETFOCUS;
            InvalidateRect(h, nullptr, FALSE);
            return 0;
        case WM_KEYUP: case WM_SYSKEYUP:
            if (wp != VK_SNAPSHOT) break;   // Windows sends PrintScreen only on release
            [[fallthrough]];
        case WM_KEYDOWN: case WM_SYSKEYDOWN: {
            if (!st) break;
            const UINT vk = (UINT)wp;
            if (vk == VK_PROCESSKEY || vk == VK_PACKET) return 0;   // IME / injected characters, not real keys
            const bool ctrl = GetKeyState(VK_CONTROL) < 0, alt = GetKeyState(VK_MENU) < 0, shift = GetKeyState(VK_SHIFT) < 0,
                       win = GetKeyState(VK_LWIN) < 0 || GetKeyState(VK_RWIN) < 0;
            if (vk == VK_TAB && !ctrl && !alt) { HWND n = GetNextDlgTabItem(parent, h, shift); if (n) SetFocus(n); return 0; }
            if (vk == VK_ESCAPE && !ctrl && !alt && !shift) { SetFocus(GetDlgItem(parent, IDCANCEL)); return 0; }
            if (vk == VK_F4 && alt) break;  // keep Alt+F4 working
            if (vk == VK_CONTROL || vk == VK_MENU || vk == VK_SHIFT || vk == VK_LWIN || vk == VK_RWIN ||
                vk == VK_LCONTROL || vk == VK_RCONTROL || vk == VK_LMENU || vk == VK_RMENU || vk == VK_LSHIFT || vk == VK_RSHIFT) return 0;
            UINT mods = (ctrl ? MOD_CONTROL : 0) | (alt ? MOD_ALT : 0) | (shift ? MOD_SHIFT : 0) | (win ? MOD_WIN : 0);
            std::wstring s = HotkeyToString(mods, vk);
            if (vk == VK_BACK && !mods) {   // optional keys: Backspace = none; Clip 1 can't be empty (Ctrl+Backspace etc. still bind)
                if (boxId != IDC_HOTKEY) { value->clear(); InvalidateRect(h, nullptr, FALSE); }
                else MessageBeep(MB_ICONWARNING);
                return 0;
            }
            if (!s.empty()) { *value = s; InvalidateRect(h, nullptr, FALSE); }
            else MessageBeep(MB_ICONWARNING);
            return 0;
        }
        case WM_SYSCHAR: case WM_CHAR: return 0;
        case WM_ERASEBKGND: return 1;
        case WM_PRINTCLIENT: if (st) PaintHotkeyBox(h, st, value, (HDC)wp); return 0;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(h, &ps);
            if (st) PaintHotkeyBox(h, st, value, dc);
            EndPaint(h, &ps);
            return 0;
        }
    }
    return DefWindowProcW(h, msg, wp, lp);
}

// ---------------------------------------------------------------- the pages
void Build(HWND w, State* st) {
    const Config& c = st->cfg;
    // ===== sidebar (every page)
    st->buildPage = -1;
    for (int i = 0; i < kPages; i++) Button(w, st, IDC_NAV0 + i, 8, 82 + i * 46, kSideW - 16, 40, kPageNames[i]);
    Button(w, st, IDC_GALLERY, 8, kClientH - 112, kSideW - 16, 34, L"Clip Gallery");
    // footer
    st->footerLabel = st->labels.size();
    L(st, kX0, 592, 470, kFooterNote, Sub, 0, 40);
    Button(w, st, IDOK, kX1 - 184, 596, 88, 32, L"Save");
    Button(w, st, IDCANCEL, kX1 - 88, 596, 88, 32, L"Cancel");

    // ===== General & Hotkeys
    st->buildPage = 0;
    C(st, kX0, 12, kX1, 262, L"Recording & clipping");
    L(st, 232, 58, 90, L"Record");
    st->recHotkey = c.record_hotkey;
    Add(w, st, L"BufferHotkeyBox", L"", WS_TABSTOP, 330, 52, 170, 28, IDC_RECHOTKEY);
    L(st, 516, 58, 90, L"start / stop", Sub);
    const struct { int box, secs; const wchar_t* name; int value; } keys[3] = {
        { IDC_HOTKEY, IDC_CLIP1SEC, L"Clip 1", c.buffer_seconds },
        { IDC_SHORTHOTKEY, IDC_CLIP2SEC, L"Clip 2", c.short_clip_seconds },
        { IDC_CLIP3HOTKEY, IDC_CLIP3SEC, L"Clip 3", c.clip3_seconds },
    };
    st->hotkey = c.hotkey;
    st->shortHotkey = c.short_clip_hotkey;
    st->clip3Hotkey = c.clip3_hotkey;
    for (int i = 0; i < 3; i++) {
        const int y = 90 + i * 38;
        L(st, 232, y + 6, 90, keys[i].name);
        Add(w, st, L"BufferHotkeyBox", L"", WS_TABSTOP, 330, y, 170, 28, keys[i].box);
        Seconds(w, st, keys[i].secs, 522, y + 4, keys[i].value);
        L(st, 568, y + 6, 30, L"sec", Sub);
    }
    Toggle(w, st, IDC_OPENAFTER, 616, 54, 256, L"Open in Quick Trim after saving", c.open_after_save);
    Toggle(w, st, IDC_BYGAME, 616, 92, 256, L"Save into a subfolder per game", c.organize_by_game);
    Toggle(w, st, IDC_STOPONEXIT, 616, 130, 256, L"Stop recording when the game closes", c.stop_recording_on_game_exit);
    L(st, 232, 208, 636, L"Each clip key saves its own last N seconds from one buffer (RAM holds the longest). "
                         L"Backspace clears Record, Clip 2 or Clip 3; two keys can't share a combination.", Sub, 0, 36);

    C(st, kX0, 274, kX1, 372, L"Clips");
    L(st, 232, 308, 636, L"Browse, play, trim, share or delete your clips in the Clip Gallery.", Sub, 0, 18);
    Button(w, st, IDC_OPENFOLDER, 406, 332, 130, 28, L"Open folder");
    Button(w, st, IDC_GALLERY + 1000, 232, 332, 166, 28, L"Open Clip Gallery");

    C(st, kX0, 384, kX1, 522, L"Install (optional)");
    st->installLabel = st->labels.size();
    L(st, 232, 418, 636, L"", Text, 0, 20);
    L(st, 232, 440, 636, L"Optional: copies Buffer to %LOCALAPPDATA%\\Buffer and adds a Start Menu shortcut "
                         L"(no admin required; portable mode still works).", Sub, 0, 34);
    Button(w, st, IDC_INSTALL, 232, 480, 180, 28, L"Install to Windows");
    Button(w, st, IDC_UNINSTALL, 420, 480, 150, 28, L"Uninstall");

    // ===== Video & Audio
    st->buildPage = 1;
    {
        const int x = kColA + 16;
        C(st, kColA, 12, kColA + kColW, 222, L"Video");
        Button(w, st, IDC_AUTOTUNE, kColA + kColW - 16 - 150, 18, 150, 22, L"Auto-Tune for My PC");
        L(st, x, 54, 80, L"Resolution");
        HWND res = Combo(w, st, IDC_RES, x + 90, 50, 210);
        L(st, x, 88, 80, L"FPS");
        HWND fps = Combo(w, st, IDC_FPS, x + 90, 84, 210);
        st->resValues.assign(std::begin(kHeights), std::end(kHeights));
        if (std::find(st->resValues.begin(), st->resValues.end(), c.output_height) == st->resValues.end()) st->resValues.push_back(c.output_height);
        for (int v : st->resValues) {
            wchar_t b[32];
            if (v == 0) wcscpy_s(b, L"Native"); else swprintf_s(b, L"%dp", v);
            int idx = (int)SendMessageW(res, CB_ADDSTRING, 0, (LPARAM)b);
            if (v == c.output_height) SendMessageW(res, CB_SETCURSEL, idx, 0);
        }
        st->fpsValues.assign(std::begin(kFps), std::end(kFps));
        if (std::find(st->fpsValues.begin(), st->fpsValues.end(), c.fps) == st->fpsValues.end()) st->fpsValues.push_back(c.fps);
        for (int v : st->fpsValues) {
            int idx = (int)SendMessageW(fps, CB_ADDSTRING, 0, (LPARAM)(std::to_wstring(v) + L" fps").c_str());
            if (v == c.fps) SendMessageW(fps, CB_SETCURSEL, idx, 0);
        }
        L(st, x, 124, 80, L"Bitrate");
        Slider(w, st, IDC_BITRATE, x + 76, 120, 130, 2, 40, (c.video_bitrate_kbps + 250) / 500, 2);
        L(st, x + 208, 124, 86, L"", Value, IDC_BITRATE);   // fits "20000 KBPS"
        Toggle(w, st, IDC_GAMES, x, 160, 294, L"Only record fullscreen games", c.only_record_games);
        L(st, x + 50, 186, 250, L"Pauses while browsing; near-zero CPU when idle", Sub, 0, 18);
    }
    {
        const int x = kColB + 16;
        st->buildFold = 0;
        C(st, kColB, 12, kColB + kColW, 226, L"Audio", 330);
        st->cards.back().fold = kFoldAudio;
        Toggle(w, st, IDC_SYS, x, 48, 146, L"Game / system", c.capture_system_audio);
        Slider(w, st, IDC_SYSVOL, x + 146, 47, 104, 0, 200, (int)(c.system_volume * 100 + 0.5), 10);
        L(st, x + 250, 51, 44, L"", Value, IDC_SYSVOL);
        L(st, x + 50, 82, 50, L"Device", Sub);
        HWND outDev = Combo(w, st, IDC_OUTDEV, x + 106, 78, 188);
        Toggle(w, st, IDC_MIC, x, 116, 146, L"Microphone", c.capture_microphone);
        Slider(w, st, IDC_MICVOL, x + 146, 115, 104, 0, 200, (int)(c.mic_volume * 100 + 0.5), 10);
        L(st, x + 250, 119, 44, L"", Value, IDC_MICVOL);
        L(st, x + 50, 150, 50, L"Device", Sub);
        HWND micDev = Combo(w, st, IDC_MICDEV, x + 106, 146, 188);
        auto fill = [](HWND combo, std::vector<std::wstring>& ids, bool capture, const std::wstring& saved) {
            ids.assign(1, L"");
            SendMessageW(combo, CB_ADDSTRING, 0, (LPARAM)L"Windows default (follows changes)");
            int sel = 0;
            for (auto& d : ListAudioDevices(capture)) {
                std::wstring name = d.name.substr(0, 120);
                const int idx = (int)SendMessageW(combo, CB_ADDSTRING, 0, (LPARAM)name.c_str());
                ids.push_back(d.id);
                if (d.id == saved) sel = idx;
            }
            if (!saved.empty() && !sel) {
                sel = (int)SendMessageW(combo, CB_ADDSTRING, 0, (LPARAM)L"Saved device (not connected: using default)");
                ids.push_back(saved);
            }
            SendMessageW(combo, CB_SETCURSEL, sel, 0);
        };
        fill(outDev, st->outIds, false, c.output_device);
        fill(micDev, st->micIds, true, c.mic_device);
        Button(w, st, IDC_ADVAUDIO, x - 4, 188, 302, 24, L"Advanced");
        st->buildFold = kFoldAudio;
        Toggle(w, st, IDC_MONOMIC, x, 222, 294, L"Mono mic (voice in both ears)", c.mono_mic);
        Toggle(w, st, IDC_SEPAUDIO, x, 254, 294, L"Separate game and mic tracks", c.separate_audio_tracks);
        L(st, x + 50, 280, 244, L"Track 1 = mix, 2 = game, 3 = mic", Sub, 0, 18);
        L(st, x + 50, 298, 244, L"Mono fixes a one-sided USB / XLR mic.", Sub, 0, 18);
        st->buildFold = 0;
    }

    // ===== Webcam & Appearance
    st->buildPage = 2;
    C(st, kX0, 12, kX1, 300, L"Webcam overlay");
    Toggle(w, st, IDC_CAM, 232, 46, 170, L"Show webcam", c.webcam_enabled);
    HWND corner = Combo(w, st, IDC_CORNER, 412, 45, 140);
    for (auto l : kCornerLabels) SendMessageW(corner, CB_ADDSTRING, 0, (LPARAM)l);
    SendMessageW(corner, CB_SETCURSEL, CornerIndex(c.webcam_corner), 0);
    // the live preview (painted) sits at kPreview; its controls to the right
    L(st, 586, 88, 120, L"Size");
    L(st, 790, 88, 76, L"", Value, IDC_CAMSIZE);
    Slider(w, st, IDC_CAMSIZE, 580, 106, 290, 10, 50, (int)(c.webcam_scale * 100 + 0.5), 5);
    L(st, 586, 144, 120, L"Border");
    L(st, 790, 144, 76, L"", Value, IDC_BORDER);
    Slider(w, st, IDC_BORDER, 580, 162, 290, 0, 8, c.webcam_border_width, 1);
    Toggle(w, st, IDC_ROUNDED, 586, 202, 200, L"Rounded corners", c.webcam_rounded);
    L(st, 586, 236, 282, L"The preview places the camera exactly as your clips will.", Sub, 0, 34);

    C(st, kX0, 312, kX1, 482, L"Appearance");
    L(st, 232, 350, 60, L"Theme");
    for (int i = 0; i < 3; i++) Button(w, st, IDC_THEME0 + i, 300 + i * 80, 346, 76, 26, kThemeLabels[i]);
    L(st, 232, 388, 60, L"Accent");
    for (int i = 0; i < kNumSwatches; i++) Button(w, st, IDC_SWATCH0 + i, 300 + i * 30, 384, 26, 26, L"");
    Button(w, st, IDC_CUSTOMCOLOR, 300 + kNumSwatches * 30 + 4, 384, 64, 26, L"Custom");
    L(st, 586, 388, 120, L"", Sub, -1, 18);   // hex of the current accent
    L(st, 232, 444, 60, L"Icon");             // preview drawn at (kAppearIconX, kAppearIconY), 28 x 28
    Button(w, st, IDC_ICONPICK, 340, 438, 124, 28, L"Custom icon\x2026");
    Button(w, st, IDC_ICONRESET, 472, 438, 84, 28, L"Default");

    // ===== Sharing & AI
    st->buildPage = 3;
    C(st, kX0, 12, kX1, 232, L"AI Integration (optional)");
    Toggle(w, st, IDC_AIENABLE, 232, 44, 320, L"Enable AI Integration", c.ai_enabled);
    L(st, 282, 68, 270, L"Off by default. While off, nothing leaves this PC.", Sub, 0, 18);
    L(st, 232, 100, 80, L"Provider");
    HWND prov = Combo(w, st, IDC_AIPROVIDER, 316, 96, 236);
    for (auto l : kProviderLabels) SendMessageW(prov, CB_ADDSTRING, 0, (LPARAM)l);
    SendMessageW(prov, CB_SETCURSEL, IndexOf(kProviders, c.ai_provider), 0);
    L(st, 232, 134, 80, L"API key");
    HWND key = Add(w, st, WC_EDITW, L"", WS_TABSTOP | ES_AUTOHSCROLL | ES_PASSWORD, 322, 133, 160, 20, IDC_AIKEY);
    SendMessageW(key, EM_SETLIMITTEXT, 512, 0);
    Button(w, st, IDC_AIFORGET, 490, 130, 62, 26, L"Clear");
    st->aiKeyLabel = st->labels.size();
    L(st, 316, 158, 240, L"", Sub, 0, 18);
    Button(w, st, IDC_AITEST, 232, 186, 150, 28, L"Test Setup");
    Button(w, st, IDC_AIDEPS, 390, 186, 162, 28, L"Install Python & FFmpeg");
    st->aiStatusLabel = st->labels.size();
    L(st, 580, 46, 288, L"Buffer itself never talks to an AI. When this is on, ai_worker.py names each new clip and marks its "
                        L"highlight, using the provider you pick. It needs Python 3 and ffmpeg: Test Setup checks both and your provider.",
      Sub, 0, 176);

    C(st, kX0, 244, kX1, 338, L"Sharing");
    L(st, 232, 280, 80, L"Link type");
    HWND share = Combo(w, st, IDC_SHARETARGET, 316, 276, 236);
    for (auto l : kShareLabels) SendMessageW(share, CB_ADDSTRING, 0, (LPARAM)l);
    SendMessageW(share, CB_SETCURSEL, IndexOf(kShareTargets, c.share_target), 0);
    L(st, 580, 280, 70, L"Webhook");
    HWND hook = Add(w, st, WC_EDITW, L"", WS_TABSTOP | ES_AUTOHSCROLL | ES_PASSWORD, 656, 279, 140, 20, IDC_WEBHOOK);
    SendMessageW(hook, EM_SETLIMITTEXT, 300, 0);
    Button(w, st, IDC_WEBHOOKCLEAR, 806, 276, 62, 26, L"Clear");
    L(st, 232, 310, 636, L"Used only by Share Full Quality (Link) in Quick Trim or the Clip Gallery, when you press it.", Sub, 0, 18);

    C(st, kX0, 350, kX1, 388, L"", 548);   // AI Outputs: a header that opens into the card
    st->cards.back().fold = kFoldAi;
    Button(w, st, IDC_AIEXTRAS, 224, 357, 652, 24, L"AI Outputs");
    st->buildFold = kFoldAi;
    L(st, 232, 402, 70, L"Naming");
    HWND mode = Combo(w, st, IDC_AIMODE, 316, 398, 236);
    for (auto l : kModeLabels) SendMessageW(mode, CB_ADDSTRING, 0, (LPARAM)l);
    SendMessageW(mode, CB_SETCURSEL, IndexOf(kModes, c.ai_preset, kNumPresets), 0);
    L(st, 232, 436, 70, L"Prompt");
    HWND prompt = Add(w, st, WC_EDITW, c.ai_custom_prompt.c_str(), WS_TABSTOP | ES_AUTOHSCROLL, 322, 435, 226, 20, IDC_AIPROMPT);
    SendMessageW(prompt, EM_SETCUEBANNER, TRUE, (LPARAM)L"e.g. name the boss and the attack that hit me");
    SendMessageW(prompt, EM_SETLIMITTEXT, 400, 0);
    L(st, 232, 470, 70, L"Model");
    HWND model = Add(w, st, WC_EDITW, c.ai_model.c_str(), WS_TABSTOP | ES_AUTOHSCROLL, 322, 469, 226, 20, IDC_AIMODEL);
    SendMessageW(model, EM_SETCUEBANNER, TRUE, (LPARAM)L"empty = recommended");
    SendMessageW(model, EM_SETLIMITTEXT, 120, 0);
    L(st, 232, 498, 330, L"Any model id from your provider that accepts images.", Sub, 0, 18);
    L(st, 232, 518, 330, L"Progress and results: the robot button in the Clip Gallery.", Sub, 0, 18);
    Toggle(w, st, IDC_AIPACK, 580, 398, 290, L"YouTube & Shorts upload pack", c.ai_generate_upload_pack);
    L(st, 630, 422, 240, L"3 titles, a description and tags in _youtube.txt", Sub, 0, 18);
    Toggle(w, st, IDC_AICHAPTERS, 580, 452, 290, L"Chapters for recordings", c.ai_chapters_on_recording);
    L(st, 630, 476, 240, L"YouTube timestamps in _chapters.txt (uses bookmarks)", Sub, 0, 34);
    st->buildFold = 0;
    st->buildPage = -1;
}

// The AI key box and the Install card describe the current state.
void UpdateAiTexts(HWND w, State* st) {
    const int prov = (int)SendDlgItemMessageW(w, IDC_AIPROVIDER, CB_GETCURSEL, 0, 0);
    const bool ollama = prov == 2;
    const bool saved = !st->cfg.ai_key_dpapi.empty() && !st->aiKeyCleared;
    SendDlgItemMessageW(w, IDC_AIKEY, EM_SETCUEBANNER, TRUE,
                        (LPARAM)(ollama ? L"not needed for Ollama" : saved ? L"saved \x2022\x2022\x2022\x2022 (type to replace)" : L"paste your API key"));
    st->labels[st->aiKeyLabel].text = ollama ? L"Ollama runs on this PC: no key, no cloud." : L"Encrypted with Windows DPAPI for your account.";
    const bool hookSaved = !st->cfg.share_webhook_dpapi.empty() && !st->webhookCleared;
    SendDlgItemMessageW(w, IDC_WEBHOOK, EM_SETCUEBANNER, TRUE,
                        (LPARAM)(hookSaved ? L"saved \x2022\x2022\x2022\x2022 (type to replace)" : L"discord.com/api/webhooks/\x2026"));
    std::wstring s;
    if (RunningFromInstallDir()) s = L"Installed: Start Menu shortcut, ready to use.";
    else if (InstalledCopyExists()) s = L"Running a portable copy (an installed one exists).";
    else s = L"Running portable, from this folder.";
    st->labels[st->installLabel].text = s;
    EnableWindow(GetDlgItem(w, IDC_INSTALL), !RunningFromInstallDir());
    InvalidateRect(w, nullptr, FALSE);
}

// Test Setup runs off the UI thread (it may wait on the network through ai_worker.py).
void StartAiTest(HWND w, State* st) {
    if (st->aiTesting) return;
    Config c = st->cfg;
    const int prov = (int)SendDlgItemMessageW(w, IDC_AIPROVIDER, CB_GETCURSEL, 0, 0);
    const int mode = (int)SendDlgItemMessageW(w, IDC_AIMODE, CB_GETCURSEL, 0, 0);
    c.ai_provider = kProviders[prov >= 0 && prov < 3 ? prov : 0];
    c.ai_preset = kModes[mode >= 0 && mode < kNumPresets ? mode : 0];
    wchar_t buf[513] = {};
    GetDlgItemTextW(w, IDC_AIPROMPT, buf, 401);
    c.ai_custom_prompt = buf;
    GetDlgItemTextW(w, IDC_AIMODEL, buf, 121);
    c.ai_model = buf;
    GetDlgItemTextW(w, IDC_AIKEY, buf, 513);
    std::wstring key = buf;
    SecureZeroMemory(buf, sizeof buf);
    if (key.empty() && !st->aiKeyCleared) key = UnprotectSecret(st->cfg.ai_key_dpapi);
    st->aiTesting = true;
    EnableWindow(GetDlgItem(w, IDC_AITEST), FALSE);
    st->labels[st->aiStatusLabel].text = L"Testing\x2026 (looking for Python and ffmpeg, then asking " + std::wstring(kProviderLabels[prov >= 0 && prov < 3 ? prov : 0]) + L")";
    InvalidateRect(w, nullptr, FALSE);
    std::thread([w, c, key]() mutable {
        auto* r = new AiTestResult(TestAiSetup(c, key));
        SecureZeroMemory(key.data(), key.size() * sizeof(wchar_t));
        if (!PostMessageW(w, WM_AITESTED, 0, (LPARAM)r)) delete r;   // the window was closed meanwhile
    }).detach();
}

void ShowAiResult(HWND w, State* st, const AiTestResult& r) {
    st->aiTesting = false;
    EnableWindow(GetDlgItem(w, IDC_AITEST), TRUE);
    auto mark = [](bool ok) { return std::wstring(ok ? L"\x2713 " : L"\x2717 "); };
    std::wstring s = mark(r.python) + r.pythonInfo + L"\n" + mark(r.ffmpeg) + r.ffmpegInfo + L"\n" + mark(r.provider) + r.providerInfo;
    if (r.worker && r.python && r.ffmpeg && r.provider) s += L"\nReady. Turn the switch on and press Save.";
    st->labels[st->aiStatusLabel].text = s;
    st->needPython = !r.python;
    st->needFfmpeg = !r.ffmpeg;
    ShowPage(w, st, st->page);   // the Install Python & FFmpeg button
}

void InvalidatePreview(HWND w, State* st) {
    RECT r = Px({ kPreview.left - 2, kPreview.top - 2, kPreview.right + 2, kPreviewCaption.bottom }, st->dpi);
    InvalidateRect(w, &r, FALSE);
}

void UpdateEnabled(HWND w, State* st) {
    EnableWindow(GetDlgItem(w, IDC_SYSVOL), On(st, IDC_SYS));
    EnableWindow(GetDlgItem(w, IDC_MICVOL), On(st, IDC_MIC));
    EnableWindow(GetDlgItem(w, IDC_SEPAUDIO), On(st, IDC_SYS) && On(st, IDC_MIC));   // needs both sources
    BOOL cam = On(st, IDC_CAM);
    for (int id : { IDC_CORNER, IDC_CAMSIZE, IDC_BORDER, IDC_ROUNDED }) EnableWindow(GetDlgItem(w, id), cam);
    if (cam) SetTimer(w, kCamTimer, 100, nullptr);   // live preview: ~10 fps, only while the overlay is on
    else { KillTimer(w, kCamTimer); st->camLive = false; }
    EnableWindow(GetDlgItem(w, IDC_MICDEV), On(st, IDC_MIC));
    EnableWindow(GetDlgItem(w, IDC_MONOMIC), On(st, IDC_MIC));
    EnableWindow(GetDlgItem(w, IDC_OUTDEV), On(st, IDC_SYS));
    const bool hook = SendDlgItemMessageW(w, IDC_SHARETARGET, CB_GETCURSEL, 0, 0) == 2;
    EnableWindow(GetDlgItem(w, IDC_WEBHOOK), hook);
    EnableWindow(GetDlgItem(w, IDC_WEBHOOKCLEAR), hook);
    EnableWindow(GetDlgItem(w, IDC_AIPROMPT), SendDlgItemMessageW(w, IDC_AIMODE, CB_GETCURSEL, 0, 0) == kNumPresets - 1);
    const bool needsKey = SendDlgItemMessageW(w, IDC_AIPROVIDER, CB_GETCURSEL, 0, 0) != 2;
    EnableWindow(GetDlgItem(w, IDC_AIKEY), needsKey);
    EnableWindow(GetDlgItem(w, IDC_AIFORGET), needsKey);
    InvalidateRect(w, nullptr, FALSE);
}

int ClipSeconds(HWND w, int id, int fallback) {
    BOOL ok = FALSE;
    const UINT v = GetDlgItemInt(w, id, &ok, FALSE);
    return ok ? std::clamp((int)v, 5, 600) : fallback;
}

bool Collect(HWND w, State* st, Config& n) {
    n = st->cfg;  // includes accent_color / theme / dark_mode edited live
    int ri = (int)SendDlgItemMessageW(w, IDC_RES, CB_GETCURSEL, 0, 0);
    int fi = (int)SendDlgItemMessageW(w, IDC_FPS, CB_GETCURSEL, 0, 0);
    if (ri >= 0 && ri < (int)st->resValues.size()) n.output_height = st->resValues[ri];
    if (fi >= 0 && fi < (int)st->fpsValues.size()) n.fps = st->fpsValues[fi];
    n.video_bitrate_kbps = Pos(w, IDC_BITRATE) * 500;
    n.only_record_games = On(st, IDC_GAMES);
    n.capture_system_audio = On(st, IDC_SYS);
    n.capture_microphone = On(st, IDC_MIC);
    n.system_volume = Pos(w, IDC_SYSVOL) / 100.0;
    n.mic_volume = Pos(w, IDC_MICVOL) / 100.0;
    n.webcam_enabled = On(st, IDC_CAM);
    int ci = (int)SendDlgItemMessageW(w, IDC_CORNER, CB_GETCURSEL, 0, 0);
    n.webcam_corner = kCornerNames[ci >= 0 && ci < 4 ? ci : 3];
    n.webcam_scale = Pos(w, IDC_CAMSIZE) / 100.0;
    n.webcam_border_width = Pos(w, IDC_BORDER);
    n.webcam_rounded = On(st, IDC_ROUNDED);
    n.open_after_save = On(st, IDC_OPENAFTER);
    n.separate_audio_tracks = On(st, IDC_SEPAUDIO);
    // Recording & clipping: one Record key, three clip keys with their own lengths
    UINT mods, vk;
    n.hotkey = ParseHotkey(st->hotkey, mods, vk) ? st->hotkey : st->cfg.hotkey;
    auto optional = [&](const std::wstring& v, const std::wstring& old) { return v.empty() || ParseHotkey(v, mods, vk) ? v : old; };
    n.record_hotkey = optional(st->recHotkey, st->cfg.record_hotkey);
    n.short_clip_hotkey = optional(st->shortHotkey, st->cfg.short_clip_hotkey);
    n.clip3_hotkey = optional(st->clip3Hotkey, st->cfg.clip3_hotkey);
    n.buffer_seconds = ClipSeconds(w, IDC_CLIP1SEC, st->cfg.buffer_seconds);
    n.short_clip_seconds = ClipSeconds(w, IDC_CLIP2SEC, st->cfg.short_clip_seconds);
    n.clip3_seconds = ClipSeconds(w, IDC_CLIP3SEC, st->cfg.clip3_seconds);
    {
        const std::pair<const wchar_t*, const std::wstring*> keys[4] = {
            { L"Record", &n.record_hotkey }, { L"Clip 1", &n.hotkey }, { L"Clip 2", &n.short_clip_hotkey }, { L"Clip 3", &n.clip3_hotkey } };
        for (int i = 0; i < 4; i++)
            for (int j = i + 1; j < 4; j++)
                if (!keys[i].second->empty() && _wcsicmp(keys[i].second->c_str(), keys[j].second->c_str()) == 0) {
                    std::wstring m = std::wstring(keys[i].first) + L" and " + keys[j].first + L" both use " + *keys[i].second +
                                     L". Give one of them another key (Backspace clears an optional one).";
                    ShowPage(w, st, 0);
                    MessageBoxW(w, m.c_str(), L"Buffer", MB_ICONWARNING);
                    return false;
                }
    }
    n.mono_mic = On(st, IDC_MONOMIC);
    n.organize_by_game = On(st, IDC_BYGAME);
    n.stop_recording_on_game_exit = On(st, IDC_STOPONEXIT);
    const int od = (int)SendDlgItemMessageW(w, IDC_OUTDEV, CB_GETCURSEL, 0, 0), md = (int)SendDlgItemMessageW(w, IDC_MICDEV, CB_GETCURSEL, 0, 0);
    if (od >= 0 && od < (int)st->outIds.size()) n.output_device = st->outIds[od];
    if (md >= 0 && md < (int)st->micIds.size()) n.mic_device = st->micIds[md];
    // Sharing (the webhook URL is a secret: anyone with it can post to the channel, so it is stored DPAPI-encrypted)
    const int sh = (int)SendDlgItemMessageW(w, IDC_SHARETARGET, CB_GETCURSEL, 0, 0);
    n.share_target = kShareTargets[sh >= 0 && sh < 3 ? sh : 0];
    {
        wchar_t hb[301] = {};
        GetDlgItemTextW(w, IDC_WEBHOOK, hb, 301);
        std::wstring hook = hb;
        SecureZeroMemory(hb, sizeof hb);
        while (!hook.empty() && iswspace(hook.back())) hook.pop_back();
        while (!hook.empty() && iswspace(hook.front())) hook.erase(0, 1);
        if (!hook.empty()) {
            const bool valid = hook.rfind(L"https://", 0) == 0 && hook.find(L"/api/webhooks/") != std::wstring::npos &&
                               (hook.find(L"://discord.com/") != std::wstring::npos || hook.find(L"://discordapp.com/") != std::wstring::npos ||
                                hook.find(L"://ptb.discord.com/") != std::wstring::npos || hook.find(L"://canary.discord.com/") != std::wstring::npos);
            if (!valid) {
                SecureZeroMemory(hook.data(), hook.size() * sizeof(wchar_t));
                ShowPage(w, st, 3);
                MessageBoxW(w, L"That doesn\x2019t look like a Discord webhook URL (https://discord.com/api/webhooks/\x2026). "
                               L"In Discord: Server Settings > Integrations > Webhooks > Copy Webhook URL.", L"Buffer", MB_ICONWARNING);
                SetFocus(GetDlgItem(w, IDC_WEBHOOK));
                return false;
            }
            n.share_webhook_dpapi = ProtectSecret(hook);
            SecureZeroMemory(hook.data(), hook.size() * sizeof(wchar_t));
            if (n.share_webhook_dpapi.empty()) MessageBoxW(w, L"The webhook could not be encrypted, so it was not saved.", L"Buffer", MB_ICONWARNING);
        } else if (st->webhookCleared) {
            n.share_webhook_dpapi.clear();
        }
    }
    // AI Integration
    n.ai_enabled = On(st, IDC_AIENABLE);
    n.ai_generate_upload_pack = On(st, IDC_AIPACK);
    n.ai_chapters_on_recording = On(st, IDC_AICHAPTERS);
    const int prov = (int)SendDlgItemMessageW(w, IDC_AIPROVIDER, CB_GETCURSEL, 0, 0);
    const int mode = (int)SendDlgItemMessageW(w, IDC_AIMODE, CB_GETCURSEL, 0, 0);
    n.ai_provider = kProviders[prov >= 0 && prov < 3 ? prov : 0];
    n.ai_preset = kModes[mode >= 0 && mode < kNumPresets ? mode : 0];
    wchar_t buf[513] = {};
    GetDlgItemTextW(w, IDC_AIPROMPT, buf, 401);
    n.ai_custom_prompt = buf;
    GetDlgItemTextW(w, IDC_AIMODEL, buf, 121);
    n.ai_model = buf;
    while (!n.ai_model.empty() && iswspace(n.ai_model.back())) n.ai_model.pop_back();
    while (!n.ai_model.empty() && iswspace(n.ai_model.front())) n.ai_model.erase(0, 1);
    GetDlgItemTextW(w, IDC_AIKEY, buf, 513);
    std::wstring key = buf;
    SecureZeroMemory(buf, sizeof buf);
    while (!key.empty() && iswspace(key.back())) key.pop_back();
    while (!key.empty() && iswspace(key.front())) key.erase(0, 1);
    if (!key.empty()) {   // a new key replaces the saved one; it is only ever stored encrypted
        n.ai_key_dpapi = ProtectSecret(key);
        SecureZeroMemory(key.data(), key.size() * sizeof(wchar_t));
        if (n.ai_key_dpapi.empty()) MessageBoxW(w, L"The API key could not be encrypted, so it was not saved.", L"Buffer", MB_ICONWARNING);
    } else if (st->aiKeyCleared) {
        n.ai_key_dpapi.clear();
    }
    return true;
}

// Detect this PC and move the Video controls to the tuned preset (applied on Save, like any edit).
void AutoTune(HWND w, State* st) {
    HCURSOR old = SetCursor(LoadCursorW(nullptr, IDC_WAIT));
    HwProfile hw = DetectHardware();
    Config t = st->cfg;
    int ri = (int)SendDlgItemMessageW(w, IDC_RES, CB_GETCURSEL, 0, 0);
    if (ri >= 0 && ri < (int)st->resValues.size()) t.output_height = st->resValues[ri];
    std::wstring full;
    ApplyAutoTune(hw, t, &full);
    SetCursor(old);
    auto pick = [&](int id, std::vector<int>& values, int v, const wchar_t* fmt) {
        auto it = std::find(values.begin(), values.end(), v);
        if (it == values.end()) {
            wchar_t b[32];
            swprintf_s(b, fmt, v);
            values.push_back(v);
            SendDlgItemMessageW(w, id, CB_ADDSTRING, 0, (LPARAM)b);
            it = values.end() - 1;
        }
        SendDlgItemMessageW(w, id, CB_SETCURSEL, (WPARAM)(it - values.begin()), 0);
    };
    pick(IDC_RES, st->resValues, t.output_height, L"%dp");
    pick(IDC_FPS, st->fpsValues, t.fps, L"%d fps");
    SendDlgItemMessageW(w, IDC_BITRATE, TBM_SETPOS, TRUE, t.video_bitrate_kbps / 500);
    SetDlgItemInt(w, IDC_CLIP1SEC, t.buffer_seconds, FALSE);   // Clip 1 = the tuned clip length
    st->cfg.monitor = t.monitor;
    const int h = t.output_height ? t.output_height : hw.monH;
    wchar_t b[300];
    swprintf_s(b, L"Auto-tuned for %s (%s, %d GB RAM, %s monitor): %dp%d, %g Mbps, Clip 1 %d s. Press Save to apply.",
               hw.BestGpuName().c_str(), hw.encoder.c_str(), hw.ramGB, hw.aspect.c_str(), h, t.fps, t.video_bitrate_kbps / 1000.0, t.buffer_seconds);
    st->labels[st->footerLabel].text = b;
    Log("Settings auto-tune: %s", Narrow(full).c_str());
    InvalidateRect(w, nullptr, FALSE);
}

// ---------------------------------------------------------------- painting
// Webcam overlay preview: a 16:9 screen mock with the overlay placed exactly as the encoder places it (corner,
// size % of the video width, border in output pixels, 12 % corner radius), showing the live camera when it runs.
void PaintPreview(HWND w, State* st, HDC dc, G::Graphics& g) {
    const Theme& t = st->th;
    const UINT dpi = st->dpi;
    const RECT pr = Px(kPreview, dpi);
    const G::RectF scr((float)pr.left + 0.5f, (float)pr.top + 0.5f, (float)(pr.right - pr.left) - 1, (float)(pr.bottom - pr.top) - 1);
    {
        G::GraphicsPath clip;
        RoundRectPath(clip, scr, (float)S(4, dpi));
        G::LinearGradientBrush sky(G::PointF(scr.X, scr.Y), G::PointF(scr.X, scr.Y + scr.Height),
                                   GC(Mix(t.ctrl, st->acc, 0.12f)), GC(Mix(t.ctrl, RGB(0, 0, 0), 0.25f)));
        g.FillPath(&sky, &clip);
        g.SetClip(&clip);
        G::Pen grid(GC(Mix(t.ctrl, t.sub, 0.14f)), 1.0f);   // a faint "game" horizon
        for (int i = 1; i < 4; i++) g.DrawLine(&grid, scr.X, scr.Y + scr.Height * (0.55f + i * 0.11f), scr.X + scr.Width, scr.Y + scr.Height * (0.55f + i * 0.11f));
        g.ResetClip();
        StrokeRound(g, scr, (float)S(4, dpi), t.ctrlBorder, 1.0f);
    }
    const bool on = On(st, IDC_CAM);
    // Encoder geometry in output pixels (a 16:9 frame at the configured height), scaled into the mock.
    const int outH = st->cfg.output_height > 0 ? st->cfg.output_height : 1080;
    const int outW = outH * 16 / 9;
    const double k = scr.Width / outW;
    const double scale = std::clamp(Pos(w, IDC_CAMSIZE) / 100.0, 0.05, 0.6);
    const int bw = Pos(w, IDC_BORDER);
    const double aspect = st->camLive && st->camW > 0 ? (double)st->camH / st->camW : 9.0 / 16.0;
    const double ow = outW * scale, oh = ow * aspect;
    const double m = outH / 48.0 + bw;
    int ci = (int)SendDlgItemMessageW(w, IDC_CORNER, CB_GETCURSEL, 0, 0);
    if (ci < 0 || ci > 3) ci = 3;
    const double x = (ci & 1) ? outW - ow - m : m, y = (ci & 2) ? outH - oh - m : m;
    G::RectF cam(scr.X + (float)(x * k), scr.Y + (float)(y * k), (float)(ow * k), (float)(oh * k));
    const float rad = On(st, IDC_ROUNDED) ? std::min(cam.Width, cam.Height) * 0.12f : 0.0f;
    G::GraphicsPath path;
    RoundRectPath(path, cam, rad);
    if (!on) {
        G::Pen dash(GC(t.sub, 150), 1.0f);
        dash.SetDashStyle(G::DashStyleDash);
        g.DrawPath(&dash, &path);
    } else if (st->camLive && !st->camPx.empty()) {
        G::Bitmap bmp(st->camW, st->camH, st->camW * 4, PixelFormat32bppARGB, (BYTE*)st->camPx.data());
        G::TextureBrush tb(&bmp, G::WrapModeClamp);
        tb.TranslateTransform(cam.X, cam.Y);
        tb.ScaleTransform(cam.Width / st->camW, cam.Height / st->camH);
        g.SetInterpolationMode(G::InterpolationModeBilinear);
        g.FillPath(&tb, &path);
    } else {   // placeholder: a head-and-shoulders silhouette
        G::SolidBrush fill(GC(Mix(t.card, t.sub, 0.18f)));
        g.FillPath(&fill, &path);
        g.SetClip(&path);
        G::SolidBrush ink(GC(Mix(t.card, t.sub, 0.45f)));
        const float u = cam.Height;
        g.FillEllipse(&ink, cam.X + cam.Width / 2 - u * 0.17f, cam.Y + u * 0.20f, u * 0.34f, u * 0.34f);
        g.FillEllipse(&ink, cam.X + cam.Width / 2 - u * 0.36f, cam.Y + u * 0.62f, u * 0.72f, u * 0.70f);
        g.ResetClip();
    }
    if (on && bw > 0) {   // border in the accent, at the encoder's thickness (at least a visible hairline)
        G::Pen pen(GC(st->acc), (float)std::clamp(bw * k, 1.0, 4.0));
        g.DrawPath(&pen, &path);
    }
    g.Flush();
    std::wstring cap;
    if (!on) cap = L"Camera off: no overlay in your clips.";
    else if (st->camLive) cap = L"Live preview \x00B7 " + std::wstring(kCornerLabels[ci]) + L" \x00B7 " + std::to_wstring(Pos(w, IDC_CAMSIZE)) + L"%";
    else if (!st->camRunning) cap = L"Camera starts when you press Save.";
    else if (VideoUserPaused()) cap = L"Preview unavailable: capture is paused.";
    else cap = L"Camera unavailable (not found, or in use by another app).";
    DrawText_(dc, st->fontSmall, st->camLive ? t.text : t.sub, cap, Px(kPreviewCaption, dpi), DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    if (!on || !st->camLive) {
        RECT nr{ (LONG)scr.X, (LONG)scr.Y, (LONG)(scr.X + scr.Width), (LONG)(scr.Y + scr.Height * 0.5f) };
        DrawText_(dc, st->fontSmall, Mix(t.sub, t.ctrl, 0.2f), !on ? L"Camera off" : L"Camera unavailable", nr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }
}

// ---- ambient backdrop, the same language as the mini pad: a low-alpha TON 618 blue glow hugging the top
// edges (sidebar header, top-right gutter) and the bottom edge, and a warped spacetime grid dipping into a
// gravity well in the empty middle of the sidebar. Kept off every control: nav buttons, cards and footer
// buttons paint opaque grounds, so the sidebar glow stays above y 76 and the content glow in the gutters.
void AmbientGlow(G::Graphics& g, float cx, float cy, float rx, float ry, COLORREF c, float a) {
    G::GraphicsPath path;
    path.AddEllipse(cx - rx, cy - ry, 2 * rx, 2 * ry);
    G::PathGradientBrush br(&path);
    br.SetCenterPoint(G::PointF(cx, cy));
    br.SetCenterColor(GC(c, (BYTE)std::clamp(a * 255.0f, 0.0f, 255.0f)));
    G::Color edge = GC(c, 0);
    INT n = 1;
    br.SetSurroundColors(&edge, &n);
    const G::REAL f[4] = { 0.0f, 0.12f, 0.40f, 1.0f }, pos[4] = { 0.0f, 0.30f, 0.62f, 1.0f };   // soft falloff
    br.SetBlend(f, pos, 4);
    g.FillEllipse(&br, cx - rx, cy - ry, 2 * rx, 2 * ry);
}
void AmbientGrid(G::Graphics& g, G::RectF clip, float wx, float wy, float k, COLORREF ink, float strength) {
    const int N = 11, steps = 4;
    const float cell = 21.0f * k, sigma = 46.0f * k, depth = 64.0f * k, reach = N * cell, feather = 26.0f;
    auto proj = [&](float X, float Z) {
        const float r2 = X * X + Z * Z;
        const float dip = depth * std::exp(-r2 / (2 * sigma * sigma)) + 10.0f * k * std::exp(-r2 / (2 * (sigma * 0.35f) * (sigma * 0.35f)));
        return G::PointF(wx + X, wy + Z * 0.40f + dip);
    };
    G::Pen pen(GC(ink, 0), 0.8f);
    g.SetClip(clip);
    for (int line = 0; line < 2; line++)
        for (int i = -N; i <= N; i++)
            for (int j = -N * steps; j < N * steps; j++) {
                const float a0 = (float)j / steps * cell, a1 = (float)(j + 1) / steps * cell, fixed = i * cell;
                const float X0 = line ? a0 : fixed, Z0 = line ? fixed : a0, X1 = line ? a1 : fixed, Z1 = line ? fixed : a1;
                const float mxw = (X0 + X1) / 2, mzw = (Z0 + Z1) / 2;
                const float r = std::sqrt(mxw * mxw + mzw * mzw) / reach;
                const G::PointF p0 = proj(X0, Z0), p1 = proj(X1, Z1);
                const float mx = (p0.X + p1.X) / 2, my = (p0.Y + p1.Y) / 2;
                const float edgeD = std::min({ mx - clip.X, clip.X + clip.Width - mx, my - clip.Y, clip.Y + clip.Height - my });
                if (edgeD <= 0) continue;
                const float a = 0.075f * strength * std::pow(std::clamp(1.0f - r, 0.0f, 1.0f), 0.7f) * std::min(1.0f, edgeD / feather);
                if (a < 0.004f) continue;
                pen.SetColor(GC(ink, (BYTE)(a * 255.0f + 0.5f)));
                g.DrawLine(&pen, p0, p1);
            }
    g.ResetClip();
}
void EnsureAmbient(State* st, HDC dc, const RECT& rc) {
    const Theme& t = st->th;
    const UINT dpi = st->dpi;
    const bool light = GetRValue(t.bg) > 128, mono = st->cfg.theme == L"mono";
    wchar_t key[96];
    swprintf_s(key, L"%06X|%06X|%06X|%u|%d|%d|%d|%d", (unsigned)t.bg, (unsigned)t.card, (unsigned)t.border, dpi, (int)rc.right, (int)rc.bottom, light, mono);
    if (st->ambient && st->ambientKey == key) return;
    if (st->ambient) { DeleteObject(st->ambient); st->ambient = nullptr; }
    st->ambientKey = key;
    st->ambient = Dib(rc.right, rc.bottom);
    if (!st->ambient) return;
    HDC m = CreateCompatibleDC(dc);
    HGDIOBJ o = SelectObject(m, st->ambient);
    RECT all{ 0, 0, rc.right, rc.bottom };
    HBRUSH bg = CreateSolidBrush(t.bg);
    FillRect(m, &all, bg);
    DeleteObject(bg);
    RECT sr{ 0, 0, S(kSideW, dpi), rc.bottom };
    HBRUSH sb = CreateSolidBrush(SideBg(t));
    FillRect(m, &sr, sb);
    DeleteObject(sb);
    {
        G::Graphics g(m);
        g.SetSmoothingMode(G::SmoothingModeAntiAlias);
        g.ScaleTransform(dpi / 96.0f, dpi / 96.0f);
        const COLORREF blue = mono ? RGB(0xB8, 0xBC, 0xC6) : light ? RGB(0x2F, 0x6B, 0xE0) : RGB(0x3D, 0x7B, 0xFF);
        const float ga = mono ? 0.07f : light ? 0.08f : 0.14f;
        g.SetClip(G::RectF(0, 0, (float)kSideW - 1, 76));                                       // sidebar header
        AmbientGlow(g, 30, -6, 200, 82, blue, ga);
        g.SetClip(G::RectF((float)kSideW, 0, (float)(kClientW - kSideW), (float)kClientH));   // content gutters
        AmbientGlow(g, (float)kClientW + 20, -20, 330, 150, blue, ga * 0.85f);
        AmbientGlow(g, (float)kX0 + 160, (float)kClientH + 30, 380, 84, blue, ga * 0.5f);
        g.ResetClip();
        // the grid well: the empty sidebar band between the nav buttons and the Clip Gallery button
        const COLORREF ink = light ? RGB(0x34, 0x40, 0x5A) : RGB(0xC9, 0xD4, 0xEA);
        g.SetClip(G::RectF(0, 270, (float)kSideW - 1, (float)(kClientH - 120 - 270)));
        AmbientGlow(g, kSideW * 0.5f, 372, 96, 50, blue, ga * 0.5f);   // faint core under the funnel
        g.ResetClip();
        AmbientGrid(g, G::RectF(0, 270, (float)kSideW - 1, (float)(kClientH - 120 - 270)), kSideW * 0.5f, 318, 0.92f,
                    ink, light ? 1.0f : mono ? 1.1f : 1.25f);
    }
    RECT edge{ sr.right - 1, 0, sr.right, rc.bottom };
    HBRUSH eb = CreateSolidBrush(t.border);
    FillRect(m, &edge, eb);
    DeleteObject(eb);
    SelectObject(m, o);
    DeleteDC(m);
}

void PaintWindow(HWND w, State* st, HDC dc, const RECT& rc) {
    const Theme& t = st->th;
    const UINT dpi = st->dpi;
    EnsureAmbient(st, dc, rc);
    if (st->ambient) {
        HDC m = CreateCompatibleDC(dc);
        HGDIOBJ o = SelectObject(m, st->ambient);
        BitBlt(dc, 0, 0, rc.right, rc.bottom, m, 0, 0, SRCCOPY);
        SelectObject(m, o);
        DeleteDC(m);
    } else {
        HBRUSH bg = CreateSolidBrush(t.bg);
        FillRect(dc, &rc, bg);
        DeleteObject(bg);
    }
    {   // sidebar header
        if (st->iconPreview) DrawIconEx(dc, S(18, dpi), S(22, dpi), st->iconPreview, S(28, dpi), S(28, dpi), 0, nullptr, DI_NORMAL);
        DrawText_(dc, st->fontTitle, t.text, L"Settings", Px({ 56, 16, kSideW - 8, 40 }, dpi), DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        DrawText_(dc, st->fontSmall, t.sub, std::wstring(L"Buffer v") + kBufferVersion, Px({ 56, 40, kSideW - 8, 56 }, dpi), DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    }
    {
        G::Graphics g(dc);
        g.SetSmoothingMode(G::SmoothingModeAntiAlias);
        for (auto& c : st->cards) {
            if (!OnPage(st, c.page, 0)) continue;
            RECT r = Px(CardRect(st, c), dpi);
            G::RectF rf((float)r.left + 0.5f, (float)r.top + 0.5f, (float)(r.right - r.left) - 1, (float)(r.bottom - r.top) - 1);
            FillRound(g, rf, (float)S(3, dpi), t.card);
            StrokeRound(g, rf, (float)S(3, dpi), t.border, 1.0f);
            G::Pen sheen(GC(Mix(t.card, t.text, 0.06f)), 1.0f);   // brushed top edge
            g.DrawLine(&sheen, rf.X + S(3, dpi), rf.Y + 1.0f, rf.X + rf.Width - S(3, dpi), rf.Y + 1.0f);
        }
        for (auto& it : st->items) {   // edit boxes: a control-coloured rounded frame around the borderless edit
            if (!IsEditBox(GetDlgCtrlID(it.h)) || !OnPage(st, it.page, it.fold)) continue;
            RECT r = Px({ it.dip.left - 6, it.dip.top - 4, it.dip.right + 4, it.dip.bottom + 4 }, dpi);
            G::RectF rf((float)r.left + 0.5f, (float)r.top + 0.5f, (float)(r.right - r.left) - 1, (float)(r.bottom - r.top) - 1);
            const bool en = IsWindowEnabled(it.h) != FALSE;
            FillRound(g, rf, (float)S(2, dpi), en ? t.ctrl : t.card);
            StrokeRound(g, rf, (float)S(2, dpi), GetFocus() == it.h ? Accent(st) : t.ctrlBorder, 1.0f);
        }
        if (st->page == 2) PaintPreview(w, st, dc, g);
    }
    for (auto& c : st->cards) {
        if (!OnPage(st, c.page, 0) || c.title.empty()) continue;
        RECT r = Px({ c.dip.left + 16, c.dip.top + 10, c.dip.right - 16, c.dip.top + 34 }, dpi);
        std::wstring caps = c.title;
        for (auto& ch : caps) ch = (wchar_t)towupper(ch);
        SetTextCharacterExtra(dc, S(2, dpi));
        DrawText_(dc, st->fontBold, t.text, caps, r, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        SetTextCharacterExtra(dc, 0);
        RECT a = Px({ c.dip.left, c.dip.top + 17, c.dip.left + 3, c.dip.top + 27 }, dpi);   // small accent index mark
        HBRUSH ab = CreateSolidBrush(Accent(st));
        FillRect(dc, &a, ab);
        DeleteObject(ab);
    }
    for (auto& l : st->labels) {
        if (!OnPage(st, l.page, l.fold)) continue;
        RECT r = Px(l.dip, dpi);
        std::wstring s = l.text;
        COLORREF col = l.role == Sub ? t.sub : t.text;
        UINT fmt = DT_LEFT | DT_VCENTER | DT_SINGLELINE;
        HFONT f = l.role == Sub ? st->fontSmall : st->font;
        if (l.valueOf > 0) { s = ValueText(w, l.valueOf); fmt = DT_RIGHT | DT_VCENTER | DT_SINGLELINE; col = IsWindowEnabled(GetDlgItem(w, l.valueOf)) ? t.text : t.sub; f = st->fontMono; for (auto& ch : s) ch = (wchar_t)towupper(ch); }
        else if (l.valueOf < 0) { wchar_t b[16]; swprintf_s(b, L"#%06X", AccentRGB(st->cfg)); s = b; f = st->fontMono; }
        if (l.dip.bottom - l.dip.top > 24) fmt = DT_LEFT | DT_WORDBREAK;
        DrawText_(dc, f, col, s, r, fmt);
    }
    if (st->page == 2 && st->iconPreview) {   // Appearance > Icon
        RECT ir = Px({ kAppearIconX, kAppearIconY, kAppearIconX + 28, kAppearIconY + 28 }, dpi);
        DrawIconEx(dc, ir.left, ir.top, st->iconPreview, ir.right - ir.left, ir.bottom - ir.top, 0, nullptr, DI_NORMAL);
    }
}

void DrawOwner(State* st, DRAWITEMSTRUCT* d) {
    const Theme& t = st->th;
    const COLORREF acc = Accent(st);
    const int id = (int)d->CtlID;
    RECT rc = d->rcItem;
    const int W = rc.right - rc.left, H = rc.bottom - rc.top;
    HDC mem = CreateCompatibleDC(d->hDC);
    HBITMAP bmp = Dib(W, H);
    HGDIOBJ ob = SelectObject(mem, bmp);
    RECT lr{ 0, 0, W, H };
    const bool enabled = !(d->itemState & ODS_DISABLED), pressed = (d->itemState & ODS_SELECTED) != 0,
               focus = (d->itemState & ODS_FOCUS) && !(d->itemState & ODS_NOFOCUSRECT);
    const UINT dpi = st->dpi;
    const bool inSidebar = (id >= IDC_NAV0 && id < IDC_NAV0 + kPages) || id == IDC_GALLERY;
    const COLORREF ground = inSidebar ? SideBg(t) : t.card;

    if (d->CtlType == ODT_COMBOBOX) {
        const bool edit = (d->itemState & ODS_COMBOBOXEDIT) != 0;
        const bool sel = (d->itemState & ODS_SELECTED) && !edit;
        HBRUSH b = CreateSolidBrush(sel ? Mix(t.ctrl, acc, 0.35f) : t.ctrl);
        FillRect(mem, &lr, b);
        DeleteObject(b);
        std::wstring text;
        if (d->itemID != (UINT)-1) {
            const LRESULT n = SendMessageW(d->hwndItem, CB_GETLBTEXTLEN, d->itemID, 0);
            if (n > 0 && n < 1024) { text.resize((size_t)n + 1); SendMessageW(d->hwndItem, CB_GETLBTEXT, d->itemID, (LPARAM)text.data()); text.resize((size_t)n); }
        }
        RECT tr = lr; tr.left += S(edit ? 4 : 8, dpi); tr.right -= S(4, dpi);
        DrawText_(mem, st->font, enabled ? t.text : t.sub, text, tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    } else {
        HBRUSH cb = CreateSolidBrush(ground);
        FillRect(mem, &lr, cb);
        DeleteObject(cb);
        wchar_t text[128] = {};
        GetWindowTextW(d->hwndItem, text, 128);
        G::Graphics g(mem);
        g.SetSmoothingMode(G::SmoothingModeAntiAlias);
        if (st->toggles.count(id)) {               // ---- toggle switch + label
            const bool on = st->toggles[id];
            const float sw = (float)S(36, dpi), sh = (float)S(18, dpi), y0 = (H - sh) / 2;
            G::RectF tr(0.75f, y0, sw - 1.5f, sh);
            COLORREF a = enabled ? acc : DisabledAccent(acc, t);
            FillRound(g, tr, (float)S(2, dpi), on ? a : t.ctrl);
            StrokeRound(g, tr, (float)S(2, dpi), on ? Mix(a, RGB(0, 0, 0), 0.3f) : t.ctrlBorder, 1.0f);
            if (focus) StrokeRound(g, G::RectF(tr.X - 2.5f, tr.Y - 2.5f, tr.Width + 5, tr.Height + 5), (float)S(3, dpi), t.text, 1.0f);
            const float kn = sh - S(6, dpi);
            const float kx = on ? tr.X + tr.Width - kn - S(3, dpi) : tr.X + S(3, dpi);
            FillRound(g, G::RectF(kx, y0 + S(3, dpi), kn, kn), (float)S(1, dpi), on ? OnAccent(a) : (enabled ? t.sub : t.track));
            g.Flush();
            RECT txt{ (int)sw + S(10, dpi), 0, W, H };
            DrawText_(mem, st->font, enabled ? t.text : t.sub, text, txt, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        } else if (id >= IDC_NAV0 && id < IDC_NAV0 + kPages) {   // ---- sidebar page
            const bool cur = st->page == id - IDC_NAV0;
            if (cur || pressed) FillRound(g, G::RectF(0.5f, 0.5f, W - 1.0f, H - 1.0f), (float)S(6, dpi), cur ? Mix(ground, acc, 0.16f) : t.ctrl);
            if (cur) FillRound(g, G::RectF(0, (float)S(10, dpi), (float)S(3, dpi), H - (float)S(20, dpi)), 1.5f, acc);
            if (focus) StrokeRound(g, G::RectF(0.5f, 0.5f, W - 1.0f, H - 1.0f), (float)S(6, dpi), acc, 1.2f);
            g.Flush();
            RECT ir{ S(6, dpi), 0, S(30, dpi), H };
            DrawText_(mem, st->fontIcon, cur ? acc : t.sub, kPageGlyphs[id - IDC_NAV0], ir, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            RECT tr{ S(36, dpi), 0, W - S(4, dpi), H };
            DrawText_(mem, cur ? st->fontBold : st->font, cur ? t.text : Mix(t.sub, t.text, 0.35f), text, tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        } else if (id == IDC_AIEXTRAS || id == IDC_ADVAUDIO) {   // ---- disclosure header: chevron, caps title, what is on
            const int fold = id == IDC_AIEXTRAS ? kFoldAi : kFoldAudio;
            const bool open = st->foldOpen[fold];
            const COLORREF ink = focus ? acc : t.text;
            if (open || id == IDC_ADVAUDIO) {
                G::Pen rule(GC(t.border), 1.0f);
                g.DrawLine(&rule, (float)S(4, dpi), id == IDC_ADVAUDIO ? 0.5f : H - 1.0f, W - (float)S(4, dpi), id == IDC_ADVAUDIO ? 0.5f : H - 1.0f);
            }
            g.Flush();
            RECT chev{ S(4, dpi), 0, S(22, dpi), H };
            LOGFONTW lf{}; GetObjectW(st->fontIcon, sizeof lf, &lf); lf.lfHeight = -S(10, dpi);
            HFONT chevFont = CreateFontIndirectW(&lf);
            DrawText_(mem, chevFont, acc, open ? L"\xE70D" : L"\xE76C", chev, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            DeleteObject(chevFont);
            RECT tl{ S(24, dpi), 0, W, H };
            std::wstring caps = text;
            for (auto& ch : caps) ch = (wchar_t)towupper(ch);
            SetTextCharacterExtra(mem, S(1, dpi));
            DrawText_(mem, st->fontBold, ink, caps, tl, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
            SetTextCharacterExtra(mem, 0);
            std::wstring summary;
            if (id == IDC_AIEXTRAS) {
                summary = L"Naming, markers";
                if (On(st, IDC_AIPACK)) summary += L" \x00B7 upload pack";
                if (On(st, IDC_AICHAPTERS)) summary += L" \x00B7 chapters";
            } else {
                summary = On(st, IDC_MONOMIC) ? L"Mono mic" : L"Stereo mic";
                summary += On(st, IDC_SEPAUDIO) ? L" \x00B7 3 tracks" : L" \x00B7 1 track";
            }
            RECT rr{ 0, 0, W - S(4, dpi), H };
            DrawText_(mem, st->fontSmall, t.sub, summary, rr, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
        } else if (id >= IDC_SWATCH0 && id < IDC_SWATCH0 + kNumSwatches) {   // ---- accent swatch
            uint32_t v = kSwatches[id - IDC_SWATCH0];
            COLORREF c = RGB(v >> 16, (v >> 8) & 255, v & 255);
            const bool selected = AccentRGB(st->cfg) == v;
            float inset = selected ? (float)S(4, dpi) : (float)S(2, dpi);
            G::SolidBrush b(GC(c));
            g.FillEllipse(&b, inset, inset, W - 2 * inset, H - 2 * inset);
            if (selected || focus) {
                G::Pen p(GC(selected ? t.text : t.sub), 1.6f);
                g.DrawEllipse(&p, 1.0f, 1.0f, W - 2.0f, H - 2.0f);
            }
        } else {                                    // ---- push buttons
            const bool primary = id == IDOK || id == IDC_GALLERY + 1000 ||
                                 (id >= IDC_THEME0 && id < IDC_THEME0 + 3 && st->cfg.theme == kThemeNames[id - IDC_THEME0]);
            G::RectF r(0.5f, 0.5f, W - 1.0f, H - 1.0f);
            float rad = (float)S(3, dpi);
            COLORREF fill = primary ? acc : inSidebar ? ground : t.card;
            if (pressed) fill = primary ? Mix(acc, RGB(0, 0, 0), 0.18f) : t.ctrl;
            FillRound(g, r, rad, fill);
            if (!primary) StrokeRound(g, r, rad, focus || id == IDC_GALLERY ? acc : t.ctrlBorder, 1.0f);
            else StrokeRound(g, r, rad, focus ? t.text : Mix(acc, RGB(0, 0, 0), 0.35f), 1.0f);
            if (!pressed) {
                G::Pen hi(GC(primary ? Mix(acc, RGB(255, 255, 255), 0.35f) : Mix(fill, t.text, 0.08f)), 1.0f);
                g.DrawLine(&hi, (float)S(3, dpi), 1.5f, W - (float)S(3, dpi), 1.5f);
            }
            g.Flush();
            COLORREF tc = primary ? OnAccent(acc) : enabled ? t.text : t.sub;
            if (id == IDC_GALLERY) {   // sidebar: icon + label
                RECT ir{ S(6, dpi), 0, S(30, dpi), H };
                DrawText_(mem, st->fontIcon, acc, L"\xE8B9", ir, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                RECT tr{ S(36, dpi), 0, W, H };
                DrawText_(mem, st->font, tc, text, tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
            } else DrawText_(mem, st->font, tc, text, lr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        }
    }
    BitBlt(d->hDC, rc.left, rc.top, W, H, mem, 0, 0, SRCCOPY);
    SelectObject(mem, ob);
    DeleteObject(bmp);
    DeleteDC(mem);
}

// ---------------------------------------------------------------- window proc
LRESULT CALLBACK SettingsProc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    State* st = St(w);
    switch (msg) {
        case WM_ERASEBKGND: return 1;
        case WM_PRINTCLIENT: {   // the theme fade renders the new look off screen
            if (st) { RECT rc; GetClientRect(w, &rc); PaintWindow(w, st, (HDC)wp, rc); }
            return 0;
        }
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(w, &ps);
            if (st) {
                RECT rc; GetClientRect(w, &rc);
                HDC mem = CreateCompatibleDC(dc);
                HBITMAP bmp = Dib(rc.right, rc.bottom);
                HGDIOBJ ob = SelectObject(mem, bmp);
                PaintWindow(w, st, mem, rc);
                BitBlt(dc, ps.rcPaint.left, ps.rcPaint.top, ps.rcPaint.right - ps.rcPaint.left, ps.rcPaint.bottom - ps.rcPaint.top,
                       mem, ps.rcPaint.left, ps.rcPaint.top, SRCCOPY);
                SelectObject(mem, ob);
                DeleteObject(bmp);
                DeleteDC(mem);
            }
            EndPaint(w, &ps);
            return 0;
        }
        case WM_HSCROLL: {   // a slider moved: its value label (and the webcam preview) follow
            if (!st) return 0;
            const int id = lp ? GetDlgCtrlID((HWND)lp) : 0;
            if (id <= 0) return 0;
            for (auto& l : st->labels) if (l.valueOf == id) { RECT r = Px(l.dip, st->dpi); InvalidateRect(w, &r, FALSE); }
            if (id == IDC_CAMSIZE || id == IDC_BORDER) InvalidatePreview(w, st);
            return 0;
        }
        case WM_MEASUREITEM: {
            auto* m = (MEASUREITEMSTRUCT*)lp;
            if (m->CtlType == ODT_COMBOBOX) m->itemHeight = S(m->itemID == (UINT)-1 ? 22 : 24, st ? st->dpi : 96);
            return TRUE;
        }
        case WM_DRAWITEM: if (st) DrawOwner(st, (DRAWITEMSTRUCT*)lp); return TRUE;
        case WM_CTLCOLORSTATIC: {   // disabled edit boxes
            SetBkColor((HDC)wp, st->th.card);
            SetTextColor((HDC)wp, st->th.sub);
            return (LRESULT)st->cardBrush;
        }
        case WM_CTLCOLORLISTBOX: case WM_CTLCOLOREDIT: {         // edit boxes and the combo drop-down list
            HDC dc = (HDC)wp;
            SetTextColor(dc, st->th.text);
            SetBkColor(dc, st->th.ctrl);
            return (LRESULT)st->ctrlBrush;
        }
        case WM_TIMER:
            if (!st) return 0;
            if (wp == kFadeTimer) FadeStep(w, st);
            if (wp == kCamTimer) {
                std::vector<uint32_t> px;
                int cw = 0, ch = 0;
                const bool live = WebcamPreviewFrame(px, cw, ch);
                if (live || live != st->camLive) {
                    st->camLive = live;
                    if (live) { st->camPx.swap(px); st->camW = cw; st->camH = ch; }
                    if (st->page == 2) InvalidatePreview(w, st);
                }
            }
            return 0;
        case WM_COMMAND: {
            if (!st) break;
            const int id = LOWORD(wp);
            if (st->toggles.count(id) && HIWORD(wp) == BN_CLICKED) {
                st->toggles[id] = !st->toggles[id];
                InvalidateRect(GetDlgItem(w, id), nullptr, FALSE);
                if (id == IDC_AIPACK || id == IDC_AICHAPTERS) InvalidateRect(GetDlgItem(w, IDC_AIEXTRAS), nullptr, FALSE);
                if (id == IDC_MONOMIC || id == IDC_SEPAUDIO) InvalidateRect(GetDlgItem(w, IDC_ADVAUDIO), nullptr, FALSE);
                if (id == IDC_CAM || id == IDC_ROUNDED) InvalidatePreview(w, st);
                UpdateEnabled(w, st);
                return 0;
            }
            if (id >= IDC_NAV0 && id < IDC_NAV0 + kPages) { ShowPage(w, st, id - IDC_NAV0); return 0; }
            if (id >= IDC_THEME0 && id < IDC_THEME0 + 3) {   // Dark / Light / Mono
                const std::wstring was = st->cfg.theme;
                st->cfg.theme = kThemeNames[id - IDC_THEME0];
                st->cfg.dark_mode = st->cfg.theme != L"light";
                if (st->cfg.theme == L"mono") st->cfg.accent_color = L"#E2E8F0";                       // silver on black
                else if (was == L"mono" && AccentRGB(st->cfg) == kMonoAccent) st->cfg.accent_color = L"#38BDF8";   // back to Quasar Cyan
                if (st->cfg.theme != was) ApplyTheme(w, st);
                return 0;
            }
            if (id >= IDC_SWATCH0 && id < IDC_SWATCH0 + kNumSwatches) {
                wchar_t b[16];
                swprintf_s(b, L"#%06X", kSwatches[id - IDC_SWATCH0]);
                if (st->cfg.accent_color != b) { st->cfg.accent_color = b; ApplyTheme(w, st); }
                return 0;
            }
            if (IsEditBox(id) && (HIWORD(wp) == EN_SETFOCUS || HIWORD(wp) == EN_KILLFOCUS)) {   // the frame shows focus
                for (auto& it : st->items) if (it.h == (HWND)lp) { RECT r = Px({ it.dip.left - 8, it.dip.top - 6, it.dip.right + 6, it.dip.bottom + 6 }, st->dpi); InvalidateRect(w, &r, FALSE); }
                return 0;
            }
            if (id == IDC_AIPROVIDER && HIWORD(wp) == CBN_SELCHANGE) SetDlgItemTextW(w, IDC_AIMODEL, L"");   // ids differ per provider
            if ((id == IDC_AIPROVIDER || id == IDC_AIMODE || id == IDC_SHARETARGET) && HIWORD(wp) == CBN_SELCHANGE) { UpdateEnabled(w, st); UpdateAiTexts(w, st); return 0; }
            if (id == IDC_CORNER && HIWORD(wp) == CBN_SELCHANGE) { InvalidatePreview(w, st); return 0; }
            switch (id) {
                case IDC_AIEXTRAS: SetFold(w, st, kFoldAi, !st->foldOpen[kFoldAi]); return 0;
                case IDC_ADVAUDIO: SetFold(w, st, kFoldAudio, !st->foldOpen[kFoldAudio]); return 0;
                case IDC_GALLERY: case IDC_GALLERY + 1000: RequestOpenGallery(); return 0;
                case IDC_AITEST: StartAiTest(w, st); return 0;
                case IDC_WEBHOOKCLEAR:
                    SetDlgItemTextW(w, IDC_WEBHOOK, L"");
                    st->webhookCleared = true;
                    UpdateAiTexts(w, st);
                    return 0;
                case IDC_AIFORGET:
                    SetDlgItemTextW(w, IDC_AIKEY, L"");
                    st->aiKeyCleared = true;
                    UpdateAiTexts(w, st);
                    return 0;
                case IDC_AIDEPS: {
                    std::wstring what = st->needPython && st->needFfmpeg ? L"Python 3.12 and FFmpeg" : st->needPython ? L"Python 3.12" : L"FFmpeg";
                    std::wstring m = L"This opens PowerShell and installs " + what + L" for your user with winget (Microsoft's package manager). "
                                     L"Their license agreements are accepted automatically.\n\nWhen it finishes, press Test Setup again.";
                    if (MessageBoxW(w, m.c_str(), L"Install Python & FFmpeg", MB_OKCANCEL | MB_ICONINFORMATION) == IDOK &&
                        !LaunchDependencyInstaller(st->needPython, st->needFfmpeg))
                        MessageBoxW(w, L"Couldn't start PowerShell.", L"Buffer", MB_ICONWARNING);
                    return 0;
                }
                case IDC_INSTALL: {   // save what's in this window first: installing restarts Buffer from the new place
                    Config n;
                    if (!Collect(w, st, n)) return 0;
                    auto cb = st->onSave;
                    DestroyWindow(w);
                    if (cb) cb(n);
                    RequestInstall();
                    return 0;
                }
                case IDC_UNINSTALL: RequestUninstall(); return 0;
                case IDC_CUSTOMCOLOR: {
                    static COLORREF custom[16] = {};
                    CHOOSECOLORW cc{ sizeof cc };
                    cc.hwndOwner = w;
                    cc.rgbResult = AccentColorRef(st->cfg);
                    cc.lpCustColors = custom;
                    cc.Flags = CC_FULLOPEN | CC_RGBINIT;
                    if (ChooseColorW(&cc)) {
                        wchar_t b[16];
                        swprintf_s(b, L"#%02X%02X%02X", GetRValue(cc.rgbResult), GetGValue(cc.rgbResult), GetBValue(cc.rgbResult));
                        st->cfg.accent_color = b;
                        ApplyTheme(w, st);
                    }
                    return 0;
                }
                case IDC_OPENFOLDER: ShellExecuteW(w, L"open", st->folder.c_str(), nullptr, nullptr, SW_SHOWNORMAL); return 0;
                case IDC_AUTOTUNE: AutoTune(w, st); return 0;
                case IDC_ICONPICK: {
                    wchar_t file[MAX_PATH] = {};
                    OPENFILENAMEW of{ sizeof of };
                    of.hwndOwner = w;
                    of.lpstrFilter = L"Icons and images (*.png, *.ico)\0*.png;*.ico;*.jpg;*.jpeg;*.bmp;*.gif\0All files\0*.*\0";
                    of.lpstrFile = file;
                    of.nMaxFile = MAX_PATH;
                    of.lpstrTitle = L"Choose your icon";
                    of.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
                    if (GetOpenFileNameW(&of)) {
                        if (!IsReadableImage(file)) { MessageBoxW(w, L"That file couldn't be read as an image. Try a .png or .ico.", L"Buffer", MB_ICONWARNING); return 0; }
                        st->cfg.custom_icon = file;
                        ApplyTheme(w, st, false);   // window icons + preview update right away; tray/popup on Save
                    }
                    return 0;
                }
                case IDC_ICONRESET: st->cfg.custom_icon.clear(); ApplyTheme(w, st, false); return 0;
                case IDOK: {
                    Config n;
                    if (!Collect(w, st, n)) return 0;
                    auto cb = st->onSave;
                    DestroyWindow(w);   // close first so the hotkeys are free to re-register
                    if (cb) cb(n);
                    return 0;
                }
                case IDCANCEL: DestroyWindow(w); return 0;
            }
            if (HIWORD(wp) == CBN_SELCHANGE) InvalidateRect(w, nullptr, FALSE);
            break;
        }
        case WM_AITESTED: {
            std::unique_ptr<AiTestResult> r((AiTestResult*)lp);
            if (st) ShowAiResult(w, st, *r);
            return 0;
        }
        case WM_DPICHANGED: {
            EndFade(w, st);
            st->dpi = HIWORD(wp);
            RECT* r = (RECT*)lp;
            SetWindowPos(w, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
            Layout(w, st);
            return 0;
        }
        case WM_MOVING: case WM_SIZE:   // the fade is short; a move or resize just finishes it
            if (st && st->fadeOverlay) EndFade(w, st);
            break;
        case WM_CLOSE: DestroyWindow(w); return 0;
        case WM_NCDESTROY:
            if (st) {
                auto closed = st->onClosed;
                EndFade(w, st, false);
                KillTimer(w, kCamTimer);
                WebcamPreviewWanted(false);
                for (HFONT f : { st->font, st->fontBold, st->fontSmall, st->fontIcon, st->fontMono, st->fontTitle }) if (f) DeleteObject(f);
                for (HBRUSH b : { st->cardBrush, st->ctrlBrush, st->oldCard, st->oldCtrl }) if (b) DeleteObject(b);
                if (st->iconSmall) DestroyIcon(st->iconSmall);
                if (st->iconBig) DestroyIcon(st->iconBig);
                if (st->iconPreview) DestroyIcon(st->iconPreview);
                if (st->ambient) DeleteObject(st->ambient);
                if (st->gdip) G::GdiplusShutdown(st->gdip);
                delete st;
                SetWindowLongPtrW(w, GWLP_USERDATA, 0);
                if (closed) closed();
            }
            return 0;
    }
    return DefWindowProcW(w, msg, wp, lp);
}

}  // namespace

void ShowSettingsPage(HWND w, int page) { if (State* st = St(w)) ShowPage(w, st, page); }

HWND OpenSettingsWindow(HINSTANCE inst, const Config& current, void (*onSave)(const Config&), void (*onClosed)(), void (*onLook)(const Config&)) {
    static bool registered = false;
    if (!registered) {
        INITCOMMONCONTROLSEX icc{ sizeof icc, ICC_STANDARD_CLASSES };
        InitCommonControlsEx(&icc);
        WNDCLASSW wc{};
        wc.lpfnWndProc = SettingsProc;
        wc.hInstance = inst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"BufferSettings";
        RegisterClassW(&wc);
        WNDCLASSW hc{};
        hc.lpfnWndProc = HotkeyBoxProc;
        hc.hInstance = inst;
        hc.hCursor = LoadCursorW(nullptr, IDC_IBEAM);
        hc.lpszClassName = L"BufferHotkeyBox";
        RegisterClassW(&hc);
        WNDCLASSW sc{};
        sc.lpfnWndProc = SliderProc;
        sc.hInstance = inst;
        sc.hCursor = LoadCursorW(nullptr, IDC_HAND);
        sc.lpszClassName = L"BufferSlider";
        RegisterClassW(&sc);
        WNDCLASSW fc{};
        fc.lpfnWndProc = FadeOverlayProc;
        fc.hInstance = inst;
        fc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        fc.lpszClassName = L"BufferFadeOverlay";
        RegisterClassW(&fc);
        registered = true;
    }
    auto st = new State();
    st->cfg = current;
    st->camRunning = current.webcam_enabled;
    st->onSave = onSave;
    st->onClosed = onClosed;
    st->onLook = onLook;
    st->folder = ReplayFolder(current);
    G::GdiplusStartupInput gi;
    G::GdiplusStartup(&st->gdip, &gi, nullptr);

    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN;
    // WS_EX_COMPOSITED: double-buffers the window and its children together, so drags don't flicker.
    HWND w = CreateWindowExW(WS_EX_COMPOSITED, L"BufferSettings", L"Buffer \x2014 Settings", style,
                             CW_USEDEFAULT, CW_USEDEFAULT, 100, 100, nullptr, nullptr, inst, nullptr);
    if (!w) { G::GdiplusShutdown(st->gdip); delete st; return nullptr; }
    st->dpi = GetDpiForWindow(w);
    SetWindowLongPtrW(w, GWLP_USERDATA, (LONG_PTR)st);
    st->th = ThemeFor(current);
    st->acc = AccentColorRef(current);
    st->cardBrush = CreateSolidBrush(st->th.card);
    st->ctrlBrush = CreateSolidBrush(st->th.ctrl);
    Build(w, st);
    Layout(w, st);
    ApplyTheme(w, st, false);
    WebcamPreviewWanted(true);   // the running camera keeps a thumbnail for the preview while this window is open
    UpdateEnabled(w, st);
    UpdateAiTexts(w, st);
    ShowPage(w, st, 0);
    SendMessageW(w, WM_CHANGEUISTATE, MAKEWPARAM(UIS_SET, UISF_HIDEFOCUS), 0);

    RECT r{ 0, 0, S(kClientW, st->dpi), S(kClientH, st->dpi) };
    AdjustWindowRectExForDpi(&r, style, FALSE, 0, st->dpi);
    RECT wa;
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    int ww = r.right - r.left, wh = r.bottom - r.top;
    SetWindowPos(w, nullptr, wa.left + std::max(0L, (wa.right - wa.left - ww) / 2), wa.top + std::max(0L, (wa.bottom - wa.top - wh) / 2), ww, wh, SWP_NOZORDER);
    ShowWindow(w, SW_SHOW);
    SetForegroundWindow(w);
    return w;
}
