// Quick Trim window: preview a clip (MFPlay -> EVR, hardware decoded), pick a range with a
// dual-handle timeline, then Save Trim (lossless stream copy), Copy for Discord (clipboard CF_HDROP,
// auto-shrunk with the GPU encoder when over 19 MB, fully offline) or Share Full Quality (Link) (share.cpp,
// uploads only on that button press). Bookmarks and the AI highlight from <clip>.json show as glowing pips. "TON 618 Event-Horizon" look: borderless
// window, Direct2D drawing into the paint DC (the EVR video child is never painted over), a precision NLE
// timeline with photon-ring handles that snap magnetically to the 3-second keyframes (hold Alt to place
// freely), tabular mm:ss.cc timestamps and a live output-size readout that turns green when it fits Discord.
// Timers run only while playing or while a hover/press transition is moving. Created on demand; the
// player, worker thread, every D2D object and the icons are released when the window closes.
#include "ui.h"
#include <shellapi.h>
#include <shlobj.h>
#include <wincodec.h>
#include <windowsx.h>
#include <mfplay.h>
#include <mfapi.h>
#include <commctrl.h>
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace {
using namespace ui;

constexpr UINT WM_JOBDONE = WM_APP + 20, WM_JOBPROGRESS = WM_APP + 21, WM_SHAREMSG = WM_APP + 22;
constexpr UINT_PTR kTick = 1, kAnim = 2, kSidecarTimer = 10;
constexpr float kClientW = 880, kClientH = 784, kHeaderH = 46;
constexpr uint64_t kDiscordBudget = 19000000;     // bytes: a margin under Discord's 20 MB free limit
constexpr int64_t kMinSel = kHnsPerSec / 2;
constexpr int64_t kSnapStep = 3 * kHnsPerSec;     // the recorder's keyframe interval (video.cpp kGopSeconds)
constexpr float kSnapDip = 7;                     // magnet range
constexpr D2D1_RECT_F kVideo{ 16, 52, 864, 582 };
constexpr D2D1_RECT_F kPanel{ 16, 592, 864, 672 };   // timeline + readout card
constexpr D2D1_RECT_F kTrack{ 34, 598, 846, 640 };   // handle/track hit area
constexpr D2D1_RECT_F kReadout{ 32, 642, 848, 666 };
constexpr D2D1_RECT_F kStatus{ 18, 734, 862, 774 };

// Bottom row: play, open, save trim, Copy for Discord (offline), Share Full Quality (Link).
// [Copy YouTube Title/Tags] sits in the header when the clip has an upload pack.
enum Item { kNone = -1, kMin, kClose, kPlay, kOpen, kSave, kYouTube, kDiscord, kShare, kHandleA, kHandleB, kItems };
constexpr int kLastButton = kShare;
constexpr D2D1_RECT_F kItemRect[] = {
    { kClientW - 16 - 66, 12, kClientW - 16 - 36, 34 }, { kClientW - 16 - 30, 12, kClientW - 16, 34 },
    { 16, 684, 60, 724 }, { 68, 684, 188, 724 }, { 196, 684, 300, 724 },
    { kClientW - 16 - 66 - 10 - 184, 10, kClientW - 16 - 66 - 10, 36 },
    { 308, 684, 584, 724 }, { 592, 684, 864, 724 },
};

struct Trim;
void OnPlayerEvent(Trim* t, MFP_EVENT_HEADER* e);

class PlayerCb : public IMFPMediaPlayerCallback {
public:
    Trim* owner = nullptr;
    STDMETHODIMP QueryInterface(REFIID iid, void** pv) override {
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IMFPMediaPlayerCallback)) { *pv = static_cast<IMFPMediaPlayerCallback*>(this); AddRef(); return S_OK; }
        *pv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return ++ref_; }
    STDMETHODIMP_(ULONG) Release() override { ULONG r = --ref_; if (!r) delete this; return r; }
    void STDMETHODCALLTYPE OnMediaPlayerEvent(MFP_EVENT_HEADER* e) override { if (owner) OnPlayerEvent(owner, e); }
private:
    std::atomic<ULONG> ref_{1};
};

struct JobResult {
    enum Kind { Cut, Discord } kind;
    bool ok = false;
    std::wstring out;
    std::string err, summary;
    int64_t actualStart = 0, a = 0, b = 0;
    double ms = 0;
    bool copy = false;
    bool transcoded = false;
};

struct Trim {
    HWND w = nullptr, video = nullptr;
    Config cfg;
    std::wstring path, name;
    void (*onClosed)() = nullptr;
    ComPtr<IMFPMediaPlayer> player;
    PlayerCb* cb = nullptr;
    bool ready = false, playing = false;
    int64_t dur = 0, pos = 0, a = 0, b = 0;
    uint64_t fileBytes = 0;
    int drag = 0;                 // 1 start handle, 2 end handle, 3 playhead
    int64_t snapped = -1;         // marker the drag is stuck to (-1 none)
    bool wasPlaying = false;
    int64_t lastSeekHns = 0;
    std::wstring status;
    bool statusError = false;
    std::thread job;
    std::atomic<bool> cancel{false};
    bool busy = false;
    float progress = -1;
    std::wstring lastTrimPath;
    int64_t lastTrimA = -1, lastTrimB = -1;
    UINT dpi = 96;
    HICON iconSmall = nullptr, iconBig = nullptr;
    // drawing
    Gfx g;
    ComPtr<ID2D1DCRenderTarget> rt;
    ComPtr<ID2D1SolidColorBrush> brush;
    ComPtr<ID2D1Bitmap> backdrop, logo, layer;   // layer = everything except the live timeline
    std::wstring layerKey;
    ComPtr<IDWriteTextFormat> fTitle, fSub, fBtn, fBtnBold, fClock, fMono, fStatus, fHint, fChip;
    Animator anim;
    AnimFloat hover[kItems], press[kItems];
    int hot = kNone, down = kNone;
    bool tracking = false;
    TrimAction autoAction = TrimAction::None;   // opened from the hub's Discord / Link button: start once loaded
    // sidecar (<clip>.json from bookmarks / AI, <clip>_youtube.txt from the AI upload pack)
    ClipMarkers markers;
    bool haveMarkers = false;
    std::wstring youtubePath;     // "" = no upload pack (the button is hidden)
    int sidecarChecks = 0;
    // Share Full Quality (Link)
    bool sharing = false, shareAfterTrim = false;
    int shareProgress = 0;
    std::shared_ptr<std::atomic<bool>> shareCancel;
};

void StartJob(Trim* t, JobResult::Kind kind);

int S(float v, UINT dpi) { return (int)std::lround(v * dpi / 96.0f); }
Trim* T(HWND w) { return (Trim*)GetWindowLongPtrW(w, GWLP_USERDATA); }
D2D1_COLOR_F Acc(Trim* t) { return Hex(AccentRGB(t->cfg)); }

std::wstring Clock(int64_t t) {   // 00:14.20 (mm:ss.cc; hours roll into the minutes)
    if (t < 0) t = 0;
    int64_t cs = t / 100000;  // centiseconds
    wchar_t b[32];
    swprintf_s(b, L"%02lld:%02lld.%02lld", cs / 6000, (cs / 100) % 60, cs % 100);
    return b;
}
std::wstring Mb(uint64_t bytes) { wchar_t b[32]; swprintf_s(b, L"%.1f MB", bytes / 1e6); return b; }
uint64_t FileSize(const std::wstring& p) {
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &fa)) return 0;
    return ((uint64_t)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
}
std::wstring BaseName(const std::wstring& p) { return p.substr(p.find_last_of(L"\\/") + 1); }
std::wstring UniquePath(const std::wstring& clip, const wchar_t* suffix) {
    std::wstring stem = clip.substr(0, clip.size() - 4);
    std::wstring p = stem + suffix + L".mp4";
    for (int i = 2; GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; i++) p = stem + suffix + L" (" + std::to_wstring(i) + L").mp4";
    return p;
}
uint64_t EstimateBytes(Trim* t) { return t->dur > 0 ? (uint64_t)((double)t->fileBytes * (t->b - t->a) / t->dur) : t->fileBytes; }
bool FullRange(Trim* t) { return t->a <= 0 && t->b >= t->dur; }

// ---------------------------------------------------------------- clipboard (CF_HDROP)
bool CopyFileToClipboard(HWND owner, const std::wstring& path) {
    const size_t bytes = sizeof(DROPFILES) + (path.size() + 2) * sizeof(wchar_t);
    HGLOBAL h = GlobalAlloc(GHND, bytes);
    if (!h) return false;
    auto* df = (DROPFILES*)GlobalLock(h);
    df->pFiles = sizeof(DROPFILES);
    df->fWide = TRUE;
    memcpy((BYTE*)df + sizeof(DROPFILES), path.c_str(), path.size() * sizeof(wchar_t));  // + double null from GHND
    GlobalUnlock(h);
    HGLOBAL eff = GlobalAlloc(GHND, sizeof(DWORD));
    if (eff) { *(DWORD*)GlobalLock(eff) = DROPEFFECT_COPY; GlobalUnlock(eff); }
    for (int i = 0; i < 10 && !OpenClipboard(owner); i++) Sleep(20);   // another app may hold it briefly
    if (!EmptyClipboard()) { CloseClipboard(); GlobalFree(h); if (eff) GlobalFree(eff); return false; }
    bool ok = SetClipboardData(CF_HDROP, h) != nullptr;
    if (!ok) GlobalFree(h);
    if (eff && !SetClipboardData(RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT), eff)) GlobalFree(eff);
    CloseClipboard();
    return ok;
}

// ---------------------------------------------------------------- text clipboard
bool CopyTextToClipboard(HWND owner, const std::wstring& s) {
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, (s.size() + 1) * sizeof(wchar_t));
    if (!h) return false;
    memcpy(GlobalLock(h), s.c_str(), (s.size() + 1) * sizeof(wchar_t));
    GlobalUnlock(h);
    for (int i = 0; i < 10 && !OpenClipboard(owner); i++) Sleep(20);
    if (!EmptyClipboard()) { CloseClipboard(); GlobalFree(h); return false; }
    const bool ok = SetClipboardData(CF_UNICODETEXT, h) != nullptr;
    if (!ok) GlobalFree(h);
    CloseClipboard();
    return ok;
}
std::wstring ReadUtf8File(const std::wstring& path) {
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"rb") || !f) return {};
    std::string s;
    char buf[4096];
    size_t n;
    while (s.size() < 256 * 1024 && (n = fread(buf, 1, sizeof buf, f)) > 0) s.append(buf, n);
    fclose(f);
    if (s.size() >= 3 && (unsigned char)s[0] == 0xEF) s.erase(0, 3);
    std::wstring w(s.size(), L'\0');
    w.resize(MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), (int)w.size()));
    std::wstring crlf;   // the clipboard wants CRLF
    for (wchar_t c : w) { if (c == L'\n' && (crlf.empty() || crlf.back() != L'\r')) crlf += L'\r'; crlf += c; }
    return crlf;
}

// The clip's sidecar files: markers (bookmarks, AI highlight) and the YouTube upload pack. AI results arrive a
// little after the save, so an open window looks again every 2 s for a few minutes.
bool LoadSidecar(Trim* t) {
    t->haveMarkers = ReadClipMarkers(t->path, t->markers);
    const std::wstring yt = t->path.substr(0, t->path.size() - 4) + L"_youtube.txt";
    t->youtubePath = GetFileAttributesW(yt.c_str()) != INVALID_FILE_ATTRIBUTES ? yt : L"";
    return t->haveMarkers && t->markers.highlight >= 0;
}

// ---------------------------------------------------------------- player
void InvalidateDip(Trim* t, D2D1_RECT_F r) { RECT px = ToPx(Inflate(r, 8), t->dpi); InvalidateRect(t->w, &px, FALSE); }
void InvalidatePanel(Trim* t) { InvalidateDip(t, kPanel); }

int64_t PlayerPos(Trim* t) {
    if (!t->player) return 0;
    PROPVARIANT pv;
    PropVariantInit(&pv);
    int64_t p = t->pos;
    if (SUCCEEDED(t->player->GetPosition(MFP_POSITIONTYPE_100NS, &pv)) && pv.vt == VT_I8) p = pv.hVal.QuadPart;
    PropVariantClear(&pv);
    return p;
}
void SeekTo(Trim* t, int64_t p) {
    if (!t->player || !t->ready) return;
    p = std::clamp<int64_t>(p, 0, std::max<int64_t>(0, t->dur - 1));
    PROPVARIANT pv;
    PropVariantInit(&pv);
    pv.vt = VT_I8;
    pv.hVal.QuadPart = p;
    t->player->SetPosition(MFP_POSITIONTYPE_100NS, &pv);
    t->pos = p;
}
void Play(Trim* t, bool on) {
    if (!t->player || !t->ready) return;
    if (on) {
        if (t->pos < t->a || t->pos >= t->b - kHnsPerSec / 20) SeekTo(t, t->a);
        t->player->Play();
        SetTimer(t->w, kTick, 30, nullptr);   // playhead: only while playing
    } else {
        t->player->Pause();
        KillTimer(t->w, kTick);
    }
    t->playing = on;
    InvalidateDip(t, kItemRect[kPlay]);
}
void SetStatus(Trim* t, const std::wstring& s, bool error = false) {
    t->status = s;
    t->statusError = error;
    InvalidateDip(t, kStatus);
}

void OnPlayerEvent(Trim* t, MFP_EVENT_HEADER* e) {
    switch (e->eEventType) {
        case MFP_EVENT_TYPE_MEDIAITEM_SET: {
            if (FAILED(e->hrEvent)) { SetStatus(t, L"Could not play this clip.", true); break; }
            PROPVARIANT pv;
            PropVariantInit(&pv);
            if (SUCCEEDED(t->player->GetDuration(MFP_POSITIONTYPE_100NS, &pv)) && pv.vt == VT_UI8) t->dur = (int64_t)pv.uhVal.QuadPart;
            PropVariantClear(&pv);
            t->a = 0;
            t->b = t->dur;
            t->ready = true;
            Play(t, true);
            InvalidateRect(t->w, nullptr, FALSE);
#ifdef RB_TEST_INSTANCE
            if (GetEnvironmentVariableW(L"RB_TRIM_DUMP", nullptr, 0)) SetTimer(t->w, 9, 800, nullptr);   // test hook
#endif
            if (t->autoAction == TrimAction::CopyForDiscord) StartJob(t, JobResult::Discord);
            else if (t->autoAction == TrimAction::ShareLink) PostMessageW(t->w, WM_COMMAND, kShare, 0);   // after this event: may show a dialog
            t->autoAction = TrimAction::None;
            break;
        }
        case MFP_EVENT_TYPE_PLAYBACK_ENDED:   // loop inside the selection
            if (t->playing) { SeekTo(t, t->a); t->player->Play(); }
            break;
        case MFP_EVENT_TYPE_ERROR:
            SetStatus(t, L"Playback error.", true);
            break;
        default: break;
    }
}

// ---------------------------------------------------------------- jobs
void StartJob(Trim* t, JobResult::Kind kind) {
    if (t->busy || !t->ready) return;
    if (t->job.joinable()) t->job.join();
    JobResult r;
    r.kind = kind;
    r.a = t->a;
    r.b = t->b;
    const std::wstring src = t->path;
    const bool full = FullRange(t);
    const uint64_t est = EstimateBytes(t);
    HWND w = t->w;

    if (kind == JobResult::Discord) {
        r.copy = true;
        // Already small enough and nothing to cut: just copy the file.
        if (full && t->fileBytes <= kDiscordBudget) {
            if (CopyFileToClipboard(w, src)) { SetStatus(t, L"Copied " + t->name + L" (" + Mb(t->fileBytes) + L"). Paste into Discord with Ctrl+V."); Log("Quick Trim: copied %s to the clipboard as-is", Narrow(src).c_str()); }
            else SetStatus(t, L"Couldn't open the clipboard. Try again.", true);
            return;
        }
        // The same range was already trimmed losslessly and fits: copy that file.
        if (!t->lastTrimPath.empty() && t->lastTrimA == t->a && t->lastTrimB == t->b && FileSize(t->lastTrimPath) <= kDiscordBudget &&
            GetFileAttributesW(t->lastTrimPath.c_str()) != INVALID_FILE_ATTRIBUTES) {
            if (CopyFileToClipboard(w, t->lastTrimPath)) SetStatus(t, L"Copied " + BaseName(t->lastTrimPath) + L". Paste into Discord with Ctrl+V.");
            return;
        }
        r.transcoded = est > kDiscordBudget;
    }
    r.out = r.transcoded ? UniquePath(src, L"_discord") : UniquePath(src, L"_trim");
    t->busy = true;
    t->cancel = false;
    t->progress = r.transcoded ? 0.0f : -1.0f;
    if (r.transcoded)
        SetStatus(t, L"Shrinking " + Mb(est) + L" to fit Discord's 20 MB with Quick Sync\x2026");
    else
        SetStatus(t, L"Trimming (lossless)\x2026");
    InvalidateRect(w, nullptr, FALSE);   // buttons dim while busy

    std::atomic<bool>* cancel = &t->cancel;
    t->job = std::thread([r, src, w, cancel]() mutable {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        MakeBackgroundThread(L"RB trim/transcode");
        const int64_t t0 = NowHns();
        if (r.transcoded) {
            r.ok = TranscodeToFit(src, r.out, r.a, r.b, kDiscordBudget,
                                  [w](float p) { PostMessageW(w, WM_JOBPROGRESS, (WPARAM)(p * 1000), 0); }, cancel, r.err, r.summary);
            r.actualStart = r.a;
        } else {
            r.ok = TrimLossless(src, r.out, r.a, r.b, &r.actualStart, cancel, r.err);
        }
        r.ms = (NowHns() - t0) / 10000.0;
        CoUninitialize();
        PostMessageW(w, WM_JOBDONE, 0, (LPARAM)new JobResult(r));
    });
}

void BeginUpload(Trim* t, const std::wstring& file);
void OnJobDone(Trim* t, JobResult* r) {
    t->busy = false;
    t->progress = -1;
    InvalidateRect(t->w, nullptr, FALSE);
    const bool share = t->shareAfterTrim;
    t->shareAfterTrim = false;
    if (!r->ok) {
        Log("Quick Trim: %s failed: %s", r->transcoded ? "Discord transcode" : "trim", r->err.c_str());
        SetStatus(t, L"Failed: " + std::wstring(r->err.begin(), r->err.end()), true);
        return;
    }
    const uint64_t size = FileSize(r->out);
    Log("Quick Trim: %s -> %s (%.2f MB, %.0f ms%s%s)", r->transcoded ? "transcoded" : "trimmed losslessly", Narrow(r->out).c_str(),
        size / 1e6, r->ms, r->summary.empty() ? "" : ", ", r->summary.c_str());
    if (!r->transcoded) { t->lastTrimPath = r->out; t->lastTrimA = r->a; t->lastTrimB = r->b; }
    if (share) { BeginUpload(t, r->out); return; }
    wchar_t b[512];
    if (r->copy) {
        if (!CopyFileToClipboard(t->w, r->out)) { SetStatus(t, L"Made " + BaseName(r->out) + L" but couldn't open the clipboard.", true); return; }
        swprintf_s(b, L"Copied %s (%s). Paste into Discord with Ctrl+V.", BaseName(r->out).c_str(), Mb(size).c_str());
    } else {
        double early = (r->a - r->actualStart) / (double)kHnsPerSec;
        swprintf_s(b, L"Saved %s (%s) in %.0f ms.%s", BaseName(r->out).c_str(), Mb(size).c_str(), r->ms,
                   early > 0.05 ? (L" Starts " + std::to_wstring((int)(early * 10) / 10) + L"." + std::to_wstring((int)(early * 10) % 10) +
                                   L" s early, on a keyframe.").c_str() : L"");
    }
    SetStatus(t, b);
}

// ---------------------------------------------------------------- timeline geometry (dip)
float XOf(Trim* t, int64_t v) { return t->dur > 0 ? kTrack.left + (kTrack.right - kTrack.left) * (float)((double)v / t->dur) : kTrack.left; }
int64_t TimeAt(Trim* t, float x) {
    const double f = (x - kTrack.left) / (double)(kTrack.right - kTrack.left);
    return (int64_t)(std::clamp(f, 0.0, 1.0) * t->dur);
}
int TrackHit(Trim* t, D2D1_POINT_2F p) {   // 1 start handle, 2 end handle, 3 track (playhead)
    if (!t->ready || !Inside({ kTrack.left - 14, kTrack.top - 2, kTrack.right + 14, kTrack.bottom + 2 }, p)) return 0;
    const float tol = 10, da = std::fabs(p.x - XOf(t, t->a)), db = std::fabs(p.x - XOf(t, t->b));
    if (da <= tol || db <= tol) return da <= db ? 1 : 2;
    return 3;
}
bool Visible(Trim* t, int item) { return item != kYouTube || !t->youtubePath.empty(); }
int ItemAt(Trim* t, D2D1_POINT_2F p) {
    for (int i = kMin; i <= kLastButton; i++) if (Visible(t, i) && Inside(kItemRect[i], p)) return i;
    const int h = TrackHit(t, p);
    return h == 1 ? kHandleA : h == 2 ? kHandleB : kNone;
}
// Magnetic snap to the 3 s keyframe markers (and the clip's ends); Alt places freely.
int64_t Snap(Trim* t, int64_t v, float x) {
    t->snapped = -1;
    if (GetKeyState(VK_MENU) < 0 || t->dur <= 0) return v;
    int64_t m = (v + kSnapStep / 2) / kSnapStep * kSnapStep;
    if (std::fabs(XOf(t, t->dur) - x) < std::fabs(XOf(t, m) - x)) m = t->dur;
    if (std::fabs(XOf(t, m) - x) <= kSnapDip) { t->snapped = m; return m; }
    return v;
}
void DragTo(Trim* t, float x) {
    const int64_t v = Snap(t, TimeAt(t, x), x);
    if (t->drag == 1) t->a = std::clamp<int64_t>(v, 0, t->b - kMinSel);
    else if (t->drag == 2) t->b = std::clamp<int64_t>(v, t->a + kMinSel, t->dur);
    const int64_t target = t->drag == 1 ? t->a : t->drag == 2 ? t->b : v;
    const int64_t now = NowHns();
    if (now - t->lastSeekHns > kHnsPerSec / 25) { SeekTo(t, target); t->lastSeekHns = now; }  // live scrub preview
    t->pos = target;
    InvalidatePanel(t);
}

// ---------------------------------------------------------------- drawing
void MakeFormats(Trim* t) {
    auto& g = t->g;
    t->fTitle = g.Format(g.display, 15, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    t->fSub = g.Format(g.text, 12.5f, DWRITE_FONT_WEIGHT_NORMAL);
    t->fBtn = g.Format(g.text, 13, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
    t->fBtnBold = g.Format(g.display, 13.5f, DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
    t->fClock = g.Format(g.mono, 14, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    t->fMono = g.Format(g.mono, 12.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_TRAILING);
    t->fStatus = g.Format(g.text, 12.5f, DWRITE_FONT_WEIGHT_NORMAL);
    t->fStatus->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
    t->fChip = g.Format(g.mono, 11.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
    t->fHint = g.Format(g.text, 12, DWRITE_FONT_WEIGHT_NORMAL);
    t->fHint->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
}
void DropTarget(Trim* t) { t->layer.Reset(); t->backdrop.Reset(); t->logo.Reset(); t->brush.Reset(); t->rt.Reset(); }

void DrawButton(Trim* t, Painter& p, int item, D2D1_COLOR_F acc) {
    auto* rt = p.rt;
    D2D1_RECT_F r = kItemRect[item];
    const float hv = t->hover[item].cur, pr = t->press[item].cur;
    const bool enabled = !(t->busy && (item == kSave || item == kDiscord || item == kShare)) && !(t->sharing && (item == kSave || item == kDiscord)) &&
                         (t->ready || item == kOpen);
    const float dim = enabled ? 1.0f : 0.45f;
    r.top += pr;
    r.bottom += pr;
    const bool primary = item == kDiscord || item == kPlay || (item == kShare && t->sharing);
    if (primary) {
        p.Glow(r, 10, acc, (0.14f + 0.22f * hv) * dim, 4 + 4 * hv);
        p.FillV(r, 10, Alpha(Mix(acc, Hex(0xFFFFFF), 0.10f + 0.12f * hv - 0.1f * pr), dim), Alpha(Mix(acc, Hex(0x000000), 0.22f + 0.1f * pr), dim));
        p.Line({ r.left + 10, r.top + 1.5f }, { r.right - 10, r.top + 1.5f }, Hex(0xFFFFFF, 0.3f * dim), 1);
    } else {
        p.Glow(r, 10, acc, 0.12f * hv * dim, 4);
        p.Glass(r, 10, hv * dim, pr, acc);
    }
    const D2D1_COLOR_F ink = Alpha(primary ? OnColor(acc) : Mix(Hex(0xC9CEE6), Hex(0xFFFFFF), hv), enabled ? 1.0f : 0.5f);
    if (item == kPlay) {
        const D2D1_POINT_2F c{ (r.left + r.right) / 2, (r.top + r.bottom) / 2 };
        if (t->playing) {
            p.Fill({ c.x - 6, c.y - 7, c.x - 2, c.y + 7 }, 1.2f, ink);
            p.Fill({ c.x + 2, c.y - 7, c.x + 6, c.y + 7 }, 1.2f, ink);
        } else {
            ComPtr<ID2D1PathGeometry> tri;
            ComPtr<ID2D1GeometrySink> sk;
            if (SUCCEEDED(p.f->CreatePathGeometry(&tri)) && SUCCEEDED(tri->Open(&sk))) {
                sk->BeginFigure({ c.x - 5, c.y - 8 }, D2D1_FIGURE_BEGIN_FILLED);
                D2D1_POINT_2F pts[] = { { c.x - 5, c.y + 8 }, { c.x + 8, c.y } };
                sk->AddLines(pts, 2);
                sk->EndFigure(D2D1_FIGURE_END_CLOSED);
                sk->Close();
                rt->FillGeometry(tri.Get(), p.Brush(ink));
            }
        }
        return;
    }
    std::wstring label = item == kOpen ? L"Open in player" : item == kSave ? L"Save Trim" : item == kYouTube ? L"Copy YouTube Title/Tags"
                       : item == kDiscord ? L"Copy for Discord (<=20 MB)" : L"Share Full Quality (Link)";
    if (item == kShare && t->sharing) {   // live progress on the button itself; pressing it again cancels
        if (t->shareCancel && *t->shareCancel) label = L"Cancelling\x2026";
        else label = (t->shareProgress >= 99 ? std::wstring(L"Finishing\x2026") : L"Uploading " + std::to_wstring(t->shareProgress) + L"%") + L"  \x00B7  Cancel";
        const float fw = (r.right - r.left) * std::clamp(t->shareProgress, 0, 100) / 100.0f;
        p.Fill({ r.left + 4, r.bottom - 5, r.left + 4 + std::max(0.0f, fw - 8), r.bottom - 3 }, 1, Alpha(Hex(0xFFFFFF), 0.7f));
    }
    t->g.Text(rt, t->brush.Get(), item == kDiscord ? t->fBtnBold.Get() : t->fBtn.Get(), label, { r.left + 6, r.top, r.right - 6, r.bottom }, ink);
}

// Everything except the timeline contents: re-rendered only when it changes.
void DrawLayer(Trim* t, ID2D1RenderTarget* rt, Painter& p) {
    const D2D1_COLOR_F acc = Acc(t);
    rt->SetTransform(D2D1::Matrix3x2F::Identity());
    if (t->backdrop) rt->DrawBitmap(t->backdrop.Get(), { 0, 0, kClientW, kClientH }, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
    else Backdrop(rt, t->g.d2d.Get(), kClientW, kClientH, kClientW - 110, 6, 0.8f);
    // header
    DrawLogo(p, t->logo.Get(), { 29, 23 }, 26, acc, 0.4f);
    t->g.Text(rt, t->brush.Get(), t->fTitle.Get(), L"Quick Trim", { 50, 10, 150, 36 }, Hex(kText));
    t->g.Text(rt, t->brush.Get(), t->fSub.Get(), t->name, { 140, 10, (Visible(t, kYouTube) ? kItemRect[kYouTube].left : kItemRect[kMin].left) - 12, 36 }, Hex(kSub));
    ChromeButton(p, kItemRect[kMin], Chrome::Minimize, t->hover[kMin].cur, t->press[kMin].cur);
    ChromeButton(p, kItemRect[kClose], Chrome::Close, t->hover[kClose].cur, t->press[kClose].cur);
    // video frame: a soft accent rim around the (separately drawn) video
    p.Glow(kVideo, 6, acc, 0.06f, 5);
    p.Stroke(Inflate(kVideo, 1), 6, Hex(Edge()), 1);
    p.Fill(kVideo, 0, Hex(0x000000));
    // timeline card
    p.Glass(kPanel, 12);
    // buttons
    for (int i = kPlay; i <= kLastButton; i++) if (Visible(t, i)) DrawButton(t, p, i, acc);
    // status / hints + progress
    D2D1_RECT_F st = kStatus;
    if (t->busy && t->progress >= 0) {
        st.bottom -= 8;
        const float y = kStatus.bottom - 5, wd = kStatus.right - kStatus.left;
        p.Fill({ kStatus.left, y, kStatus.right, y + 4 }, 2, Hex(TrackC()));
        p.Fill({ kStatus.left, y - 1.5f, kStatus.left + std::max(4.0f, wd * t->progress), y + 5.5f }, 3.5f, Alpha(acc, 0.2f));
        p.Fill({ kStatus.left, y, kStatus.left + std::max(4.0f, wd * t->progress), y + 4 }, 2, acc);
    }
    if (t->status.empty())
        t->g.Text(rt, t->brush.Get(), t->fHint.Get(), L"Handles snap to the 3 s keyframes (hold Alt for free).  "
                  L"Space play \x00B7 I / O start/end \x00B7 \x2190 \x2192 step \x00B7 M next marker.  "
                  L"Copy for Discord stays on this PC; Share uploads only when you press it.", st, Hex(kSub));
    else
        t->g.Text(rt, t->brush.Get(), t->fStatus.Get(), t->status, st, t->statusError ? Hex(0xFF7A85) : Hex(kText));
}

// Live: keyframe ticks, selection, photon-ring handles, playhead, readout.
void DrawTimeline(Trim* t, ID2D1RenderTarget* rt, Painter& p) {
    const D2D1_COLOR_F acc = Acc(t);
    const D2D1_COLOR_F white = Hex(0xFFFFFF);
    const float cy = (kTrack.top + kTrack.bottom) / 2;
    p.Fill({ kTrack.left, cy - 2, kTrack.right, cy + 2 }, 2, Hex(TrackC()));
    if (t->ready && t->dur > 0) {
        const float xa = XOf(t, t->a), xb = XOf(t, t->b), xp = XOf(t, t->pos);
        // 3 s keyframe ticks (taller every 15 s), lit when a handle is stuck to one
        for (int64_t m = kSnapStep; m < t->dur; m += kSnapStep) {
            const float x = XOf(t, m);
            const bool lit = m == t->snapped && t->drag;
            const bool inSel = m >= t->a && m <= t->b;
            const bool major = m % (5 * kSnapStep) == 0;
            const float top = kTrack.bottom - (major ? 12.0f : 8.0f);
            p.Fill({ x - (lit ? 1.0f : 0.5f), top, x + (lit ? 1.0f : 0.5f), kTrack.bottom - 4 }, 0,
                   lit ? acc : Hex(inSel ? 0x9AA1B5 : 0x464C5E, major ? 0.95f : 0.7f));
            if (lit) p.Circle({ x, kTrack.bottom - 1.5f }, 2.2f, acc);
        }
        // markers from the sidecar: bookmarks (small pips) and the AI highlight (a brighter glowing pip)
        if (t->haveMarkers) {
            for (double s : t->markers.bookmarks) {
                const int64_t v = (int64_t)(s * kHnsPerSec);
                if (v < 0 || v > t->dur) continue;
                const float x = XOf(t, v);
                p.Line({ x, kTrack.top + 6 }, { x, kTrack.bottom - 6 }, Alpha(white, 0.35f), 1);
                p.Circle({ x, kTrack.top + 6 }, 5.5f, Alpha(acc, 0.18f));
                p.Circle({ x, kTrack.top + 6 }, 3, Mix(acc, white, 0.55f));
            }
            if (t->markers.highlight >= 0 && t->markers.highlight * kHnsPerSec <= t->dur) {
                const float x = XOf(t, (int64_t)(t->markers.highlight * kHnsPerSec));
                const D2D1_COLOR_F gold = Hex(kWarn);
                p.Line({ x, kTrack.top + 6 }, { x, kTrack.bottom - 6 }, Alpha(gold, 0.55f), 1.2f);
                p.Circle({ x, kTrack.top + 6 }, 9, Alpha(gold, 0.12f));
                p.Circle({ x, kTrack.top + 6 }, 6, Alpha(gold, 0.25f));
                p.Circle({ x, kTrack.top + 6 }, 3.6f, Mix(gold, white, 0.35f));
            }
        }
        // selection: accent rail + faint wash, dimmed outside
        p.Fill({ xa, kTrack.top + 4, xb, kTrack.bottom - 4 }, 4, Alpha(acc, 0.07f));
        p.Fill({ xa, cy - 2, xb, cy + 2 }, 2, acc);
        // handles: a hairline with a photon ring (black core, crisp white ring, accent halo); grows on hover / drag
        for (int i = 0; i < 2; i++) {
            const int item = i ? kHandleB : kHandleA;
            const float hv = std::max(t->hover[item].cur, t->drag == i + 1 ? 1.0f : 0.0f);
            const float x = i ? xb : xa, rr = 6.5f + 1.5f * hv;
            p.Line({ x, kTrack.top + 1 }, { x, kTrack.bottom - 1 }, Mix(acc, white, 0.5f), 1.5f);
            p.Circle({ x, cy }, rr + 4 + 3 * hv, Alpha(acc, 0.10f + 0.16f * hv));
            p.Circle({ x, cy }, rr, Hex(0x050608));
            p.Ring({ x, cy }, rr - 0.75f, Mix(white, acc, 0.15f), 1.5f);
            p.Circle({ x, cy }, 1.6f, Alpha(acc, 0.9f));
        }
        // playhead: a crisp white line with a small cap
        p.Line({ xp, kTrack.top - 1 }, { xp, kTrack.bottom + 1 }, Alpha(white, 0.18f), 4.0f);
        p.Line({ xp, kTrack.top - 1 }, { xp, kTrack.bottom + 1 }, white, 1.5f);
        p.Fill({ xp - 4, kTrack.top - 5, xp + 4, kTrack.top + 1 }, 1.5f, white);
        // readout: playhead / length on the left, in -> out, duration and size on the right
        t->g.Text(rt, t->brush.Get(), t->fClock.Get(), Clock(t->pos), { kReadout.left, kReadout.top, kReadout.left + 90, kReadout.bottom }, Hex(kText), true);
        t->g.Text(rt, t->brush.Get(), t->fSub.Get(), L"/ " + Clock(t->dur), { kReadout.left + 86, kReadout.top, kReadout.left + 180, kReadout.bottom }, Hex(kSub), true);
        const uint64_t est = EstimateBytes(t);
        const bool fits = est <= kDiscordBudget;
        wchar_t sel[96], size[64];
        swprintf_s(sel, L"%s \x2192 %s   %.2f s", Clock(t->a).c_str(), Clock(t->b).c_str(), (t->b - t->a) / (double)kHnsPerSec);
        swprintf_s(size, L"\x2248 %.1f MB", est / 1e6);
        const float sizeW = 176;
        t->g.Text(rt, t->brush.Get(), t->fMono.Get(), sel, { kReadout.left + 190, kReadout.top, kReadout.right - sizeW - 10, kReadout.bottom }, Hex(kText), true);
        const D2D1_RECT_F chip{ kReadout.right - sizeW, kReadout.top + 2, kReadout.right, kReadout.bottom - 2 };
        const D2D1_COLOR_F sc = fits ? Hex(kGood) : Hex(kWarn);
        p.Fill(chip, 5, Alpha(sc, 0.10f));
        p.Stroke(chip, 5, Alpha(sc, 0.45f));
        t->g.Text(rt, t->brush.Get(), t->fChip.Get(), std::wstring(size) + (fits ? L" \x00B7 fits Discord" : L" \x00B7 will shrink"), chip, sc, true);
    } else {
        t->g.Text(rt, t->brush.Get(), t->fSub.Get(), L"Loading\x2026", kReadout, Hex(kSub));
    }
}
std::wstring LayerKey(Trim* t) {
    std::wstring k;
    wchar_t b[64];
    for (int i = kMin; i <= kLastButton; i++) { swprintf_s(b, L"%.3f,%.3f;", t->hover[i].cur, t->press[i].cur); k += b; }
    swprintf_s(b, L"%d%d%d%d%.3f%06X|%d%d%d|", t->playing, t->busy, t->ready, t->statusError, t->progress, AccentRGB(t->cfg),
               t->sharing, t->shareProgress, t->shareCancel && *t->shareCancel);
    k += b + t->youtubePath + t->name;
    return k + b + t->status;
}

void Paint(Trim* t, HDC dc) {
    if (!t->rt) {
        // Software rasterizer: a DC target draws into GDI's bitmap anyway (a hardware one would render on the GPU
        // and read every frame back), and it leaves the GPU to the decoder and the game (see hub.cpp EnsureTarget).
        auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,
                                                  D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), (float)t->dpi, (float)t->dpi);
        if (FAILED(t->g.d2d->CreateDCRenderTarget(&props, &t->rt))) return;
    }
    RECT rc;
    GetClientRect(t->w, &rc);
    if (FAILED(t->rt->BindDC(dc, &rc))) return;
    auto* rt = t->rt.Get();
    if (!t->brush) rt->CreateSolidColorBrush(Hex(kText), &t->brush);
    if (!t->backdrop) t->backdrop = CacheBackdrop(rt, t->g.d2d.Get(), kClientW, kClientH, kClientW - 110, 6, 0.8f);
    if (!t->logo) t->logo = LogoBitmap(rt, t->cfg.custom_icon, S(26 * 1.25f, t->dpi), AccentColorRef(t->cfg));
    Painter p{ rt, t->g.d2d.Get(), t->brush.Get() };
    const std::wstring key = LayerKey(t);
    if (!t->layer || key != t->layerKey) {
        t->layer.Reset();
        ComPtr<ID2D1BitmapRenderTarget> lrt;
        if (SUCCEEDED(rt->CreateCompatibleRenderTarget(D2D1::SizeF(kClientW, kClientH), &lrt))) {
            Painter lp{ lrt.Get(), t->g.d2d.Get(), t->brush.Get() };   // shapes go to the layer, not the window target
            lrt->BeginDraw();
            lrt->Clear(Hex(Base()));
            DrawLayer(t, lrt.Get(), lp);
            if (SUCCEEDED(lrt->EndDraw())) lrt->GetBitmap(&t->layer);
        }
        t->layerKey = key;
    }
    rt->BeginDraw();
    rt->SetTransform(D2D1::Matrix3x2F::Identity());
    rt->Clear(Hex(Base()));
    if (t->layer) rt->DrawBitmap(t->layer.Get(), { 0, 0, kClientW, kClientH }, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
    else DrawLayer(t, rt, p);
    DrawTimeline(t, rt, p);
    const HRESULT hr = rt->EndDraw();
    if (FAILED(hr)) {
        if (hr != D2DERR_RECREATE_TARGET) Log("Quick Trim: EndDraw failed 0x%08X; recreating the render target", (unsigned)hr);
        DropTarget(t);
        InvalidateRect(t->w, nullptr, FALSE);
    }
}

// Test hook (RB_TRIM_DUMP=path.png): renders the window offscreen once the clip is loaded, with the end
// handle hovered and snapped, "Copy for Discord" hovered (the video area stays black: EVR draws it).
void DumpPng(Trim* t, const std::wstring& path) {
    ComPtr<IWICImagingFactory> f;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f)))) return;
    const int pw = S(kClientW, t->dpi), ph = S(kClientH, t->dpi);
    ComPtr<IWICBitmap> bmp;
    ComPtr<ID2D1RenderTarget> rt;
    if (FAILED(f->CreateBitmap(pw, ph, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bmp))) return;
    auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT,
                                              D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), (float)t->dpi, (float)t->dpi);
    if (FAILED(t->g.d2d->CreateWicBitmapRenderTarget(bmp.Get(), props, &rt))) return;
    auto sb = t->brush; auto sbd = t->backdrop; auto sc = t->logo;
    t->brush.Reset();
    rt->CreateSolidColorBrush(Hex(kText), &t->brush);
    t->backdrop = CacheBackdrop(rt.Get(), t->g.d2d.Get(), kClientW, kClientH, kClientW - 110, 6, 0.8f);
    t->logo = LogoBitmap(rt.Get(), t->cfg.custom_icon, S(26 * 1.25f, t->dpi), AccentColorRef(t->cfg));
    const int64_t oldB = t->b;
    if (t->dur > 4 * kSnapStep) { t->b = (t->dur / kSnapStep - 1) * kSnapStep; t->snapped = t->b; t->drag = 2; }
    t->hover[kDiscord].Snap(1);
    Painter p{ rt.Get(), t->g.d2d.Get(), t->brush.Get() };
    rt->BeginDraw();
    DrawLayer(t, rt.Get(), p);
    DrawTimeline(t, rt.Get(), p);
    rt->EndDraw();
    t->hover[kDiscord].Snap(0);
    t->b = oldB; t->snapped = -1; t->drag = 0;
    t->brush = sb; t->backdrop = sbd; t->logo = sc;
    std::vector<BYTE> px((size_t)pw * ph * 4);
    bmp->CopyPixels(nullptr, pw * 4, (UINT)px.size(), px.data());
    SavePng(path.c_str(), pw, ph, px.data());
}

void LayoutVideo(Trim* t) {
    RECT v = ToPx(kVideo, t->dpi);
    SetWindowPos(t->video, nullptr, v.left, v.top, v.right - v.left, v.bottom - v.top, SWP_NOZORDER | SWP_NOACTIVATE);
    if (t->player) t->player->UpdateVideo();
}

void SetHot(Trim* t, int item) {
    if (item == t->hot) return;
    if (t->hot != kNone) t->hover[t->hot].Set(0, 0.20);
    t->hot = item;
    if (item != kNone) t->hover[item].Set(1, 0.15);
    t->anim.Kick();
}
// ---------------------------------------------------------------- Share Full Quality (Link)
// First press: a plain-English explanation and the choice of where the link lives (remembered; Settings >
// Sharing changes it). Nothing is ever uploaded without pressing the button.
bool AskShareConsent(Trim* t, std::wstring& target) {
    const TASKDIALOG_BUTTON radios[] = {
        { 1, L"Temporary link: 72 hours, up to 1 GB (Litterbox)" },
        { 2, L"Long-term link: up to 200 MB, removed after 2 years unused (Catbox)" },
        { 3, L"My Discord webhook (add it in Settings > Sharing)" },
    };
    const TASKDIALOG_BUTTON buttons[] = { { IDOK, L"Upload and copy link" } };
    TASKDIALOGCONFIG c{ sizeof c };
    c.hwndParent = t->w;
    c.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW;
    c.dwCommonButtons = TDCBF_CANCEL_BUTTON;
    c.pszWindowTitle = L"Share Full Quality (Link)";
    c.pszMainInstruction = L"Upload this clip to get a link Discord plays in full quality?";
    c.pszContent = L"Discord embeds a direct .mp4 link and plays it right in the chat, at full quality and without the 20 MB limit.\n\n"
                   L"The clip is uploaded without an account to the service you pick below, which can see your IP address. Anyone with the link can watch it. "
                   L"Buffer only uploads when you press this button: nothing is ever uploaded automatically.";
    c.pButtons = buttons;
    c.cButtons = 1;
    c.nDefaultButton = IDOK;
    c.pRadioButtons = radios;
    c.cRadioButtons = 3;
    c.nDefaultRadioButton = target == L"catbox" ? 2 : target == L"webhook" ? 3 : 1;
    c.pszFooter = L"Your choice is remembered. Change it any time in Settings > Sharing.";
    c.pszFooterIcon = TD_INFORMATION_ICON;
    int button = 0, radio = 0;
    if (FAILED(TaskDialogIndirect(&c, &button, &radio, nullptr)) || button != IDOK) return false;
    target = radio == 2 ? L"catbox" : radio == 3 ? L"webhook" : L"litterbox";
    return true;
}

void BeginUpload(Trim* t, const std::wstring& file) {
    std::wstring hook;
    if (t->cfg.share_target == L"webhook") {
        hook = UnprotectSecret(t->cfg.share_webhook_dpapi);
        if (hook.empty()) { SetStatus(t, L"No Discord webhook saved yet: add it in Settings > Sharing (or pick another link type there).", true); return; }
    }
    t->sharing = true;
    t->shareProgress = 0;
    t->shareCancel = std::make_shared<std::atomic<bool>>(false);
    SetStatus(t, L"Uploading " + BaseName(file) + L" (" + Mb(FileSize(file)) + L") \x2192 " + ShareTargetLabel(t->cfg.share_target) + L"\x2026");
    if (!StartShareUpload(file, t->cfg.share_target, hook, t->w, WM_SHAREMSG, t->shareCancel)) {
        t->sharing = false;
        SetStatus(t, L"Couldn't start the upload.", true);
    }
    if (!hook.empty()) SecureZeroMemory(hook.data(), hook.size() * sizeof(wchar_t));
    InvalidateRect(t->w, nullptr, FALSE);
}

void Share(Trim* t) {
    if (t->sharing) {   // second press: cancel
        if (t->shareCancel) *t->shareCancel = true;
        InvalidateRect(t->w, nullptr, FALSE);
        return;
    }
    if (t->busy || !t->ready) return;
    if (!t->cfg.share_consent) {
        std::wstring target = t->cfg.share_target;
        if (t->playing) Play(t, false);
        if (!AskShareConsent(t, target)) { SetStatus(t, L"Nothing was uploaded."); return; }
        t->cfg.share_target = target;
        t->cfg.share_consent = true;
        SaveShareChoice(target);
    }
    if (FullRange(t)) { BeginUpload(t, t->path); return; }
    // A selection: cut it losslessly first (no quality loss), then upload that file.
    t->shareAfterTrim = true;
    StartJob(t, JobResult::Cut);
    if (!t->busy) t->shareAfterTrim = false;
}

void OnShareDone(Trim* t, ShareResult* r) {
    const bool cancelled = t->shareCancel && *t->shareCancel;
    t->sharing = false;
    t->shareCancel.reset();
    InvalidateRect(t->w, nullptr, FALSE);
    if (!r->ok) {
        SetStatus(t, cancelled ? L"Upload cancelled." : L"Upload failed: " + r->error + L". Copy for Discord (<=20 MB) still works offline.", !cancelled);
        return;
    }
    if (!CopyTextToClipboard(t->w, r->url)) { SetStatus(t, L"Uploaded: " + r->url + L"  (couldn't open the clipboard: copy it from here)"); return; }
    PlayChime();
    std::wstring s = L"Link copied: " + r->url + L"  \x2014 paste it in Discord (Ctrl+V).";
    if (r->target == L"litterbox") s += L" It expires in 72 hours.";
    if (r->fellBack) s += L" Over 200 MB, so Catbox couldn't keep it: this is a 72-hour link.";
    SetStatus(t, s);
}

void Activate(Trim* t, int item) {
    switch (item) {
        case kMin: ShowWindow(t->w, SW_MINIMIZE); break;
        case kClose: DestroyWindow(t->w); return;
        case kPlay: Play(t, !t->playing); break;
        case kOpen:
            if (t->playing) Play(t, false);
            ShellExecuteW(t->w, L"open", t->path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            break;
        case kSave: StartJob(t, JobResult::Cut); break;
        case kDiscord: StartJob(t, JobResult::Discord); break;
        case kShare: Share(t); break;
        case kYouTube:
            if (!t->youtubePath.empty()) {
                const std::wstring text = ReadUtf8File(t->youtubePath);
                if (!text.empty() && CopyTextToClipboard(t->w, text)) SetStatus(t, L"Copied the YouTube titles, description, hashtags and tags. Paste them into YouTube Studio.");
                else SetStatus(t, L"Couldn't read " + BaseName(t->youtubePath) + L".", true);
            }
            break;
    }
}
D2D1_POINT_2F Dip(Trim* t, LPARAM lp) { return { GET_X_LPARAM(lp) * 96.0f / t->dpi, GET_Y_LPARAM(lp) * 96.0f / t->dpi }; }

// ---------------------------------------------------------------- window procs
LRESULT CALLBACK VideoProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    Trim* t = T(GetParent(h));
    switch (msg) {
        case WM_ERASEBKGND: return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(h, &ps);
            if (t && t->player && t->ready) t->player->UpdateVideo();
            else { RECT r; GetClientRect(h, &r); FillRect(dc, &r, (HBRUSH)GetStockObject(BLACK_BRUSH)); }
            EndPaint(h, &ps);
            return 0;
        }
        case WM_LBUTTONDOWN: if (t) { Play(t, !t->playing); SetFocus(t->w); } return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

LRESULT CALLBACK TrimProc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    Trim* t = T(w);
    if (!t) return DefWindowProcW(w, msg, wp, lp);
    switch (msg) {
        case WM_NCCALCSIZE: if (wp) return 0; break;                 // custom chrome: all client
        case WM_NCACTIVATE: return DefWindowProcW(w, msg, wp, -1);
        case WM_NCHITTEST: {
            POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            ScreenToClient(w, &pt);
            const D2D1_POINT_2F d{ pt.x * 96.0f / t->dpi, pt.y * 96.0f / t->dpi };
            if (d.y < kHeaderH && !Inside(kItemRect[kMin], d) && !Inside(kItemRect[kClose], d) && !(Visible(t, kYouTube) && Inside(kItemRect[kYouTube], d))) return HTCAPTION;
            return HTCLIENT;
        }
        case WM_ERASEBKGND: return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(w, &ps);
            Paint(t, dc);
            EndPaint(w, &ps);
            return 0;
        }
        case WM_TIMER:
            if (t->anim.OnTimer(wp)) return 0;
            if (wp == 9) {
                KillTimer(w, 9);
#ifdef RB_TEST_INSTANCE
                wchar_t dp[MAX_PATH];
                if (GetEnvironmentVariableW(L"RB_TRIM_DUMP", dp, MAX_PATH)) DumpPng(t, dp);
#endif
                return 0;
            }
            if (wp == kSidecarTimer) {
                if (LoadSidecar(t) && !t->youtubePath.empty()) KillTimer(w, kSidecarTimer);
                else if (++t->sidecarChecks > 90) KillTimer(w, kSidecarTimer);   // ~3 minutes
                InvalidateRect(w, nullptr, FALSE);
                return 0;
            }
            if (wp == kTick && t->ready && t->playing && !t->drag) {
                t->pos = PlayerPos(t);
                if (t->pos >= t->b) SeekTo(t, t->a);   // loop the selection
                InvalidatePanel(t);
            }
            return 0;
        case WM_SETCURSOR:
            if (LOWORD(lp) == HTCLIENT) {
                POINT p; GetCursorPos(&p); ScreenToClient(w, &p);
                const D2D1_POINT_2F d{ p.x * 96.0f / t->dpi, p.y * 96.0f / t->dpi };
                const int hit = t->drag ? t->drag : TrackHit(t, d);
                if (hit == 1 || hit == 2) { SetCursor(LoadCursorW(nullptr, IDC_SIZEWE)); return TRUE; }
                if (hit == 3 || t->hot != kNone) { SetCursor(LoadCursorW(nullptr, IDC_HAND)); return TRUE; }
            }
            break;
        case WM_LBUTTONDOWN: {
            const D2D1_POINT_2F d = Dip(t, lp);
            SetFocus(w);
            for (int i = kMin; i <= kLastButton; i++) {
                if (!Visible(t, i) || !Inside(kItemRect[i], d)) continue;
                t->down = i;
                t->press[i].Set(1, 0.08);
                t->anim.Kick();
                SetCapture(w);
                return 0;
            }
            const int hit = TrackHit(t, d);
            if (!hit) return 0;
            t->drag = hit;
            t->wasPlaying = t->playing;
            if (t->playing) { t->player->Pause(); t->playing = false; KillTimer(w, kTick); }
            SetCapture(w);
            DragTo(t, d.x);
            return 0;
        }
        case WM_MOUSEMOVE: {
            if (!t->tracking) {
                TRACKMOUSEEVENT tm{ sizeof tm, TME_LEAVE, w, 0 };
                TrackMouseEvent(&tm);
                t->tracking = true;
            }
            const D2D1_POINT_2F d = Dip(t, lp);
            if (t->drag) { DragTo(t, d.x); return 0; }
            const int item = ItemAt(t, d);
            SetHot(t, t->down != kNone ? (item == t->down ? item : kNone) : item);
            return 0;
        }
        case WM_MOUSELEAVE:
            t->tracking = false;
            if (!t->drag) SetHot(t, kNone);
            return 0;
        case WM_LBUTTONUP: {
            if (t->down != kNone) {
                const int item = t->down;
                t->down = kNone;
                ReleaseCapture();
                t->press[item].Set(0, 0.2);
                t->anim.Kick();
                if (Inside(kItemRect[item], Dip(t, lp))) Activate(t, item);   // may destroy the window
                return 0;
            }
            if (t->drag) {
                const int d = t->drag;
                t->drag = 0;
                t->snapped = -1;
                ReleaseCapture();
                SeekTo(t, d == 1 ? t->a : d == 2 ? std::max(t->a, t->b - 2 * kHnsPerSec) : t->pos);  // end handle: preview the last 2 s
                if (t->wasPlaying || d == 2) Play(t, true);
                InvalidatePanel(t);
            }
            return 0;
        }
        case WM_CAPTURECHANGED:
            if ((HWND)lp != w) {
                if (t->down != kNone) { t->press[t->down].Set(0, 0.2); t->down = kNone; t->anim.Kick(); }
                if (t->drag) { t->drag = 0; t->snapped = -1; InvalidatePanel(t); }
            }
            return 0;
        case WM_SYSKEYDOWN: case WM_SYSKEYUP:
            if (wp == VK_MENU && t->drag) { InvalidatePanel(t); return 0; }   // Alt toggles snapping mid-drag; don't open the menu
            break;
        case WM_KEYDOWN:
            if (wp == VK_ESCAPE) { DestroyWindow(w); return 0; }
            if (!t->ready) break;
            switch (wp) {
                case VK_SPACE: Play(t, !t->playing); return 0;
                case 'I': t->a = std::min(PlayerPos(t), t->b - kMinSel); InvalidatePanel(t); return 0;
                case 'O': t->b = std::max(PlayerPos(t), t->a + kMinSel); InvalidatePanel(t); return 0;
                case VK_LEFT: case VK_RIGHT: {
                    const int64_t step = GetKeyState(VK_SHIFT) < 0 ? kHnsPerSec / 10 : kHnsPerSec;
                    SeekTo(t, PlayerPos(t) + (wp == VK_LEFT ? -step : step));
                    InvalidatePanel(t);
                    return 0;
                }
                case VK_HOME: SeekTo(t, t->a); InvalidatePanel(t); return 0;
                case 'S': if (GetKeyState(VK_CONTROL) < 0) StartJob(t, JobResult::Cut); return 0;
                case 'C': if (GetKeyState(VK_CONTROL) < 0) StartJob(t, JobResult::Discord); return 0;
                case 'M': {   // jump to the next marker (bookmark or highlight), wrapping around
                    std::vector<int64_t> ms;
                    for (double s : t->markers.bookmarks) ms.push_back((int64_t)(s * kHnsPerSec));
                    if (t->markers.highlight >= 0) ms.push_back((int64_t)(t->markers.highlight * kHnsPerSec));
                    std::sort(ms.begin(), ms.end());
                    if (ms.empty()) return 0;
                    const int64_t now = PlayerPos(t);
                    int64_t next = ms.front();
                    for (int64_t m : ms) if (m > now + kHnsPerSec / 4) { next = m; break; }
                    SeekTo(t, next);
                    InvalidatePanel(t);
                    return 0;
                }
            }
            break;
        case WM_COMMAND:
            if (wp == kShare) Share(t);
            return 0;
        case WM_SHAREMSG:
            if (wp == 0) {
                if (t->sharing && (int)lp != t->shareProgress) { t->shareProgress = (int)lp; InvalidateDip(t, kItemRect[kShare]); }
            } else {
                std::unique_ptr<ShareResult> r((ShareResult*)lp);
                OnShareDone(t, r.get());
            }
            return 0;
        case WM_JOBPROGRESS:
            t->progress = (float)wp / 1000.0f;
            InvalidateDip(t, kStatus);
            return 0;
        case WM_JOBDONE: {
            std::unique_ptr<JobResult> r((JobResult*)lp);
            OnJobDone(t, r.get());
            return 0;
        }
        case WM_SIZE:
            if (wp == SIZE_MINIMIZED) t->anim.Stop();
            return 0;
        case WM_DPICHANGED: {
            t->dpi = HIWORD(wp);
            RECT* r = (RECT*)lp;
            DropTarget(t);
            SetWindowPos(w, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
            LayoutVideo(t);
            InvalidateRect(w, nullptr, FALSE);
            return 0;
        }
        case WM_DISPLAYCHANGE: DropTarget(t); InvalidateRect(w, nullptr, FALSE); return 0;
        case WM_CLOSE: DestroyWindow(w); return 0;
        case WM_DESTROY:
            KillTimer(w, kTick);
            t->anim.Stop();
            t->cancel = true;
            if (t->shareCancel) *t->shareCancel = true;   // the upload thread stops at the next chunk; its result is dropped
            KillTimer(w, kSidecarTimer);
            if (t->job.joinable()) t->job.join();   // transcode checks `cancel` every sample
            if (t->cb) t->cb->owner = nullptr;
            if (t->player) { t->player->Shutdown(); t->player.Reset(); }
            if (t->cb) { t->cb->Release(); t->cb = nullptr; }
            return 0;
        case WM_NCDESTROY: {
            auto closed = t->onClosed;
            SendMessageW(w, WM_SETICON, ICON_SMALL, 0);
            SendMessageW(w, WM_SETICON, ICON_BIG, 0);
            if (t->iconSmall) DestroyIcon(t->iconSmall);
            if (t->iconBig) DestroyIcon(t->iconBig);
            MSG m;   // drop any late job messages (their payloads)
            while (PeekMessageW(&m, w, WM_JOBDONE, WM_JOBDONE, PM_REMOVE)) delete (JobResult*)m.lParam;
            while (PeekMessageW(&m, w, WM_SHAREMSG, WM_SHAREMSG, PM_REMOVE)) if (m.wParam == 1) delete (ShareResult*)m.lParam;
            SetWindowLongPtrW(w, GWLP_USERDATA, 0);
            delete t;   // every D2D/DWrite object goes with it
            if (closed) closed();
            return 0;
        }
    }
    return DefWindowProcW(w, msg, wp, lp);
}

}  // namespace

void TrimAiChanged(HWND w, const AiJob& j) {
    Trim* t = T(w);
    if (!t) return;
    const bool renamed = j.clip != j.origin && !_wcsicmp(t->path.c_str(), j.origin.c_str());
    if (renamed) {   // the player keeps its open file; everything else uses the new name from here on
        t->path = j.clip;
        t->name = BaseName(j.clip);
        SetWindowTextW(w, (L"Quick Trim \x2014 " + t->name).c_str());
    } else if (_wcsicmp(t->path.c_str(), j.clip.c_str())) return;   // another clip
    if (j.stage == AiStage::Done) LoadSidecar(t);
    if (!t->busy && !t->sharing) {
        if (j.Running()) SetStatus(t, L"AI: " + j.note + L"\x2026");
        else if (j.stage == AiStage::Done) SetStatus(t, j.title.empty() ? L"AI finished with this clip." : L"AI named this clip: " + j.title);
        else if (j.stage == AiStage::Failed) SetStatus(t, L"AI couldn't name this clip: " + j.error + L".", true);
        else SetStatus(t, L"AI naming stopped.");
    }
    InvalidateRect(w, nullptr, FALSE);
}

HWND OpenTrimWindow(HINSTANCE inst, const Config& cfg, const std::wstring& clip, void (*onClosed)(), TrimAction action) {
    static bool registered = false;
    if (!registered) {
        WNDCLASSW wc{};
        wc.lpfnWndProc = TrimProc;
        wc.hInstance = inst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"BufferTrim";
        RegisterClassW(&wc);
        WNDCLASSW vc{};
        vc.lpfnWndProc = VideoProc;
        vc.hInstance = inst;
        vc.hCursor = LoadCursorW(nullptr, IDC_HAND);
        vc.lpszClassName = L"BufferTrimVideo";
        RegisterClassW(&vc);
        registered = true;
    }
    auto t = new Trim();
    t->cfg = cfg;
    t->path = clip;
    t->name = BaseName(clip);
    t->onClosed = onClosed;
    t->autoAction = action;
    t->fileBytes = FileSize(clip);
    LoadSidecar(t);
    if (!t->g.Init()) { delete t; return nullptr; }
    MakeFormats(t);
    for (int i = 0; i < kItems; i++) { t->anim.Track(&t->hover[i]); t->anim.Track(&t->press[i]); }

    // Captioned window with its frame removed (WM_NCCALCSIZE): taskbar button, minimise animation,
    // header drag, DWM shadow and rounded corners stay; WS_CLIPCHILDREN keeps D2D off the video.
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN;
    std::wstring title = L"Quick Trim \x2014 " + t->name;
    HWND w = CreateWindowExW(0, L"BufferTrim", title.c_str(), style, CW_USEDEFAULT, CW_USEDEFAULT, 100, 100,
                             nullptr, nullptr, inst, nullptr);
    if (!w) { delete t; return nullptr; }
    t->w = w;
    t->dpi = GetDpiForWindow(w);
    t->anim.Attach(w, kAnim);
    SetWindowLongPtrW(w, GWLP_USERDATA, (LONG_PTR)t);
    ApplyChrome(w);
    t->iconSmall = LoadAppIcon(GetSystemMetricsForDpi(SM_CXSMICON, t->dpi));
    t->iconBig = LoadAppIcon(GetSystemMetricsForDpi(SM_CXICON, t->dpi));
    SendMessageW(w, WM_SETICON, ICON_SMALL, (LPARAM)t->iconSmall);
    SendMessageW(w, WM_SETICON, ICON_BIG, (LPARAM)t->iconBig);

    t->video = CreateWindowExW(0, L"BufferTrimVideo", L"", WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS, 0, 0, 10, 10, w, nullptr, inst, nullptr);
    RECT wa;
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    const int ww = S(kClientW, t->dpi), wh = S(kClientH, t->dpi);
    SetWindowPos(w, nullptr, wa.left + (wa.right - wa.left - ww) / 2, wa.top + std::max(0L, (wa.bottom - wa.top - wh) / 2), ww, wh,
                 SWP_NOZORDER | SWP_FRAMECHANGED);
    LayoutVideo(t);

    t->cb = new PlayerCb();
    t->cb->owner = t;
    HRESULT hr = MFPCreateMediaPlayer(clip.c_str(), FALSE, MFP_OPTION_NONE, t->cb, t->video, &t->player);
    if (FAILED(hr)) { Log("Quick Trim: MFPCreateMediaPlayer failed 0x%08X", (unsigned)hr); SetStatus(t, L"Could not open the clip for playback.", true); }
    else t->player->SetBorderColor(RGB(0, 0, 0));
    {   // a fresh clip with AI Integration on: its .json / _youtube.txt are still being written
        WIN32_FILE_ATTRIBUTE_DATA fa{};
        FILETIME now;
        GetSystemTimeAsFileTime(&now);
        const bool fresh = GetFileAttributesExW(clip.c_str(), GetFileExInfoStandard, &fa) &&
                           (((uint64_t)now.dwHighDateTime << 32 | now.dwLowDateTime) - ((uint64_t)fa.ftLastWriteTime.dwHighDateTime << 32 | fa.ftLastWriteTime.dwLowDateTime)) < 300ull * kHnsPerSec;
        AiJob running;
        if (((cfg.ai_enabled && fresh) || (AiJobFor(clip, running) && running.Running())) && (t->markers.highlight < 0 || t->youtubePath.empty())) SetTimer(w, kSidecarTimer, 2000, nullptr);
    }
    ShowWindow(w, SW_SHOW);
    SetForegroundWindow(w);
    SetFocus(w);
    Log("Quick Trim: opened %s", Narrow(clip).c_str());
    return w;
}
