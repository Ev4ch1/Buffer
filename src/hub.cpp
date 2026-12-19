// Buffer mini pad (Control Hub): one borderless Direct2D window with no child controls. Status badge (click
// to pause / resume) with the buffer meter, a primary Record button, three Clip pills (Clip 1 / 2 / 3, each
// with its hotkey and length), the Clip Gallery, Settings and Hide to tray. It follows the Dark / Light / Mono
// theme and the accent colour, cross-fading on a change (also while Settings previews one).
// Opaque software render target (D2D1_ALPHA_MODE_IGNORE, cleared to an opaque colour; no layered window).
// Hover/press transitions run on a timer only while something moves; closing destroys every D2D object, so
// capture continues in the tray with no UI cost at all.
#include "ui.h"
#include <commctrl.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <wincodec.h>
#include <windowsx.h>
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace {
using namespace ui;

enum Item { kNone = -1, kMin, kClose, kPill, kRec, kClip1, kClip2, kClip3, kGallery, kSettings, kHide, kStartup, kWelcomeOk, kInstall, kItems };
constexpr int kTabOrder[] = { kRec, kClip1, kClip2, kClip3, kPill, kGallery, kWelcomeOk, kInstall, kSettings, kHide, kStartup };
constexpr UINT WM_HUBREFRESH = WM_APP + 1;
constexpr UINT_PTR kTick = 1, kAfterClip = 2, kAnim = 3, kFade = 4, kIntro = 5;
// Entrance (each time the pad opens): the blocks fade in and rise 8 dip, top to bottom, 35 ms apart, 220 ms each;
// the logo's accretion disk turns once. About 0.5 s in all; skipped when Windows animations are turned off.
constexpr double kIntroStagger = 0.035, kIntroDur = 0.22, kIntroSpin = 0.5;
constexpr float kIntroRise = 8;
constexpr int kIntroBands = 7;

// ---- layout (dip): 500 wide, 28 dip side padding, 16 dip between blocks; the height grows for the
// welcome card / install banner. Hierarchy top to bottom: status, Record (primary), Clip 1/2/3, Gallery.
constexpr float kW = 500, kPad = 28, kHeaderH = 80, kGap = 16;
constexpr float kTextX = kPad + 56;   // header text, right of the logo
constexpr D2D1_RECT_F kStatusCard{ kPad, 84, kW - kPad, 150 };
constexpr D2D1_RECT_F kRecR{ kPad, 150 + kGap, kW - kPad, 150 + kGap + 60 };          // 166..226
constexpr float kPillTop = 226 + kGap, kPillH = 76, kPillGap = 12;                   // 242..318
constexpr D2D1_RECT_F kGalleryR{ kPad, 318 + kGap, kW - kPad, 318 + kGap + 56 };      // 334..390
constexpr float kExtraTop = 390 + kGap;   // welcome card / install banner go here
constexpr float kWelcomeH = 108, kBannerH = 34, kFootH = 34;
constexpr D2D1_RECT_F kMinR{ kW - kPad - 66, 26, kW - kPad - 36, 48 };
constexpr D2D1_RECT_F kCloseR{ kW - kPad - 30, 26, kW - kPad, 48 };

bool g_welcome = false, g_banner = false;
float ExtraH() { return (g_welcome ? kWelcomeH + kGap : 0.0f) + (g_banner ? kBannerH + kGap : 0.0f); }
float FootTop() { return kExtraTop + ExtraH() + 4; }
float HubH() { return FootTop() + kFootH + 26; }
D2D1_RECT_F WelcomeRect() { return { kPad, kExtraTop, kW - kPad, kExtraTop + kWelcomeH }; }
D2D1_RECT_F WelcomeOkRect() { const auto r = WelcomeRect(); return { r.right - 86, r.top + 12, r.right - 14, r.top + 34 }; }
D2D1_RECT_F BannerRect() { const float y = kExtraTop + (g_welcome ? kWelcomeH + kGap : 0.0f); return { kPad, y, kW - kPad, y + kBannerH }; }
D2D1_RECT_F InstallRect() { const auto b = BannerRect(); return { b.right - 8 - 70, b.top + 6, b.right - 8, b.bottom - 6 }; }
D2D1_RECT_F HideRect() { return { kW - kPad - 116, FootTop(), kW - kPad, FootTop() + kFootH }; }
D2D1_RECT_F SettingsRect() { const auto h = HideRect(); return { h.left - 10 - 100, FootTop(), h.left - 10, FootTop() + kFootH }; }
D2D1_RECT_F StartupRect() { return { kPad, FootTop(), SettingsRect().left - 12, FootTop() + kFootH }; }
D2D1_RECT_F PillRect(int i) {
    const float bw = (kW - 2 * kPad - 2 * kPillGap) / 3, x = kPad + i * (bw + kPillGap);
    return { x, kPillTop, i == 2 ? kW - kPad : x + bw, kPillTop + kPillH };
}

struct Hub {
    HubHooks hooks{};
    HubStatus s;
    UINT dpi = 96;
    HWND w = nullptr, tip = nullptr;
    Gfx g;
    ComPtr<ID2D1HwndRenderTarget> rt;
    ComPtr<ID2D1SolidColorBrush> brush;
    ComPtr<ID2D1Bitmap> backdrop, lightGrid, logo, layer;   // layer = everything but the live status pill
    std::wstring logoKey, layerKey;
    bool backdropMono = false;
    float backdropH = 0;
    ComPtr<IDWriteTextFormat> fTitle, fVer, fSub, fBody, fSmall, fAct, fKey, fBtn, fMono, fRec, fPillT, fPillS, fIcon;
    HICON iconSmall = nullptr, iconBig = nullptr;
    std::wstring iconKey = L"\x1";
    bool startup = false;
    ULONGLONG galleryCheck = 0;
    size_t clipCount = 0;
    std::wstring newest;   // "Today 14:02" of the newest clip
    ThemeFade fade;
    Animator anim;
    AnimFloat hover[kItems], press[kItems], toggle;
    int hot = kNone, down = kNone, focus = kRec;
    bool keyboardFocus = false, tracking = false;
    D2D1_RECT_F pillR{};
    double introT0 = -1;              // entrance start (Now()); < 0 = not playing
    bool introDrawing = false;        // DrawStatic is filling the entrance layer: no base, backdrop or logo
    ComPtr<ID2D1Bitmap> introLayer;   // the finished pad on transparent, sliced into bands while it plays
};
Hub* H(HWND w) { return (Hub*)GetWindowLongPtrW(w, GWLP_USERDATA); }
int S(float v, UINT dpi) { return (int)std::lround(v * dpi / 96.0f); }
D2D1_COLOR_F Accent(Hub* h) { return Hex(AccentRGB(h->s.cfg)); }

std::wstring EncoderName(const std::wstring& tag) {   // "INTEL QSV" -> "Intel Quick Sync" etc.
    if (tag == L"INTEL QSV") return L"Intel Quick Sync";
    if (tag == L"NVENC") return L"NVIDIA NVENC";
    if (tag == L"AMD AMF") return L"AMD AMF";
    if (tag == L"CPU H.264") return L"CPU encoder";
    if (tag.empty()) return L"No encoder";
    return L"Hardware encoder";
}
std::wstring Duration(int secs) {   // 120 -> "2m", 90 -> "1m 30s", 45 -> "45s"
    wchar_t b[24];
    if (secs >= 60 && secs % 60 == 0) swprintf_s(b, L"%dm", secs / 60);
    else if (secs > 60) swprintf_s(b, L"%dm %ds", secs / 60, secs % 60);
    else swprintf_s(b, L"%ds", secs);
    return b;
}
std::wstring MinSec(double secs) {
    const int t = std::max(0, (int)std::lround(secs));
    wchar_t b[16];
    swprintf_s(b, L"%d:%02d", t / 60, t % 60);
    return b;
}
std::wstring RecClock(double s) {   // 0:07, 12:34, 1:02:03
    const int t = (int)std::max(0.0, s);
    wchar_t b[32];
    if (t >= 3600) swprintf_s(b, L"%d:%02d:%02d", t / 3600, t / 60 % 60, t % 60);
    else swprintf_s(b, L"%d:%02d", t / 60, t % 60);
    return b;
}
int ClipSecs(const HubStatus& s, int i) { return i == 0 ? std::max(1, s.cfg.buffer_seconds) : i == 1 ? s.cfg.short_clip_seconds : s.cfg.clip3_seconds; }
const std::wstring& ClipKey(const HubStatus& s, int i) { return i == 0 ? s.cfg.hotkey : i == 1 ? s.cfg.short_clip_hotkey : s.cfg.clip3_hotkey; }

// ---- startup shortcut (shell:startup\Buffer.lnk -> Buffer.exe --minimized)
std::wstring StartupLink() {
    PWSTR p = nullptr;
    std::wstring r;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Startup, 0, nullptr, &p))) r = p;
    CoTaskMemFree(p);
#ifdef RB_TEST_INSTANCE
    return r.empty() ? r : r + L"\\Buffer (test build).lnk";
#else
    return r.empty() ? r : r + L"\\Buffer.lnk";
#endif
}

// ---- the Clip Gallery row: how many clips, and when the newest was saved
void RefreshGalleryInfo(Hub* h) {
    auto clips = ListClips(ReplayFolder(h->s.cfg));
    h->clipCount = clips.size();
    h->newest.clear();
    if (clips.empty()) return;
    FILETIME lt; SYSTEMTIME st, now;
    FileTimeToLocalFileTime(&clips[0].time, &lt);
    FileTimeToSystemTime(&lt, &st);
    GetLocalTime(&now);
    static const wchar_t* mon[] = { L"Jan", L"Feb", L"Mar", L"Apr", L"May", L"Jun", L"Jul", L"Aug", L"Sep", L"Oct", L"Nov", L"Dec" };
    wchar_t b[48];
    if (st.wYear == now.wYear && st.wMonth == now.wMonth && st.wDay == now.wDay) swprintf_s(b, L"today %02d:%02d", st.wHour, st.wMinute);
    else swprintf_s(b, L"%s %d", mon[(st.wMonth + 11) % 12], st.wDay);
    h->newest = b;
}

// ---- status badge: "● Background Recording | ❚❚" (click to pause), "● Background Recording Paused | ▶" (click to resume)
std::wstring BadgeText(const HubStatus& s) {
    return !s.videoUp ? L"Capture error" : s.userPaused ? L"Background Recording Paused" : s.paused ? L"Waiting for game" : L"Background Recording";
}
D2D1_COLOR_F BadgeDot(const HubStatus& s, const Pal& pal) { return !s.videoUp ? Hex(kBad) : s.userPaused ? Hex(kWarn) : s.paused ? pal.sub : Hex(kGood); }
bool Capturing(const HubStatus& s) { return s.videoUp && !s.paused && !s.userPaused; }

D2D1_RECT_F ItemRect(Hub* h, int i) {
    switch (i) {
        case kMin: return kMinR;
        case kClose: return kCloseR;
        case kPill: return h->pillR;
        case kRec: return kRecR;
        case kClip1: case kClip2: case kClip3: return PillRect(i - kClip1);
        case kGallery: return kGalleryR;
        case kSettings: return SettingsRect();
        case kHide: return HideRect();
        case kStartup: return StartupRect();
        case kWelcomeOk: return g_welcome ? WelcomeOkRect() : D2D1_RECT_F{};
        case kInstall: return g_banner ? InstallRect() : D2D1_RECT_F{};
    }
    return {};
}
int HitTest(Hub* h, D2D1_POINT_2F p) {
    for (int i = 0; i < kItems; i++) if (Inside(ItemRect(h, i), p)) return i;
    return kNone;
}
D2D1_POINT_2F Dip(Hub* h, LPARAM lp) { return { GET_X_LPARAM(lp) * 96.0f / h->dpi, GET_Y_LPARAM(lp) * 96.0f / h->dpi }; }

void PlacePill(Hub* h) {
    const float tw = h->fSmall ? h->g.Width(h->fSmall.Get(), BadgeText(h->s)) : 80;
    const float pw = 12 + 8 + 8 + tw + 10 + 1 + 9 + 10 + 12;
    const float top = kStatusCard.top + 12;
    h->pillR = { kStatusCard.left + 14, top, kStatusCard.left + 14 + pw, top + 28 };
    if (h->tip) {
        TTTOOLINFOW ti{ TTTOOLINFOW_V2_SIZE };
        ti.hwnd = h->w;
        ti.uId = 1;
        ti.rect = ToPx(h->pillR, h->dpi);
        SendMessageW(h->tip, TTM_NEWTOOLRECTW, 0, (LPARAM)&ti);
        ti.lpszText = (LPWSTR)(h->s.userPaused ? L"Resume Background Recording" : L"Pause Background Recording (capture and encoding stop until you resume)");
        SendMessageW(h->tip, TTM_UPDATETIPTEXTW, 0, (LPARAM)&ti);
    }
}

// Taskbar / Alt+Tab icons (HICONs) follow the theme colour; inside the window the logo is a D2D bitmap.
void LoadIcons(Hub* h) {
    wchar_t key[32];
    swprintf_s(key, L"|%06X", AccentRGB(h->s.cfg));
    if (h->iconKey == h->s.cfg.custom_icon + key && h->iconSmall) return;
    h->iconKey = h->s.cfg.custom_icon + key;
    const COLORREF tint = AccentColorRef(h->s.cfg);
    SendMessageW(h->w, WM_SETICON, ICON_SMALL, 0);
    SendMessageW(h->w, WM_SETICON, ICON_BIG, 0);
    for (HICON* i : { &h->iconSmall, &h->iconBig }) if (*i) { DestroyIcon(*i); *i = nullptr; }
    h->iconSmall = LoadAppIconFrom(h->s.cfg.custom_icon, GetSystemMetricsForDpi(SM_CXSMICON, h->dpi), tint);
    h->iconBig = LoadAppIconFrom(h->s.cfg.custom_icon, GetSystemMetricsForDpi(SM_CXICON, h->dpi), tint);
    SendMessageW(h->w, WM_SETICON, ICON_SMALL, (LPARAM)h->iconSmall);
    SendMessageW(h->w, WM_SETICON, ICON_BIG, (LPARAM)h->iconBig);
}

// ---- Direct2D resources (device-dependent ones are rebuilt after a device loss)
void MakeFormats(Hub* h) {
    auto& g = h->g;
    h->fTitle = g.Format(g.display, 20, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    h->fVer = g.Format(g.mono, 10.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
    h->fSub = g.Format(g.text, 12, DWRITE_FONT_WEIGHT_NORMAL);
    h->fBody = g.Format(g.text, 13, DWRITE_FONT_WEIGHT_NORMAL);
    h->fSmall = g.Format(g.text, 12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    h->fAct = g.Format(g.display, 15, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    h->fKey = g.Format(g.mono, 10.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
    h->fBtn = g.Format(g.text, 12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
    h->fMono = g.Format(g.mono, 12.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_TRAILING);
    h->fRec = g.Format(g.mono, 13, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    h->fPillT = g.Format(g.text, 13, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    h->fPillS = g.Format(g.mono, 12, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_TRAILING);
    h->fIcon = g.Format(L"Segoe MDL2 Assets", 15, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER);
}
void DropTarget(Hub* h) { h->introLayer.Reset(); h->layer.Reset(); h->backdrop.Reset(); h->lightGrid.Reset(); h->logo.Reset(); h->logoKey.clear(); h->brush.Reset(); h->rt.Reset(); }
bool EnsureTarget(Hub* h) {
    if (h->rt) return true;
    RECT rc;
    GetClientRect(h->w, &rc);
    // Software (CPU) rasterizer on purpose: a small card of cached bitmaps costs next to nothing, it never
    // touches the game's GPU, and some drivers (seen on Intel UHD) leak kernel handles for every hardware
    // device Direct2D creates and drops, which an on-demand window does on each open. Opaque: ALPHA_MODE_IGNORE.
    auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,
                                              D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), (float)h->dpi, (float)h->dpi);
    auto hp = D2D1::HwndRenderTargetProperties(h->w, D2D1::SizeU(rc.right, rc.bottom), D2D1_PRESENT_OPTIONS_IMMEDIATELY);
    if (FAILED(h->g.d2d->CreateHwndRenderTarget(props, hp, &h->rt))) return false;
    h->rt->CreateSolidColorBrush(Hex(kText), &h->brush);
    return true;
}
void EnsureBitmaps(Hub* h, ID2D1RenderTarget* rt) {
    if (!h->backdrop || h->backdropMono != Mono() || h->backdropH != HubH()) {   // once per size / DPI / device / theme
        h->backdropMono = Mono();
        h->backdropH = HubH();
        h->backdrop = CacheBackdrop(rt, h->g.d2d.Get(), kW, HubH(), kW - 104, 14, 1.0f, 1.0f);
        h->lightGrid = CacheLightGrid(rt, kW, HubH(), kW - 104, 14, 1.0f);
    }
    wchar_t key[48];
    swprintf_s(key, L"|%06X|%u", AccentRGB(h->s.cfg), h->dpi);
    if (!h->logo || h->logoKey != h->s.cfg.custom_icon + key) {
        h->logoKey = h->s.cfg.custom_icon + key;
        h->logo = LogoBitmap(rt, h->s.cfg.custom_icon, S(46 * 1.25f, h->dpi), AccentColorRef(h->s.cfg));
    }
}

// ---- painting
void FocusRing(Painter& p, Hub* h, int item, float rad, D2D1_COLOR_F accent) {
    if (h->keyboardFocus && h->focus == item && GetFocus() == h->w)
        p.Stroke(Inflate(ItemRect(h, item), 3), rad + 3, Alpha(accent, 0.9f), 1.5f);
}
void Card(Painter& p, const Pal& pal, D2D1_RECT_F r, float rad, float hv = 0, float pr = 0, D2D1_COLOR_F acc = {}) {
    D2D1_COLOR_F fill = Mix(pal.card, pal.cardHi, hv);
    if (pr > 0) fill = Mix(fill, pal.base, pr * 0.6f);
    p.Fill(r, rad, fill);
    p.Stroke(r, rad, acc.a > 0 ? Mix(pal.edge, acc, hv * 0.7f) : pal.edge);
    p.Line({ r.left + rad, r.top + 1.0f }, { r.right - rad, r.top + 1.0f }, Alpha(pal.wash, 0.035f + 0.03f * hv), 1);   // brushed top edge
}
void Chrome(Painter& p, const Pal& pal, D2D1_RECT_F r, bool close, float hv, float pr) {
    const float rad = (r.bottom - r.top) / 2;
    D2D1_COLOR_F fill = Alpha(pal.wash, 0.03f + 0.07f * hv);
    if (close) fill = Mix(fill, Hex(kBad, 0.85f), hv);
    if (pr > 0) fill = Mix(fill, Alpha(pal.wash, 0.2f), pr * 0.5f);
    p.Fill(r, rad, fill);
    p.Stroke(r, rad, Alpha(pal.edge, 0.9f - 0.5f * hv));
    const D2D1_POINT_2F c{ (r.left + r.right) / 2, (r.top + r.bottom) / 2 };
    const D2D1_COLOR_F ink = close && hv > 0.5f ? Hex(0xFFFFFF) : Mix(pal.sub, pal.text, hv);
    if (!close) p.Line({ c.x - 4.5f, c.y + 0.5f }, { c.x + 4.5f, c.y + 0.5f }, ink, 1.3f);
    else { p.Line({ c.x - 3.6f, c.y - 3.6f }, { c.x + 3.6f, c.y + 3.6f }, ink, 1.3f); p.Line({ c.x - 3.6f, c.y + 3.6f }, { c.x + 3.6f, c.y - 3.6f }, ink, 1.3f); }
}

// The status pill and its halo: the only thing redrawn on halo frames (over the cached layer).
void DrawPill(Hub* h, ID2D1RenderTarget* rt, Painter& p, const Pal& pal, double now) {
    const D2D1_COLOR_F accent = Accent(h);
    const bool cap = Capturing(h->s);
    const D2D1_COLOR_F dot = BadgeDot(h->s, pal);
    const D2D1_RECT_F r = h->pillR;
    const float hv = h->hover[kPill].cur, pr = h->press[kPill].cur, rad = (r.bottom - r.top) / 2;
    if (cap) {   // slow breathing halo, only while capturing with the hub open
        const float ph = (float)std::fmod(now, 2.4) / 2.4f;
        const float breathe = 0.5f - 0.5f * std::cos(ph * 6.2831853f);
        p.Glow(r, rad, Hex(kGood), 0.08f + 0.08f * breathe, 2 + 3 * breathe);
    }
    p.Fill(r, rad, Mix(pal.base, pal.cardHi, hv * 0.9f - pr * 0.4f));
    p.Stroke(r, rad, Mix(pal.edge, accent, hv * 0.7f));
    const float cy = (r.top + r.bottom) / 2;
    float x = r.left + 12;
    if (cap) {
        const float ph = (float)std::fmod(now, 1.6) / 1.6f;
        p.Circle({ x + 4, cy }, 4 + 5 * ph, Alpha(dot, 0.30f * (1 - ph)));
    }
    p.Circle({ x + 4, cy }, 3.5f, dot);
    x += 16;
    const float tw = h->g.Width(h->fSmall.Get(), BadgeText(h->s));
    h->g.Text(rt, h->brush.Get(), h->fSmall.Get(), BadgeText(h->s), { x, r.top, x + tw + 2, r.bottom }, pal.text);
    x += tw + 10;
    p.Line({ x + 0.5f, r.top + 7 }, { x + 0.5f, r.bottom - 7 }, pal.edge, 1);
    x += 10;
    if (h->s.userPaused) {   // play: resume
        ComPtr<ID2D1PathGeometry> tri;
        ComPtr<ID2D1GeometrySink> sk;
        if (SUCCEEDED(p.f->CreatePathGeometry(&tri)) && SUCCEEDED(tri->Open(&sk))) {
            sk->BeginFigure({ x + 1, cy - 5 }, D2D1_FIGURE_BEGIN_FILLED);
            D2D1_POINT_2F pts[] = { { x + 1, cy + 5 }, { x + 9.5f, cy } };
            sk->AddLines(pts, 2);
            sk->EndFigure(D2D1_FIGURE_END_CLOSED);
            sk->Close();
            rt->FillGeometry(tri.Get(), p.Brush(Hex(kGood)));
        }
    } else {
        const D2D1_COLOR_F c = Mix(pal.sub, pal.text, hv);
        p.Fill({ x + 1, cy - 5, x + 4, cy + 5 }, 1, c);
        p.Fill({ x + 7, cy - 5, x + 10, cy + 5 }, 1, c);
    }
    FocusRing(p, h, kPill, rad, accent);
}

// Record: the primary block (accent; red while a recording runs), hotkey keycaps on the right.
void DrawRecord(Hub* h, ID2D1RenderTarget* rt, Painter& p, const Pal& pal) {
    const float hv = h->hover[kRec].cur, pr = h->press[kRec].cur;
    D2D1_RECT_F r = kRecR;
    r.top += pr * 1.5f;
    r.bottom += pr * 1.5f;
    const D2D1_COLOR_F tone = h->s.recording ? Hex(kBad) : Accent(h);
    p.Glow(r, 10, tone, 0.10f + 0.16f * hv - 0.08f * pr, 4 + 4 * hv);
    p.FillV(r, 10, Mix(tone, Hex(0xFFFFFF), 0.06f + 0.10f * hv - 0.08f * pr), Mix(tone, Hex(0x000000), 0.16f + 0.10f * pr));
    p.Line({ r.left + 10, r.top + 1.5f }, { r.right - 10, r.top + 1.5f }, Hex(0xFFFFFF, 0.30f + 0.15f * hv), 1);
    const D2D1_COLOR_F ink = OnColor(tone);
    const float cx = r.left + 28, cy = (r.top + r.bottom) / 2;
    p.Circle({ cx, cy }, 15, Alpha(Hex(0x000000), 0.14f));   // icon well
    if (h->s.recording) p.Fill({ cx - 6, cy - 6, cx + 6, cy + 6 }, 2, ink);   // stop square
    else { p.Circle({ cx, cy }, 8, Hex(0xFFFFFF, 0.95f)); p.Circle({ cx, cy }, 5.5f, Mix(Hex(0xC8364F), Hex(kBad), hv)); }
    const std::wstring title = h->s.recording ? L"Stop recording  " + RecClock(h->s.recordSeconds) : L"Record";
    h->g.Text(rt, h->brush.Get(), h->s.recording ? h->fRec.Get() : h->fAct.Get(), title, { r.left + 54, r.top + 9, r.right - 150, r.top + 32 }, ink,
              h->s.recording);
    h->g.Text(rt, h->brush.Get(), h->fSub.Get(), h->s.recording ? L"Saving straight to disk" : L"Start / stop a full recording to disk",
              { r.left + 54, r.top + 31, r.right - 150, r.bottom - 9 }, Alpha(ink, 0.78f));
    const std::wstring& key = h->s.cfg.record_hotkey;
    if (key.empty()) h->g.Text(rt, h->brush.Get(), h->fSub.Get(), L"no hotkey", { r.right - 140, r.top, r.right - 16, r.bottom }, Alpha(ink, 0.8f));
    else {
        const float w = Keycaps(h->g, p, h->fKey.Get(), key, 0, 0, 20, ink, ink, ink, true);
        Keycaps(h->g, p, h->fKey.Get(), key, r.right - 16 - w, cy - 10, 20, ink, Alpha(Hex(0x000000), 0.20f), Alpha(ink, 0.35f));
    }
    FocusRing(p, h, kRec, 10, tone);
}

// Clip 1 / 2 / 3: "Clip 1   2m" over its hotkey keycaps.
void DrawClipPill(Hub* h, ID2D1RenderTarget* rt, Painter& p, const Pal& pal, int i) {
    const int item = kClip1 + i;
    const float hv = h->hover[item].cur, pr = h->press[item].cur;
    D2D1_RECT_F r = PillRect(i);
    r.top += pr * 1.5f;
    r.bottom += pr * 1.5f;
    const D2D1_COLOR_F acc = Accent(h);
    Card(p, pal, r, 12, hv, pr, acc);
    p.Fill({ r.left + 1, r.top + 14, r.left + 3, r.top + 30 }, 1, Mix(Alpha(acc, 0.55f), acc, hv));   // accent index mark
    // row 1: title left, duration badge right; row 2: hotkey caps
    h->g.Text(rt, h->brush.Get(), h->fPillT.Get(), L"Clip " + std::to_wstring(i + 1), { r.left + 14, r.top + 11, r.right - 56, r.top + 33 }, pal.text);
    const std::wstring dur = Duration(ClipSecs(h->s, i));
    const float dw = h->g.Width(h->fPillS.Get(), dur) + 16;
    const D2D1_RECT_F badge{ r.right - 12 - dw, r.top + 12, r.right - 12, r.top + 32 };
    p.Fill(badge, 10, Mix(Alpha(acc, 0.13f), Alpha(acc, 0.22f), hv));
    p.Stroke(badge, 10, Alpha(acc, 0.30f + 0.25f * hv));
    h->g.Text(rt, h->brush.Get(), h->fPillS.Get(), dur, { badge.left + 4, badge.top, badge.right - 8, badge.bottom },
              Mix(acc, pal.text, 0.25f + pal.light * 0.35f), true);
    const std::wstring& key = ClipKey(h->s, i);
    if (key.empty()) h->g.Text(rt, h->brush.Get(), h->fSub.Get(), L"no hotkey", { r.left + 14, r.bottom - 32, r.right - 10, r.bottom - 12 }, pal.muted);
    else Keycaps(h->g, p, h->fKey.Get(), key, r.left + 14, r.bottom - 31, 18, pal.sub, Alpha(pal.base, 0.9f), pal.edge);
    FocusRing(p, h, item, 12, acc);
}

void SmallButton(Hub* h, ID2D1RenderTarget* rt, Painter& p, const Pal& pal, int item, const wchar_t* label, bool strong) {
    const D2D1_COLOR_F accent = Accent(h);
    const float hv = h->hover[item].cur, pr = h->press[item].cur;
    const D2D1_RECT_F r = ItemRect(h, item);
    const float rad = (r.bottom - r.top) / 2;
    D2D1_COLOR_F fill = strong ? Mix(Alpha(accent, 0.14f), Alpha(accent, 0.28f), hv) : Mix(Alpha(pal.wash, 0.035f), Alpha(pal.wash, 0.09f), hv);
    if (pr > 0) fill = Mix(fill, Alpha(pal.wash, 0.2f), pr * 0.5f);
    p.Fill(r, rad, fill);
    p.Stroke(r, rad, strong ? Alpha(accent, 0.45f + 0.35f * hv) : Mix(pal.edge, accent, hv * 0.5f));
    h->g.Text(rt, h->brush.Get(), h->fBtn.Get(), label, r, strong ? Mix(accent, pal.text, pal.light * 0.4f + hv * 0.3f) : Mix(pal.sub, pal.text, 0.5f + hv * 0.5f));
    FocusRing(p, h, item, rad, accent);
}

// First run: what Buffer picked for this PC and the main hotkeys, until "Got it".
void DrawWelcome(Hub* h, ID2D1RenderTarget* rt, Painter& p, const Pal& pal, D2D1_COLOR_F accent) {
    const D2D1_RECT_F r = WelcomeRect();
    Card(p, pal, r, 10);
    p.Fill({ r.left + 1, r.top + 12, r.left + 3, r.bottom - 12 }, 1, accent);
    const float x = r.left + 16;
    h->g.Text(rt, h->brush.Get(), h->fBody.Get(), L"Welcome to Buffer \x2014 it's already recording", { x, r.top + 10, WelcomeOkRect().left - 8, r.top + 30 }, pal.text);
    const int hgt = h->s.vi.height ? h->s.vi.height : h->s.cfg.output_height;
    const int fps = h->s.vi.fps ? h->s.vi.fps : h->s.cfg.fps;
    wchar_t b[200];
    swprintf_s(b, L"Tuned for this PC: %s  \x00B7  %dp%d  \x00B7  %.1f Mbps", EncoderName(h->s.encoder).c_str(), hgt, fps, h->s.cfg.video_bitrate_kbps / 1000.0);
    h->g.Text(rt, h->brush.Get(), h->fSub.Get(), b, { x, r.top + 32, r.right - 14, r.top + 50 }, pal.sub);
    float cx = x;
    const float cy = r.top + 58;
    struct K { const std::wstring* key; std::wstring what; };
    for (const K& k : { K{ &h->s.cfg.hotkey, L"Clip " + Duration(std::max(1, h->s.cfg.buffer_seconds)) }, K{ &h->s.cfg.record_hotkey, std::wstring(L"Record") } }) {
        if (k.key->empty()) continue;
        cx += Keycaps(h->g, p, h->fKey.Get(), *k.key, cx, cy, 18, pal.text, Alpha(pal.wash, 0.06f), pal.edge) + 6;
        const float tw = h->g.Width(h->fSub.Get(), k.what);
        h->g.Text(rt, h->brush.Get(), h->fSub.Get(), k.what, { cx, cy, cx + tw + 2, cy + 18 }, pal.sub);
        cx += tw + 16;
    }
    h->g.Text(rt, h->brush.Get(), h->fSub.Get(), L"Clips go to Videos\\Replays. Closing this window keeps Buffer in the tray.",
              { x, r.bottom - 24, r.right - 14, r.bottom - 6 }, pal.muted);
    SmallButton(h, rt, p, pal, kWelcomeOk, L"Got it", true);
}

// The opaque base: theme colour, then the spacetime grid + TON 618 glow (the dark backdrop fades out towards
// Light while a dark-ink version fades in).
constexpr D2D1_POINT_2F kLogoC{ kPad + 22, 44 };
constexpr float kLogoSize = 48;
float LogoGlow(const Pal& pal) { return 0.7f * (1 - pal.light * 0.6f); }
void DrawBase(Hub* h, ID2D1RenderTarget* rt, const Pal& pal) {
    const float H_ = HubH();
    D2D1_COLOR_F bg = pal.base;
    bg.a = 1.0f;
    rt->Clear(bg);
    if (pal.light < 0.999f && h->backdrop)
        rt->DrawBitmap(h->backdrop.Get(), { 0, 0, kW, H_ }, 1.0f - pal.light, D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
    if (pal.light > 0.001f && h->lightGrid)
        rt->DrawBitmap(h->lightGrid.Get(), { 0, 0, kW, H_ }, pal.light, D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
}

// Everything else: rendered into the cached layer only when it changes (hover, state, the clock, a fade).
void DrawStatic(Hub* h, ID2D1RenderTarget* rt, Painter& p, const Pal& pal) {
    const D2D1_COLOR_F accent = Accent(h);
    const float H_ = HubH();
    rt->SetTransform(D2D1::Matrix3x2F::Identity());
    if (h->introDrawing) rt->Clear(D2D1::ColorF(0, 0, 0, 0));   // offscreen entrance layer: content only
    else DrawBase(h, rt, pal);

    // header: logo, name + version (or REC badge), encoder line, chrome
    if (!h->introDrawing) DrawLogo(p, h->logo.Get(), kLogoC, kLogoSize, accent, LogoGlow(pal));
    h->g.Text(rt, h->brush.Get(), h->fTitle.Get(), L"Buffer", { kTextX, 23, kTextX + 90, 47 }, pal.text);
    const float nameW = h->g.Width(h->fTitle.Get(), L"Buffer");
    const float bx = kTextX + nameW + 8;
    if (h->s.recording) {
        const std::wstring rt2 = L"REC  " + RecClock(h->s.recordSeconds);
        const float bw = h->g.Width(h->fRec.Get(), rt2) + 26;
        const D2D1_RECT_F b{ bx, 27, bx + bw, 44 };
        p.Fill(b, 8.5f, Mix(Hex(0x2A0B14, 0.95f), Hex(0xFDE8EC), pal.light));
        p.Stroke(b, 8.5f, Alpha(Hex(kBad), 0.8f));
        p.Circle({ b.left + 10, (b.top + b.bottom) / 2 }, 3.5f, Hex(kBad));
        h->g.Text(rt, h->brush.Get(), h->fRec.Get(), rt2, { b.left + 18, b.top, b.right - 4, b.bottom }, pal.text, true);
    } else {
        const std::wstring ver = std::wstring(L"v") + kBufferVersion;
        const float vw = h->g.Width(h->fVer.Get(), ver) + 12;
        const D2D1_RECT_F b{ bx, 29, bx + vw, 44 };
        p.Fill(b, 4, Alpha(pal.wash, 0.04f));
        p.Stroke(b, 4, pal.edge);
        h->g.Text(rt, h->brush.Get(), h->fVer.Get(), ver, b, pal.sub);
    }
    {
        const int hgt = h->s.vi.height ? h->s.vi.height : h->s.cfg.output_height;
        const int fps = h->s.vi.fps ? h->s.vi.fps : h->s.cfg.fps;
        wchar_t b[160];
        swprintf_s(b, L"%s  \x00B7  %dp%d  \x00B7  %.1f Mbps%s", EncoderName(h->s.encoder).c_str(), hgt, fps, h->s.cfg.video_bitrate_kbps / 1000.0,
                   h->s.cfg.separate_audio_tracks && h->s.cfg.capture_microphone && h->s.cfg.capture_system_audio ? L"  \x00B7  3 audio tracks" : L"");
        h->g.Text(rt, h->brush.Get(), h->fSub.Get(), b, { kTextX, 48, kMinR.left + 60, 64 }, pal.sub);
    }
    Chrome(p, pal, kMinR, false, h->hover[kMin].cur, h->press[kMin].cur);
    Chrome(p, pal, kCloseR, true, h->hover[kClose].cur, h->press[kClose].cur);

    // status card: badge (drawn live), buffered / longest clip, meter
    Card(p, pal, kStatusCard, 12);
    const bool cap = Capturing(h->s);
    const int window = std::max(1, BufferMemorySeconds(h->s.cfg));
    const double buffered = std::min<double>(h->s.buffered, window);
    h->g.Text(rt, h->brush.Get(), h->fMono.Get(), MinSec(buffered) + L" / " + MinSec(window),
              { h->pillR.right + 8, h->pillR.top, kStatusCard.right - 16, h->pillR.bottom }, pal.text, true);
    {
        const float x0 = kStatusCard.left + 16, x1 = kStatusCard.right - 16, y = kStatusCard.bottom - 15;
        const float fx = x0 + (x1 - x0) * (float)std::clamp(buffered / window, 0.0, 1.0);
        const D2D1_COLOR_F c = !h->s.videoUp ? Hex(kBad) : cap ? accent : pal.sub;
        p.Fill({ x0, y, x1, y + 3 }, 1.5f, pal.track);
        if (fx > x0 + 1) {
            p.Fill({ x0, y - 1.5f, fx, y + 4.5f }, 3, Alpha(c, 0.16f));
            p.Fill({ x0, y, fx, y + 3 }, 1.5f, c);
        }
    }

    DrawRecord(h, rt, p, pal);
    for (int i = 0; i < 3; i++) DrawClipPill(h, rt, p, pal, i);

    {   // Clip Gallery row
        const float hv = h->hover[kGallery].cur, pr = h->press[kGallery].cur;
        D2D1_RECT_F r = kGalleryR;
        r.top += pr; r.bottom += pr;
        Card(p, pal, r, 12, hv, pr, accent);
        const D2D1_RECT_F tile{ r.left + 12, r.top + 10, r.left + 48, r.bottom - 10 };   // accent icon tile
        p.Fill(tile, 9, Mix(Alpha(accent, 0.14f), Alpha(accent, 0.24f), hv));
        h->g.Text(rt, h->brush.Get(), h->fIcon.Get(), L"\xE8B9", tile, Mix(accent, pal.text, pal.light * 0.3f));
        h->g.Text(rt, h->brush.Get(), h->fPillT.Get(), L"Clip Gallery", { r.left + 60, r.top + 9, r.right - 150, r.top + 29 }, pal.text);
        wchar_t b[96];
        if (h->clipCount) swprintf_s(b, L"%zu clip%s  \x00B7  newest %s", h->clipCount, h->clipCount == 1 ? L"" : L"s", h->newest.c_str());
        else wcscpy_s(b, L"no clips yet");
        h->g.Text(rt, h->brush.Get(), h->fSub.Get(), b, { r.left + 60, r.top + 29, r.right - 150, r.bottom - 9 }, pal.sub);
        h->g.Text(rt, h->brush.Get(), h->fSub.Get(), L"Play \x00B7 Trim \x00B7 Share", { r.right - 150, r.top, r.right - 36, r.bottom },
                  Mix(pal.muted, pal.sub, hv));
        h->g.Text(rt, h->brush.Get(), h->fIcon.Get(), L"\xE76C", { r.right - 34, r.top, r.right - 10, r.bottom }, Mix(pal.sub, accent, hv));
        FocusRing(p, h, kGallery, 12, accent);
    }

    if (g_welcome) DrawWelcome(h, rt, p, pal, accent);
    if (g_banner) {   // "Install to Windows": running from Downloads / Temp / a read-only folder
        // Compact and secondary: one quiet line, neutral chrome, a small outline button.
        const D2D1_RECT_F b = BannerRect();
        p.Fill(b, 9, Alpha(pal.wash, 0.025f));
        p.Stroke(b, 9, pal.edge);
        p.Circle({ b.left + 15, (b.top + b.bottom) / 2 }, 2.5f, Mix(pal.sub, accent, 0.5f));
        h->g.Text(rt, h->brush.Get(), h->fSub.Get(), L"Running from a temporary folder  \x00B7  optional install, no admin",
                  { b.left + 26, b.top, InstallRect().left - 8, b.bottom }, pal.sub);
        SmallButton(h, rt, p, pal, kInstall, L"Install", false);
    }

    // footer: Start with Windows switch, Settings, Hide to tray
    {
        const D2D1_RECT_F sr = StartupRect();
        const float hv = h->hover[kStartup].cur, t = h->toggle.cur;
        const float cy = (sr.top + sr.bottom) / 2;
        const D2D1_RECT_F track{ sr.left, cy - 9, sr.left + 32, cy + 9 };
        p.Fill(track, 9, Mix(Mix(pal.track, pal.cardHi, hv), accent, t));
        p.Stroke(track, 9, Mix(Mix(pal.edge, accent, hv * 0.4f), Mix(accent, Hex(0xFFFFFF), 0.25f), t));
        const float tx = track.left + 9 + 14 * t;
        p.Circle({ tx, cy }, 6.5f, Mix(Mix(pal.sub, pal.text, hv), Hex(0xFFFFFF), t));
        h->g.Text(rt, h->brush.Get(), h->fBody.Get(), L"Start with Windows", { track.right + 10, sr.top, sr.right, sr.bottom }, Mix(pal.sub, pal.text, 0.6f + 0.4f * hv));
        if (h->keyboardFocus && h->focus == kStartup && GetFocus() == h->w) p.Stroke(Inflate(track, 3), 12, Alpha(accent, 0.9f), 1.5f);
    }
    for (int item : { (int)kSettings, (int)kHide }) {
        D2D1_RECT_F r = ItemRect(h, item);
        const float hv = h->hover[item].cur, pr = h->press[item].cur;
        r.top += pr; r.bottom += pr;
        Card(p, pal, r, 8, hv, pr, accent);
        h->g.Text(rt, h->brush.Get(), h->fBtn.Get(), item == kSettings ? L"Settings" : L"Hide to tray", r, Mix(pal.sub, pal.text, 0.6f + 0.4f * hv));
        FocusRing(p, h, item, 8, accent);
    }
}

// What the cached layer depends on; when this string changes, the layer is re-rendered.
std::wstring LayerKey(Hub* h) {
    std::wstring k;
    wchar_t b[128];
    for (int i = 0; i < kItems; i++) { swprintf_s(b, L"%.3f,%.3f;", h->hover[i].cur, h->press[i].cur); k += b; }
    swprintf_s(b, L"%.3f,%d,%d,%d,%d,%d,%d,%d,%06X,%d,%d,%.4f|", h->toggle.cur, h->focus, h->keyboardFocus, GetFocus() == h->w,
               (int)h->s.buffered, h->s.videoUp, h->s.paused, h->s.userPaused, AccentRGB(h->s.cfg), Mono(), h->fade.theme, h->fade.Now().base.r);
    k += b;
    swprintf_s(b, L"rec%d,%d|%d|%zu|", h->s.recording, (int)h->s.recordSeconds, h->s.cfg.separate_audio_tracks, h->clipCount);
    k += b + h->newest;
    k += g_welcome ? L"W" : L"-";
    k += g_banner ? L"B" : L"-";
    for (int i = 0; i < 3; i++) k += ClipKey(h->s, i) + L"=" + std::to_wstring(ClipSecs(h->s, i)) + L";";
    return k + h->s.cfg.record_hotkey + L"|" + h->s.encoder + L"|" + h->s.cfg.custom_icon;
}

HRESULT Draw(Hub* h, ID2D1RenderTarget* rt) {   // whole frame in one pass (offscreen dumps)
    EnsureBitmaps(h, rt);
    const Pal pal = h->fade.Now();
    Painter p{ rt, h->g.d2d.Get(), h->brush.Get() };
    rt->BeginDraw();
    DrawStatic(h, rt, p, pal);
    DrawPill(h, rt, p, pal, Now());
    return rt->EndDraw();
}
// ---- entrance
double IntroTotal() { return std::max((kIntroBands - 1) * kIntroStagger + kIntroDur, kIntroSpin); }
bool IntroPlaying(Hub* h) { return h->introT0 >= 0 && Now() - h->introT0 < IntroTotal(); }
float EaseOutCubic(double t) { t = std::clamp(t, 0.0, 1.0); const double u = 1 - t; return (float)(1 - u * u * u); }
// Horizontal bands, cut in the gaps between blocks (wide enough for the Record glow).
void IntroBands(float top[kIntroBands + 1]) {
    top[0] = 0;
    top[1] = kStatusCard.top - 4;
    top[2] = kRecR.top - 8;
    top[3] = kPillTop - 8;
    top[4] = kGalleryR.top - 8;
    top[5] = kExtraTop - 8;
    top[6] = std::max(top[5], FootTop() - 8);
    top[7] = HubH();
}
// One entrance frame at `el` seconds: opaque base + backdrop stay put; each band of the finished pad fades in
// and rises; the logo is drawn live with its disk turning once (phase 0 -> 10 pi is exactly one full turn).
HRESULT DrawIntro(Hub* h, ID2D1RenderTarget* rt, double el) {
    EnsureBitmaps(h, rt);
    const Pal pal = h->fade.Now();
    Painter p{ rt, h->g.d2d.Get(), h->brush.Get() };
    const float H_ = HubH();
    if (!h->introLayer) {   // the pad as it will look when the entrance ends, once per entrance
        ComPtr<ID2D1BitmapRenderTarget> lrt;
        if (SUCCEEDED(rt->CreateCompatibleRenderTarget(D2D1::SizeF(kW, H_), &lrt))) {
            lrt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);   // ClearType needs an opaque surface
            Painter lp{ lrt.Get(), h->g.d2d.Get(), h->brush.Get() };
            h->introDrawing = true;
            lrt->BeginDraw();
            DrawStatic(h, lrt.Get(), lp, pal);
            DrawPill(h, lrt.Get(), lp, pal, Now());
            if (SUCCEEDED(lrt->EndDraw())) lrt->GetBitmap(&h->introLayer);
            h->introDrawing = false;
        }
    }
    rt->BeginDraw();
    rt->SetTransform(D2D1::Matrix3x2F::Identity());
    DrawBase(h, rt, pal);
    float top[kIntroBands + 1];
    IntroBands(top);
    float headerK = 1;
    for (int i = 0; i < kIntroBands; i++) {
        if (top[i + 1] <= top[i]) continue;
        const float k = EaseOutCubic((el - i * kIntroStagger) / kIntroDur);
        if (i == 0) headerK = k;
        if (k <= 0.001f || !h->introLayer) continue;
        const float dy = (1 - k) * kIntroRise;
        rt->DrawBitmap(h->introLayer.Get(), { 0, top[i] + dy, kW, top[i + 1] + dy }, k, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR,
                       { 0, top[i], kW, top[i + 1] });
    }
    const float spin = EaseOutCubic(el / kIntroSpin);
    ComPtr<ID2D1Bitmap> logo = spin < 0.999f
        ? LogoBitmap(rt, h->s.cfg.custom_icon, S(46 * 1.25f, h->dpi), AccentColorRef(h->s.cfg), spin * 31.415927f)
        : h->logo;
    if (headerK > 0.001f) {
        // DrawLogo has no opacity; fade it by drawing into a layer of the header band's opacity, scaling up from 92 %.
        D2D1_LAYER_PARAMETERS lp = D2D1::LayerParameters();
        lp.opacity = headerK;
        rt->PushLayer(lp, nullptr);
        DrawLogo(p, logo.Get(), kLogoC, kLogoSize, Accent(h), LogoGlow(pal), 0.92f + 0.08f * headerK);
        rt->PopLayer();
    }
    return rt->EndDraw();
}
void StartIntro(Hub* h) {
    BOOL anim = TRUE;
    SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &anim, 0);
    if (!anim) return;   // Settings > Accessibility > Visual effects > Animation effects: off
    h->introLayer.Reset();
    h->introT0 = Now();
    SetTimer(h->w, kIntro, FramePeriodMs(), nullptr);
}
void EndIntro(Hub* h) {
    KillTimer(h->w, kIntro);
    h->introT0 = -1;
    h->introLayer.Reset();
}

void Paint(Hub* h) {
    if (!EnsureTarget(h)) return;
    if (h->introT0 >= 0) {
        if (IntroPlaying(h)) {
            const HRESULT hr = DrawIntro(h, h->rt.Get(), Now() - h->introT0);
            if (SUCCEEDED(hr)) return;
            if (hr != D2DERR_RECREATE_TARGET) Log("Control Hub: entrance frame failed 0x%08X", (unsigned)hr);
            DropTarget(h);
        }
        EndIntro(h);   // finished (or failed): the normal cached path below draws the final frame
        if (!EnsureTarget(h)) return;
    }
    auto* rt = h->rt.Get();
    EnsureBitmaps(h, rt);
    const Pal pal = h->fade.Now();
    Painter p{ rt, h->g.d2d.Get(), h->brush.Get() };
    const std::wstring key = LayerKey(h);
    const float H_ = HubH();
    if (!h->layer || key != h->layerKey) {
        h->layer.Reset();
        ComPtr<ID2D1BitmapRenderTarget> lrt;
        if (SUCCEEDED(rt->CreateCompatibleRenderTarget(D2D1::SizeF(kW, H_), &lrt))) {
            Painter lp{ lrt.Get(), h->g.d2d.Get(), h->brush.Get() };
            lrt->BeginDraw();
            DrawStatic(h, lrt.Get(), lp, pal);
            if (SUCCEEDED(lrt->EndDraw())) lrt->GetBitmap(&h->layer);
        }
        h->layerKey = key;
    }
    rt->BeginDraw();
    rt->SetTransform(D2D1::Matrix3x2F::Identity());
    D2D1_COLOR_F bg = pal.base;
    bg.a = 1.0f;   // explicit opaque clear: nothing behind the window ever shows through
    rt->Clear(bg);
    if (h->layer) rt->DrawBitmap(h->layer.Get(), { 0, 0, kW, H_ }, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
    else DrawStatic(h, rt, p, pal);
    DrawPill(h, rt, p, pal, Now());
    const HRESULT hr = rt->EndDraw();
    if (FAILED(hr)) {
        if (hr != D2DERR_RECREATE_TARGET) Log("Control Hub: EndDraw failed 0x%08X; recreating the render target", (unsigned)hr);
        DropTarget(h);
        InvalidateRect(h->w, nullptr, FALSE);
    }
}

// Test hook (RB_HUB_DUMP=prefix): renders the hub offscreen (normal, then hovered) to prefix_0.png / prefix_1.png.
void DumpPngs(Hub* h, const std::wstring& prefix) {
    ComPtr<IWICImagingFactory> f;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f)))) return;
    const int pw = S(kW, h->dpi), ph = S(HubH(), h->dpi);
    for (int pass = 0; pass < 2; pass++) {
        ComPtr<IWICBitmap> bmp;
        ComPtr<ID2D1RenderTarget> rt;
        if (FAILED(f->CreateBitmap(pw, ph, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bmp))) return;
        auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,
                                                  D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), (float)h->dpi, (float)h->dpi);
        if (FAILED(h->g.d2d->CreateWicBitmapRenderTarget(bmp.Get(), props, &rt))) return;
        auto saveBrush = h->brush; auto saveBack = h->backdrop; auto saveGrid = h->lightGrid; auto saveLogo = h->logo; auto saveKey = h->logoKey;
        h->brush.Reset(); h->backdrop.Reset(); h->lightGrid.Reset(); h->logo.Reset(); h->logoKey.clear();
        rt->CreateSolidColorBrush(Hex(kText), &h->brush);
        const int hovered[] = { kClip1, kGallery, kPill, kSettings };
        if (pass == 1) { for (int i : hovered) h->hover[i].Snap(1); h->keyboardFocus = true; h->focus = kClip2; }
        Draw(h, rt.Get());
        if (pass == 1) { for (int i : hovered) h->hover[i].Snap(0); h->keyboardFocus = false; h->focus = kRec; }
        h->brush = saveBrush; h->backdrop = saveBack; h->lightGrid = saveGrid; h->logo = saveLogo; h->logoKey = saveKey;
        std::vector<BYTE> px((size_t)pw * ph * 4);
        bmp->CopyPixels(nullptr, pw * 4, (UINT)px.size(), px.data());
        SavePng((prefix + L"_" + std::to_wstring(pass) + L".png").c_str(), pw, ph, px.data());
    }
    // entrance frames: prefix_intro_<ms>.png
    for (int ms : { 0, 60, 120, 200, 320 }) {
        ComPtr<IWICBitmap> bmp;
        ComPtr<ID2D1RenderTarget> rt;
        if (FAILED(f->CreateBitmap(pw, ph, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bmp))) return;
        auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,
                                                  D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), (float)h->dpi, (float)h->dpi);
        if (FAILED(h->g.d2d->CreateWicBitmapRenderTarget(bmp.Get(), props, &rt))) return;
        auto saveBrush = h->brush; auto saveBack = h->backdrop; auto saveGrid = h->lightGrid; auto saveLogo = h->logo; auto saveKey = h->logoKey;
        auto saveIntro = h->introLayer;
        h->brush.Reset(); h->backdrop.Reset(); h->lightGrid.Reset(); h->logo.Reset(); h->logoKey.clear(); h->introLayer.Reset();
        rt->CreateSolidColorBrush(Hex(kText), &h->brush);
        DrawIntro(h, rt.Get(), ms / 1000.0);
        h->brush = saveBrush; h->backdrop = saveBack; h->lightGrid = saveGrid; h->logo = saveLogo; h->logoKey = saveKey; h->introLayer = saveIntro;
        std::vector<BYTE> px((size_t)pw * ph * 4);
        bmp->CopyPixels(nullptr, pw * 4, (UINT)px.size(), px.data());
        SavePng((prefix + L"_intro_" + std::to_wstring(ms) + L".png").c_str(), pw, ph, px.data());
    }
}

// ---- state
void SyncAnimations(Hub* h) {
    const bool visible = IsWindowVisible(h->w) && !IsIconic(h->w);
    h->anim.SetContinuous(visible && Capturing(h->s));   // the halo; nothing runs while minimised
    h->anim.Kick();
}
void FitHeight(Hub* h) {   // the welcome card / banner change the window height
    RECT rc;
    GetClientRect(h->w, &rc);
    const int want = S(HubH(), h->dpi);
    if (rc.bottom == want) return;
    RECT wr;
    GetWindowRect(h->w, &wr);
    SetWindowPos(h->w, nullptr, 0, 0, wr.right - wr.left, want, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
}
void UpdateMode(Hub* h) {
    g_welcome = h->s.welcome;
    g_banner = h->s.offerInstall;
    FitHeight(h);
    if (!ItemRect(h, h->focus).right) h->focus = kRec;
}
void Refresh(Hub* h, bool force) {
    const std::wstring oldKey = BadgeText(h->s) + (h->s.userPaused ? L"|u" : L"");
    if (h->hooks.status) h->hooks.status(h->s);
    if (h->fade.Set(ThemeIndex(h->s.cfg), IsWindowVisible(h->w) != FALSE)) {   // Dark / Light / Mono: cross-fade
        ApplyChrome(h->w, h->fade.to);
        SetTimer(h->w, kFade, FramePeriodMs(), nullptr);
    }
    UpdateMode(h);
    LoadIcons(h);
    if (force || oldKey != BadgeText(h->s) + (h->s.userPaused ? L"|u" : L"")) PlacePill(h);
    const ULONGLONG now = GetTickCount64();
    if (force || now - h->galleryCheck > 3000) {
        h->galleryCheck = now;
        RefreshGalleryInfo(h);
    }
    SyncAnimations(h);
    if (!IsIconic(h->w)) InvalidateRect(h->w, nullptr, FALSE);
}
void SetHot(Hub* h, int item) {
    if (item == h->hot) return;
    if (h->hot != kNone) h->hover[h->hot].Set(0, 0.20);
    h->hot = item;
    if (item != kNone) h->hover[item].Set(1, 0.15);
    h->anim.Kick();
}

void Activate(Hub* h, int item) {
    HWND w = h->w;
    switch (item) {
        case kMin: ShowWindow(w, SW_MINIMIZE); return;
        case kClose: case kHide: DestroyWindow(w); return;
        case kClip1: case kClip2: case kClip3: {
            auto fn = item == kClip1 ? h->hooks.clipNow : item == kClip2 ? h->hooks.clipShort : h->hooks.clip3;
            if (fn) fn();
            SetTimer(w, kAfterClip, 1500, nullptr);   // pick up the new clip quickly
            return;
        }
        case kPill:
            if (h->hooks.togglePause) h->hooks.togglePause();
            Refresh(h, false);
            return;
        case kRec:
            if (h->hooks.toggleRecord) h->hooks.toggleRecord();
            Refresh(h, true);
            return;
        case kGallery: if (h->hooks.gallery) h->hooks.gallery(); return;
        case kWelcomeOk: if (h->hooks.dismissWelcome) h->hooks.dismissWelcome(); Refresh(h, true); return;
        case kInstall: if (h->hooks.install) h->hooks.install(); return;
        case kSettings: if (h->hooks.settings) h->hooks.settings(); return;
        case kStartup:
            if (SetStartup(!h->startup)) h->startup = StartupEnabled();
            else MessageBoxW(w, L"Couldn't change the Startup shortcut.", L"Buffer", MB_ICONWARNING);
            h->toggle.Set(h->startup ? 1.0f : 0.0f, 0.18);
            h->anim.Kick();
            InvalidateRect(w, nullptr, FALSE);
            return;
    }
}

LRESULT CALLBACK HubProc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    Hub* h = H(w);
    if (!h) return DefWindowProcW(w, msg, wp, lp);
    switch (msg) {
        case WM_NCCALCSIZE: if (wp) return 0; break;            // the whole window is client: our own chrome
        case WM_NCACTIVATE: return DefWindowProcW(w, msg, wp, -1);
        case WM_NCHITTEST: {
            POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            ScreenToClient(w, &pt);
            const D2D1_POINT_2F d{ pt.x * 96.0f / h->dpi, pt.y * 96.0f / h->dpi };
            if (d.y < kHeaderH && HitTest(h, d) == kNone) return HTCAPTION;   // drag (and Aero Snap) from the header
            return HTCLIENT;
        }
        case WM_ERASEBKGND: return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            BeginPaint(w, &ps);
            Paint(h);
            EndPaint(w, &ps);
            return 0;
        }
        case WM_SIZE:
            if (h->rt && wp != SIZE_MINIMIZED) { h->rt->Resize(D2D1::SizeU(LOWORD(lp), HIWORD(lp))); h->layer.Reset(); }
            SyncAnimations(h);
            if (wp != SIZE_MINIMIZED) InvalidateRect(w, nullptr, FALSE);
            return 0;
        case WM_MOUSEMOVE: {
            if (!h->tracking) { TRACKMOUSEEVENT t{ sizeof t, TME_LEAVE, w, 0 }; TrackMouseEvent(&t); h->tracking = true; }
            const D2D1_POINT_2F d = Dip(h, lp);
            SetHot(h, h->down != kNone ? (HitTest(h, d) == h->down ? h->down : kNone) : HitTest(h, d));
            return 0;
        }
        case WM_MOUSELEAVE: h->tracking = false; SetHot(h, kNone); return 0;
        case WM_SETCURSOR:
            if (LOWORD(lp) == HTCLIENT && h->hot != kNone) { SetCursor(LoadCursorW(nullptr, IDC_HAND)); return TRUE; }
            break;
        case WM_LBUTTONDOWN: {
            const int item = HitTest(h, Dip(h, lp));
            if (item == kNone) return 0;
            h->down = item;
            h->keyboardFocus = false;
            if (item != kMin && item != kClose) h->focus = item;
            SetCapture(w);
            h->press[item].Set(1, 0.08);
            h->anim.Kick();
            return 0;
        }
        case WM_LBUTTONUP: {
            if (h->down == kNone) return 0;
            const int item = h->down;
            h->down = kNone;
            ReleaseCapture();
            h->press[item].Set(0, 0.20);
            h->anim.Kick();
            if (HitTest(h, Dip(h, lp)) == item) Activate(h, item);   // may destroy the window
            return 0;
        }
        case WM_CAPTURECHANGED:
            if (h->down != kNone && (HWND)lp != w) { h->press[h->down].Set(0, 0.2); h->down = kNone; h->anim.Kick(); }
            return 0;
        case WM_GETDLGCODE: return DLGC_WANTALLKEYS;
        case WM_KEYDOWN:
            switch (wp) {
                case VK_ESCAPE: DestroyWindow(w); return 0;
                case VK_TAB: {
                    const int n = (int)std::size(kTabOrder);
                    int i = 0;
                    while (i < n && kTabOrder[i] != h->focus) i++;
                    const int step = (GetKeyState(VK_SHIFT) < 0) ? n - 1 : 1;
                    for (int k = 0; k < n; k++) {   // skip items that aren't shown
                        i = (i + step) % n;
                        const D2D1_RECT_F r = ItemRect(h, kTabOrder[i]);
                        if (r.right > r.left) break;
                    }
                    h->focus = kTabOrder[i];
                    h->keyboardFocus = true;
                    InvalidateRect(w, nullptr, FALSE);
                    return 0;
                }
                case VK_RETURN: case VK_SPACE:
                    h->press[h->focus].Set(1, 0.06);
                    h->press[h->focus].Set(0, 0.22);
                    h->anim.Kick();
                    Activate(h, h->focus);
                    return 0;
            }
            break;
        case WM_SETFOCUS: case WM_KILLFOCUS: InvalidateRect(w, nullptr, FALSE); return 0;
        case WM_HUBREFRESH: Refresh(h, false); return 0;
        case WM_TIMER:
            if (h->anim.OnTimer(wp)) return 0;
            if (wp == kFade) { if (!h->fade.Moving()) { KillTimer(w, kFade); } InvalidateRect(w, nullptr, FALSE); return 0; }
            if (wp == kIntro) { InvalidateRect(w, nullptr, FALSE); return 0; }   // Paint ends it after the last frame
            if (wp == kTick) Refresh(h, false);
            if (wp == kAfterClip) { KillTimer(w, kAfterClip); Refresh(h, true); }
            return 0;
        case WM_DPICHANGED: {
            h->dpi = HIWORD(wp);
            const RECT* r = (const RECT*)lp;
            DropTarget(h);
            LoadIcons(h);
            SetWindowPos(w, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
            PlacePill(h);
            InvalidateRect(w, nullptr, FALSE);
            return 0;
        }
        case WM_DISPLAYCHANGE: DropTarget(h); InvalidateRect(w, nullptr, FALSE); return 0;
        case WM_CLOSE: DestroyWindow(w); return 0;
        case WM_DESTROY: {
            h->anim.Stop();
            for (UINT_PTR t : { kTick, kAfterClip, kFade, kIntro }) KillTimer(w, t);
            SendMessageW(w, WM_SETICON, ICON_SMALL, 0);
            SendMessageW(w, WM_SETICON, ICON_BIG, 0);
            for (HICON i : { h->iconSmall, h->iconBig }) if (i) DestroyIcon(i);
            auto closed = h->hooks.closed;
            SetWindowLongPtrW(w, GWLP_USERDATA, 0);
            delete h;   // releases every D2D/DWrite object (target, bitmaps, brushes, formats, factories)
            if (closed) closed();
            return 0;
        }
    }
    return DefWindowProcW(w, msg, wp, lp);
}

}  // namespace

void RefreshHub(HWND hub) { if (hub) PostMessageW(hub, WM_HUBREFRESH, 0, 0); }

bool StartupEnabled() {
    std::wstring l = StartupLink();
    return !l.empty() && GetFileAttributesW(l.c_str()) != INVALID_FILE_ATTRIBUTES;
}

bool SetStartup(bool on) {
    const std::wstring link = StartupLink();
    if (link.empty()) return false;
    if (!on) {
        bool ok = DeleteFileW(link.c_str()) || GetLastError() == ERROR_FILE_NOT_FOUND;
        Log("Start with Windows: off%s", ok ? "" : " (could not delete the shortcut)");
        return ok;
    }
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring dir = exe;
    dir.resize(dir.find_last_of(L'\\'));
    ComPtr<IShellLinkW> sl;
    ComPtr<IPersistFile> pf;
    HRESULT hr = CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&sl));
    if (SUCCEEDED(hr)) {
        sl->SetPath(exe);
        sl->SetArguments(L"--minimized");   // boot launches go straight to the tray
        sl->SetWorkingDirectory(dir.c_str());
        sl->SetIconLocation(exe, 0);
        sl->SetDescription(L"Buffer (starts in the tray)");
        hr = sl.As(&pf);
    }
    if (SUCCEEDED(hr)) hr = pf->Save(link.c_str(), TRUE);
    Log("Start with Windows: %s (%s)", SUCCEEDED(hr) ? "on" : "FAILED", Narrow(link).c_str());
    return SUCCEEDED(hr);
}

// The app used to be called ReplayBuffer: an old shell:startup\ReplayBuffer.lnk (pointing at the old exe)
// becomes Buffer.lnk pointing at this one, so "Start with Windows" survives the rename.
void MigrateLegacyStartup() {
#ifndef RB_TEST_INSTANCE
    const std::wstring link = StartupLink();
    if (link.empty()) return;
    const std::wstring legacy = link.substr(0, link.find_last_of(L'\\')) + L"\\ReplayBuffer.lnk";
    if (GetFileAttributesW(legacy.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    DeleteFileW(legacy.c_str());
    Log("Start with Windows: replaced the old ReplayBuffer.lnk");
    SetStartup(true);
#endif
}

HWND OpenHub(HINSTANCE inst, const HubHooks& hooks) {
    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW wc{ sizeof wc };
        wc.lpfnWndProc = HubProc;
        wc.hInstance = inst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"BufferHub";
        RegisterClassExW(&wc);
        registered = true;
    }
    Hub* h = new Hub();
    h->hooks = hooks;
    if (!h->g.Init()) { delete h; return nullptr; }
    if (hooks.status) hooks.status(h->s);
    g_welcome = h->s.welcome;
    g_banner = h->s.offerInstall;
    h->fade.Set(ThemeIndex(h->s.cfg), false);
    h->startup = StartupEnabled();
    h->toggle.Snap(h->startup ? 1.0f : 0.0f);
    for (int i = 0; i < kItems; i++) { h->anim.Track(&h->hover[i]); h->anim.Track(&h->press[i]); }
    h->anim.Track(&h->toggle);
    MakeFormats(h);

    // centred on the monitor under the cursor
    POINT pt; GetCursorPos(&pt);
    HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{ sizeof mi };
    GetMonitorInfoW(mon, &mi);
    h->dpi = GetDpiForSystem();
    {
        using Fn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
        UINT dx = 96, dy = 96;
        if (HMODULE sh = LoadLibraryW(L"shcore.dll")) {
            if (auto f = (Fn)GetProcAddress(sh, "GetDpiForMonitor")) if (SUCCEEDED(f(mon, 0, &dx, &dy))) h->dpi = dx;
            FreeLibrary(sh);
        }
    }
    // A captioned window with its frame removed (WM_NCCALCSIZE): keeps the taskbar button, minimise
    // animation, header dragging + Aero Snap, DWM shadow and Windows 11 rounded corners.
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    const int ww = S(kW, h->dpi), wh = S(HubH(), h->dpi);
    const RECT& wa = mi.rcWork;
    HWND w = CreateWindowExW(0, L"BufferHub", L"Buffer", style,
                             wa.left + (wa.right - wa.left - ww) / 2, wa.top + (wa.bottom - wa.top - wh) / 2, ww, wh,
                             nullptr, nullptr, inst, nullptr);
    if (!w) { delete h; return nullptr; }
    h->w = w;
    h->anim.Attach(w, kAnim);
    SetWindowLongPtrW(w, GWLP_USERDATA, (LONG_PTR)h);
    const UINT real = GetDpiForWindow(w);
    if (real != h->dpi) h->dpi = real;
    SetWindowPos(w, nullptr, 0, 0, S(kW, h->dpi), S(HubH(), h->dpi), SWP_NOMOVE | SWP_NOZORDER | SWP_FRAMECHANGED);
    ApplyChrome(w, h->fade.to);
    h->tip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP,
                             CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, w, nullptr, inst, nullptr);
    if (h->tip) {
        TTTOOLINFOW ti{ TTTOOLINFOW_V2_SIZE };
        ti.uFlags = TTF_SUBCLASS;
        ti.hwnd = w;
        ti.uId = 1;
        ti.lpszText = (LPWSTR)L"Pause Background Recording";
        SendMessageW(h->tip, TTM_ADDTOOLW, 0, (LPARAM)&ti);
    }
    Refresh(h, true);
    SetTimer(w, kTick, 1000, nullptr);   // badge + buffered time, only while the window exists
    StartIntro(h);                       // before the first paint, so the pad never flashes fully drawn first
    ShowWindow(w, SW_SHOWNORMAL);
    SetForegroundWindow(w);
    SetFocus(w);
    SyncAnimations(h);
#ifdef RB_TEST_INSTANCE
    wchar_t dump[MAX_PATH];
    if (GetEnvironmentVariableW(L"RB_HUB_DUMP", dump, MAX_PATH)) DumpPngs(h, dump);
#endif
    return w;
}
