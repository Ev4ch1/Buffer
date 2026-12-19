// Save popup: a non-activating, topmost popup in the top-right corner. A small "Event-Horizon" card (dark-matter
// fill, DWM-rounded corners and 1 px edge, accent hairline) with the TON 618 emblem, "Last N seconds clipped!"
// and an accent bar that drains as it goes. The window itself is opaque (no layered window, no per-pixel alpha:
// a software HwndRenderTarget with D2D1_ALPHA_MODE_IGNORE, cleared opaque); only its content animates: it fades
// up from the card colour while sliding in, then fades back and drifts up on exit. Clicking it dismisses it.
// The card is rendered once per toast into a cached bitmap; frames only blit it and draw the emblem and the bar.
// It lives on its own thread only while visible (~2.5 s); afterwards the window, every D2D object and the
// thread are gone. It is excluded from screen capture, so it never shows up in your recordings.
#include "ui.h"
#include <shellscalingapi.h>
#include <dwmapi.h>
#include <wincodec.h>
#include <cmath>
#include <algorithm>

namespace {
using namespace ui;

constexpr double kDuration = 2.5, kFadeIn = 0.18, kSlideIn = 0.30, kFadeOut = 0.45;

constexpr double kSpinIn = 0.60;   // accretion spin while sliding in, and again while fading out
// Disk phase (radians) at time el: a fast eased turn on entry, still while readable, a short turn on exit.
double DiskPhase(double el, double dur) {
    const double in = std::min(el / kSpinIn, 1.0);
    double ph = 5.5 * (1 - std::pow(1 - in, 3));
    const double outStart = dur - kFadeOut;
    if (el > outStart) { const double t = std::min((el - outStart) / kFadeOut, 1.0); ph += 3.5 * t * t; }
    return ph;
}double EaseOutBack(double t) { const double c1 = 1.70158, c3 = c1 + 1; return 1 + c3 * std::pow(t - 1, 3) + c1 * std::pow(t - 1, 2); }
double EaseOutCubic(double t) { t = std::clamp(t, 0.0, 1.0); return 1 - std::pow(1 - t, 3); }

std::mutex g_m;
std::thread g_th;
bool g_running = false, g_restart = false;
std::atomic<bool> g_quit{ false };
bool g_dismiss = false;   // clicked (toast thread only)
ToastInfo g_next;

// The card, without the emblem and the bar: drawn once per toast (and again if a newer save replaces it).
void DrawCard(Gfx& g, ID2D1RenderTarget* rt, ID2D1SolidColorBrush* b, const ToastInfo& info, D2D1_RECT_F card,
              IDWriteTextFormat* fTitle, IDWriteTextFormat* fDetail, D2D1_COLOR_F acc) {
    Painter p{ rt, g.d2d.Get(), b };
    const float rad = 12, w = card.right - card.left;
    D2D1_COLOR_F base = Hex(Base());
    base.a = 1.0f;
    rt->Clear(base);
    p.FillV(card, 0, Hex(CardHi()), Hex(Base()));
    {   // a faint accent glow behind the emblem, clipped to the card
        ComPtr<ID2D1RoundedRectangleGeometry> clip;
        g.d2d->CreateRoundedRectangleGeometry(D2D1::RoundedRect(card, rad, rad), &clip);
        ComPtr<ID2D1Layer> layer;
        rt->CreateLayer(&layer);
        rt->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), clip.Get()), layer.Get());
        D2D1_GRADIENT_STOP st[2] = { { 0.0f, Alpha(acc, 0.16f) }, { 1.0f, Alpha(acc, 0.0f) } };
        ComPtr<ID2D1GradientStopCollection> sc;
        ComPtr<ID2D1RadialGradientBrush> glow;
        const D2D1_POINT_2F c{ card.left + 50, (card.top + card.bottom) / 2 };
        if (SUCCEEDED(rt->CreateGradientStopCollection(st, 2, &sc)) &&
            SUCCEEDED(rt->CreateRadialGradientBrush(D2D1::RadialGradientBrushProperties(c, { 0, 0 }, w * 0.32f, w * 0.32f), sc.Get(), &glow)))
            rt->FillRectangle(card, glow.Get());
        rt->PopLayer();
    }
    {   // accent hairline across the top, fading out at both ends
        D2D1_GRADIENT_STOP st[3] = { { 0.0f, Alpha(acc, 0.0f) }, { 0.3f, Alpha(acc, 0.85f) }, { 1.0f, Alpha(acc, 0.0f) } };
        ComPtr<ID2D1GradientStopCollection> sc;
        ComPtr<ID2D1LinearGradientBrush> lb;
        if (SUCCEEDED(rt->CreateGradientStopCollection(st, 3, &sc)) &&
            SUCCEEDED(rt->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties({ card.left + rad, 0 }, { card.right - rad, 0 }), sc.Get(), &lb)))
            rt->DrawLine({ card.left + rad, card.top + 0.5f }, { card.right - rad, card.top + 0.5f }, lb.Get(), 1.0f);
    }
    const float tx = card.left + 100;
    wchar_t line[160];
    if (!info.title.empty()) wcsncpy_s(line, info.title.c_str(), _TRUNCATE);
    else if (info.ok) swprintf_s(line, L"Last %d seconds clipped!", info.seconds);
    else wcscpy_s(line, L"Clip could not be saved");
    g.Text(rt, b, fTitle, line, { tx, card.top + 14, card.right - 18, card.top + 40 }, Hex(0xF5F7FF));
    const bool tall = !info.title.empty();
    if (tall) fDetail->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
    g.Text(rt, b, fDetail, info.detail, { tx, card.top + 42, card.right - 18, card.bottom - (tall ? 22 : 26) }, Hex(kSub));
    const float by = card.bottom - 18;
    p.Fill({ tx, by, card.right - 20, by + 3 }, 1.5f, Hex(TrackC()));   // progress track
}
void ToastThread() {
    static bool registered = false;
    if (!registered) {
        WNDCLASSW wc{};
        wc.lpfnWndProc = [](HWND h, UINT m, WPARAM wp, LPARAM lp) -> LRESULT {
            if (m == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
            if (m == WM_LBUTTONDOWN || m == WM_RBUTTONDOWN) { g_dismiss = true; return 0; }   // click: fade out now
            if (m == WM_ERASEBKGND) return 1;
            return DefWindowProcW(h, m, wp, lp);
        };
        wc.hCursor = LoadCursorW(nullptr, IDC_HAND);
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"BufferToast";
        RegisterClassW(&wc);
        registered = true;
    }
    Gfx g;
    if (!g.Init()) { std::lock_guard<std::mutex> l(g_m); g_running = false; return; }
    // Show on the monitor the user is looking at (the game's).
    HMONITOR mon = MonitorFromWindow(GetForegroundWindow(), MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{ sizeof mi };
    GetMonitorInfoW(mon, &mi);
    UINT dpiX = 96, dpiY = 96;
    GetDpiForMonitor(mon, MDT_EFFECTIVE_DPI, &dpiX, &dpiY);
    const float sc = dpiX / 96.0f;
    bool tall = false;   // welcome toast: two lines of detail
    { std::lock_guard<std::mutex> l(g_m); tall = !g_next.title.empty(); }
    const float cardW = tall ? 420.0f : 380.0f, cardH = tall ? 112.0f : 92.0f, slideDip = 28;
    const float Wd = cardW, Hd = cardH;   // the window is the card; the content slides inside it
    const int W = (int)std::ceil(Wd * sc), H = (int)std::ceil(Hd * sc);
    const int baseX = mi.rcWork.right - (int)std::lround((20 + cardW) * sc), baseY = mi.rcWork.top + (int)std::lround(20 * sc);

    g_dismiss = false;
    HWND w = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
                             L"BufferToast", L"", WS_POPUP, baseX, baseY, W, H, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    SetWindowDisplayAffinity(w, 0x11 /*WDA_EXCLUDEFROMCAPTURE: keep it out of the recording*/);
    {   // Windows 11: rounded corners and a 1 px edge from DWM (an opaque window, nothing behind shows through)
        DWORD corner = 2 /*DWMWCP_ROUND*/;
        DwmSetWindowAttribute(w, 33 /*DWMWA_WINDOW_CORNER_PREFERENCE*/, &corner, sizeof corner);
        COLORREF edge = RGB(0x1F, 0x24, 0x33);
        DwmSetWindowAttribute(w, 34 /*DWMWA_BORDER_COLOR*/, &edge, sizeof edge);
    }

    ComPtr<ID2D1HwndRenderTarget> rt;
    // Software rasterizer: the popup appears over a running game, so it never creates a GPU device of its own
    // (and avoids a per-popup kernel-handle leak some drivers have when Direct2D drops a hardware device).
    // Opaque: D2D1_ALPHA_MODE_IGNORE, and every frame starts with an opaque Clear.
    auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,
                                              D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), (float)dpiX, (float)dpiX);
    g.d2d->CreateHwndRenderTarget(props, D2D1::HwndRenderTargetProperties(w, D2D1::SizeU(W, H), D2D1_PRESENT_OPTIONS_IMMEDIATELY), &rt);
    ComPtr<ID2D1SolidColorBrush> brush;
    ComPtr<ID2D1Bitmap> emblem, layer;
    if (rt) rt->CreateSolidColorBrush(Hex(kText), &brush);
    auto fTitle = g.Format(g.display, 17.5f, DWRITE_FONT_WEIGHT_BOLD);
    auto fDetail = g.Format(g.text, 12.5f, DWRITE_FONT_WEIGHT_NORMAL);
    fDetail->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);

    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    // Test hook: RB_TOAST_DUMP=<prefix> writes <prefix>_<ms>.png at these moments and logs the frame rate.
    wchar_t dumpBuf[MAX_PATH] = {};
#ifdef RB_TEST_INSTANCE
    const wchar_t* dumpPath = GetEnvironmentVariableW(L"RB_TOAST_DUMP", dumpBuf, MAX_PATH) ? dumpBuf : nullptr;
#else
    const wchar_t* dumpPath = nullptr;   // test builds only
    (void)dumpBuf;
#endif
    static const double kDumpAt[] = { 0.10, 0.36, 0.58, 1.08, 2.05, 2.30 };
    size_t dumpNext = 0;
    int frames = 0, layerGen = -1, infoGen = 0, emblemGen = -1, emblemRenders = 0;
    float emblemPhase = -1;
    const int emblemPx = (int)std::ceil(58 * sc);
    bool shown = false;
    ToastInfo info;
    std::vector<std::wstring> toOpen;
    int64_t t0 = 0;
    const D2D1_RECT_F card{ 0, 0, cardW, cardH };
    // One frame (between BeginDraw and EndDraw is the caller's): card ground, sliding content, emblem, bar, fade.
    auto compose = [&](ID2D1RenderTarget* t, ID2D1SolidColorBrush* b, ID2D1Bitmap* lay, ID2D1Bitmap* emb, double el, double dur, double alpha,
                       float dx, float dy, float pop, D2D1_COLOR_F acc) {
        t->BeginDraw();
        D2D1_COLOR_F base = Hex(Base());
        base.a = 1.0f;
        t->Clear(base);
        Painter p{ t, g.d2d.Get(), b };
        if (lay) t->DrawBitmap(lay, { 0, 0, Wd, Hd }, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);   // card ground
        t->SetTransform(D2D1::Matrix3x2F::Translation(dx, dy));
        if (lay) {   // text and track slide in over the ground (the card bitmap again, clipped to its content)
            t->PushAxisAlignedClip({ card.left + 92, card.top + 8, card.right - 10, card.bottom - 8 }, D2D1_ANTIALIAS_MODE_ALIASED);
            t->DrawBitmap(lay, { 0, 0, Wd, Hd }, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
            t->PopAxisAlignedClip();
        }
        DrawLogo(p, emb, { card.left + 50, (card.top + card.bottom) / 2 }, 58, acc, 0.0f, pop);
        const float tx = card.left + 100, bw = card.right - 20 - tx, by = card.bottom - 18;   // neon bar draining over the toast's life
        const float left = (float)std::clamp(1.0 - el / dur, 0.0, 1.0);
        if (left > 0) {
            p.Fill({ tx - 2, by - 2, tx + bw * left + 2, by + 5 }, 3.5f, Alpha(acc, 0.16f));
            p.Fill({ tx, by, tx + std::max(4.0f, bw * left), by + 3 }, 1.5f, acc);
        }
        t->SetTransform(D2D1::Matrix3x2F::Identity());
        if (alpha < 0.999) p.Fill({ 0, 0, Wd, Hd }, 0, Alpha(base, (float)(1.0 - alpha)));   // content fades from the card colour
    };
    for (;;) {
        {
            std::lock_guard<std::mutex> l(g_m);
            if (g_restart) {               // a newer save replaces the current toast
                if (!info.openPath.empty()) toOpen.push_back(info.openPath);
                info = g_next;
                infoGen++;
                g_restart = false;
                t0 = NowHns();
            }
            const double el = (NowHns() - t0) / (double)kHnsPerSec;
            if (g_dismiss && el < std::max(kDuration, info.duration) - kFadeOut) {   // clicked: jump to the fade-out
                t0 = NowHns() - (int64_t)((std::max(kDuration, info.duration) - kFadeOut) * kHnsPerSec);
                g_dismiss = false;
            }
            if (el >= std::max(kDuration, info.duration) || g_quit) {
                if (!info.openPath.empty() && !g_quit) toOpen.push_back(info.openPath);
                g_running = false;
                break;
            }
        }
        const double el = (NowHns() - t0) / (double)kHnsPerSec;
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);

        const D2D1_COLOR_F acc = info.ok ? Ref(info.accent) : Hex(kBad);
        const double dur = std::max(kDuration, info.duration);
        const double fadeIn = EaseOutCubic(el / kFadeIn), out = el > dur - kFadeOut ? EaseOutCubic((el - (dur - kFadeOut)) / kFadeOut) : 0.0;
        const double alpha = std::clamp(fadeIn * (1.0 - out), 0.0, 1.0);
        const float dx = slideDip * (float)(1.0 - EaseOutCubic(el / kSlideIn)), dy = -6.0f * (float)out;   // content slides in from the right, drifts up on exit
        if (rt) {
            if (layerGen != infoGen && fTitle && fDetail) {
                layerGen = infoGen;
                layer.Reset();
                ComPtr<ID2D1BitmapRenderTarget> lrt;
                if (SUCCEEDED(rt->CreateCompatibleRenderTarget(D2D1::SizeF(Wd, Hd), &lrt))) {
                    lrt->BeginDraw();
                    DrawCard(g, lrt.Get(), brush.Get(), info, card, fTitle.Get(), fDetail.Get(), acc);
                    if (SUCCEEDED(lrt->EndDraw())) lrt->GetBitmap(&layer);
                }
            }
            // TON 618 emblem: pops in; the disk turns only while sliding in and fading out (re-rendered then)
            const float pop = (float)(el < 0.35 ? std::max(0.0, EaseOutBack(el / 0.35)) : 1.0);
            const float phase = (float)DiskPhase(el, dur);
            const bool spinning = el < kSpinIn || el > dur - kFadeOut;
            if (!emblem || (spinning && std::fabs(phase - emblemPhase) > 0.004f) || emblemGen != infoGen) {
                emblem = LogoBitmap(rt.Get(), CustomIcon(), emblemPx, info.accent, phase);
                emblemPhase = phase;
                emblemGen = infoGen;
                emblemRenders++;
            }
            compose(rt.Get(), brush.Get(), layer.Get(), emblem.Get(), el, dur, alpha, dx, dy, pop, acc);
            if (rt->EndDraw() == D2DERR_RECREATE_TARGET) { layer.Reset(); emblem.Reset(); layerGen = -1; }
        }
        frames++;
        if (dumpPath && dumpNext < std::size(kDumpAt) && el >= kDumpAt[dumpNext]) {
            wchar_t pth[MAX_PATH + 32];
            swprintf_s(pth, L"%s_%04d.png", dumpPath, (int)std::lround(el * 1000));
            ComPtr<IWICImagingFactory> wf;
            ComPtr<IWICBitmap> wb;
            ComPtr<ID2D1RenderTarget> wrt;
            ComPtr<ID2D1SolidColorBrush> wbr;
            auto wp = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,
                                                   D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), (float)dpiX, (float)dpiX);
            if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wf))) &&
                SUCCEEDED(wf->CreateBitmap(W, H, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &wb)) &&
                SUCCEEDED(g.d2d->CreateWicBitmapRenderTarget(wb.Get(), wp, &wrt)) && SUCCEEDED(wrt->CreateSolidColorBrush(Hex(kText), &wbr))) {
                const D2D1_COLOR_F acc = info.ok ? Ref(info.accent) : Hex(kBad);
                const double dur = std::max(kDuration, info.duration);
                ComPtr<ID2D1Bitmap> wl;
                ComPtr<ID2D1BitmapRenderTarget> lrt;
                if (SUCCEEDED(wrt->CreateCompatibleRenderTarget(D2D1::SizeF(Wd, Hd), &lrt))) {
                    lrt->BeginDraw();
                    DrawCard(g, lrt.Get(), wbr.Get(), info, card, fTitle.Get(), fDetail.Get(), acc);
                    if (SUCCEEDED(lrt->EndDraw())) lrt->GetBitmap(&wl);
                }
                auto we = LogoBitmap(wrt.Get(), CustomIcon(), emblemPx, info.accent, (float)DiskPhase(el, dur));
                const float dx = slideDip * (float)(1.0 - EaseOutCubic(el / kSlideIn));
                const double out = el > dur - kFadeOut ? EaseOutCubic((el - (dur - kFadeOut)) / kFadeOut) : 0.0;
                compose(wrt.Get(), wbr.Get(), wl.Get(), we.Get(), el, dur, alpha, dx, -6.0f * (float)out,
                        (float)(el < 0.35 ? std::max(0.0, EaseOutBack(el / 0.35)) : 1.0), acc);
                wrt->EndDraw();
                std::vector<BYTE> px((size_t)W * H * 4);
                wb->CopyPixels(nullptr, W * 4, (UINT)px.size(), px.data());
                SavePng(pth, W, H, px.data());
            }
            Log("toast test frame t=%.3f s phase=%.2f alpha=%.2f", el, DiskPhase(el, std::max(kDuration, info.duration)), alpha);
            dumpNext++;
        }

        if (!shown) { ShowWindow(w, SW_SHOWNOACTIVATE); shown = true; continue; }   // draw the first frame again, now on screen

        // Fixed 60 Hz schedule (absolute deadlines), so drawing time never stretches the frame period.
        const int64_t frameHns = kHnsPerSec / 60;
        const int64_t next = t0 + ((NowHns() - t0) / frameHns + 1) * frameHns;
        const int64_t wait = next - NowHns();
        if (wait > 0) {
            LARGE_INTEGER due;
            due.QuadPart = -wait;
            if (timer) { SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE); WaitForSingleObject(timer, 100); }
            else Sleep((DWORD)(wait / 10000));
        }
    }
    Log("Save toast: %d frames in %.2f s (%.1f fps), emblem rendered %d times", frames, (NowHns() - t0) / (double)kHnsPerSec,
        frames / ((NowHns() - t0) / (double)kHnsPerSec), emblemRenders);
    // Everything the animation used ends here: window, frame timer, D2D objects (scope).
    DestroyWindow(w);
    if (timer) CloseHandle(timer);
    layer.Reset(); emblem.Reset(); brush.Reset(); rt.Reset();
    // The clip opens (in Quick Trim) as the toast finishes, so the window never covers the toast.
    for (auto& p : toOpen) RequestOpenClip(p);
}

void ToastMain() {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);  // STA for ShellExecute + WIC
    ToastThread();
    CoUninitialize();
}

}  // namespace

void ShowSaveToast(const ToastInfo& t) {
    std::lock_guard<std::mutex> l(g_m);
    g_next = t;
    g_restart = true;
    if (g_running) return;              // the live toast picks the new info up on its next frame
    if (g_th.joinable()) g_th.join();   // previous toast thread is finishing (or done)
    g_running = true;
    g_quit = false;
    g_th = std::thread(ToastMain);
}

void ShutdownToast() {
    g_quit = true;
    std::thread t;
    { std::lock_guard<std::mutex> l(g_m); t = std::move(g_th); }
    if (t.joinable()) t.join();
}
