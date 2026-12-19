// Buffer - headless GPU replay buffer daemon for Windows (internal class name: ReplayBuffer).
constexpr wchar_t kBufferVersion[] = L"1.0.1";
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <wrl/client.h>
#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;

// ---------------------------------------------------------------- config
struct Config {
    int output_height = 720;          // 0 = native desktop resolution
    int fps = 60;
    int video_bitrate_kbps = 6000;
    int buffer_seconds = 120;           // Clip key 1: seconds it saves (a full Geometry Dash run in one clip)
    std::wstring hotkey = L"Alt+F10";   // Clip key 1
    int monitor = -1;                 // -1 = primary monitor, else index across all adapters' outputs
    bool capture_system_audio = true;
    bool capture_microphone = true;
    double system_volume = 1.0;
    double mic_volume = 1.0;
    int audio_bitrate_kbps = 160;     // 96, 128, 160 or 192
    std::wstring output_folder;       // empty = %USERPROFILE%\Videos\Replays
    bool beep = false;                // optional sound; the tray icon flash is the default save signal
    bool open_after_save = true;      // open the finished clip in the default media player
    bool show_console = false;
    bool webcam_enabled = false;
    std::wstring webcam_corner = L"bottom-right";  // top-left | top-right | bottom-left | bottom-right
    double webcam_scale = 0.22;                     // overlay width as a fraction of video width
    int webcam_border_width = 2;                    // accent-coloured border in output pixels (0 = none)
    bool webcam_rounded = true;                     // rounded corners on the webcam overlay
    std::wstring accent_color = L"#38BDF8";         // UI accent (Quasar Cyan): TON 618 logo disk, webcam border, popup, tray flash
    bool dark_mode = true;                          // Settings window theme (false = light); kept in step with `theme`
    std::wstring theme = L"dark";                   // "dark", "light" or "mono" (Singularity Mono: silver on pure black)
    bool only_record_games = false;                 // pause capture unless a fullscreen/borderless app is in front
    bool save_overlay = true;                       // TON 618 save popup in the top-right corner
    std::wstring custom_icon;                       // .png/.ico for tray, windows and toast (empty = built-in icon)
    // Opt-in automation (both off by default; nothing runs or listens unless set):
    std::wstring on_clip_saved_cmd;                 // run after each save; {clip_path} -> "C:\...\clip.mp4" (quoted)
    bool enable_ipc_pipe = false;                   // \\.\pipe\Buffer: CLIP_NOW, PAUSE, RESUME, STATUS, RECORD_START, RECORD_STOP
    // Normal Recording (full sessions straight to disk, alongside the replay buffer):
    std::wstring record_hotkey = L"Alt+F9";         // starts/stops a recording ("" = no hotkey)
    bool run_ai_on_normal_recording = false;        // also run on_clip_saved_cmd for finished recordings
    // Clip keys 2 and 3: more hotkeys that save the newest N seconds of the same buffer. RAM holds the longest
    // of the three clip lengths (BufferMemorySeconds), so a shorter key costs nothing extra.
    int short_clip_seconds = 30;                    // Clip key 2
    std::wstring short_clip_hotkey = L"Alt+F11";
    int clip3_seconds = 60;                         // Clip key 3
    std::wstring clip3_hotkey = L"Alt+F12";
    // Multi-track audio: track 1 = game + mic mix (what players and Discord play), 2 = game only, 3 = mic only
    bool separate_audio_tracks = false;
    // AI Integration (optional, off by default: with it off Buffer never touches the network). After each save
    // Buffer runs ai_worker.py (next to the exe) with these settings in the child's environment block.
    bool ai_enabled = false;
    std::wstring ai_provider = L"openrouter";       // "openrouter" | "gemini" | "ollama" (local, no key)
    std::wstring ai_preset = L"general";            // "general" | "youtube" | "geometry_dash" | "bug_report" | "custom"
    std::wstring ai_custom_prompt;                  // used when ai_preset is "custom"
    std::wstring ai_model;                          // empty = the provider's default model
    std::wstring ai_key_dpapi;                      // API key, encrypted with Windows DPAPI for this user (base64)
    bool ai_generate_upload_pack = true;            // {clip}_youtube.txt: 3 titles, description + hashtags, tags
    bool ai_chapters_on_recording = false;          // {recording}_chapters.txt for Normal Recordings
    // Share Full Quality (Link): nothing is ever uploaded unless you press the button (and agreed once)
    std::wstring share_target = L"litterbox";       // "litterbox" (72 h, 1 GB) | "catbox" (long-term, 200 MB) | "webhook"
    bool share_consent = false;                     // the first-time explanation was accepted
    std::wstring share_webhook_dpapi;               // your Discord webhook URL, DPAPI-encrypted
    // Audio devices ("" = the Windows default; a missing device falls back to the default until it returns)
    std::wstring mic_device, output_device;
    bool mono_mic = true;                           // put a one-sided / mono interface mic in both ears
    // Recording QoL
    std::wstring bookmark_hotkey = L"Alt+F8";       // marks a moment in the current Normal Recording
    bool stop_recording_on_game_exit = true;        // finish a Normal Recording when the app it started on exits
    bool organize_by_game = false;                  // Videos\Replays\<GameName>\...
};
uint32_t AccentRGB(const Config& c);                // 0xRRGGBB parsed from accent_color
inline COLORREF AccentColorRef(const Config& c) { uint32_t v = AccentRGB(c); return RGB((v >> 16) & 255, (v >> 8) & 255, v & 255); }
// Loads config; writes a default file if missing. Returns false on parse error (defaults kept).
bool LoadConfig(const std::wstring& path, Config& cfg, std::string& err);
bool SaveConfig(const std::wstring& path, const Config& cfg);
int CornerIndex(const std::wstring& corner);        // 0 TL, 1 TR, 2 BL, 3 BR
// Seconds the RAM buffer keeps: the longest of the three clip keys.
inline int BufferMemorySeconds(const Config& c) {
    int s = c.buffer_seconds;
    if (c.short_clip_seconds > s) s = c.short_clip_seconds;
    if (c.clip3_seconds > s) s = c.clip3_seconds;
    return s;
}
extern const wchar_t* const kCornerNames[4];

// Hotkeys: "Ctrl+Alt+F10" <-> MOD_* flags + virtual key.
bool ParseHotkey(const std::wstring& spec, UINT& mods, UINT& vk);
std::wstring HotkeyToString(UINT mods, UINT vk);    // empty if vk unsupported

// ---------------------------------------------------------------- util
// E-core preference, EcoQoS and below-normal priority (util.cpp). Init once at startup (after the log);
// every worker thread calls MakeBackgroundThread first thing.
void InitBackgroundProcess();
void MakeBackgroundThread(const wchar_t* name);
void CpuTopology(int& logical, int& pThreads, int& eThreads);   // eThreads = 0 on non-hybrid CPUs

// Clips in the Replays folder and its game subfolders (one level), newest first (util.cpp).
struct ClipFile { std::wstring path; FILETIME time{}; uint64_t size = 0; };
std::vector<ClipFile> ListClips(const std::wstring& dir, size_t max = 0);
double Mp4Duration(const std::wstring& path);         // seconds from the mvhd box (0 if unreadable)
void PlayChime(bool soft = false);                  // short TON 618 chime (winmm, async); soft = bookmark tick
// The app in front, as a folder-safe name ("GeometryDash"), or "" for the desktop, Explorer, Buffer itself.
// pid receives its process id (0 if none).
std::wstring ForegroundAppName(DWORD* pid = nullptr);
// Clip sidecar: <clip>.json next to the .mp4 (written by Buffer for bookmarks and by ai_worker.py).
struct ClipMarkers { double highlight = -1; std::vector<double> bookmarks; };
bool ReadClipMarkers(const std::wstring& clip, ClipMarkers& m);
bool WriteRecordingBookmarks(const std::wstring& clip, const std::vector<double>& secs);

// ---------------------------------------------------------------- hardware auto-tune (autotune.cpp)
struct HwProfile {
    struct Gpu { std::wstring name; UINT vendor = 0; uint64_t vramMB = 0; LUID luid{}; bool drivesPrimary = false; };
    std::vector<Gpu> gpus;
    int best = -1;              // most dedicated VRAM (the gaming GPU)
    int capture = -1;           // drives the primary monitor: duplication + encoding happen here
    bool hwEncoder = false;
    std::wstring encoder;       // "NVENC", "AMD AMF", "Quick Sync" or "software H.264"
    int ramGB = 0, logical = 0, pThreads = 0, eThreads = 0;
    int monW = 0, monH = 0, monHz = 0;
    std::wstring aspect;        // "16:9", "16:10", "21:9", ...
    std::wstring BestGpuName() const;
};
HwProfile DetectHardware();     // needs COM + MFStartup on the calling thread
// Tiered preset: gaming (>=4 GB VRAM, >=16 GB RAM) 1080p60 10 Mbps 120 s; thin/integrated (<=2 GB) 720p60
// 4.5 Mbps 120 s; otherwise 900p60 7 Mbps 90 s. Sets output_height, fps, bitrate, buffer and monitor.
void ApplyAutoTune(const HwProfile& p, Config& c, std::wstring* summary = nullptr);
void InitLog(const std::wstring& path, bool console);
void CloseLog();                                            // last thing before exit (uninstall deletes the folder)
void Log(const char* fmt, ...);
std::string Narrow(const std::wstring& w);
int64_t NowHns();                     // 100 ns ticks since process start (QPC)

constexpr int64_t kHnsPerSec = 10000000;

// ---------------------------------------------------------------- packets / buffer
struct Packet {
    std::vector<uint8_t> data;        // video: AVCC (4-byte length-prefixed NALs); audio: raw AAC frame
    int64_t pts = 0;                  // 100 ns, NowHns() timeline
    bool key = false;
    uint8_t track = 0;                // audio: 0 = mix, 1 = game only, 2 = mic only (separate_audio_tracks)
};
constexpr int kAudioTracks = 3;
using PacketPtr = std::shared_ptr<const Packet>;

struct VideoInfo { int width = 0, height = 0, fps = 0, bitrate = 0; };

// Receives every encoded packet the buffer accepts (Normal Recording). Called with the buffer's lock
// held, from the encoder threads: implementations only queue the pointer.
struct PacketTap {
    virtual ~PacketTap() = default;
    virtual void OnPacket(const PacketPtr& p, bool video) = 0;
    virtual void OnParamSets(const std::vector<uint8_t>& sps, const std::vector<uint8_t>& pps) = 0;
};

class ReplayBuffer {
public:
    struct Snapshot {
        std::vector<PacketPtr> video, audio;
        std::vector<uint8_t> sps, pps;
    };
    void Configure(int64_t windowHns) { window_ = windowHns; }
    void PushVideo(std::shared_ptr<Packet> p);
    void PushAudio(std::shared_ptr<Packet> p);
    // Idle pauses: packets inside [begin, end) are dropped and later packets are shifted back,
    // so a saved clip plays straight through without the paused stretch.
    void BeginGap(int64_t t);
    void EndGap(int64_t t);
    void SetParamSets(const std::vector<uint8_t>& sps, const std::vector<uint8_t>& pps);
    Snapshot Take();
    void Clear();
    size_t BytesUsed();
    double SecondsBuffered();         // span of video currently held
    void SetTap(std::shared_ptr<PacketTap> tap, bool fromLastKeyframe = false);
    void ParamSets(std::vector<uint8_t>& sps, std::vector<uint8_t>& pps);
private:
    std::shared_ptr<PacketTap> tap_;
    void TrimLocked();
    bool AdjustLocked(int64_t& pts);
    struct Gap { int64_t start, end; };
    std::vector<Gap> gaps_;
    int64_t baseShift_ = 0, gapStart_ = 0;
    bool inGap_ = false;
    std::mutex m_;
    std::deque<PacketPtr> v_, a_;
    std::vector<uint8_t> sps_, pps_;
    int64_t window_ = 45 * kHnsPerSec;
};

bool WriteMp4(const std::wstring& path, const ReplayBuffer::Snapshot& s, const VideoInfo& vi,
              int audioKbps, std::string& err, double* seconds, int lastSeconds = 0);   // 0 = all of it
// After a Media Foundation stream copy: only the first audio track stays enabled (the mix); the
// game-only / mic-only tracks stay in the file for editors but players don't play them on top.
void MarkExtraAudioTracks(const std::wstring& path);

// Normal Recording (mp4.cpp): streams the buffer's own encoded packets into an MP4 on disk.
struct RecordingResult { bool ok = false; std::wstring path; double seconds = 0; uint64_t bytes = 0; std::string err; };
bool StartRecording(ReplayBuffer& rb, const std::wstring& path, const VideoInfo& vi, int audioKbps,
                    void (*onFinished)(), std::string& err);   // onFinished: writer thread, file complete
void StopRecording(ReplayBuffer& rb);                         // async; onFinished fires when the file is closed
bool FinishRecording(ReplayBuffer& rb, RecordingResult& r);   // stops if needed, waits, returns the result
bool RecordingActive();
double RecordingSeconds();
std::wstring RecordingPath();

// ---------------------------------------------------------------- pipelines
bool StartVideo(const Config& cfg, ReplayBuffer& rb, VideoInfo& info);
void StopVideo();
void SetVideoOptions(const Config& cfg);                  // live: webcam, border, accent, only_record_games
void SetVideoPauseCallback(void (*cb)(bool paused));       // called from the capture thread
// Opt-in named pipe (ipc.cpp). The handler runs on the pipe thread and returns the reply line.
bool StartIpcPipe(std::string (*handler)(const std::string& command));
void StopIpcPipe();
bool IpcPipeRunning();
void SetVideoUserPaused(bool paused);                      // Pause/Resume button: same zero-cost idle as smart idle
bool VideoUserPaused();
void SetVideoLostCallback(void (*cb)());                   // capture thread: pipeline died (GPU reset/switch, encoder hang)
bool VideoNeedsOtherGpu();                                 // last StartVideo failed: this process is on the wrong GPU (hybrid laptop)
std::wstring VideoEncoderTag();                            // "INTEL QSV", "NVENC", "AMD AMF", "CPU H.264" (last started encoder)

// Control Hub (hub.cpp): opened on manual launch / tray click; destroyed completely on close.
struct HubStatus {
    Config cfg;
    bool videoUp = false, paused = false, userPaused = false;   // paused = capture idle (by you or smart idle)
    bool recording = false;                                // Normal Recording to disk
    double recordSeconds = 0;
    double buffered = 0;                                   // seconds in the buffer
    VideoInfo vi;
    std::wstring encoder;
    bool welcome = false;                                  // first run: show the welcome card
    bool offerInstall = false;                             // running from Downloads/Temp/read-only and not installed
};
struct HubHooks {
    void (*status)(HubStatus&) = nullptr;                  // polled 4x/s while the hub is open
    void (*clipNow)() = nullptr;
    void (*clipShort)() = nullptr;                         // Clip 2 (the short-clip hotkey path)
    void (*clip3)() = nullptr;                             // Clip 3
    void (*gallery)() = nullptr;                           // open the Clip Gallery
    void (*discordClip)(const std::wstring&) = nullptr;    // Quick Trim, then Copy for Discord right away
    void (*shareClip)(const std::wstring&) = nullptr;      // Quick Trim, then Share Full Quality (Link)
    void (*togglePause)() = nullptr;
    void (*toggleRecord)() = nullptr;
    void (*settings)() = nullptr;
    void (*openClip)(const std::wstring&) = nullptr;
    void (*openFolder)() = nullptr;
    void (*install)() = nullptr;                           // "Install to Windows" banner
    void (*dismissWelcome)() = nullptr;
    void (*closed)() = nullptr;
};
HWND OpenHub(HINSTANCE inst, const HubHooks& hooks);
void RefreshHub(HWND hub);                                 // state changed elsewhere (tray pause): redraw now
bool StartupEnabled();                                     // shell:startup\Buffer.lnk exists
void MigrateLegacyStartup();                               // old ReplayBuffer.lnk -> Buffer.lnk
bool SetStartup(bool on);                               // creates/removes it (Buffer.exe --minimized)
bool MakeShortcut(const std::wstring& link, const std::wstring& target, const std::wstring& args, const std::wstring& desc);

// Self-install (install.cpp): per-user, no admin. %LOCALAPPDATA%\Buffer + a Start Menu shortcut.
std::wstring OwnExePath();
std::wstring InstallDir();                                  // %LOCALAPPDATA%\Buffer
bool RunningFromInstallDir();
bool InstalledCopyExists();
bool ShouldOfferInstall();                                  // in Downloads / Temp / a read-only folder, not the installed copy
// Copies Buffer.exe (+ ai_worker.py, LICENSE, the current config.json if the install has none), creates the
// Start Menu shortcut and Videos\Replays, repoints an existing Startup shortcut. installedExe = the new exe.
bool InstallToPc(const std::wstring& cfgPath, std::wstring& installedExe, std::string& err);
// Removes the Start Menu + Startup shortcuts and this exe's GPU preference; returns the folder to delete
// once Buffer has exited (ScheduleFolderRemoval). Clips in Videos\Replays are never touched.
std::wstring UninstallShortcuts();
bool ScheduleFolderRemoval(const std::wstring& dir);       // only %LOCALAPPDATA%\Buffer; runs after we exit

// AI Integration (ai.cpp). Buffer itself never talks to an AI provider: ai_worker.py does, and only when
// ai_enabled is on. The key travels in the child's environment block, never on a command line.
std::wstring ProtectSecret(const std::wstring& plain);      // DPAPI (this Windows user) -> base64
std::wstring UnprotectSecret(const std::wstring& b64);
std::wstring AiWorkerPath();                                // ai_worker.py next to Buffer.exe ("" if missing)
bool AiIntegrationWanted(const Config& cfg);                // enabled, and on_clip_saved_cmd doesn't already run the worker
// Below-normal priority. recording = a Normal Recording (chapters when enabled); manual = started from the
// gallery. Every run is a job that the gallery, Quick Trim and the popup follow live (any thread).
void RunAiIntegration(const Config& cfg, const std::wstring& clip, bool recording = false, bool manual = false);
enum class AiStage { Starting, Frames, Asking, Writing, Renaming, Done, Failed, Cancelled };
struct AiJob {
    int id = 0;
    std::wstring clip, origin;                 // the file now, and when the job started (the AI renames it)
    std::wstring provider, model, note, title, error;   // note = the current step in words
    AiStage stage = AiStage::Starting;
    float percent = 0;
    ULONGLONG started = 0, stageAt = 0, ended = 0;      // GetTickCount64
    bool recording = false, manual = false, seen = false;
    bool Running() const { return stage < AiStage::Done; }
};
std::vector<AiJob> AiJobs();                                // this session's, newest first
bool AiJobFor(const std::wstring& clip, AiJob& job);        // the newest job for that clip
bool AiJobById(int id, AiJob& job);
int AiRunningCount();
bool CancelAiJob(int id);                                   // only until the answer is being written
void MarkAiJobSeen(int id);
float AiJobProgress(const AiJob& j);                        // 0..1, eases along while waiting for the provider
std::wstring AiCurrentPath(const std::wstring& clip);       // follows renames made this session
std::wstring AiProviderName(const std::wstring& provider);
void SetAiNotify(HWND w, UINT msg);                         // posted on every change: wParam = job id, lParam = 1 when it ended
struct AiInfo {                                             // what ai_worker.py saved in <clip>.json
    std::wstring game, level, event, summary, model, provider;
    std::vector<std::wstring> titles, tags;
    double highlight = -1, seconds = -1, cost = -1;
    int tokens = 0;
};
bool ReadAiInfo(const std::wstring& clip, AiInfo& info);
struct AiTestResult {
    bool worker = false, python = false, ffmpeg = false, provider = false;
    std::wstring pythonInfo, ffmpegInfo, providerInfo;
};
// Blocking (run it off the UI thread): finds Python 3 and ffmpeg, then asks the worker to check the provider.
AiTestResult TestAiSetup(const Config& cfg, const std::wstring& keyPlain);
bool LaunchDependencyInstaller(bool python, bool ffmpeg);   // a visible PowerShell window running winget
void RequestInstall();                                      // main.cpp: install, then relaunch from %LOCALAPPDATA%\Buffer
void RequestUninstall();                                    // main.cpp: confirm, remove, exit
// Share Full Quality (Link) (share.cpp): the only code in Buffer.exe that opens a network connection, and only
// when you press the button. Uploads on its own thread; posts msg to notify: wParam 0 = progress (lParam
// = percent), wParam 1 = done (lParam = ShareResult*, the receiver deletes it).
struct ShareResult { bool ok = false; std::wstring url, error, target; bool fellBack = false; };
bool StartShareUpload(const std::wstring& file, const std::wstring& target, const std::wstring& webhookUrl,
                      HWND notify, UINT msg, std::shared_ptr<std::atomic<bool>> cancel);
std::wstring ShareTargetLabel(const std::wstring& target);
// Quick Trim asks main.cpp to remember the sharing choice (main thread).
void SaveShareChoice(const std::wstring& target);

// Audio endpoints for Settings (id + friendly name), active ones only.
struct AudioDevice { std::wstring id, name; };
std::vector<AudioDevice> ListAudioDevices(bool capture);
bool StartAudio(const Config& cfg, ReplayBuffer& rb);
void StopAudio();
void SetAudioGains(double system, double mic);            // live
void SetAudioPaused(bool paused);                          // skip mixing/encoding while idle

// Webcam capture (webcam.cpp)
struct ID3D11Device;
struct ID3D11Texture2D;
struct Webcam;
Webcam* WebcamStart(ID3D11Device* dev, int targetW, bool yuy2Ok);
void WebcamStop(Webcam* c);
// fmt = DXGI_FORMAT of the texture (NV12, YUY2 or B8G8R8A8).
bool WebcamCurrent(Webcam* c, ComPtr<ID3D11Texture2D>& tex, UINT& w, UINT& h, UINT& fmt, uint64_t& gen);
// Settings preview: while wanted, the running camera also keeps a small BGRA thumbnail (<= 10 fps, ~200 px wide).
// Returns false if no frame arrived in the last second (camera off, busy or not started).
void WebcamPreviewWanted(bool on);
bool WebcamPreviewFrame(std::vector<uint32_t>& bgra, int& w, int& h);

// Clip Gallery (gallery.cpp): every clip, newest first, as thumbnail cards with filters and per-clip actions.
// Thumbnails come from Windows (the shell's thumbnail cache), fetched lazily; destroyed completely on close.
struct GalleryHooks {
    void (*look)(Config&) = nullptr;                       // the current config, with a Settings theme preview applied
    void (*openClip)(const std::wstring&) = nullptr;       // Quick Trim
    void (*discordClip)(const std::wstring&) = nullptr;    // Quick Trim, then Copy for Discord (<=20 MB)
    void (*shareClip)(const std::wstring&) = nullptr;      // Quick Trim, then Share Full Quality (Link) (asks first)
    void (*runAi)(const std::wstring&, bool recording) = nullptr;
    void (*aiSettings)() = nullptr;
    void (*closed)() = nullptr;
};
HWND OpenGallery(HINSTANCE inst, const GalleryHooks& hooks);
void RefreshGallery(HWND gallery);                         // look or clips changed
void RequestOpenGallery();                                 // main.cpp, any thread: opens (or raises) the gallery
// Settings window (settings.cpp). Modeless; destroyed completely on close.
// onLook: the theme / accent being previewed (live while you click; the saved look again on Cancel).
HWND OpenSettingsWindow(HINSTANCE inst, const Config& current,
                        void (*onSave)(const Config&), void (*onClosed)(), void (*onLook)(const Config&) = nullptr);
std::wstring ReplayFolder(const Config& cfg);              // main.cpp; created if missing

// Tray icon (tray.cpp): drawn at runtime in the accent colour.
HICON MakeTrayIcon(COLORREF accent, int state, int size);  // state: 0 recording, 1 flash (saved), 2 paused, 3 failed
HICON LoadAppIcon(int size);                               // custom icon if set, else the built-in one (resource 1)
HICON LoadAppIconFrom(const std::wstring& path, int size, COLORREF tint = CLR_INVALID);  // explicit path; tint = logo colour (default: SetIconTint)
void SetIconTint(COLORREF accent);                         // theme colour of the built-in TON 618 logo
void SetCustomIcon(const std::wstring& path);               // process-wide custom icon ("" = built-in)
std::wstring CustomIcon();
bool IsReadableImage(const std::wstring& path);             // .png / .ico / any WIC-readable image
// Square straight-alpha BGRA pixels of the brand image (custom icon, else the TON 618 logo; phase turns its
// accretion disk, tint overrides the theme colour).
bool LoadBrandPixels(const std::wstring& path, int size, std::vector<uint32_t>& bgra, float phase = 0.0f, COLORREF tint = CLR_INVALID);
HICON MakeDimIcon(HICON base);                             // greyed, half-transparent copy (paused)

// Save toast (toast.cpp): click-through popup with the TON 618 emblem; own thread, gone after ~2.5 s.
struct ToastInfo {
    bool ok = true;
    int seconds = 45;           // "Last N seconds clipped!"
    std::wstring detail;        // file name and size, or the error
    std::wstring openPath;      // opened in the default player when the toast finishes (empty = don't)
    COLORREF accent = RGB(0, 255, 0);
    std::wstring title;         // replaces "Last N seconds clipped!" (welcome toast); detail then wraps to 2 lines
    double duration = 2.5;      // seconds on screen
};
void ShowSaveToast(const ToastInfo& t);
void ShutdownToast();

// Clip editing (remux.cpp). Times are 100 ns from the start of the clip.
// Lossless: compressed samples copied as-is; the cut starts on the keyframe at/before `start`.
bool TrimLossless(const std::wstring& in, const std::wstring& out, int64_t start, int64_t end,
                  int64_t* actualStart, std::atomic<bool>* cancel, std::string& err);
// Hardware re-encode of [start, end) sized to stay under targetBytes (lowers resolution/fps if needed).
bool TranscodeToFit(const std::wstring& in, const std::wstring& out, int64_t start, int64_t end, uint64_t targetBytes,
                    std::function<void(float)> progress, std::atomic<bool>* cancel, std::string& err, std::string& summary);

// Quick Trim window (trim.cpp). One at a time; destroyed completely on close.
enum class TrimAction { None, CopyForDiscord, ShareLink };   // started as soon as the clip has loaded
HWND OpenTrimWindow(HINSTANCE inst, const Config& cfg, const std::wstring& clip, void (*onClosed)(), TrimAction action = TrimAction::None);
void TrimAiChanged(HWND trim, const AiJob& job);             // shows the job's progress and follows its rename
void ShowSettingsPage(HWND settings, int page);
// Thread-safe: asks the main thread to open a clip in the Quick Trim window (main.cpp).
void RequestOpenClip(const std::wstring& path);
