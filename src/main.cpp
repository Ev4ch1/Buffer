// Entry point: hidden window for the global hotkey + tray icon, no preview, no compositing.
#include "replay.h"
#include "ui.h"
#include <shellapi.h>
#include <shlobj.h>
#include <mfapi.h>
#include <cstdio>
#include <optional>

namespace {

Config g_cfg;
ReplayBuffer g_rb;
VideoInfo g_vi;
std::wstring g_outDir, g_cfgPath;
HINSTANCE g_inst = nullptr;
HWND g_hwnd = nullptr;
HWND g_settings = nullptr;
NOTIFYICONDATAW g_nid{};
UINT g_taskbarCreated = 0;
std::atomic<bool> g_saving{false};
std::atomic<bool> g_pipeClosing{false};   // the pipe is being stopped: refuse commands instead of waiting on us
std::thread g_saveThread;
HICON g_icons[4] = {};          // recording, saved flash, paused, save failed
bool g_paused = false;
int g_flashLeft = 0, g_flashState = 1;

constexpr UINT WM_TRAY = WM_APP + 1, WM_SAVED = WM_APP + 2, WM_PAUSED = WM_APP + 3, WM_OPENCLIP = WM_APP + 4, WM_VIDEOLOST = WM_APP + 5,
               WM_PIPECMD = WM_APP + 6, WM_RECDONE = WM_APP + 7, WM_WRAPEXIT = WM_APP + 8, WM_INSTALLREQ = WM_APP + 9,
               WM_UNINSTALLREQ = WM_APP + 10, WM_RECAPPEXIT = WM_APP + 11;
constexpr int kSaveHotkeyId = 1, kRecordHotkeyId = 2, kShortHotkeyId = 3, kBookmarkHotkeyId = 4, kClip3HotkeyId = 5;
void UnregisterAllHotkeys();
HANDLE g_game = nullptr;          // --wrap: the game we launched (we exit when it does)
std::wstring g_ownArgs;           // our own switches (the command line before --wrap)
bool HasArg(const wchar_t* a) { return g_ownArgs.find(a) != std::wstring::npos; }
std::mutex g_lastMx;
std::wstring g_lastClip;          // newest saved clip (IPC STATUS)
constexpr UINT_PTR kFlashTimer = 1, kVideoRetryTimer = 2;
HANDLE g_single = nullptr;        // single-instance mutex (released early when relaunching on the other GPU)
std::wstring g_afterExitCmd;      // started once we have fully shut down (relaunch from the installed copy)
std::wstring g_removeDir;         // deleted after we exit (uninstall)
bool g_welcomeCard = false;       // first run: the hub shows the welcome card until dismissed
bool g_videoUp = false;           // a video pipeline is running
int g_videoRetries = 0;           // consecutive failed restarts (backoff)
bool g_fresh = false;             // first run (or its relaunch): show the welcome popup
enum { ID_SAVE = 100, ID_OPEN, ID_SETTINGS, ID_EXIT, ID_TRIMLAST };
HWND g_trim = nullptr;           // Quick Trim window (created on demand, destroyed on close)
HWND g_hub = nullptr;            // Control Hub (created on demand, destroyed on close / Hide to Tray)
UINT g_showHubMsg = 0;           // registered message: a second launch asks the running instance for the hub
enum { ID_HUB = 110, ID_PAUSE = 111, ID_RECORD = 112, ID_SAVESHORT = 113, ID_SAVE3 = 114, ID_GALLERY = 115 };
#ifdef RB_TEST_INSTANCE
const wchar_t* const kHiddenClass = L"BufferHidden_TestInstance";
#else
const wchar_t* const kHiddenClass = L"BufferHidden";
#endif

// The look the UI shows (theme + accent + icon): the saved one, or what an open Settings window is previewing,
// so the hub, tray icon and tray menu follow each click before Save. Main thread only.
Config g_look;
bool g_lookPreview = false;
const Config& Look() { return g_lookPreview ? g_look : g_cfg; }
constexpr UINT WM_LOOKREVERT = WM_APP + 12, WM_OPENGALLERY = WM_APP + 13, WM_AICHANGED = WM_APP + 14;
HWND g_gallery = nullptr;        // Clip Gallery (created on demand, destroyed on close)

void OnTrimClosed() { g_trim = nullptr; }

void OpenClip(const std::wstring& asked, TrimAction action = TrimAction::None) {   // main thread
    const std::wstring path = AiCurrentPath(asked);   // the AI may have renamed it since it was saved
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) { Log("Open clip: %s is gone", Narrow(path).c_str()); return; }
    if (g_trim) DestroyWindow(g_trim);       // one at a time: the newest clip replaces the old window
    g_trim = OpenTrimWindow(g_inst, g_cfg, path, OnTrimClosed, action);
    if (!g_trim) ShellExecuteW(nullptr, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    AiJob j;
    if (g_trim && AiJobFor(path, j) && j.Running()) TrimAiChanged(g_trim, j);
}

// An AI job moved on (ai.cpp): the open windows follow it; when it ends by itself a popup says how it went.
void OnAiChanged(int id, bool ended) {
    AiJob j;
    if (!AiJobById(id, j)) return;
    if (j.clip != j.origin) { std::lock_guard<std::mutex> l(g_lastMx); g_lastClip = AiCurrentPath(g_lastClip); }
    if (g_trim) TrimAiChanged(g_trim, j);
    if (g_gallery) RefreshGallery(g_gallery);
    if (!ended || j.manual || !g_cfg.save_overlay || j.stage == AiStage::Cancelled) return;
    ToastInfo t;
    t.ok = j.stage == AiStage::Done;
    t.accent = AccentColorRef(g_cfg);
    t.title = t.ok ? L"AI named your clip" : L"AI couldn't name your clip";
    t.detail = t.ok ? j.title : j.error;
    t.duration = t.ok ? 3.0 : 5.0;
    if (!t.detail.empty()) ShowSaveToast(t);
}

std::wstring NewestClip() {
    const auto v = ListClips(g_outDir, 1);
    return v.empty() ? std::wstring() : v[0].path;
}

// organize_by_game: the game's folder name. Under --wrap it is the game we launched, otherwise whatever app is
// in front (the desktop, Explorer and Buffer itself don't count: those clips stay in the main folder).
std::wstring GameFolderName() {
    if (g_game) {
        wchar_t p[MAX_PATH];
        DWORD n = MAX_PATH;
        if (QueryFullProcessImageNameW(g_game, 0, p, &n)) {
            std::wstring s = p;
            s = s.substr(s.find_last_of(L'\\') + 1);
            if (s.size() > 4) s.resize(s.size() - 4);
            std::wstring clean;
            for (wchar_t c : s) if (iswalnum(c) || c == L'-' || c == L'_' || c == L' ') clean += c;
            if (!clean.empty()) return clean;
        }
    }
    return ForegroundAppName();
}
std::wstring ClipDir() {   // where the next clip or recording goes; created (with parents) every time
    std::wstring dir = g_outDir;
    if (g_cfg.organize_by_game) { const std::wstring g = GameFolderName(); if (!g.empty()) dir += L"\\" + g; }
    SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
    return dir;
}

void MakeIcons() {
    const int s = GetSystemMetricsForDpi(SM_CXSMICON, GetDpiForSystem());
    for (auto& i : g_icons) if (i) { DestroyIcon(i); i = nullptr; }
    const COLORREF accent = AccentColorRef(Look());
    SetIconTint(accent);                                // the TON 618 logo (tray, popup, Quick Trim) follows the theme
    g_icons[0] = LoadAppIcon(s);                        // the logo (or your custom icon)
    g_icons[2] = MakeDimIcon(g_icons[0]);               // greyed logo while idle
    for (int i : { 1, 3 }) g_icons[i] = MakeTrayIcon(accent, i, s);  // saved / failed flash
    for (int i : { 0, 2 }) if (!g_icons[i]) g_icons[i] = MakeTrayIcon(accent, i, s);
}

struct SaveResult { bool ok; std::wstring path; std::string err; double secs; int want; };

void SetTrayIcon(int state) {
    g_nid.hIcon = g_icons[state] ? g_icons[state] : LoadIconW(nullptr, IDI_APPLICATION);
    g_nid.uFlags = NIF_ICON;
    Shell_NotifyIconW(NIM_MODIFY, &g_nid);
}
int RestingIcon() { return g_paused || VideoUserPaused() ? 2 : 0; }

void OnVideoLost() {   // capture thread
    if (g_hwnd) PostMessageW(g_hwnd, WM_VIDEOLOST, 0, 0);
}

// Hybrid laptops: Desktop Duplication only works from the GPU that drives the monitor, and Windows
// decides per process which GPU that is (NVIDIA Control Panel "High-performance" globally, or Windows
// Settings > Display > Graphics). When we landed on the wrong one, flip our own per-app preference -
// the same value that Settings page writes - and start again. Only ever this exe, never the game.
bool RelaunchOnOtherGpu() {
    if (HasArg(L"--gpu-switched")) {
        Log("Still on the wrong GPU after switching; set Buffer.exe to \"Power saving\" in Windows Settings > Display > Graphics");
        return false;
    }
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    HKEY k;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\DirectX\\UserGpuPreferences", 0, nullptr, 0,
                        KEY_QUERY_VALUE | KEY_SET_VALUE, nullptr, &k, nullptr) != ERROR_SUCCESS) return false;
    wchar_t cur[128] = L"";
    DWORD cb = sizeof cur - sizeof(wchar_t);
    RegQueryValueExW(k, exe, nullptr, nullptr, (BYTE*)cur, &cb);
    const bool wasPowerSaving = wcsstr(cur, L"GpuPreference=1;") != nullptr;
    const wchar_t* want = wasPowerSaving ? L"GpuPreference=2;" : L"GpuPreference=1;";
    LSTATUS st = RegSetValueExW(k, exe, 0, REG_SZ, (const BYTE*)want, (DWORD)((wcslen(want) + 1) * sizeof(wchar_t)));
    RegCloseKey(k);
    if (st != ERROR_SUCCESS) return false;
    Log("This GPU can't capture the monitor (hybrid graphics): switching Buffer to the %s GPU and restarting",
        wasPowerSaving ? "high-performance" : "power-saving (integrated)");
    // Hand over cleanly: the new process must be able to take the hotkey, tray icon and mutex.
    UnregisterAllHotkeys();
    Shell_NotifyIconW(NIM_DELETE, &g_nid);
    if (g_single) { CloseHandle(g_single); g_single = nullptr; }
    std::wstring cmd = L"\"" + std::wstring(exe) + L"\" --gpu-switched";
    if (g_fresh) cmd += L" --welcome";
    if (HasArg(L"--console")) cmd += L" --console";
    if (HasArg(L"--settings")) cmd += L" --settings";
    if (HasArg(L"--minimized") || g_game) cmd += L" --minimized";
    if (g_game) cmd += L" --wrap-pid " + std::to_wstring(GetProcessId(g_game));   // the new instance watches our game
    STARTUPINFOW si{ sizeof si };
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        Log("Relaunch failed (%lu)", GetLastError());
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

// Rebuild the video pipeline after a GPU reset / switch or encoder hang. Footage already in the
// buffer is kept when the new encoder produces the same stream (the outage becomes a cut).
void RecoverVideo() {   // main thread
    KillTimer(g_hwnd, kVideoRetryTimer);
    if (g_saveThread.joinable()) g_saveThread.join();
    g_rb.BeginGap(NowHns());
    if (g_videoUp) { StopVideo(); g_videoUp = false; }
    if (StartVideo(g_cfg, g_rb, g_vi)) {
        g_videoUp = true;
        g_videoRetries = 0;
        g_rb.EndGap(NowHns());
        Log("Capture recovered: %dx%d @ %d fps", g_vi.width, g_vi.height, g_vi.fps);
        return;
    }
    if (VideoNeedsOtherGpu() && RelaunchOnOtherGpu()) { DestroyWindow(g_hwnd); return; }
    const UINT delay = std::min(30000u, 2000u << std::min(g_videoRetries, 4));
    g_videoRetries++;
    Log("Capture restart failed; retrying in %u s", delay / 1000);
    SetTimer(g_hwnd, kVideoRetryTimer, delay, nullptr);
}

void OnPauseChanged(bool paused) {   // capture thread
    SetAudioPaused(paused);
    if (g_hwnd) PostMessageW(g_hwnd, WM_PAUSED, paused, 0);
}

// Replay_2026-12-18_14-02-11.mp4 (short clips end in _30s). Never an existing name: two saves in the same
// second (Alt+F10 then Alt+F11) used to overwrite each other.
std::wstring ClipPath(const std::wstring& dir, int lastSeconds) {
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t b[80];
    swprintf_s(b, L"Replay_%04d-%02d-%02d_%02d-%02d-%02d", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    std::wstring stem = dir + L"\\" + b;
    if (lastSeconds > 0) stem += L"_" + std::to_wstring(lastSeconds) + L"s";
    std::wstring p = stem + L".mp4";
    for (int i = 2; GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; i++) p = stem + L" (" + std::to_wstring(i) + L").mp4";
    return p;
}

// on_clip_saved_cmd: "{clip_path}" becomes the quoted full path (left as-is if the user already quoted it).
std::wstring ExpandClipCmd(std::wstring cmd, const std::wstring& path) {
    const std::wstring key = L"{clip_path}";
    for (size_t p = 0; (p = cmd.find(key, p)) != std::wstring::npos;) {
        const bool quoted = p > 0 && cmd[p - 1] == L'"' && p + key.size() < cmd.size() && cmd[p + key.size()] == L'"';
        const std::wstring v = quoted ? path : L"\"" + path + L"\"";
        cmd.replace(p, key.size(), v);
        p += v.size();
    }
    return cmd;
}

// Fire-and-forget: no console, below-normal priority, handles closed at once; the save thread never waits.
// Runs in the exe's folder, so "python ai_worker.py {clip_path}" finds a script placed next to the exe.
void RunClipHook(const std::wstring& tmpl, const std::wstring& clip) {
    std::wstring cmd = ExpandClipCmd(tmpl, clip);
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring dir = exe;
    dir.resize(dir.find_last_of(L'\\'));
    STARTUPINFOW si{ sizeof si };
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS,
                       nullptr, dir.c_str(), &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        Log("on_clip_saved_cmd started (pid %lu): %s", pi.dwProcessId, Narrow(cmd).c_str());
    } else {
        Log("on_clip_saved_cmd failed to start (error %lu): %s", GetLastError(), Narrow(cmd).c_str());
    }
}

// A save asked for while another one is still being written waits here (one deep). Its snapshot is taken
// at the moment of the press, so it holds exactly the footage you wanted; it is only pointers, no copy.
struct PendingSave { std::shared_ptr<ReplayBuffer::Snapshot> snap; VideoInfo vi; int lastSeconds; };
std::optional<PendingSave> g_pending;   // main thread only

void StartSave(std::shared_ptr<ReplayBuffer::Snapshot> snap, const VideoInfo& vi, int lastSeconds);

// lastSeconds > 0: a short clip, cut from the same snapshot (no copy of the footage, no extra buffer).
// Returns false only when a save is running and another one is already queued.
bool SaveReplay(int lastSeconds = 0) {
    // Snapshot is just a copy of shared_ptrs: recording continues untouched.
    auto snap = std::make_shared<ReplayBuffer::Snapshot>(g_rb.Take());
    if (g_pending && !g_saving) {   // the last save just ended and its WM_SAVED is still on its way: keep the order
        PendingSave next = std::move(*g_pending);
        g_pending.reset();
        StartSave(next.snap, next.vi, next.lastSeconds);
    }
    if (g_saving) {
        if (g_pending) { Log("Save already in progress and one queued, ignoring"); return false; }
        g_pending = PendingSave{ snap, g_vi, lastSeconds };
        Log("Save in progress: queued the %s", lastSeconds > 0 ? "short clip" : "replay");
        return true;
    }
    StartSave(snap, g_vi, lastSeconds);
    return true;
}

void StartSave(std::shared_ptr<ReplayBuffer::Snapshot> snap, const VideoInfo& vi, int lastSeconds) {   // main thread
    g_saving = true;
    if (g_saveThread.joinable()) g_saveThread.join();
    const int abr = g_cfg.audio_bitrate_kbps;
    const bool beep = g_cfg.beep;
    const bool openAfter = g_cfg.open_after_save;
    const bool overlay = g_cfg.save_overlay;
    const std::wstring hook = g_cfg.on_clip_saved_cmd;
    const int want = lastSeconds > 0 ? lastSeconds : BufferMemorySeconds(g_cfg);
    const std::wstring path = ClipPath(ClipDir(), lastSeconds);   // decided here: the save thread never reads globals
    const std::shared_ptr<const Config> ai = AiIntegrationWanted(g_cfg) ? std::make_shared<const Config>(g_cfg) : nullptr;
    g_saveThread = std::thread([snap, vi, abr, beep, openAfter, overlay, hook, lastSeconds, want, path, ai] {
        MakeBackgroundThread(L"RB save");   // muxing may take a bit longer; the game keeps its P-cores
        int64_t t0 = NowHns();
        std::string err;
        double secs = 0;
        bool ok = WriteMp4(path, *snap, vi, abr, err, &secs, lastSeconds);
        if (ok) Log("Saved %.1f s %s -> %s (%lld ms)", secs, lastSeconds > 0 ? "short clip" : "replay", Narrow(path).c_str(), (long long)((NowHns() - t0) / 10000));
        else Log("Save FAILED: %s", err.c_str());
        if (ok) {
            { std::lock_guard<std::mutex> l(g_lastMx); g_lastClip = path; }
            if (!hook.empty()) RunClipHook(hook, path);   // WriteMp4 has flushed and closed the file
            if (ai) RunAiIntegration(*ai, path);
        }
        // Main thread shows the toast (which opens the clip when it finishes) or flashes the tray icon.
        auto* res = new SaveResult{ ok, path, err, secs, want };
        if (!PostMessageW(g_hwnd, WM_SAVED, 0, (LPARAM)res)) delete res;   // shutting down
        if (beep) MessageBeep(ok ? MB_OK : MB_ICONHAND);
        if (ok && openAfter && !overlay) RequestOpenClip(path);   // file is closed: open it in Quick Trim
        g_saving = false;
    });
}

// ---- Normal Recording: the replay buffer's own encoded packets also stream into Rec_*.mp4 (mp4.cpp),
// so there is still exactly one capture and one GPU encode.
void UpdateTrayTip();
void RefreshAllUi();
std::wstring RecordName() {
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t b[64];
    swprintf_s(b, L"Rec_%04d-%02d-%02d_%02d-%02d-%02d.mp4", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    return b;
}
void OnRecordingFinished() {   // writer thread: the file is complete
    if (g_hwnd) PostMessageW(g_hwnd, WM_RECDONE, 0, 0);
}
std::wstring FromUtf8(const std::string& s) {
    std::wstring w(s.size(), L'\0');
    w.resize(MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), (int)w.size()));
    return w;
}
std::wstring MbText(uint64_t bytes) {
    wchar_t b[32];
    if (bytes >= (1ull << 30)) swprintf_s(b, L"%.2f GB", bytes / 1073741824.0);
    else swprintf_s(b, L"%.1f MB", bytes / 1048576.0);
    return b;
}
// Bookmarks (bookmark_hotkey) of the running recording, in seconds of the file. Main thread only.
std::vector<double> g_bookmarks;
std::wstring g_recStopReason;     // set when the recording was finished for you (its app exited)

// stop_recording_on_game_exit: one sleeping thread waits on the app the recording started on (or the --wrap
// game). When it exits, the recording is finished and saved. Signalled to stop when the recording ends.
struct RecWatch {
    HANDLE proc = nullptr, stop = nullptr;
    std::wstring name;
    ~RecWatch() { if (proc) CloseHandle(proc); if (stop) CloseHandle(stop); }
};
std::shared_ptr<RecWatch> g_recWatch;
UINT g_recGen = 0;
void EndRecWatch() { if (g_recWatch) { SetEvent(g_recWatch->stop); g_recWatch.reset(); } }
void StartRecWatch() {
    EndRecWatch();
    if (!g_cfg.stop_recording_on_game_exit) return;
    auto w = std::make_shared<RecWatch>();
    if (g_game) {
        DuplicateHandle(GetCurrentProcess(), g_game, GetCurrentProcess(), &w->proc, SYNCHRONIZE, FALSE, 0);
        w->name = GameFolderName();
    } else {
        // Only a game: a window covering its whole monitor (exclusive or borderless fullscreen). A browser or
        // the desktop in front means a desktop recording, which runs until you stop it.
        HWND fg = GetForegroundWindow();
        RECT r{};
        MONITORINFO mi{ sizeof mi };
        const bool full = fg && IsWindowVisible(fg) && !IsIconic(fg) && !IsZoomed(fg) && GetWindowRect(fg, &r) &&
                          GetMonitorInfoW(MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST), &mi) &&
                          r.left <= mi.rcMonitor.left && r.top <= mi.rcMonitor.top && r.right >= mi.rcMonitor.right && r.bottom >= mi.rcMonitor.bottom;
        DWORD pid = 0;
        if (full) w->name = ForegroundAppName(&pid);
        if (pid) w->proc = OpenProcess(SYNCHRONIZE, FALSE, pid);
    }
    w->stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!w->proc || !w->stop) return;
    const UINT gen = ++g_recGen;
    try {
        std::thread([w, gen] {
            HANDLE hs[2] = { w->stop, w->proc };
            if (WaitForMultipleObjects(2, hs, FALSE, INFINITE) == WAIT_OBJECT_0 + 1 && g_hwnd) PostMessageW(g_hwnd, WM_RECAPPEXIT, gen, 0);
        }).detach();
    } catch (...) { return; }
    g_recWatch = w;
    Log("Recording: finishes automatically when %s exits", Narrow(w->name).c_str());
}

void HandleRecordingDone() {   // main thread
    RecordingResult r;
    if (!FinishRecording(g_rb, r)) return;
    EndRecWatch();
    const std::vector<double> marks = std::move(g_bookmarks);
    g_bookmarks.clear();
    const std::wstring reason = std::move(g_recStopReason);
    g_recStopReason.clear();
    if (r.ok) {
        Log("Recording saved: %.1f s, %s -> %s", r.seconds, Narrow(MbText(r.bytes)).c_str(), Narrow(r.path).c_str());
        if (!marks.empty() && !WriteRecordingBookmarks(r.path, marks)) Log("Recording: could not write the bookmarks file");
        else if (!marks.empty()) Log("Recording: %zu bookmark(s) saved next to it", marks.size());
        { std::lock_guard<std::mutex> l(g_lastMx); g_lastClip = r.path; }
        if (g_cfg.run_ai_on_normal_recording && !g_cfg.on_clip_saved_cmd.empty()) RunClipHook(g_cfg.on_clip_saved_cmd, r.path);
        if ((g_cfg.run_ai_on_normal_recording || g_cfg.ai_chapters_on_recording) && AiIntegrationWanted(g_cfg)) RunAiIntegration(g_cfg, r.path, true);
    } else {
        Log("Recording FAILED: %s", r.err.c_str());
    }
    if (g_cfg.save_overlay) {
        ToastInfo t;
        t.ok = r.ok;
        t.accent = AccentColorRef(g_cfg);
        const int s = (int)r.seconds;
        wchar_t title[96];
        if (r.ok && !reason.empty()) swprintf_s(title, L"Recording saved (%d:%02d), %s closed", s / 60, s % 60, reason.c_str());
        else if (r.ok) swprintf_s(title, L"Recording saved (%d:%02d)", s / 60, s % 60);
        else swprintf_s(title, L"Recording failed");
        t.title = title;
        t.detail = r.ok ? r.path.substr(r.path.find_last_of(L'\\') + 1) + L"  \x00B7  " + MbText(r.bytes) : FromUtf8(r.err);
        if (r.ok && !marks.empty()) t.detail += L"  \x00B7  " + std::to_wstring(marks.size()) + (marks.size() == 1 ? L" bookmark" : L" bookmarks");
        t.duration = 3.5;
        ShowSaveToast(t);
    }
    if (g_cfg.beep) MessageBeep(r.ok ? MB_OK : MB_ICONHAND);
    RefreshAllUi();
}
bool StartNormalRecording(std::string& why) {   // main thread
    if (RecordingActive()) return true;
    HandleRecordingDone();   // a recording that ended on its own but whose message hasn't arrived yet
    if (!g_videoUp) { why = "capture is not running"; return false; }
    const std::wstring path = ClipDir() + L"\\" + RecordName();
    if (!StartRecording(g_rb, path, g_vi, g_cfg.audio_bitrate_kbps, OnRecordingFinished, why)) return false;
    Log("Recording started -> %s", Narrow(path).c_str());
    g_bookmarks.clear();
    g_recStopReason.clear();
    StartRecWatch();
    RefreshAllUi();
    return true;
}
// bookmark_hotkey / IPC BOOKMARK: a marker at this moment of the running recording (Quick Trim shows it).
bool AddBookmark(double* at = nullptr) {   // main thread
    if (!RecordingActive()) { Log("Bookmark: no Normal Recording running (start one with %s)", Narrow(g_cfg.record_hotkey).c_str()); return false; }
    const double s = RecordingSeconds();
    if (!g_bookmarks.empty() && s - g_bookmarks.back() < 1.0) return true;   // a key held down / double press
    g_bookmarks.push_back(s);
    if (at) *at = s;
    PlayChime(true);
    Log("Bookmark %zu at %.1f s", g_bookmarks.size(), s);
    return true;
}

bool StopNormalRecording() {   // main thread; the file is finished on the writer thread (WM_RECDONE)
    if (!RecordingActive()) return false;
    EndRecWatch();
    Log("Recording: stop requested (%.1f s)", RecordingSeconds());
    StopRecording(g_rb);
    return true;
}
void ToggleRecording() {
    if (StopNormalRecording()) return;
    std::string why;
    if (!StartNormalRecording(why)) {
        Log("Recording could not start: %s", why.c_str());
        ToastInfo t;
        t.ok = false;
        t.title = L"Recording didn't start";
        t.detail = FromUtf8(why);
        ShowSaveToast(t);
    }
}

void UpdateTrayTip() {
    if (RecordingActive()) swprintf_s(g_nid.szTip, L"Buffer - recording to disk (%s or tray menu to stop)", g_cfg.record_hotkey.empty() ? L"Hub" : g_cfg.record_hotkey.c_str());
    else if (VideoUserPaused()) swprintf_s(g_nid.szTip, L"Buffer - Background Recording Paused (right-click > Resume)");
    else if (g_paused) swprintf_s(g_nid.szTip, L"Buffer - Background Recording waits for a fullscreen game");
    else swprintf_s(g_nid.szTip, L"Buffer - Background Recording \x2022 %s saves the last %d s", g_cfg.hotkey.c_str(), g_cfg.buffer_seconds);
    g_nid.uFlags = NIF_TIP;
    Shell_NotifyIconW(NIM_MODIFY, &g_nid);
}

void AddTray() {
    g_nid.cbSize = sizeof g_nid;
    g_nid.hWnd = g_hwnd;
    g_nid.uID = 1;
    g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_nid.uCallbackMessage = WM_TRAY;
    g_nid.hIcon = g_icons[RestingIcon()] ? g_icons[RestingIcon()] : LoadIconW(nullptr, IDI_APPLICATION);
    swprintf_s(g_nid.szTip, L"Buffer");
    Shell_NotifyIconW(NIM_ADD, &g_nid);
    UpdateTrayTip();
}

// Optional hotkeys (Clip keys 2 and 3, bookmark): quiet on failure (logged), since Clip key 1 and the tray still
// work. A key already used by an earlier Buffer hotkey in `before` is skipped.
bool RegisterOptionalHotkey(int id, const std::wstring& spec, const char* name, std::initializer_list<const std::wstring*> before) {
    UnregisterHotKey(g_hwnd, id);
    if (spec.empty()) return true;
    UINT mods = 0, vk = 0;
    if (!ParseHotkey(spec, mods, vk)) { Log("Invalid %s \"%s\" (ignored)", name, Narrow(spec).c_str()); return false; }
    for (const std::wstring* other : before)
        if (!other->empty() && _wcsicmp(spec.c_str(), other->c_str()) == 0) { Log("%s clashes with another Buffer hotkey (ignored)", name); return false; }
    if (RegisterHotKey(g_hwnd, id, mods | MOD_NOREPEAT, vk)) return true;
    Log("Could not register %s %s (in use by another app?)", name, Narrow(spec).c_str());
    return false;
}
bool RegisterShortHotkey() {   // Clip keys 2 and 3
    const bool a = RegisterOptionalHotkey(kShortHotkeyId, g_cfg.short_clip_hotkey, "clip key 2", { &g_cfg.hotkey, &g_cfg.record_hotkey });
    const bool b = RegisterOptionalHotkey(kClip3HotkeyId, g_cfg.clip3_hotkey, "clip key 3", { &g_cfg.hotkey, &g_cfg.record_hotkey, &g_cfg.short_clip_hotkey });
    return a && b;
}
bool RegisterBookmarkHotkey() {
    return RegisterOptionalHotkey(kBookmarkHotkeyId, g_cfg.bookmark_hotkey, "bookmark_hotkey",
                                  { &g_cfg.hotkey, &g_cfg.record_hotkey, &g_cfg.short_clip_hotkey, &g_cfg.clip3_hotkey });
}
void UnregisterAllHotkeys() {
    for (int id : { kSaveHotkeyId, kRecordHotkeyId, kShortHotkeyId, kBookmarkHotkeyId, kClip3HotkeyId }) UnregisterHotKey(g_hwnd, id);
}
// Seconds to pass to SaveReplay for a clip key: 0 (the whole buffer) when the key wants all the RAM holds.
int ClipArg(int seconds) { return seconds >= BufferMemorySeconds(g_cfg) ? 0 : seconds; }

bool RegisterRecordHotkey(bool warn) {
    UnregisterHotKey(g_hwnd, kRecordHotkeyId);
    if (g_cfg.record_hotkey.empty()) return true;
    UINT mods = 0, vk = 0;
    if (!ParseHotkey(g_cfg.record_hotkey, mods, vk)) { Log("Invalid record_hotkey \"%s\" (ignored)", Narrow(g_cfg.record_hotkey).c_str()); return false; }
    if (_wcsicmp(g_cfg.record_hotkey.c_str(), g_cfg.hotkey.c_str()) == 0) { Log("record_hotkey is the same as the save hotkey (ignored)"); return false; }
    if (RegisterHotKey(g_hwnd, kRecordHotkeyId, mods | MOD_NOREPEAT, vk)) return true;
    Log("Could not register record hotkey %s (in use by another app?)", Narrow(g_cfg.record_hotkey).c_str());
    if (warn) {
        std::wstring m = L"Record hotkey " + g_cfg.record_hotkey + L" is already taken by another program.\nChange \"record_hotkey\" in config.json, or record from the Hub / tray icon.";
        MessageBoxW(nullptr, m.c_str(), L"Buffer", MB_ICONWARNING);
    }
    return false;
}

bool RegisterSaveHotkey(bool warn) {
    UnregisterHotKey(g_hwnd, kSaveHotkeyId);
    UINT mods = 0, vk = 0;
    if (!ParseHotkey(g_cfg.hotkey, mods, vk)) {
        Log("Invalid hotkey \"%s\", using Alt+F10", Narrow(g_cfg.hotkey).c_str());
        g_cfg.hotkey = L"Alt+F10"; mods = MOD_ALT; vk = VK_F10;
    }
    if (RegisterHotKey(g_hwnd, kSaveHotkeyId, mods | MOD_NOREPEAT, vk)) return true;
    Log("Could not register hotkey %s (in use by another app?). Use the tray menu to save.", Narrow(g_cfg.hotkey).c_str());
    if (warn) {
        std::wstring m = L"Hotkey " + g_cfg.hotkey + L" is already taken by another program.\nPick another one in Settings, or save from the tray icon.";
        MessageBoxW(nullptr, m.c_str(), L"Buffer", MB_ICONWARNING);
    }
    return false;
}

std::string OnPipeCommand(const std::string& c);

// Apply new settings to the running pipelines, touching only what changed.
void ApplyConfig(const Config& n) {
    if (g_saveThread.joinable()) g_saveThread.join();  // never swap pipelines under a running save
    const Config o = g_cfg;
    g_cfg = n;
    g_lookPreview = false;   // the saved look is now the real one
    if (!SaveConfig(g_cfgPath, g_cfg)) Log("WARNING: could not write %s", Narrow(g_cfgPath).c_str());

    const bool videoRestart = o.fps != n.fps || o.output_height != n.output_height ||
                              o.video_bitrate_kbps != n.video_bitrate_kbps || o.monitor != n.monitor;
    const bool audioRestart = o.capture_system_audio != n.capture_system_audio || o.capture_microphone != n.capture_microphone ||
                              o.audio_bitrate_kbps != n.audio_bitrate_kbps || o.separate_audio_tracks != n.separate_audio_tracks ||
                              o.mic_device != n.mic_device || o.output_device != n.output_device || o.mono_mic != n.mono_mic;
    if (videoRestart) {
        Log("Settings: restarting video pipeline (buffer cleared)");
        if (RecordingActive()) { StopRecording(g_rb); HandleRecordingDone(); }   // new stream: finish the file first
        KillTimer(g_hwnd, kVideoRetryTimer);
        StopVideo();
        g_rb.Clear();
        g_videoUp = StartVideo(g_cfg, g_rb, g_vi);
        if (!g_videoUp) {
            MessageBoxW(nullptr, L"Could not restart capture with the new settings.\nSee buffer.log.", L"Buffer", MB_ICONERROR);
            SetTimer(g_hwnd, kVideoRetryTimer, 5000, nullptr);
        }
    } else {
        SetVideoOptions(n);  // webcam, border, rounded, accent, only_record_games: applied live
    }
    if (o.output_folder != n.output_folder) { g_outDir = ReplayFolder(n); Log("Replays folder: %s", Narrow(g_outDir).c_str()); }
    ui::SetMono(n.theme == L"mono");
    if (o.custom_icon != n.custom_icon) SetCustomIcon(n.custom_icon);
    if (AccentRGB(o) != AccentRGB(n) || o.custom_icon != n.custom_icon) { MakeIcons(); SetTrayIcon(RestingIcon()); }
    if (audioRestart) {
        Log("Settings: restarting audio pipeline");
        StopAudio();
        StartAudio(g_cfg, g_rb);
    } else {
        SetAudioGains(n.system_volume, n.mic_volume);
    }
    g_rb.Configure((int64_t)BufferMemorySeconds(n) * kHnsPerSec);
    if (n.enable_ipc_pipe && !o.enable_ipc_pipe) { g_pipeClosing = false; StartIpcPipe(OnPipeCommand); }
    if (!n.enable_ipc_pipe && o.enable_ipc_pipe) { g_pipeClosing = true; StopIpcPipe(); }
    RegisterSaveHotkey(true);
    if (o.record_hotkey != n.record_hotkey || o.hotkey != n.hotkey) RegisterRecordHotkey(true);
    RegisterShortHotkey();
    RegisterBookmarkHotkey();
    RefreshAllUi();
    Log("Settings applied: %dp@%d %d kbps, %d s, sys %.0f%% mic %.0f%%, webcam %s %s %.0f%% border %d%s, hotkey %s, "
        "accent #%06X, %s, only games %s, open after save %s",
        n.output_height, n.fps, n.video_bitrate_kbps, n.buffer_seconds, n.system_volume * 100, n.mic_volume * 100,
        n.webcam_enabled ? "on" : "off", Narrow(n.webcam_corner).c_str(), n.webcam_scale * 100, n.webcam_border_width,
        n.webcam_rounded ? " rounded" : "", Narrow(n.hotkey).c_str(), AccentRGB(n), n.dark_mode ? "dark" : "light",
        n.only_record_games ? "on" : "off", n.open_after_save ? "on" : "off");
}

void OnSettingsSaved(const Config& n) { ApplyConfig(n); }
// Settings previews a theme / accent: the hub (Mono or Dark, accent), the tray icon and the tray menu follow at once.
void ApplyLook() {
    ui::SetMono(Look().theme == L"mono");
    MakeIcons();
    if (g_flashLeft <= 0) SetTrayIcon(RestingIcon());
    if (g_hub) RefreshHub(g_hub);
    if (g_gallery) RefreshGallery(g_gallery);
}
void OnSettingsLook(const Config& c) {
    const Config& was = Look();
    if (was.theme == c.theme && AccentRGB(was) == AccentRGB(c)) return;
    g_look = g_cfg;
    g_look.theme = c.theme;
    g_look.dark_mode = c.dark_mode;
    g_look.accent_color = c.accent_color;
    g_lookPreview = g_look.theme != g_cfg.theme || AccentRGB(g_look) != AccentRGB(g_cfg);
    ApplyLook();
}
void OnSettingsClosed() {
    g_settings = nullptr;
    // Closed without saving: back to the saved look. Posted, so a Save (applied right after the window closes)
    // goes first and this then finds nothing to undo.
    if (g_hwnd) PostMessageW(g_hwnd, WM_LOOKREVERT, 0, 0);
    RegisterSaveHotkey(false);  // were released so the hotkey box could capture them
    RegisterRecordHotkey(false);
    RegisterShortHotkey();
    RegisterBookmarkHotkey();
}

void OpenSettings();

// ---- Self-install (install.cpp). Install copies us to %LOCALAPPDATA%\Buffer and relaunches from there
// once this process has fully shut down (so the new one gets the hotkeys, tray icon and mutex).
bool ShouldOfferInstallCached() {
    static int v = -1;   // the answer can't change while we run (except right after installing: then we exit)
    if (v < 0) v = ShouldOfferInstall() ? 1 : 0;
    return v == 1;
}
void DoInstall() {   // main thread
    std::wstring exe;
    std::string err;
    SaveConfig(g_cfgPath, g_cfg);
    if (!InstallToPc(g_cfgPath, exe, err)) {
        MessageBoxW(g_hub ? g_hub : nullptr, (L"Buffer could not be installed:\n" + FromUtf8(err)).c_str(), L"Buffer", MB_ICONWARNING);
        return;
    }
    g_afterExitCmd = L"\"" + exe + L"\" --relaunch";
    Log("Install: relaunching from %s after shutdown", Narrow(exe).c_str());
    DestroyWindow(g_hwnd);   // normal shutdown (recording finished, clips saved), then the installed copy starts
}
void DoUninstall(HWND owner) {   // main thread
    const std::wstring dir = InstallDir();
    std::wstring msg = L"Uninstall Buffer?\n\nThis removes the Start Menu and Start with Windows shortcuts";
    if (GetFileAttributesW(dir.c_str()) != INVALID_FILE_ATTRIBUTES) msg += L", and the folder\n" + dir + L"\n(Buffer.exe, settings, the saved AI key and logs)";
    msg += L".\n\nYour clips in " + g_outDir + L" are kept. Buffer closes afterwards.";
    if (MessageBoxW(owner, msg.c_str(), L"Uninstall Buffer", MB_OKCANCEL | MB_ICONQUESTION | MB_DEFBUTTON2) != IDOK) return;
    g_removeDir = UninstallShortcuts();
    Log("Uninstall: shortcuts removed%s", g_removeDir.empty() ? "" : "; the install folder is removed after exit");
    if (g_settings) DestroyWindow(g_settings);
    DestroyWindow(g_hwnd);
}

// ---- Control Hub glue (all on the main thread)
void HubStatusHook(HubStatus& s) {
    s.cfg = g_cfg;
    s.cfg.theme = Look().theme;              // a Settings preview shows in the hub right away
    s.cfg.dark_mode = Look().dark_mode;
    s.cfg.accent_color = Look().accent_color;
    s.videoUp = g_videoUp;
    s.paused = g_paused || VideoUserPaused();
    s.userPaused = VideoUserPaused();
    s.buffered = g_rb.SecondsBuffered();
    s.vi = g_vi;
    s.encoder = VideoEncoderTag();
    s.recording = RecordingActive();
    s.recordSeconds = RecordingSeconds();
    s.welcome = g_welcomeCard;
    s.offerInstall = ShouldOfferInstallCached();
}
void RefreshAllUi() {
    UpdateTrayTip();
    if (g_hub) RefreshHub(g_hub);
    if (g_gallery) RefreshGallery(g_gallery);
}
void HubClipNow() { SaveReplay(ClipArg(g_cfg.buffer_seconds)); }
void HubClipShort() { SaveReplay(ClipArg(g_cfg.short_clip_seconds)); }
void HubClip3() { SaveReplay(ClipArg(g_cfg.clip3_seconds)); }
// Pause/Resume: the capture thread drops to the same idle as smart idle (no duplication, no encoding,
// audio discarded, webcam closed). The buffer keeps what it had, so a clip after resuming still works.
void TogglePause() {
    const bool p = !VideoUserPaused();
    SetVideoUserPaused(p);
    Log(p ? "Pause requested" : "Resume requested");
    if (g_flashLeft <= 0) SetTrayIcon(RestingIcon());
    UpdateTrayTip();
    if (g_hub) RefreshHub(g_hub);
}
void HubSettings() { OpenSettings(); }
void HubOpenClip(const std::wstring& p) { OpenClip(p); }
void HubDiscordClip(const std::wstring& p) { OpenClip(p, TrimAction::CopyForDiscord); }   // Quick Trim copies it as soon as it has loaded
void HubShareClip(const std::wstring& p) { OpenClip(p, TrimAction::ShareLink); }
void HubOpenFolder() { ShellExecuteW(nullptr, L"open", g_outDir.c_str(), nullptr, nullptr, SW_SHOWNORMAL); }
void HubClosed() { g_hub = nullptr; Log("Control Hub closed (UI resources released)"); }
void HubInstall() { if (g_hwnd) PostMessageW(g_hwnd, WM_INSTALLREQ, 0, 0); }
void HubDismissWelcome() { g_welcomeCard = false; if (g_hub) RefreshHub(g_hub); }

// ---- IPC pipe glue: the pipe thread hands each command to the main thread, so CLIP_NOW, PAUSE and
// RESUME take exactly the hotkey / tray paths.
std::string JsonStr(const std::wstring& w) {
    std::string s = Narrow(w), o = "\"";
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') { o += '\\'; o += (char)c; }
        else if (c < 0x20) { char b[8]; sprintf_s(b, "\\u%04x", c); o += b; }
        else o += (char)c;
    }
    return o + "\"";
}
std::string PipeStatusJson() {
    const bool userPaused = VideoUserPaused();
    const char* state = !g_videoUp ? "capture_error" : userPaused ? "paused" : g_paused ? "waiting_for_game" : "recording";
    std::wstring last;
    { std::lock_guard<std::mutex> l(g_lastMx); last = g_lastClip; }
    char b[256];
    sprintf_s(b, "{\"state\":\"%s\",\"recording\":%s,\"paused\":%s,\"saving\":%s,\"buffer_seconds\":%d,\"buffered_seconds\":%.1f,",
              state, g_videoUp && !userPaused && !g_paused ? "true" : "false", userPaused ? "true" : "false",
              g_saving ? "true" : "false", g_cfg.buffer_seconds, g_rb.SecondsBuffered());
    const bool rec = RecordingActive();
    char r[96];
    sprintf_s(r, "\"normal_recording\":%s,\"record_seconds\":%.1f,", rec ? "true" : "false", RecordingSeconds());
    return std::string(b) + r + "\"record_file\":" + (rec ? JsonStr(RecordingPath()) : "null") + ",\"hotkey\":" + JsonStr(g_cfg.hotkey) +
           ",\"record_hotkey\":" + JsonStr(g_cfg.record_hotkey) + ",\"short_clip_hotkey\":" + JsonStr(g_cfg.short_clip_hotkey) +
           ",\"short_clip_seconds\":" + std::to_string(g_cfg.short_clip_seconds) + ",\"clip3_hotkey\":" + JsonStr(g_cfg.clip3_hotkey) +
           ",\"clip3_seconds\":" + std::to_string(g_cfg.clip3_seconds) + ",\"separate_audio_tracks\":" +
           (g_cfg.separate_audio_tracks ? "true" : "false") + ",\"last_clip\":" + (last.empty() ? "null" : JsonStr(last)) + "}";
}
std::string RunPipeCommand(const std::string& c) {   // main thread
    if (c == "CLIP_NOW" || c == "CLIP_SHORT" || c == "CLIP_3") {   // the clip-key paths: a save during a save is queued (one deep)
        const bool queued = g_saving;
        const int secs = ClipArg(c == "CLIP_SHORT" ? g_cfg.short_clip_seconds : c == "CLIP_3" ? g_cfg.clip3_seconds : g_cfg.buffer_seconds);
        if (!SaveReplay(secs)) return "BUSY save in progress";
        std::string r = queued ? "OK queued" : "OK saving";
        if (secs) r += " last " + std::to_string(secs) + " s";
        return r;
    }
    if (c == "PAUSE") { if (!VideoUserPaused()) TogglePause(); return "OK paused"; }
    if (c == "RESUME") { if (VideoUserPaused()) TogglePause(); return "OK recording"; }
    if (c == "RECORD_START") {
        if (RecordingActive()) return "OK already recording " + Narrow(RecordingPath());
        std::string why;
        if (!StartNormalRecording(why)) return "ERR " + why;
        return "OK recording " + Narrow(RecordingPath());
    }
    if (c == "RECORD_STOP") {
        if (!RecordingActive()) return "OK not recording";
        const std::wstring p = RecordingPath();
        StopNormalRecording();
        return "OK stopping " + Narrow(p);
    }
    if (c == "BOOKMARK") {
        double at = -1;
        if (!AddBookmark(&at)) return "ERR not recording";
        char b[48];
        sprintf_s(b, "OK bookmark at %.1f s", at < 0 ? RecordingSeconds() : at);
        return b;
    }
    if (c == "STATUS") return PipeStatusJson();
    return "ERR unknown command (CLIP_NOW, CLIP_SHORT, CLIP_3, PAUSE, RESUME, STATUS, RECORD_START, RECORD_STOP, BOOKMARK)";
}
std::string OnPipeCommand(const std::string& c) {   // pipe thread
    if (g_pipeClosing) return "ERR shutting down";
    std::string out;
    DWORD_PTR res = 0;
    if (!g_hwnd || !SendMessageTimeoutW(g_hwnd, WM_PIPECMD, (WPARAM)&c, (LPARAM)&out, SMTO_ABORTIFHUNG | SMTO_BLOCK, 3000, &res))
        return "ERR buffer is busy or shutting down";
    return out;
}

// ---- Clip Gallery glue (main thread)
void GalleryLook(Config& c) {
    c = g_cfg;
    c.theme = Look().theme;
    c.dark_mode = Look().dark_mode;
    c.accent_color = Look().accent_color;
}
void GalleryRunAi(const std::wstring& clip, bool recording) {   // off the UI thread: the first run looks for Python
    std::thread([c = g_cfg, clip, recording] { RunAiIntegration(c, clip, recording, true); }).detach();
}
void GalleryAiSettings() { OpenSettings(); if (g_settings) ShowSettingsPage(g_settings, 3); }
void GalleryClosed() { g_gallery = nullptr; Log("Clip Gallery closed (UI resources released)"); }
void OpenGalleryWindow() {
    if (g_gallery) {
        if (IsIconic(g_gallery)) ShowWindow(g_gallery, SW_RESTORE);
        SetForegroundWindow(g_gallery);
        return;
    }
    GalleryHooks gh;
    gh.look = GalleryLook;
    gh.openClip = HubOpenClip;
    gh.discordClip = HubDiscordClip;
    gh.shareClip = HubShareClip;
    gh.runAi = GalleryRunAi;
    gh.aiSettings = GalleryAiSettings;
    gh.closed = GalleryClosed;
    g_gallery = OpenGallery(g_inst, gh);
}
void HubGallery() { OpenGalleryWindow(); }

void OpenHubWindow() {
    if (g_hub) {
        if (IsIconic(g_hub)) ShowWindow(g_hub, SW_RESTORE);
        SetForegroundWindow(g_hub);
        return;
    }
    HubHooks hk;
    hk.status = HubStatusHook; hk.clipNow = HubClipNow; hk.clipShort = HubClipShort; hk.clip3 = HubClip3; hk.gallery = HubGallery; hk.togglePause = TogglePause; hk.settings = HubSettings;
    hk.discordClip = HubDiscordClip;
    hk.shareClip = HubShareClip;
    hk.toggleRecord = ToggleRecording;
    hk.openClip = HubOpenClip; hk.openFolder = HubOpenFolder; hk.closed = HubClosed;
    hk.install = HubInstall; hk.dismissWelcome = HubDismissWelcome;
    g_hub = OpenHub(g_inst, hk);
}

void OpenSettings() {
    if (g_settings) { SetForegroundWindow(g_settings); return; }
    UnregisterAllHotkeys();   // so the hotkey boxes can capture any combination
    g_settings = OpenSettingsWindow(g_inst, g_cfg, OnSettingsSaved, OnSettingsClosed, OnSettingsLook);
    if (!g_settings) { RegisterSaveHotkey(false); RegisterRecordHotkey(false); RegisterShortHotkey(); RegisterBookmarkHotkey(); }
}

// ---- Tray menu: owner-drawn in the current look (theme + accent, including what Settings is previewing).
// Built when it opens and freed when it closes, like every other piece of UI.
struct TrayItem { std::wstring text, keys; bool check = false, gray = false, sep = false, bold = false; };
std::vector<TrayItem> g_trayItems;            // alive while the menu is open (itemData points into it)
HFONT g_trayFont = nullptr, g_trayBold = nullptr;
struct TrayPal { COLORREF bg, edge, text, sub, accent; };
TrayPal TrayColors() {
    const Config& l = Look();
    TrayPal p;
    if (l.theme == L"light")     p = { RGB(0xF5, 0xF4, 0xF0), RGB(0xB9, 0xB5, 0xAB), RGB(0x1C, 0x1C, 0x1A), RGB(0x58, 0x56, 0x50), 0 };
    else if (l.theme == L"mono") p = { RGB(0x0B, 0x0B, 0x0D), RGB(0x26, 0x26, 0x2B), RGB(0xF2, 0xF2, 0xF4), RGB(0x8E, 0x8E, 0x95), 0 };
    else                         p = { RGB(0x10, 0x12, 0x1A), RGB(0x1F, 0x24, 0x33), RGB(0xED, 0xEF, 0xF5), RGB(0x8B, 0x92, 0xA6), 0 };
    p.accent = AccentColorRef(l);
    return p;
}
COLORREF MixRef(COLORREF a, COLORREF b, float t) {
    return RGB((int)(GetRValue(a) + (GetRValue(b) - GetRValue(a)) * t), (int)(GetGValue(a) + (GetGValue(b) - GetGValue(a)) * t),
               (int)(GetBValue(a) + (GetBValue(b) - GetBValue(a)) * t));
}
// The menu's frame and border follow the theme: uxtheme's SetPreferredAppMode / FlushMenuThemes (ordinals 135/136,
// Windows 10 1903+; skipped where they don't exist).
void ThemeMenuFrame(bool dark) {
    HMODULE ux = GetModuleHandleW(L"uxtheme.dll");
    if (!ux) return;
    using SetMode = int(WINAPI*)(int);
    using Flush = void(WINAPI*)();
    OSVERSIONINFOW v{ sizeof v };
    using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
    if (auto rgv = (RtlGetVersionFn)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion")) rgv(&v);
    if (v.dwBuildNumber < 18362) return;
    auto set = (SetMode)GetProcAddress(ux, MAKEINTRESOURCEA(135));
    auto flush = (Flush)GetProcAddress(ux, MAKEINTRESOURCEA(136));
    if (set) set(dark ? 2 /*ForceDark*/ : 3 /*ForceLight*/);
    if (flush) flush();
}
bool TrayMeasure(MEASUREITEMSTRUCT* m) {
    if (m->CtlType != ODT_MENU || !m->itemData) return false;
    const TrayItem& it = *(const TrayItem*)m->itemData;
    const UINT dpi = GetDpiForSystem();
    if (it.sep) { m->itemWidth = 1; m->itemHeight = MulDiv(9, dpi, 96); return true; }
    HDC dc = GetDC(nullptr);
    HGDIOBJ of = SelectObject(dc, it.bold ? g_trayBold : g_trayFont);
    SIZE a{}, b{};
    GetTextExtentPoint32W(dc, it.text.c_str(), (int)it.text.size(), &a);
    if (!it.keys.empty()) GetTextExtentPoint32W(dc, it.keys.c_str(), (int)it.keys.size(), &b);
    SelectObject(dc, of);
    ReleaseDC(nullptr, dc);
    m->itemWidth = a.cx + (b.cx ? b.cx + MulDiv(36, dpi, 96) : 0) + MulDiv(44, dpi, 96);
    m->itemHeight = MulDiv(30, dpi, 96);
    return true;
}
bool TrayDraw(DRAWITEMSTRUCT* d) {
    if (d->CtlType != ODT_MENU || !d->itemData) return false;
    const TrayItem& it = *(const TrayItem*)d->itemData;
    const TrayPal p = TrayColors();
    const UINT dpi = GetDpiForSystem();
    auto S = [dpi](int v) { return MulDiv(v, dpi, 96); };
    RECT r = d->rcItem;
    const bool hot = (d->itemState & ODS_SELECTED) && !it.gray;
    HBRUSH bg = CreateSolidBrush(hot ? MixRef(p.bg, p.accent, 0.20f) : p.bg);
    FillRect(d->hDC, &r, bg);
    DeleteObject(bg);
    if (it.sep) {
        RECT l{ r.left + S(10), (r.top + r.bottom) / 2, r.right - S(10), (r.top + r.bottom) / 2 + 1 };
        HBRUSH e = CreateSolidBrush(p.edge); FillRect(d->hDC, &l, e); DeleteObject(e);
        return true;
    }
    if (hot) {   // accent index bar, like the cards' title marks
        RECT bar{ r.left + S(3), r.top + S(7), r.left + S(6), r.bottom - S(7) };
        HBRUSH a = CreateSolidBrush(p.accent); FillRect(d->hDC, &bar, a); DeleteObject(a);
    }
    if (it.check) {   // a running recording: an accent dot instead of a check mark
        const int cx = r.left + S(17), cy = (r.top + r.bottom) / 2, rad = S(4);
        HBRUSH a = CreateSolidBrush(p.accent);
        HGDIOBJ ob = SelectObject(d->hDC, a), op = SelectObject(d->hDC, GetStockObject(NULL_PEN));
        Ellipse(d->hDC, cx - rad, cy - rad, cx + rad + 1, cy + rad + 1);
        SelectObject(d->hDC, op); SelectObject(d->hDC, ob);
        DeleteObject(a);
    }
    SetBkMode(d->hDC, TRANSPARENT);
    HGDIOBJ of = SelectObject(d->hDC, it.bold ? g_trayBold : g_trayFont);
    RECT tr{ r.left + S(30), r.top, r.right - S(12), r.bottom };
    SetTextColor(d->hDC, it.gray ? MixRef(p.sub, p.bg, 0.35f) : p.text);
    DrawTextW(d->hDC, it.text.c_str(), (int)it.text.size(), &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    if (!it.keys.empty()) {
        SetTextColor(d->hDC, hot ? MixRef(p.sub, p.text, 0.5f) : p.sub);
        DrawTextW(d->hDC, it.keys.c_str(), (int)it.keys.size(), &tr, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    }
    SelectObject(d->hDC, of);
    return true;
}

void ShowMenu() {
    auto secs = [](int s) { return s % 60 == 0 && s >= 60 ? std::to_wstring(s / 60) + L" min" : std::to_wstring(s) + L" s"; };
    g_trayItems.clear();
    g_trayItems.reserve(16);   // itemData points into it: no reallocation while the menu is open
    std::vector<std::pair<UINT, size_t>> ids;
    auto add = [&](UINT id, TrayItem t) { ids.push_back({ id, g_trayItems.size() }); g_trayItems.push_back(std::move(t)); };
    add(ID_HUB, { L"Open Buffer", L"", false, false, false, true });
    add(0, { L"", L"", false, false, true });
    add(ID_SAVE, { L"Save last " + secs(g_cfg.buffer_seconds), g_cfg.hotkey });
    if (!g_cfg.short_clip_hotkey.empty() || g_cfg.short_clip_seconds != g_cfg.buffer_seconds)
        add(ID_SAVESHORT, { L"Save last " + secs(g_cfg.short_clip_seconds), g_cfg.short_clip_hotkey });
    if (!g_cfg.clip3_hotkey.empty()) add(ID_SAVE3, { L"Save last " + secs(g_cfg.clip3_seconds), g_cfg.clip3_hotkey });
    add(ID_RECORD, { RecordingActive() ? L"Stop Recording" : L"Start Recording", g_cfg.record_hotkey, RecordingActive() });
    add(ID_PAUSE, { VideoUserPaused() ? L"Resume Background Recording" : L"Pause Background Recording" });
    add(0, { L"", L"", false, false, true });
    add(ID_GALLERY, { L"Clip Gallery" });
    add(ID_TRIMLAST, { L"Open last clip (Quick Trim)", L"", false, NewestClip().empty() });
    add(ID_OPEN, { L"Open Replays folder" });
    add(ID_SETTINGS, { L"Settings\x2026" });
    add(0, { L"", L"", false, false, true });
    add(ID_EXIT, { L"Exit" });

    NONCLIENTMETRICSW ncm{ sizeof ncm };
    SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof ncm, &ncm, 0, GetDpiForSystem());
    g_trayFont = CreateFontIndirectW(&ncm.lfMenuFont);
    LOGFONTW b = ncm.lfMenuFont; b.lfWeight = FW_SEMIBOLD;
    g_trayBold = CreateFontIndirectW(&b);
    const TrayPal pal = TrayColors();
    HBRUSH back = CreateSolidBrush(pal.bg);
    HMENU m = CreatePopupMenu();
    for (auto& [id, i] : ids) {
        const TrayItem& t = g_trayItems[i];
        UINT f = MF_OWNERDRAW | (t.sep ? MF_SEPARATOR : 0) | (t.gray ? MF_GRAYED : 0);
        AppendMenuW(m, f, id, (LPCWSTR)&g_trayItems[i]);
    }
    MENUINFO mi{ sizeof mi };
    mi.fMask = MIM_BACKGROUND;
    mi.hbrBack = back;
    SetMenuInfo(m, &mi);
    ThemeMenuFrame(Look().theme != L"light");
    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(g_hwnd);
    TrackPopupMenu(m, TPM_RIGHTBUTTON, pt.x, pt.y, 0, g_hwnd, nullptr);
    PostMessageW(g_hwnd, WM_NULL, 0, 0);
    DestroyMenu(m);
    DeleteObject(back);
    DeleteObject(g_trayFont); g_trayFont = nullptr;
    DeleteObject(g_trayBold); g_trayBold = nullptr;
    g_trayItems.clear();
    g_trayItems.shrink_to_fit();
}

LRESULT CALLBACK WndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_HOTKEY:
            if (wp == kRecordHotkeyId) ToggleRecording();
            else if (wp == kBookmarkHotkeyId) AddBookmark();
            else if (wp == kShortHotkeyId) SaveReplay(ClipArg(g_cfg.short_clip_seconds));
            else if (wp == kClip3HotkeyId) SaveReplay(ClipArg(g_cfg.clip3_seconds));
            else SaveReplay(ClipArg(g_cfg.buffer_seconds));
            return 0;
        case WM_RECDONE: HandleRecordingDone(); return 0;
        case WM_LOOKREVERT:
            if (g_lookPreview && !g_settings) { g_lookPreview = false; ApplyLook(); }
            return 0;
        case WM_MEASUREITEM: if (TrayMeasure((MEASUREITEMSTRUCT*)lp)) return TRUE; break;
        case WM_DRAWITEM: if (TrayDraw((DRAWITEMSTRUCT*)lp)) return TRUE; break;
        case WM_RECAPPEXIT:
            if ((UINT)wp == g_recGen && g_recWatch && RecordingActive()) {
                g_recStopReason = g_recWatch->name;
                Log("Recording: %s exited, finishing the recording", Narrow(g_recStopReason).c_str());
                StopNormalRecording();
            }
            return 0;
        case WM_INSTALLREQ: DoInstall(); return 0;
        case WM_OPENGALLERY: OpenGalleryWindow(); return 0;
        case WM_AICHANGED: OnAiChanged((int)wp, lp != 0); return 0;
        case WM_UNINSTALLREQ: DoUninstall(g_settings ? g_settings : g_hub); return 0;
        case WM_WRAPEXIT:
            Log("Wrapped game exited (code %lu): shutting down", (DWORD)wp);
            PostMessageW(h, WM_COMMAND, ID_EXIT, 0);
            return 0;
        case WM_SAVED: {
            std::unique_ptr<SaveResult> r((SaveResult*)lp);
            if (g_pending) {   // a save pressed during this one: write it now
                if (g_saveThread.joinable()) g_saveThread.join();   // the thread is past its last line: g_saving is false
                PendingSave next = std::move(*g_pending);
                g_pending.reset();
                StartSave(next.snap, next.vi, next.lastSeconds);
            }
            if (g_cfg.save_overlay) {   // TON 618 save popup; it opens the clip as it finishes
                ToastInfo t;
                t.ok = r->ok;
                t.seconds = r->want;
                t.accent = AccentColorRef(g_cfg);
                if (r->ok) {
                    WIN32_FILE_ATTRIBUTE_DATA fa{};
                    GetFileAttributesExW(r->path.c_str(), GetFileExInfoStandard, &fa);
                    wchar_t d[300];
                    swprintf_s(d, L"%s  \x00B7  %.1f MB", r->path.substr(r->path.find_last_of(L'\\') + 1).c_str(),
                               (((uint64_t)fa.nFileSizeHigh << 32) | fa.nFileSizeLow) / 1048576.0);
                    t.detail = d;
                    if (g_cfg.open_after_save) t.openPath = r->path;
                } else {
                    t.detail = std::wstring(r->err.begin(), r->err.end());
                }
                ShowSaveToast(t);
                if (r->ok) return 0;   // failures also flash the tray red below
            }
            g_flashState = r->ok ? 1 : 3;
            g_flashLeft = 7;
            SetTrayIcon(g_flashState);
            SetTimer(h, kFlashTimer, 160, nullptr);
            return 0;
        }
        case WM_VIDEOLOST:
            RecoverVideo();
            return 0;
        case WM_TIMER:
            if (wp == kVideoRetryTimer) { RecoverVideo(); return 0; }
            if (wp == kFlashTimer) {
                if (--g_flashLeft <= 0) { KillTimer(h, kFlashTimer); SetTrayIcon(RestingIcon()); }
                else SetTrayIcon(g_flashLeft % 2 ? g_flashState : RestingIcon());
            }
            return 0;
        case WM_PAUSED:
            g_paused = wp != 0;
            if (g_flashLeft <= 0) SetTrayIcon(RestingIcon());
            UpdateTrayTip();
            if (g_hub) RefreshHub(g_hub);
            return 0;
        case WM_TRAY:
            if (lp == WM_RBUTTONUP || lp == WM_CONTEXTMENU) ShowMenu();
            else if (lp == WM_LBUTTONUP || lp == WM_LBUTTONDBLCLK) OpenHubWindow();
            return 0;
        case WM_COMMAND:
            switch (LOWORD(wp)) {
                case ID_SAVE: SaveReplay(ClipArg(g_cfg.buffer_seconds)); break;
                case ID_SAVESHORT: SaveReplay(ClipArg(g_cfg.short_clip_seconds)); break;
                case ID_SAVE3: SaveReplay(ClipArg(g_cfg.clip3_seconds)); break;
                case ID_PAUSE: TogglePause(); break;
                case ID_RECORD: ToggleRecording(); break;
                case ID_OPEN: ShellExecuteW(nullptr, L"open", g_outDir.c_str(), nullptr, nullptr, SW_SHOWNORMAL); break;
                case ID_TRIMLAST: { std::wstring c = NewestClip(); if (!c.empty()) OpenClip(c); break; }
                case ID_SETTINGS: OpenSettings(); break;
                case ID_HUB: OpenHubWindow(); break;
                case ID_GALLERY: OpenGalleryWindow(); break;
                case ID_EXIT:
                    if (g_hub) DestroyWindow(g_hub);
                    if (g_gallery) DestroyWindow(g_gallery);
                    if (g_settings) DestroyWindow(g_settings);
                    if (g_trim) DestroyWindow(g_trim);
                    DestroyWindow(h);
                    break;
            }
            return 0;
        case WM_PIPECMD: {
            const std::string cmd = *(const std::string*)wp;
            if (g_pipeClosing) { *(std::string*)lp = "ERR shutting down"; return 1; }
            *(std::string*)lp = RunPipeCommand(cmd);
            Log("IPC pipe: %s -> %s", cmd.c_str(), cmd == "STATUS" ? "status sent" : ((std::string*)lp)->c_str());
            return 1;
        }
        case WM_OPENCLIP: {
            std::unique_ptr<std::wstring> p((std::wstring*)lp);
            OpenClip(*p);
            return 0;
        }
        case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    if (msg == g_taskbarCreated && g_taskbarCreated) { AddTray(); return 0; }  // explorer restarted
    if (msg == g_showHubMsg && g_showHubMsg) { OpenHubWindow(); return 0; }    // ReplayBuffer.exe launched again
    return DefWindowProcW(h, msg, wp, lp);
}

bool DirWritable(const std::wstring& dir) {
    std::wstring probe = dir + L"\\.buffer_write_test";
    HANDLE h = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    CloseHandle(h);
    return true;
}

// "NVIDIA GeForce RTX 4060 Laptop GPU" -> "NVIDIA RTX 4060"
std::wstring ShortGpuName(std::wstring s) {
    for (const wchar_t* junk : { L"GeForce ", L" Laptop GPU", L" Graphics Family", L"Corporation " })
        for (size_t p; (p = s.find(junk)) != std::wstring::npos;) s.erase(p, wcslen(junk));
    return s;
}

void ShowWelcomeToast(const HwProfile& hw, bool hotkeyOk) {
    ToastInfo t;
    t.accent = AccentColorRef(g_cfg);
    t.duration = 6.0;
    t.title = L"Auto-configured for your PC!";
    wchar_t d[300];
    swprintf_s(d, L"%s: %dp%d @ %g Mbps (%s)\n%s", ShortGpuName(hw.BestGpuName()).c_str(), g_vi.height, g_vi.fps,
               g_vi.bitrate / 1e6, hw.encoder.c_str(),
               hotkeyOk ? (L"Press " + g_cfg.hotkey + L" to clip the last " + std::to_wstring(g_cfg.buffer_seconds) + L" s!").c_str()
                        : L"Pick a save hotkey in Settings (tray icon).");
    t.detail = d;
    std::wstring s = t.detail;
    for (auto& ch : s) if (ch == L'\n') ch = L' ';
    Log("Welcome: %s - %s", Narrow(t.title).c_str(), Narrow(s).c_str());
    ShowSaveToast(t);
}

// ---- --wrap: Steam launch option  "...\Buffer.exe" --minimized --wrap %command%
// Everything after the --wrap token is the game's own command line, passed on untouched (quotes and all).
std::wstring SplitWrap(const wchar_t* cl, std::wstring& own) {
    const wchar_t* p = cl;
    bool first = true;
    while (*p) {
        while (*p == L' ' || *p == L'\t') p++;
        if (!*p) break;
        const wchar_t* start = p;
        bool q = false;
        while (*p && (q || (*p != L' ' && *p != L'\t'))) {
            if (!first && p[0] == L'\\' && p[1] == L'"') { p += 2; continue; }
            if (*p == L'"') q = !q;
            p++;
        }
        if (!first && std::wstring(start, p) == L"--wrap") {
            own.assign(cl, start);
            while (*p == L' ' || *p == L'\t') p++;
            return p;
        }
        first = false;
    }
    own = cl;
    return L"";
}

std::atomic<bool> g_gameExited{ false };
std::atomic<DWORD> g_gameExitCode{ 0 };
std::string g_wrapNote;    // logged once the log file is open

// The game starts at normal priority with our environment (Steam's SteamAppId etc.) in its own folder;
// none of our background tuning (E-cores, EcoQoS, below-normal) is applied yet, so none of it is inherited.
bool LaunchWrapped(std::wstring cmd) {
    std::wstring dir;
    {   // working folder = the game exe's folder (Steam sets it too; this keeps it right when it doesn't)
        std::wstring exe = cmd;
        if (!exe.empty() && exe[0] == L'"') { size_t e = exe.find(L'"', 1); exe = exe.substr(1, e == std::wstring::npos ? std::wstring::npos : e - 1); }
        else { size_t e = exe.find_first_of(L" \t"); if (e != std::wstring::npos) exe.resize(e); }
        size_t s = exe.find_last_of(L"\\/");
        if (s != std::wstring::npos && GetFileAttributesW(exe.c_str()) != INVALID_FILE_ATTRIBUTES) dir = exe.substr(0, s);
    }
    STARTUPINFOW si{ sizeof si };
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, NORMAL_PRIORITY_CLASS, nullptr,
                        dir.empty() ? nullptr : dir.c_str(), &si, &pi)) {
        g_wrapNote = "--wrap: could not start the game (error " + std::to_string(GetLastError()) + "): " + Narrow(cmd);
        return false;
    }
    CloseHandle(pi.hThread);
    g_game = pi.hProcess;
    g_wrapNote = "--wrap: started the game (pid " + std::to_string(pi.dwProcessId) + "): " + Narrow(cmd);
    return true;
}

// One sleeping thread: WaitForSingleObject costs nothing until the game exits, then we shut down.
void WatchGame() {
    std::thread([g = g_game] {
        WaitForSingleObject(g, INFINITE);
        DWORD code = 0;
        GetExitCodeProcess(g, &code);
        g_gameExitCode = code;
        g_gameExited = true;
        if (g_hwnd) PostMessageW(g_hwnd, WM_WRAPEXIT, code, 0);
    }).detach();
}

// Steam counts the game as running while the process it launched (us) is alive, so never leave early.
int ExitAfterGame(int code) {
    if (g_game) WaitForSingleObject(g_game, INFINITE);
    return code;
}

BOOL WINAPI ConsoleHandler(DWORD type) {
    if (g_hwnd) PostMessageW(g_hwnd, WM_CLOSE, 0, 0);
    if (type == CTRL_CLOSE_EVENT) Sleep(3000);
    return TRUE;
}

}  // namespace

void SaveShareChoice(const std::wstring& target) {   // main thread (Quick Trim)
    g_cfg.share_target = target;
    g_cfg.share_consent = true;
    if (!SaveConfig(g_cfgPath, g_cfg)) Log("WARNING: could not write %s", Narrow(g_cfgPath).c_str());
}

void RequestInstall() { if (g_hwnd) PostMessageW(g_hwnd, WM_INSTALLREQ, 0, 0); }
void RequestOpenGallery() { if (g_hwnd) PostMessageW(g_hwnd, WM_OPENGALLERY, 0, 0); }
void RequestUninstall() { if (g_hwnd) PostMessageW(g_hwnd, WM_UNINSTALLREQ, 0, 0); }

void RequestOpenClip(const std::wstring& path) {
    if (!g_hwnd || !PostMessageW(g_hwnd, WM_OPENCLIP, 0, (LPARAM)new std::wstring(path))) Log("Open clip: main window unavailable");
}

std::wstring ReplayFolder(const Config& cfg) {
    std::wstring dir;
    if (cfg.output_folder.empty()) {
        PWSTR vids = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Videos, 0, nullptr, &vids))) dir = std::wstring(vids) + L"\\Replays";
        CoTaskMemFree(vids);
    } else dir = cfg.output_folder;
    while (!dir.empty() && (dir.back() == L'\\' || dir.back() == L'/')) dir.pop_back();
    SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
    return dir;
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int) {
    g_inst = inst;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    const std::wstring wrapCmd = SplitWrap(GetCommandLineW(), g_ownArgs);
    const bool wrapped = !wrapCmd.empty();
    if (wrapped) LaunchWrapped(wrapCmd);   // first of all: the game never waits for us, and starts even if we fail
    else if (size_t p = g_ownArgs.find(L"--wrap-pid "); p != std::wstring::npos)   // relaunched on the other GPU
        g_game = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)_wtoi(g_ownArgs.c_str() + p + 11));
#ifdef RB_TEST_INSTANCE   // developer test builds only: may run next to the real app
    const wchar_t* mutexName = L"Local\\BufferDaemon_TestInstance";
#else
    const wchar_t* mutexName = L"Local\\Buffer_SingleInstance";
#endif
    g_single = CreateMutexW(nullptr, TRUE, mutexName);
    bool already = GetLastError() == ERROR_ALREADY_EXISTS;
#ifndef RB_TEST_INSTANCE
    if (!already) {   // a Buffer from before 1.0.0 (older mutex name) is still running
        if (HANDLE old = OpenMutexW(SYNCHRONIZE, FALSE, L"Local\\BufferDaemon_SingleInstance")) { CloseHandle(old); already = true; }
    }
#endif
    if (already && (HasArg(L"--gpu-switched") || HasArg(L"--relaunch"))) {
        // Relaunched by ourselves: the old process released the mutex just before starting us,
        // but give it a moment in case it is still on its way out.
        for (int i = 0; i < 50 && already; i++) {
            CloseHandle(g_single);
            Sleep(100);
            g_single = CreateMutexW(nullptr, TRUE, mutexName);
            already = GetLastError() == ERROR_ALREADY_EXISTS;
        }
    }
    g_showHubMsg = RegisterWindowMessageW(L"Buffer.ShowControlHub");
    const bool minimized = HasArg(L"--minimized") || g_game;
    if (already && (HasArg(L"--install") || HasArg(L"--uninstall"))) {
        MessageBoxW(nullptr, L"Buffer is running. Exit it from the tray menu first, then try again.", L"Buffer", MB_ICONINFORMATION);
        return 0;
    }
    if (already) {
        // Buffer is already running in the tray (e.g. started with Windows) and keeps recording there:
        // this process only stands in for the game so Steam sees it running, then leaves.
        if (g_game) return ExitAfterGame(0);
        // Already recording in the tray: bring up its Control Hub instead of a second process.
        if (HWND other = FindWindowW(kHiddenClass, nullptr)) {
            if (!minimized) {
                DWORD pid = 0;
                GetWindowThreadProcessId(other, &pid);
                AllowSetForegroundWindow(pid);
                PostMessageW(other, g_showHubMsg, 0, 0);
            }
            return 0;
        }
        if (!minimized) MessageBoxW(nullptr, L"Buffer is already running (see the tray).", L"Buffer", MB_ICONINFORMATION);
        return 0;
    }

    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring dir = exe;
    dir.resize(dir.find_last_of(L'\\'));
    // Portable: config.json + log live next to the exe. If that folder is read-only (Program Files,
    // a zip preview...), use %LOCALAPPDATA%\Buffer instead.
    if (GetFileAttributesW((dir + L"\\config.json").c_str()) == INVALID_FILE_ATTRIBUTES && !DirWritable(dir)) {
        PWSTR la = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &la))) {
            dir = std::wstring(la) + L"\\Buffer";
            SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
        }
        CoTaskMemFree(la);
    }
    g_cfgPath = dir + L"\\config.json";
    const bool firstRun = GetFileAttributesW(g_cfgPath.c_str()) == INVALID_FILE_ATTRIBUTES;
    g_fresh = firstRun || HasArg(L"--welcome");
    g_welcomeCard = g_fresh;

    std::string cfgErr;
    bool cfgOk = LoadConfig(g_cfgPath, g_cfg, cfgErr);
    bool console = g_cfg.show_console || HasArg(L"--console");
    if (console) {
        AllocConsole();
        FILE* fp = nullptr;
        freopen_s(&fp, "CONOUT$", "w", stdout);
        SetConsoleTitleW(L"Buffer");
        SetConsoleCtrlHandler(ConsoleHandler, TRUE);
    }
    InitLog(dir + L"\\buffer.log", console);
    if (!cfgOk) Log("config.json parse error (%s) - using defaults", cfgErr.c_str());
    if (!g_wrapNote.empty()) Log("%s", g_wrapNote.c_str());
    if (g_game && !wrapped) Log("--wrap: watching the game (pid %lu) after the GPU switch", GetProcessId(g_game));
    Log("Buffer starting: %dp@%d, %d kbps, %d s buffer, hotkey %s, webcam %s",
        g_cfg.output_height, g_cfg.fps, g_cfg.video_bitrate_kbps, g_cfg.buffer_seconds, Narrow(g_cfg.hotkey).c_str(),
        g_cfg.webcam_enabled ? "on" : "off");

    InitBackgroundProcess();   // E-cores, EcoQoS, below-normal priority for everything we run
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION, MFSTARTUP_LITE);
    // Command-line self-install:  Buffer.exe --install   /   Buffer.exe --uninstall [--quiet]
    if (HasArg(L"--install")) {
        std::wstring exe;
        std::string err;
        // a config written just now holds defaults: leave it behind so the installed copy auto-tunes itself
        if (!InstallToPc(firstRun ? std::wstring() : g_cfgPath, exe, err)) {
            if (!HasArg(L"--quiet")) MessageBoxW(nullptr, (L"Buffer could not be installed:\n" + FromUtf8(err)).c_str(), L"Buffer", MB_ICONWARNING);
            MFShutdown();
            return 1;
        }
        if (!RunningFromInstallDir()) g_afterExitCmd = L"\"" + exe + L"\" --relaunch" + (minimized ? L" --minimized" : L"");
    } else if (HasArg(L"--uninstall")) {
        const bool quiet = HasArg(L"--quiet");
        if (!quiet && MessageBoxW(nullptr, L"Uninstall Buffer?\n\nRemoves the Start Menu and Start with Windows shortcuts and the %LOCALAPPDATA%\\Buffer folder. Your clips are kept.",
                                  L"Uninstall Buffer", MB_OKCANCEL | MB_ICONQUESTION | MB_DEFBUTTON2) != IDOK) { MFShutdown(); return 0; }
        g_removeDir = UninstallShortcuts();
    }
    if (HasArg(L"--install") || HasArg(L"--uninstall")) {
        MFShutdown();
        if (g_single) { CloseHandle(g_single); g_single = nullptr; }
        if (!g_afterExitCmd.empty()) {
            STARTUPINFOW si{ sizeof si };
            PROCESS_INFORMATION pi{};
            if (CreateProcessW(nullptr, g_afterExitCmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) { CloseHandle(pi.hThread); CloseHandle(pi.hProcess); }
        }
        if (!g_removeDir.empty()) { CloseLog(); ScheduleFolderRemoval(g_removeDir); }
        return 0;
    }
#ifdef RB_TEST_INSTANCE   // RB_EDIT_TEST=clip.mp4: run Quick Trim's two edit paths on it headlessly, then exit
    {
        wchar_t in[MAX_PATH];
        if (GetEnvironmentVariableW(L"RB_EDIT_TEST", in, MAX_PATH)) {
            std::wstring src = in, base = src.substr(0, src.size() - 4);
            std::string e1, e2, sum;
            int64_t actual = 0;
            const bool t1 = TrimLossless(src, base + L"_trim.mp4", 4 * kHnsPerSec, 9 * kHnsPerSec, &actual, nullptr, e1);
            const bool t2 = TranscodeToFit(src, base + L"_discord.mp4", 2 * kHnsPerSec, 12 * kHnsPerSec, 1500000, nullptr, nullptr, e2, sum);
            Log("EDIT TEST: trim %s (%s, start %.2f s), discord %s (%s %s)", t1 ? "ok" : "FAILED", e1.c_str(), actual / 1e7,
                t2 ? "ok" : "FAILED", e2.c_str(), sum.c_str());
            MFShutdown();
            return 0;
        }
    }
#endif

    // First run (no config.json yet): look at this PC and pick settings for it.
    HwProfile hw;
    if (g_fresh) hw = DetectHardware();   // also for the welcome popup after a GPU-switch relaunch
    if (firstRun) {
        std::wstring summary;
        ApplyAutoTune(hw, g_cfg, &summary);
        g_cfg.webcam_enabled = false;
        Log("First run, auto-tuned: %s", Narrow(summary).c_str());
        if (!SaveConfig(g_cfgPath, g_cfg)) Log("WARNING: could not write %s", Narrow(g_cfgPath).c_str());
    }
    SetCustomIcon(g_cfg.custom_icon);
    ui::SetMono(g_cfg.theme == L"mono");

    g_outDir = ReplayFolder(g_cfg);
    Log("Replays folder: %s", Narrow(g_outDir).c_str());

    // The tray window exists before capture starts so pause notifications always have a target.
    WNDCLASSW wc{};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.lpszClassName = kHiddenClass;
    RegisterClassW(&wc);
    g_hwnd = CreateWindowExW(0, wc.lpszClassName, L"Buffer", 0, 0, 0, 0, 0, nullptr, nullptr, inst, nullptr);
    MakeIcons();
    SetAiNotify(g_hwnd, WM_AICHANGED);
    SetVideoPauseCallback(OnPauseChanged);
    SetVideoLostCallback(OnVideoLost);

    g_rb.Configure((int64_t)BufferMemorySeconds(g_cfg) * kHnsPerSec);
    g_videoUp = StartVideo(g_cfg, g_rb, g_vi);
    if (!g_videoUp && VideoNeedsOtherGpu() && RelaunchOnOtherGpu()) {
        MFShutdown();
        return ExitAfterGame(0);
    }
    if (!g_videoUp && !VideoNeedsOtherGpu() && (g_cfg.output_height != 720 || g_cfg.fps != 30)) {
        // Some encoders reject a size/rate the tuner picked: try the safest settings before giving up.
        Config safe = g_cfg;
        safe.output_height = 720; safe.fps = 30; safe.video_bitrate_kbps = 4000;
        Log("Retrying capture with safe settings: 720p30, 4 Mbps");
        g_videoUp = StartVideo(safe, g_rb, g_vi);
        if (g_videoUp) { g_cfg = safe; SaveConfig(g_cfgPath, g_cfg); }
    }
    if (!g_videoUp && g_game) {   // no popup over the game; the log says why
        Log("Capture could not start; staying out of the way until the game exits");
        MFShutdown();
        return ExitAfterGame(1);
    }
    if (!g_videoUp) {
        MessageBoxW(nullptr, VideoNeedsOtherGpu()
                        ? L"Screen capture isn't possible from the graphics card Windows gave Buffer.\n\nOpen Windows Settings > System > Display > Graphics, add Buffer.exe, set it to \"Power saving\" and start it again."
                        : L"Could not start screen capture / H.264 encoder.\nSee buffer.log next to the exe.",
                    L"Buffer", MB_ICONERROR);
        return 1;
    }
    StartAudio(g_cfg, g_rb);

    g_taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    AddTray();
    bool hotkeyOk = RegisterSaveHotkey(!g_fresh);
    if (!hotkeyOk && g_fresh) {
        // Fresh install and the default is taken (Alt+F10 is also NVIDIA ShadowPlay's): pick a free one quietly.
        for (const wchar_t* alt : { L"Ctrl+Alt+F10", L"Alt+F9", L"Ctrl+Shift+F10", L"Alt+Insert", L"Ctrl+Alt+R" }) {
            g_cfg.hotkey = alt;
            if ((hotkeyOk = RegisterSaveHotkey(false))) break;
        }
        if (hotkeyOk) { Log("Default hotkey was taken; using %s", Narrow(g_cfg.hotkey).c_str()); SaveConfig(g_cfgPath, g_cfg); UpdateTrayTip(); }
    }
    if (hotkeyOk) Log("Recording. Press %s to save a replay.", Narrow(g_cfg.hotkey).c_str());
    if (RegisterRecordHotkey(!g_fresh && !g_game) && !g_cfg.record_hotkey.empty())
        Log("Normal Recording: press %s to start/stop recording to disk", Narrow(g_cfg.record_hotkey).c_str());
    RegisterShortHotkey();
    if (!g_cfg.short_clip_hotkey.empty()) Log("Clip key 2: %s saves the last %d s", Narrow(g_cfg.short_clip_hotkey).c_str(), g_cfg.short_clip_seconds);
    if (!g_cfg.clip3_hotkey.empty()) Log("Clip key 3: %s saves the last %d s", Narrow(g_cfg.clip3_hotkey).c_str(), g_cfg.clip3_seconds);
    if (RegisterBookmarkHotkey() && !g_cfg.bookmark_hotkey.empty())
        Log("Bookmarks: press %s during a recording to mark a moment", Narrow(g_cfg.bookmark_hotkey).c_str());
    MigrateLegacyStartup();
    if (g_game) {
        WatchGame();
        if (g_gameExited) PostMessageW(g_hwnd, WM_WRAPEXIT, g_gameExitCode, 0);   // it was quicker than us
    }
    g_lastClip = NewestClip();
    if (g_cfg.enable_ipc_pipe) StartIpcPipe(OnPipeCommand);   // opt-in; nothing listens otherwise
    if (!g_cfg.on_clip_saved_cmd.empty()) Log("on_clip_saved_cmd: %s", Narrow(g_cfg.on_clip_saved_cmd).c_str());
    if (g_fresh && (minimized || g_game)) ShowWelcomeToast(hw, hotkeyOk);   // the hub's welcome card covers the rest
    if (HasArg(L"--settings")) OpenSettings();
    // manual launch: show the Control Hub (boot launches use --minimized). The very first run always shows it
    // (with the welcome card), except under Steam --wrap, where it would pop up over the game.
    else if (!minimized || (g_fresh && !g_game)) OpenHubWindow();

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (g_settings && IsDialogMessageW(g_settings, &msg)) continue;  // Tab / Enter / Esc in Settings
        TranslateMessage(&msg);                                           // (the hub handles its own keys)
        DispatchMessageW(&msg);
    }

    Log("Shutting down");
    g_pipeClosing = true;
    StopIpcPipe();
    EndRecWatch();
    if (RecordingActive() || !RecordingPath().empty()) {   // close the file properly (moov) before the encoder stops
        RecordingResult r;
        if (FinishRecording(g_rb, r)) {
            if (r.ok) Log("Recording saved on exit: %.1f s -> %s", r.seconds, Narrow(r.path).c_str());
            else Log("Recording FAILED on exit: %s", r.err.c_str());
            if (r.ok && !g_bookmarks.empty()) WriteRecordingBookmarks(r.path, g_bookmarks);
            if (r.ok && g_cfg.run_ai_on_normal_recording && !g_cfg.on_clip_saved_cmd.empty()) RunClipHook(g_cfg.on_clip_saved_cmd, r.path);
            if (r.ok && g_removeDir.empty() && (g_cfg.run_ai_on_normal_recording || g_cfg.ai_chapters_on_recording) && AiIntegrationWanted(g_cfg))
                RunAiIntegration(g_cfg, r.path, true);
        }
    }
    UnregisterAllHotkeys();
    Shell_NotifyIconW(NIM_DELETE, &g_nid);
    if (g_saveThread.joinable()) g_saveThread.join();
    if (g_pending) {   // a queued save still gets written before we go
        StartSave(g_pending->snap, g_pending->vi, g_pending->lastSeconds);
        g_pending.reset();
        if (g_saveThread.joinable()) g_saveThread.join();
    }
    ShutdownToast();
    StopAudio();
    SetVideoPauseCallback(nullptr);
    SetVideoLostCallback(nullptr);
    StopVideo();
    for (HICON i : g_icons) if (i) DestroyIcon(i);
    MFShutdown();
    if (g_single) { CloseHandle(g_single); g_single = nullptr; }
    if (!g_afterExitCmd.empty()) {   // installed: start the installed copy now that we are out of its way
        STARTUPINFOW si{ sizeof si };
        PROCESS_INFORMATION pi{};
        if (CreateProcessW(nullptr, g_afterExitCmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        } else Log("Install: could not start the installed copy (%lu)", GetLastError());
    }
    if (!g_removeDir.empty()) { Log("Uninstall: removing %s after exit", Narrow(g_removeDir).c_str()); CloseLog(); ScheduleFolderRemoval(g_removeDir); }
    if (g_game && !g_gameExited) {   // exited early (tray Exit, GPU-switch relaunch): Steam still sees the game running
        Log("Waiting for the wrapped game to exit");
        return ExitAfterGame(0);
    }
    Log("Bye");
    return 0;
}
