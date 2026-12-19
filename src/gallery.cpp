// Clip Gallery: every clip in the replay folder (and its per-game subfolders), newest first, as a grid of
// cards with thumbnails, length and size. Filter chips (All, Today, This week, Recordings, one per game) and
// per-clip actions: Play, Quick Trim, Reveal in Explorer, Copy for Discord (<=20 MB), Share Full Quality (Link)
// and Delete (to the Recycle Bin, after asking). Copy for Discord and the link go through Quick Trim, which
// does the shrinking and asks the first-time sharing question.
//
// Thumbnails come from Windows itself (IShellItemImageFactory, the same thumbnails Explorer shows, cached on
// disk by Windows), so Buffer.exe carries no video decoder. They are fetched lazily on a worker thread, only
// for cards that scroll into view, and kept in memory while the window is open. One borderless Direct2D
// window, opaque software render target (no layered window, no per-pixel alpha); closing it frees everything.
#include "ui.h"
#include <shlobj.h>
#include <shobjidl.h>
#include <shellapi.h>
#include <windowsx.h>
#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <map>
#include <thread>
#include <wincodec.h>

namespace {
using namespace ui;

constexpr float kW = 980, kH = 660, kPad = 20, kHeaderH = 64;
constexpr float kChipTop = 72, kChipH = 26, kGridTop = 112, kFootH = 30;
constexpr int kCols = 4;
constexpr float kGap = 14;
constexpr float kCardW = (kW - 2 * kPad - (kCols - 1) * kGap) / kCols;
constexpr float kThumbH = kCardW * 9 / 16;
constexpr float kCardH = kThumbH + 92;
constexpr float kBtnW = 30, kBtnH = 26, kBtnGap = 4;
constexpr int kActions = 6;   // Play, Trim, Reveal, Discord, Link, Delete
const wchar_t* const kGlyph[kActions] = { L"\xE768", L"\xE8C6", L"\xE838", L"\xE8BD", L"\xE71B", L"\xE74D" };
const wchar_t* const kTip[kActions] = { L"Play", L"Open in Quick Trim", L"Reveal in Explorer", L"Copy for Discord (<=20 MB)",
                                        L"Share Full Quality (Link)", L"Delete (Recycle Bin)" };
constexpr D2D1_RECT_F kMinR{ kW - kPad - 66, 20, kW - kPad - 36, 42 };
constexpr D2D1_RECT_F kCloseR{ kW - kPad - 30, 20, kW - kPad, 42 };
constexpr D2D1_RECT_F kFolderR{ kW - kPad - 210, 18, kW - kPad - 80, 44 };
constexpr UINT WM_THUMB = WM_APP + 40, WM_GALREFRESH = WM_APP + 41;
constexpr UINT_PTR kListTimer = 1, kAnimTimer = 2;

// hit-test ids
enum { kNone = -1, kHitMin = 1, kHitClose, kHitFolder, kHitChip0 = 100, kHitCard0 = 1000 };   // card: kHitCard0 + idx * 8 + part (0 body, 1.. buttons)

struct GClip {
    std::wstring path, game, title, kind;
    FILETIME time{};
    uint64_t size = 0;
    double secs = -1;
    bool requested = false, thumbDone = false;
    int tw = 0, th = 0;
    std::vector<uint32_t> px;   // thumbnail (opaque BGRA), kept so a new render target can rebuild the bitmap
    ComPtr<ID2D1Bitmap> bmp;
};
struct ThumbResult { std::wstring path; int w = 0, h = 0; std::vector<uint32_t> px; double secs = 0; };

// Worker thread: one queue, shared with the window; the window may close while a fetch is running.
struct Worker {
    std::mutex m;
    std::condition_variable cv;
    std::deque<std::wstring> q;
    bool quit = false;
    HWND w = nullptr;
};
void WorkerMain(std::shared_ptr<Worker> wk) {
    MakeBackgroundThread(L"Buffer gallery thumbnails");
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    for (;;) {
        std::wstring path;
        HWND w;
        {
            std::unique_lock<std::mutex> l(wk->m);
            wk->cv.wait(l, [&] { return wk->quit || !wk->q.empty(); });
            if (wk->quit) break;
            path = wk->q.front();
            wk->q.pop_front();
            w = wk->w;
        }
        auto* r = new ThumbResult();
        r->path = path;
        r->secs = Mp4Duration(path);
        ComPtr<IShellItemImageFactory> f;
        HBITMAP hb = nullptr;
        if (SUCCEEDED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&f))) &&
            SUCCEEDED(f->GetImage({ 320, 180 }, SIIGBF_THUMBNAILONLY, &hb)) && hb) {
            BITMAP bm{};
            GetObjectW(hb, sizeof bm, &bm);
            if (bm.bmWidth > 0 && bm.bmHeight > 0 && bm.bmWidth <= 1024 && bm.bmHeight <= 1024) {
                BITMAPINFO bi{};
                bi.bmiHeader = { sizeof(BITMAPINFOHEADER), bm.bmWidth, -bm.bmHeight, 1, 32, BI_RGB };
                r->px.resize((size_t)bm.bmWidth * bm.bmHeight);
                HDC dc = GetDC(nullptr);
                if (GetDIBits(dc, hb, 0, bm.bmHeight, r->px.data(), &bi, DIB_RGB_COLORS) == bm.bmHeight) {
                    r->w = bm.bmWidth;
                    r->h = bm.bmHeight;
                    for (auto& p : r->px) p |= 0xFF000000u;   // shown opaque
                } else r->px.clear();
                ReleaseDC(nullptr, dc);
            }
            DeleteObject(hb);
        }
        bool quit;
        { std::lock_guard<std::mutex> l(wk->m); quit = wk->quit; }
        if (quit || !PostMessageW(w, WM_THUMB, 0, (LPARAM)r)) delete r;
    }
    CoUninitialize();
}

struct Chip { std::wstring label, game; int kind; float x0, x1; };   // kind: 0 all, 1 today, 2 week, 3 recordings, 4 game

struct Gal {
    GalleryHooks hooks{};
    Config cfg;
    std::wstring folder;
    UINT dpi = 96;
    HWND w = nullptr;
    Gfx g;
    ComPtr<ID2D1HwndRenderTarget> rt;
    ComPtr<ID2D1SolidColorBrush> brush;
    ComPtr<ID2D1Bitmap> logo;
    std::wstring logoKey;
    ComPtr<IDWriteTextFormat> fTitle, fSub, fBody, fSmall, fMono, fChip, fIcon, fBadge, fTip;
    HICON iconSmall = nullptr, iconBig = nullptr;
    std::vector<GClip> clips;
    std::vector<int> shown;             // indexes into clips that pass the filter
    std::vector<Chip> chips;
    int chip = 0;
    float scroll = 0, scrollTo = 0;
    int hot = kNone, down = kNone, sel = -1;   // sel: index into shown
    bool tracking = false;
    ThemeFade fade;
    std::shared_ptr<Worker> worker;
    uint64_t listSig = 0;
};
Gal* GA(HWND w) { return (Gal*)GetWindowLongPtrW(w, GWLP_USERDATA); }
int Px(float v, UINT dpi) { return (int)std::lround(v * dpi / 96.0f); }
D2D1_POINT_2F Dip(Gal* g, LPARAM lp) { return { GET_X_LPARAM(lp) * 96.0f / g->dpi, GET_Y_LPARAM(lp) * 96.0f / g->dpi }; }
float GridBottom() { return kH - kFootH; }
float ViewH() { return GridBottom() - kGridTop; }

std::wstring SizeText(uint64_t b) {
    wchar_t t[32];
    const double mb = b / 1048576.0;
    if (mb >= 1024) swprintf_s(t, L"%.2f GB", mb / 1024);
    else swprintf_s(t, L"%.1f MB", mb);
    return t;
}
std::wstring Clock(double s) {
    const int t = std::max(0, (int)std::lround(s));
    wchar_t b[24];
    if (t >= 3600) swprintf_s(b, L"%d:%02d:%02d", t / 3600, t / 60 % 60, t % 60);
    else swprintf_s(b, L"%d:%02d", t / 60, t % 60);
    return b;
}
int64_t DayNumber(const FILETIME& ft) {   // local days since 1601
    FILETIME lt;
    FileTimeToLocalFileTime(&ft, &lt);
    return (int64_t)(((uint64_t)lt.dwHighDateTime << 32 | lt.dwLowDateTime) / (864000000000ull));
}
int64_t Today() { FILETIME ft; GetSystemTimeAsFileTime(&ft); return DayNumber(ft); }

// ---- clip list
void Describe(Gal* g, GClip& c) {
    const size_t slash = c.path.find_last_of(L'\\');
    const std::wstring name = c.path.substr(slash + 1);
    c.game = slash != std::wstring::npos && slash > g->folder.size() ? c.path.substr(g->folder.size() + 1, slash - g->folder.size() - 1) : L"";
    c.kind = name.rfind(L"Rec_", 0) == 0 ? L"Recording" : name.find(L"_trim") != std::wstring::npos ? L"Trim"
           : name.find(L"_discord") != std::wstring::npos ? L"Discord" : L"Clip";
    FILETIME lt; SYSTEMTIME st;
    FileTimeToLocalFileTime(&c.time, &lt);
    FileTimeToSystemTime(&lt, &st);
    static const wchar_t* mon[] = { L"Jan", L"Feb", L"Mar", L"Apr", L"May", L"Jun", L"Jul", L"Aug", L"Sep", L"Oct", L"Nov", L"Dec" };
    const int64_t days = Today() - DayNumber(c.time);
    wchar_t b[64];
    if (days == 0) swprintf_s(b, L"Today %02d:%02d", st.wHour, st.wMinute);
    else if (days == 1) swprintf_s(b, L"Yesterday %02d:%02d", st.wHour, st.wMinute);
    else swprintf_s(b, L"%s %d, %02d:%02d", mon[(st.wMonth + 11) % 12], st.wDay, st.wHour, st.wMinute);
    c.title = (c.game.empty() ? c.kind : c.game) + L"  \x00B7  " + b;
}
bool Passes(Gal* g, const GClip& c) {
    if (g->chip <= 0 || g->chip >= (int)g->chips.size()) return true;
    const Chip& ch = g->chips[g->chip];
    switch (ch.kind) {
        case 1: return DayNumber(c.time) == Today();
        case 2: return Today() - DayNumber(c.time) < 7;
        case 3: return c.kind == L"Recording";
        case 4: return _wcsicmp(c.game.c_str(), ch.game.c_str()) == 0;
    }
    return true;
}
void BuildChips(Gal* g) {
    g->chips.clear();
    g->chips.push_back({ L"All", L"", 0 });
    g->chips.push_back({ L"Today", L"", 1 });
    g->chips.push_back({ L"This week", L"", 2 });
    bool rec = false;
    std::map<std::wstring, int> games;
    for (auto& c : g->clips) { rec |= c.kind == L"Recording"; if (!c.game.empty()) games[c.game]++; }
    if (rec) g->chips.push_back({ L"Recordings", L"", 3 });
    std::vector<std::pair<int, std::wstring>> byCount;
    for (auto& [name, n] : games) byCount.push_back({ -n, name });
    std::sort(byCount.begin(), byCount.end());
    for (size_t i = 0; i < byCount.size() && i < 8; i++) g->chips.push_back({ byCount[i].second, byCount[i].second, 4 });
    // lay them out
    float x = kPad;
    for (auto& c : g->chips) {
        const float tw = g->fChip ? g->g.Width(g->fChip.Get(), c.label) : 60;
        c.x0 = x;
        c.x1 = x + tw + 26;
        x = c.x1 + 8;
    }
    while (g->chips.size() > 1 && g->chips.back().x1 > kW - kPad) g->chips.pop_back();   // keep one row
}
void ApplyFilter(Gal* g) {
    g->shown.clear();
    for (int i = 0; i < (int)g->clips.size(); i++) if (Passes(g, g->clips[i])) g->shown.push_back(i);
    if (g->sel >= (int)g->shown.size()) g->sel = (int)g->shown.size() - 1;
    const int rows = ((int)g->shown.size() + kCols - 1) / kCols;
    const float maxScroll = std::max(0.0f, rows * (kCardH + kGap) - kGap + 8 - ViewH());
    g->scrollTo = std::clamp(g->scrollTo, 0.0f, maxScroll);
    g->scroll = std::clamp(g->scroll, 0.0f, maxScroll);
}
// Re-reads the folder; keeps thumbnails and lengths already fetched. Returns true if anything changed.
bool Relist(Gal* g) {
    auto files = ListClips(g->folder, 600);
    uint64_t sig = files.size();
    for (auto& f : files) sig = sig * 1099511628211ull ^ (((uint64_t)f.time.dwHighDateTime << 32 | f.time.dwLowDateTime) + f.size);
    if (sig == g->listSig && !g->clips.empty()) return false;
    g->listSig = sig;
    std::map<std::wstring, GClip> old;
    for (auto& c : g->clips) old[c.path] = std::move(c);
    g->clips.clear();
    for (auto& f : files) {
        GClip c;
        auto it = old.find(f.path);
        if (it != old.end() && it->second.size == f.size) c = std::move(it->second);
        c.path = f.path;
        c.time = f.time;
        c.size = f.size;
        Describe(g, c);
        g->clips.push_back(std::move(c));
    }
    std::wstring keepGame = g->chip > 0 && g->chip < (int)g->chips.size() && g->chips[g->chip].kind == 4 ? g->chips[g->chip].game : L"";
    const int keepKind = g->chip > 0 && g->chip < (int)g->chips.size() ? g->chips[g->chip].kind : 0;
    BuildChips(g);
    g->chip = 0;
    for (int i = 0; i < (int)g->chips.size(); i++)
        if (g->chips[i].kind == keepKind && (keepKind != 4 || g->chips[i].game == keepGame)) { g->chip = i; break; }
    ApplyFilter(g);
    return true;
}

// ---- geometry
D2D1_RECT_F CardRect(Gal* g, int n) {   // n = index into shown
    const int r = n / kCols, c = n % kCols;
    const float x = kPad + c * (kCardW + kGap), y = kGridTop + 4 + r * (kCardH + kGap) - g->scroll;
    return { x, y, x + kCardW, y + kCardH };
}
D2D1_RECT_F ThumbRect(D2D1_RECT_F c) { return { c.left + 6, c.top + 6, c.right - 6, c.top + 6 + kThumbH - 6 }; }
D2D1_RECT_F BtnRect(D2D1_RECT_F c, int b) {
    const float x = c.left + 10 + b * (kBtnW + kBtnGap), y = c.bottom - 10 - kBtnH;
    return { x, y, x + kBtnW, y + kBtnH };
}
D2D1_RECT_F ChipRect(const Chip& c) { return { c.x0, kChipTop, c.x1, kChipTop + kChipH }; }
bool CardVisible(D2D1_RECT_F r) { return r.bottom > kGridTop && r.top < GridBottom(); }

int HitTest(Gal* g, D2D1_POINT_2F p) {
    if (Inside(kMinR, p)) return kHitMin;
    if (Inside(kCloseR, p)) return kHitClose;
    if (Inside(kFolderR, p)) return kHitFolder;
    for (int i = 0; i < (int)g->chips.size(); i++) if (Inside(ChipRect(g->chips[i]), p)) return kHitChip0 + i;
    if (p.y < kGridTop || p.y >= GridBottom()) return kNone;
    for (int n = 0; n < (int)g->shown.size(); n++) {
        const D2D1_RECT_F r = CardRect(g, n);
        if (!Inside(r, p)) continue;
        for (int b = 0; b < kActions; b++) if (Inside(BtnRect(r, b), p)) return kHitCard0 + n * 8 + 1 + b;
        return kHitCard0 + n * 8;
    }
    return kNone;
}

// ---- resources
void MakeFormats(Gal* g) {
    auto& x = g->g;
    g->fTitle = x.Format(x.display, 20, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    g->fSub = x.Format(x.text, 12, DWRITE_FONT_WEIGHT_NORMAL);
    g->fBody = x.Format(x.text, 12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    g->fSmall = x.Format(x.text, 11.5f, DWRITE_FONT_WEIGHT_NORMAL);
    g->fMono = x.Format(x.mono, 11.5f, DWRITE_FONT_WEIGHT_NORMAL);
    g->fChip = x.Format(x.text, 12, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
    g->fIcon = x.Format(L"Segoe MDL2 Assets", 13, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER);
    g->fBadge = x.Format(x.mono, 11, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
    g->fTip = x.Format(x.text, 11.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
}
void DropTarget(Gal* g) {
    for (auto& c : g->clips) c.bmp.Reset();
    g->logo.Reset(); g->logoKey.clear(); g->brush.Reset(); g->rt.Reset();
}
bool EnsureTarget(Gal* g) {
    if (g->rt) return true;
    RECT rc;
    GetClientRect(g->w, &rc);
    // Opaque software target, like the hub: never touches the game's GPU, no per-open driver handle leak.
    auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,
                                              D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), (float)g->dpi, (float)g->dpi);
    auto hp = D2D1::HwndRenderTargetProperties(g->w, D2D1::SizeU(rc.right, rc.bottom), D2D1_PRESENT_OPTIONS_IMMEDIATELY);
    if (FAILED(g->g.d2d->CreateHwndRenderTarget(props, hp, &g->rt))) return false;
    g->rt->CreateSolidColorBrush(Hex(kText), &g->brush);
    return true;
}
void LoadIcons(Gal* g) {
    const COLORREF tint = AccentColorRef(g->cfg);
    SendMessageW(g->w, WM_SETICON, ICON_SMALL, 0);
    SendMessageW(g->w, WM_SETICON, ICON_BIG, 0);
    for (HICON* i : { &g->iconSmall, &g->iconBig }) if (*i) { DestroyIcon(*i); *i = nullptr; }
    g->iconSmall = LoadAppIconFrom(g->cfg.custom_icon, GetSystemMetricsForDpi(SM_CXSMICON, g->dpi), tint);
    g->iconBig = LoadAppIconFrom(g->cfg.custom_icon, GetSystemMetricsForDpi(SM_CXICON, g->dpi), tint);
    SendMessageW(g->w, WM_SETICON, ICON_SMALL, (LPARAM)g->iconSmall);
    SendMessageW(g->w, WM_SETICON, ICON_BIG, (LPARAM)g->iconBig);
}
void Request(Gal* g, GClip& c) {
    if (c.requested) return;
    c.requested = true;
    { std::lock_guard<std::mutex> l(g->worker->m); g->worker->q.push_back(c.path); }
    g->worker->cv.notify_one();
}

// ---- painting
void Button(Gal* g, Painter& p, const Pal& pal, D2D1_RECT_F r, const wchar_t* glyph, bool hot, bool pressed, D2D1_COLOR_F tone, bool icon) {
    const float rad = 6;
    D2D1_COLOR_F fill = Alpha(pal.wash, hot ? 0.10f : 0.04f);
    if (pressed) fill = Alpha(pal.wash, 0.16f);
    p.Fill(r, rad, fill);
    p.Stroke(r, rad, hot ? Alpha(tone, 0.7f) : pal.edge);
    g->g.Text(p.rt, g->brush.Get(), icon ? g->fIcon.Get() : g->fChip.Get(), glyph, r, hot ? tone : pal.sub);
}
void DrawCard(Gal* g, Painter& p, const Pal& pal, D2D1_COLOR_F acc, int n) {
    GClip& c = g->clips[g->shown[n]];
    const D2D1_RECT_F r = CardRect(g, n);
    const int hotN = g->hot >= kHitCard0 ? (g->hot - kHitCard0) / 8 : -1, hotPart = g->hot >= kHitCard0 ? (g->hot - kHitCard0) % 8 : -1;
    const bool hov = hotN == n, selected = g->sel == n;
    p.Fill(r, 10, hov ? pal.cardHi : pal.card);
    p.Stroke(r, 10, selected ? acc : hov ? Mix(pal.edge, acc, 0.5f) : pal.edge, selected ? 1.5f : 1.0f);
    // thumbnail (cover-fit, rounded) or a placeholder film frame
    const D2D1_RECT_F tr = ThumbRect(r);
    Request(g, c);
    if (!c.bmp && !c.px.empty()) {
        p.rt->CreateBitmap(D2D1::SizeU(c.tw, c.th), c.px.data(), c.tw * 4,
                            D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE)), &c.bmp);
    }
    if (c.bmp) {
        const float bw = (float)c.tw, bh = (float)c.th;
        const float k = std::max((tr.right - tr.left) / bw, (tr.bottom - tr.top) / bh);
        ComPtr<ID2D1BitmapBrush> bb;
        if (SUCCEEDED(p.rt->CreateBitmapBrush(c.bmp.Get(), D2D1::BitmapBrushProperties(D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE_CLAMP,
                                                                                        D2D1_BITMAP_INTERPOLATION_MODE_LINEAR), &bb))) {
            const float ox = (tr.left + tr.right) / 2 - bw * k / 2, oy = (tr.top + tr.bottom) / 2 - bh * k / 2;
            bb->SetTransform(D2D1::Matrix3x2F::Scale(k, k) * D2D1::Matrix3x2F::Translation(ox, oy));
            p.rt->FillRoundedRectangle(D2D1::RoundedRect(tr, 6, 6), bb.Get());
        }
    } else {
        p.Fill(tr, 6, Mix(pal.base, pal.card, 0.5f));
        const float cx = (tr.left + tr.right) / 2, cy = (tr.top + tr.bottom) / 2;
        g->g.Text(p.rt, g->brush.Get(), g->fIcon.Get(), c.thumbDone ? L"\xE714" : L"\xE895", { cx - 20, cy - 12, cx + 20, cy + 12 },
                  Alpha(pal.sub, 0.7f));
    }
    p.Stroke(tr, 6, Alpha(pal.edge, 0.8f));
    if (c.secs > 0) {   // length badge
        const std::wstring t = Clock(c.secs);
        const float w = g->g.Width(g->fBadge.Get(), t) + 12;
        const D2D1_RECT_F b{ tr.right - 6 - w, tr.bottom - 6 - 18, tr.right - 6, tr.bottom - 6 };
        p.Fill(b, 4, Hex(0x000000, 0.72f));
        g->g.Text(p.rt, g->brush.Get(), g->fBadge.Get(), t, b, Hex(0xFFFFFF), true);
    }
    if (c.kind != L"Clip") {   // kind tag (Recording / Trim / Discord)
        const float w = g->g.Width(g->fBadge.Get(), c.kind) + 12;
        const D2D1_RECT_F b{ tr.left + 6, tr.top + 6, tr.left + 6 + w, tr.top + 24 };
        p.Fill(b, 4, Hex(0x000000, 0.65f));
        g->g.Text(p.rt, g->brush.Get(), g->fBadge.Get(), c.kind, b, c.kind == L"Recording" ? Hex(kBad) : acc);
    }
    // text
    const float ty = tr.bottom + 8;
    g->g.Text(p.rt, g->brush.Get(), g->fBody.Get(), c.title, { r.left + 10, ty, r.right - 10, ty + 18 }, pal.text);
    std::wstring meta = SizeText(c.size);
    if (c.secs > 0) meta = Clock(c.secs) + L"  \x00B7  " + meta;
    g->g.Text(p.rt, g->brush.Get(), g->fMono.Get(), meta, { r.left + 10, ty + 19, r.right - 10, ty + 35 }, pal.sub, true);
    // actions
    for (int b = 0; b < kActions; b++) {
        const bool bh = hov && hotPart == b + 1, bp = g->down == g->hot && bh;
        const D2D1_COLOR_F tone = b == 5 ? Hex(kBad) : b == 3 ? acc : Mix(pal.text, acc, 0.6f);
        Button(g, p, pal, BtnRect(r, b), kGlyph[b], bh, bp, tone, true);
    }
}
void DrawTip(Gal* g, Painter& p, const Pal& pal) {
    if (g->hot < kHitCard0 || (g->hot - kHitCard0) % 8 == 0) return;
    const int n = (g->hot - kHitCard0) / 8, b = (g->hot - kHitCard0) % 8 - 1;
    if (n >= (int)g->shown.size()) return;
    const D2D1_RECT_F br = BtnRect(CardRect(g, n), b);
    const float w = g->g.Width(g->fTip.Get(), kTip[b]) + 18;
    float x = (br.left + br.right) / 2 - w / 2;
    x = std::clamp(x, 6.0f, kW - 6 - w);
    const D2D1_RECT_F t{ x, br.top - 30, x + w, br.top - 6 };
    p.Fill(t, 6, Mix(pal.cardHi, pal.text, pal.light > 0.5f ? 0.85f : 0.08f));
    p.Stroke(t, 6, pal.edge);
    g->g.Text(p.rt, g->brush.Get(), g->fTip.Get(), kTip[b], t, pal.light > 0.5f ? Hex(0xFFFFFF) : pal.text);
}

HRESULT Render(Gal* g, ID2D1RenderTarget* rt) {
    const Pal pal = g->fade.Now();
    const D2D1_COLOR_F acc = Hex(AccentRGB(g->cfg));
    Painter p{ rt, g->g.d2d.Get(), g->brush.Get() };
    wchar_t key[48];
    swprintf_s(key, L"|%06X|%u", AccentRGB(g->cfg), g->dpi);
    if (!g->logo || g->logoKey != g->cfg.custom_icon + key) {
        g->logoKey = g->cfg.custom_icon + key;
        g->logo = LogoBitmap(rt, g->cfg.custom_icon, Px(40 * 1.25f, g->dpi), AccentColorRef(g->cfg));
    }
    rt->BeginDraw();
    rt->SetTransform(D2D1::Matrix3x2F::Identity());
    D2D1_COLOR_F bg = pal.base;
    bg.a = 1.0f;   // opaque: nothing behind the window shows through
    rt->Clear(bg);

    // grid (clipped to its band, under the header)
    rt->PushAxisAlignedClip({ 0, kGridTop, kW, GridBottom() }, D2D1_ANTIALIAS_MODE_ALIASED);
    for (int n = 0; n < (int)g->shown.size(); n++) if (CardVisible(CardRect(g, n))) DrawCard(g, p, pal, acc, n);
    if (g->shown.empty()) {
        const std::wstring msg = g->clips.empty() ? L"No clips yet \x2014 press " + g->cfg.hotkey + L" in a game and it shows up here."
                                                  : L"No clips match this filter.";
        g->g.Text(rt, g->brush.Get(), g->fBody.Get(), msg, { kPad, kGridTop + 40, kW - kPad, kGridTop + 64 }, pal.sub);
    }
    rt->PopAxisAlignedClip();
    {   // scrollbar
        const int rows = ((int)g->shown.size() + kCols - 1) / kCols;
        const float content = rows * (kCardH + kGap) - kGap + 8;
        if (content > ViewH()) {
            const float h = std::max(30.0f, ViewH() * ViewH() / content), y = kGridTop + (ViewH() - h) * g->scroll / (content - ViewH());
            p.Fill({ kW - 8, y, kW - 4, y + h }, 2, Alpha(pal.sub, 0.45f));
        }
    }

    // header
    DrawLogo(p, g->logo.Get(), { kPad + 18, 34 }, 40, acc, 0.6f);
    g->g.Text(rt, g->brush.Get(), g->fTitle.Get(), L"Clip Gallery", { 66, 14, 300, 38 }, pal.text);
    {
        uint64_t total = 0;
        for (auto& c : g->clips) total += c.size;
        wchar_t b[160];
        swprintf_s(b, L"%zu clip%s  \x00B7  %s  \x00B7  newest first", g->clips.size(), g->clips.size() == 1 ? L"" : L"s", SizeText(total).c_str());
        g->g.Text(rt, g->brush.Get(), g->fSub.Get(), b, { 66, 38, kFolderR.left - 10, 54 }, pal.sub);
    }
    Button(g, p, pal, kFolderR, L"Open folder", g->hot == kHitFolder, g->down == kHitFolder, acc, false);
    for (int i : { (int)kHitMin, (int)kHitClose }) {
        const D2D1_RECT_F r = i == kHitMin ? kMinR : kCloseR;
        const bool h = g->hot == i;
        p.Fill(r, 11, i == kHitClose && h ? Hex(kBad, 0.85f) : Alpha(pal.wash, h ? 0.10f : 0.03f));
        const float cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2;
        const D2D1_COLOR_F ink = i == kHitClose && h ? Hex(0xFFFFFF) : pal.sub;
        if (i == kHitMin) p.Line({ cx - 4.5f, cy }, { cx + 4.5f, cy }, ink, 1.2f);
        else { p.Line({ cx - 4, cy - 4 }, { cx + 4, cy + 4 }, ink, 1.2f); p.Line({ cx + 4, cy - 4 }, { cx - 4, cy + 4 }, ink, 1.2f); }
    }
    // filter chips
    for (int i = 0; i < (int)g->chips.size(); i++) {
        const D2D1_RECT_F r = ChipRect(g->chips[i]);
        const bool on = i == g->chip, h = g->hot == kHitChip0 + i;
        p.Fill(r, kChipH / 2, on ? acc : Alpha(pal.wash, h ? 0.09f : 0.04f));
        if (!on) p.Stroke(r, kChipH / 2, h ? Alpha(acc, 0.7f) : pal.edge);
        g->g.Text(rt, g->brush.Get(), g->fChip.Get(), g->chips[i].label, r, on ? OnColor(acc) : h ? pal.text : pal.sub);
    }
    p.Line({ kPad, kGridTop - 4.5f }, { kW - kPad, kGridTop - 4.5f }, pal.edge, 1);
    // footer
    p.Line({ kPad, GridBottom() + 0.5f }, { kW - kPad, GridBottom() + 0.5f }, pal.edge, 1);
    g->g.Text(rt, g->brush.Get(), g->fSmall.Get(),
              L"Double-click a clip for Quick Trim  \x00B7  Del moves it to the Recycle Bin  \x00B7  thumbnails come from Windows",
              { kPad, GridBottom() + 2, kW - kPad, kH - 2 }, pal.muted);
    DrawTip(g, p, pal);
    return rt->EndDraw();
}
void Paint(Gal* g) {
    if (!EnsureTarget(g)) return;
    if (FAILED(Render(g, g->rt.Get()))) { DropTarget(g); InvalidateRect(g->w, nullptr, FALSE); }
}
#ifdef RB_TEST_INSTANCE
// Test hook (RB_GALLERY_DUMP=file.png): renders the window offscreen 4 s after it opens (thumbnails loaded).
void DumpPng(Gal* g, const std::wstring& file) {
    ComPtr<IWICImagingFactory> f;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f)))) return;
    const int pw = Px(kW, g->dpi), ph = Px(kH, g->dpi);
    ComPtr<IWICBitmap> bmp;
    ComPtr<ID2D1RenderTarget> rt;
    if (FAILED(f->CreateBitmap(pw, ph, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bmp))) return;
    auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,
                                              D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), (float)g->dpi, (float)g->dpi);
    if (FAILED(g->g.d2d->CreateWicBitmapRenderTarget(bmp.Get(), props, &rt))) return;
    DropTarget(g);   // bitmaps belong to one target: the window's are rebuilt on its next paint
    rt->CreateSolidColorBrush(Hex(kText), &g->brush);
    Render(g, rt.Get());
    for (auto& c : g->clips) c.bmp.Reset();
    g->logo.Reset(); g->logoKey.clear(); g->brush.Reset();
    std::vector<BYTE> px((size_t)pw * ph * 4);
    bmp->CopyPixels(nullptr, pw * 4, (UINT)px.size(), px.data());
    SavePng(file.c_str(), pw, ph, px.data());
    InvalidateRect(g->w, nullptr, FALSE);
}
#endif

// ---- behaviour
void Animate(Gal* g) {   // runs the frame timer while scrolling eases or the theme fades
    if (std::fabs(g->scroll - g->scrollTo) > 0.5f || g->fade.Moving()) SetTimer(g->w, kAnimTimer, FramePeriodMs(), nullptr);
}
void Look(Gal* g, bool animate) {
    Config c = g->cfg;
    if (g->hooks.look) g->hooks.look(c);
    const bool accChanged = AccentRGB(c) != AccentRGB(g->cfg) || c.custom_icon != g->cfg.custom_icon;
    g->cfg = c;
    if (g->fade.Set(ThemeIndex(c), animate)) ApplyChrome(g->w, g->fade.to);
    if (accChanged) LoadIcons(g);
    Animate(g);
    InvalidateRect(g->w, nullptr, FALSE);
}
void EnsureVisible(Gal* g, int n) {
    if (n < 0) return;
    const D2D1_RECT_F r = CardRect(g, n);
    const float top = r.top + g->scroll - kGridTop - 4, bottom = top + kCardH + 8;
    if (top < g->scrollTo) g->scrollTo = top;
    else if (bottom > g->scrollTo + ViewH()) g->scrollTo = bottom - ViewH();
    ApplyFilter(g);
    Animate(g);
}
void Reveal(const std::wstring& path) {
    PIDLIST_ABSOLUTE pidl = ILCreateFromPathW(path.c_str());
    if (pidl) { SHOpenFolderAndSelectItems(pidl, 0, nullptr, 0); ILFree(pidl); }
    else ShellExecuteW(nullptr, L"open", L"explorer.exe", (L"/select,\"" + path + L"\"").c_str(), nullptr, SW_SHOWNORMAL);
}
void DeleteClip(Gal* g, int n) {
    if (n < 0 || n >= (int)g->shown.size()) return;
    const std::wstring path = g->clips[g->shown[n]].path;
    const std::wstring name = path.substr(path.find_last_of(L'\\') + 1);
    const std::wstring msg = L"Move \"" + name + L"\" to the Recycle Bin?\n\nYou can restore it from there.";
    if (MessageBoxW(g->w, msg.c_str(), L"Delete clip", MB_OKCANCEL | MB_ICONQUESTION | MB_DEFBUTTON2) != IDOK) return;
    std::wstring from = path;
    from.push_back(L'\0');
    SHFILEOPSTRUCTW op{};
    op.hwnd = g->w;
    op.wFunc = FO_DELETE;
    op.pFrom = from.c_str();
    op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI;
    if (SHFileOperationW(&op) != 0 || op.fAnyOperationsAborted) {
        MessageBoxW(g->w, L"Could not delete that clip (is it open in a player or Quick Trim?).", L"Buffer", MB_ICONWARNING);
        return;
    }
    Log("Gallery: moved clip to Recycle Bin: %s", Narrow(path).c_str());
    Relist(g);
    InvalidateRect(g->w, nullptr, FALSE);
}
void Action(Gal* g, int n, int b) {   // b: 0 Play, 1 Trim, 2 Reveal, 3 Discord, 4 Link, 5 Delete
    if (n < 0 || n >= (int)g->shown.size()) return;
    const std::wstring path = g->clips[g->shown[n]].path;
    g->sel = n;
    switch (b) {
        case 0: ShellExecuteW(g->w, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL); break;
        case 1: if (g->hooks.openClip) g->hooks.openClip(path); break;
        case 2: Reveal(path); break;
        case 3: if (g->hooks.discordClip) g->hooks.discordClip(path); break;
        case 4: if (g->hooks.shareClip) g->hooks.shareClip(path); break;   // Quick Trim asks first (plain-English consent)
        case 5: DeleteClip(g, n); break;
    }
    InvalidateRect(g->w, nullptr, FALSE);
}
void Click(Gal* g, int item) {
    switch (item) {
        case kHitMin: ShowWindow(g->w, SW_MINIMIZE); return;
        case kHitClose: DestroyWindow(g->w); return;
        case kHitFolder: ShellExecuteW(g->w, L"open", g->folder.c_str(), nullptr, nullptr, SW_SHOWNORMAL); return;
    }
    if (item >= kHitChip0 && item < kHitCard0) {
        g->chip = item - kHitChip0;
        g->sel = -1;
        g->scroll = g->scrollTo = 0;
        ApplyFilter(g);
        InvalidateRect(g->w, nullptr, FALSE);
        return;
    }
    if (item >= kHitCard0) {
        const int n = (item - kHitCard0) / 8, part = (item - kHitCard0) % 8;
        if (part == 0) { g->sel = n; InvalidateRect(g->w, nullptr, FALSE); }
        else Action(g, n, part - 1);
    }
}
void SetHot(Gal* g, int item) {
    if (item == g->hot) return;
    g->hot = item;
    InvalidateRect(g->w, nullptr, FALSE);
}

LRESULT CALLBACK GalleryProc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    Gal* g = GA(w);
    if (!g) return DefWindowProcW(w, msg, wp, lp);
    switch (msg) {
        case WM_NCCALCSIZE: if (wp) return 0; break;
        case WM_NCACTIVATE: return DefWindowProcW(w, msg, wp, -1);
        case WM_NCHITTEST: {
            POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            ScreenToClient(w, &pt);
            const D2D1_POINT_2F d{ pt.x * 96.0f / g->dpi, pt.y * 96.0f / g->dpi };
            if (d.y < kHeaderH && HitTest(g, d) == kNone) return HTCAPTION;
            return HTCLIENT;
        }
        case WM_ERASEBKGND: return 1;
        case WM_PAINT: { PAINTSTRUCT ps; BeginPaint(w, &ps); Paint(g); EndPaint(w, &ps); return 0; }
        case WM_SIZE: if (g->rt && wp != SIZE_MINIMIZED) g->rt->Resize(D2D1::SizeU(LOWORD(lp), HIWORD(lp))); return 0;
        case WM_MOUSEMOVE:
            if (!g->tracking) { TRACKMOUSEEVENT t{ sizeof t, TME_LEAVE, w, 0 }; TrackMouseEvent(&t); g->tracking = true; }
            SetHot(g, HitTest(g, Dip(g, lp)));
            return 0;
        case WM_MOUSELEAVE: g->tracking = false; SetHot(g, kNone); return 0;
        case WM_SETCURSOR:
            if (LOWORD(lp) == HTCLIENT && g->hot != kNone && (g->hot < kHitCard0 || (g->hot - kHitCard0) % 8)) { SetCursor(LoadCursorW(nullptr, IDC_HAND)); return TRUE; }
            break;
        case WM_LBUTTONDOWN:
            SetFocus(w);
            g->down = HitTest(g, Dip(g, lp));
            if (g->down != kNone) SetCapture(w);
            InvalidateRect(w, nullptr, FALSE);
            return 0;
        case WM_LBUTTONUP: {
            const int item = g->down;
            g->down = kNone;
            ReleaseCapture();
            if (item != kNone && HitTest(g, Dip(g, lp)) == item) Click(g, item);   // may destroy the window
            else InvalidateRect(w, nullptr, FALSE);
            return 0;
        }
        case WM_LBUTTONDBLCLK: {
            const int item = HitTest(g, Dip(g, lp));
            if (item >= kHitCard0 && (item - kHitCard0) % 8 == 0) Action(g, (item - kHitCard0) / 8, 1);
            return 0;
        }
        case WM_MOUSEWHEEL:
            g->scrollTo -= GET_WHEEL_DELTA_WPARAM(wp) / 120.0f * (kCardH + kGap) * 0.6f;
            ApplyFilter(g);   // clamps
            Animate(g);
            return 0;
        case WM_GETDLGCODE: return DLGC_WANTALLKEYS;
        case WM_KEYDOWN: {
            const int count = (int)g->shown.size();
            int s = g->sel;
            switch (wp) {
                case VK_ESCAPE: DestroyWindow(w); return 0;
                case VK_DELETE: DeleteClip(g, g->sel); return 0;
                case VK_RETURN: Action(g, g->sel, 1); return 0;
                case VK_LEFT: s = std::max(0, s - 1); break;
                case VK_RIGHT: s = std::min(count - 1, s + 1); break;
                case VK_UP: s = s < 0 ? 0 : std::max(0, s - kCols); break;
                case VK_DOWN: s = s < 0 ? 0 : std::min(count - 1, s + kCols); break;
                case VK_HOME: s = 0; break;
                case VK_END: s = count - 1; break;
                default: return 0;
            }
            if (count) { g->sel = s; EnsureVisible(g, s); InvalidateRect(w, nullptr, FALSE); }
            return 0;
        }
        case WM_TIMER:
            if (wp == kListTimer) { if (Relist(g)) InvalidateRect(w, nullptr, FALSE); return 0; }
            if (wp == kAnimTimer) {
                const float d = g->scrollTo - g->scroll;
                g->scroll = std::fabs(d) < 0.5f ? g->scrollTo : g->scroll + d * 0.28f;
                if (std::fabs(g->scroll - g->scrollTo) <= 0.5f && !g->fade.Moving()) { g->scroll = g->scrollTo; KillTimer(w, kAnimTimer); }
                if (g->hot != kNone) { POINT pt; GetCursorPos(&pt); ScreenToClient(w, &pt); g->hot = HitTest(g, { pt.x * 96.0f / g->dpi, pt.y * 96.0f / g->dpi }); }
                InvalidateRect(w, nullptr, FALSE);
            }
            return 0;
        case WM_THUMB: {
            std::unique_ptr<ThumbResult> r((ThumbResult*)lp);
            for (auto& c : g->clips)
                if (c.path == r->path) {
                    c.thumbDone = true;
                    c.secs = r->secs;
                    if (!r->px.empty()) { c.px = std::move(r->px); c.tw = r->w; c.th = r->h; c.bmp.Reset(); }
                    InvalidateRect(w, nullptr, FALSE);
                    break;
                }
            return 0;
        }
#ifdef RB_TEST_INSTANCE
        case WM_APP + 42: { wchar_t f[MAX_PATH]; if (GetEnvironmentVariableW(L"RB_GALLERY_DUMP", f, MAX_PATH)) DumpPng(g, f); return 0; }
#endif
        case WM_GALREFRESH: Look(g, true); if (Relist(g)) InvalidateRect(w, nullptr, FALSE); return 0;
        case WM_DPICHANGED: {
            g->dpi = HIWORD(wp);
            const RECT* r = (const RECT*)lp;
            DropTarget(g);
            LoadIcons(g);
            SetWindowPos(w, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
            InvalidateRect(w, nullptr, FALSE);
            return 0;
        }
        case WM_DISPLAYCHANGE: DropTarget(g); InvalidateRect(w, nullptr, FALSE); return 0;
        case WM_CLOSE: DestroyWindow(w); return 0;
        case WM_DESTROY: {
            KillTimer(w, kListTimer);
            KillTimer(w, kAnimTimer);
            { std::lock_guard<std::mutex> l(g->worker->m); g->worker->quit = true; g->worker->q.clear(); }
            g->worker->cv.notify_all();   // the worker exits after its current fetch (its result is dropped)
            SendMessageW(w, WM_SETICON, ICON_SMALL, 0);
            SendMessageW(w, WM_SETICON, ICON_BIG, 0);
            for (HICON i : { g->iconSmall, g->iconBig }) if (i) DestroyIcon(i);
            auto closed = g->hooks.closed;
            SetWindowLongPtrW(w, GWLP_USERDATA, 0);
            delete g;   // thumbnails, bitmaps, target, formats, factories
            if (closed) closed();
            return 0;
        }
    }
    return DefWindowProcW(w, msg, wp, lp);
}

}  // namespace

void RefreshGallery(HWND gallery) { if (gallery) PostMessageW(gallery, WM_GALREFRESH, 0, 0); }

HWND OpenGallery(HINSTANCE inst, const GalleryHooks& hooks) {
    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW wc{ sizeof wc };
        wc.style = CS_DBLCLKS;
        wc.lpfnWndProc = GalleryProc;
        wc.hInstance = inst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"BufferGallery";
        RegisterClassExW(&wc);
        registered = true;
    }
    Gal* g = new Gal();
    g->hooks = hooks;
    if (!g->g.Init()) { delete g; return nullptr; }
    if (hooks.look) hooks.look(g->cfg);
    g->folder = ReplayFolder(g->cfg);
    MakeFormats(g);
    g->fade.Set(ThemeIndex(g->cfg), false);

    POINT pt; GetCursorPos(&pt);
    MONITORINFO mi{ sizeof mi };
    GetMonitorInfoW(MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY), &mi);
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    HWND w = CreateWindowExW(0, L"BufferGallery", L"Buffer \x2014 Clip Gallery", style, mi.rcWork.left, mi.rcWork.top, 100, 100,
                             nullptr, nullptr, inst, nullptr);
    if (!w) { delete g; return nullptr; }
    g->w = w;
    g->dpi = GetDpiForWindow(w);
    SetWindowLongPtrW(w, GWLP_USERDATA, (LONG_PTR)g);
    const int ww = Px(kW, g->dpi), wh = Px(kH, g->dpi);
    const RECT& wa = mi.rcWork;
    SetWindowPos(w, nullptr, wa.left + std::max(0L, (wa.right - wa.left - ww) / 2), wa.top + std::max(0L, (wa.bottom - wa.top - wh) / 2), ww, wh,
                 SWP_NOZORDER | SWP_FRAMECHANGED);
    ApplyChrome(w, g->fade.to);
    LoadIcons(g);
    g->worker = std::make_shared<Worker>();
    g->worker->w = w;
    std::thread(WorkerMain, g->worker).detach();
    Relist(g);
    SetTimer(w, kListTimer, 2000, nullptr);   // new / deleted clips show up while it's open
    ShowWindow(w, SW_SHOWNORMAL);
    SetForegroundWindow(w);
    SetFocus(w);
    Log("Clip Gallery opened (%zu clips)", g->clips.size());
    return w;
}
