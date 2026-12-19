<p align="center"><img src="assets/ton618.png" width="160" alt="Buffer logo: the TON 618 black hole"></p>

# Buffer

**A replay buffer for Windows in one < 1 MB file.** Buffer keeps a **Background Recording** of the last few
minutes in memory; press a hotkey and the last two minutes of your game, with sound, are saved as an MP4. No separate installer, no admin rights, no account, no overlay, no web UI, no extra
DLLs: one statically linked C++ exe that uses the hardware H.264 encoder you already have (NVENC, AMD AMF or Intel
Quick Sync). It runs portable, or installs itself for your Windows user with one click.

Clipping apps like Medal or the NVIDIA App (ShadowPlay) are full desktop suites, with several background
processes, web-based interfaces, overlays and accounts. Buffer does only the recording part and stays out of
the game's way.

| | Buffer |
|---|---|
| Download | one `Buffer.exe`, about 0.96 MB, no runtimes. Run it from anywhere, or click **Install** (Start Menu, no admin) |
| Encoding | GPU only (NVENC / AMF / Quick Sync), once, even while clipping and recording at the same time |
| Memory | the replay itself is bitrate × length (6 Mbps × 120 s ≈ 90 MB). The whole process measured 172 MB idle and 192 MB capturing with a 30 s buffer on Intel UHD graphics; most of that is the GPU driver and encoder |
| CPU | below-normal priority, EcoQoS, E-cores only on hybrid CPUs. Measured on an i7-1255U: about 1 % of one core while waiting for a game (`only_record_games`), 36 % of one core while capturing 720p60 |
| UI | nothing running until you open it: the Control Hub, Settings, the Clip Gallery and Quick Trim are created on demand and fully released when closed |
| Clips | Three independent clip keys (Clip 1 / 2 / 3), each with its own editable length (Settings > General & Hotkeys, 5–600 s): **Alt+F10** saves the last 120 s, **Alt+F11** the last 30 s, **Alt+F12** the last 60 s, all from the same Background Recording. **Alt+F9** (**Record**) starts/stops a full recording straight to disk |
| Discord | **Copy for Discord (<=20 MB)** in Quick Trim, fully offline: lossless when the clip fits, otherwise a GPU re-encode that lands under 20 MB. Then Ctrl+V. Or **Share Full Quality (Link)**: an upload you start yourself, and a direct `.mp4` link Discord plays inline |
| Audio | game + mic mixed, or **separate tracks** (mix, game, mic) for video editors. **Mono mic** (on by default) puts a one-sided USB/XLR mic in both ears; pick a specific mic or output device, or follow the Windows default |
| Bookmarks | **Alt+F8** during a recording marks the moment (soft chime); Quick Trim shows the marks on the timeline |
| Steam | `--wrap %command%` starts Buffer with the game and closes it when the game exits |
| AI Integration | optional, off by default: names each clip (`EldenRing_Stormveil_BossKill_….mp4`), marks its highlight, writes YouTube titles/tags, bug-report notes or recording chapters, with OpenRouter, Google Gemini (Free Tier) or Ollama on your own PC. Set up in Settings, no config files or terminal |
| Privacy | 100 % offline by default. `Buffer.exe` opens a network connection only when you press **Share Full Quality (Link)**; the optional AI Integration (`ai_worker.py`) talks only to the provider you pick, and only after you turn it on |
| Automation | opt-in: run a command after each clip, and a local named pipe (`CLIP_NOW`, `RECORD_START`, …) |

### Quick start

1. **Download** `Buffer-Share.zip` from the Releases page, extract it, and run `Buffer.exe`.
   * **Windows SmartScreen**: Buffer is a free indie app and the exe isn't code-signed (a certificate costs
     hundreds a year), so Windows may say *"Windows protected your PC"*. Click **More info → Run anyway**. You can
     compare the file's SHA-256 with `SHA256SUMS.txt` on the release first:
     `Get-FileHash .\Buffer.exe` in PowerShell, or `certutil -hashfile Buffer.exe SHA256`.
2. **It sets itself up**: it looks at your PC and picks the encoder, resolution, frame rate and bitrate. The
   Control Hub opens with a welcome card showing what it picked and your hotkeys. It is already recording.
3. **Install (optional, one click)**: when you run it from Downloads, the Desktop or a temp folder, the hub
   shows **Install to Windows**. That copies Buffer to `%LOCALAPPDATA%\Buffer`, adds a Start Menu entry and
   restarts it from there. No admin rights, no registry clutter. Or keep it portable: it works from any folder.
4. **Play.** **Alt+F10** saves the last 2 minutes, **Alt+F11** the last 30 s, **Alt+F12** the last minute, and
   **Alt+F9** starts or stops a full recording. Files go to `Videos\Replays`. Close the hub: Buffer keeps running in the tray.
5. Optional, per Steam game: **Properties > General > Launch Options**:
   `"%LOCALAPPDATA%\Buffer\Buffer.exe" --minimized --wrap %command%` (or the path of your portable copy).
6. Optional, **AI clip names, highlights and upload notes**: Settings > **AI Integration (optional)**: switch it
   on, pick a provider and a preset, paste a key (none for Ollama), press **Test Setup**. If Python or FFmpeg is
   missing, the **Install Python & FFmpeg** button installs them with winget. Details: **AI Integration** below.

Everything else is in Settings or in `config.json` (see below).

### How it works

```
DXGI Desktop Duplication ──GPU copy──▶ D3D11 VideoProcessor stream 0 ─┐ one blit: scale,
Webcam (MF async reader, NV12) ──▶ small GPU texture ──▶ stream 1 ───┴ overlay, RGB→NV12
        ──DXGI surface──▶ hardware H.264 MFT (NVENC / AMF / Quick Sync) ──▶ RAM ring buffer
WASAPI loopback ─┐
WASAPI mic ──────┴▶ 48 kHz mixer ──▶ MF AAC-LC encoder ──────▶ RAM ring buffer
Alt+F10 ──▶ snapshot (pointer copy) ──▶ background thread muxes MP4 ──▶ Videos\Replays
Alt+F11 / Alt+F12 ──▶ the same snapshot, cut at the keyframe before the last 30 s / 60 s ──▶ Videos\Replays
Alt+F9  ──▶ the same encoded packets (pointers) ──▶ low-priority writer thread ──▶ Videos\Replays\Rec_*.mp4
```

## Use

* Run `Buffer.exe`. It is one standalone file (static runtime, no DLLs), for Windows 10/11, with an embedded
  manifest (`asInvoker`, Per-Monitor V2 DPI awareness), so the hub, keycaps and the Quick Trim timeline stay sharp at
  125 %/150 % scaling and when you drag a window between monitors.
* **Control Hub** (the mini pad, "TON 618 Event-Horizon" UI): a manual launch opens a centred 500-wide borderless
  window drawn with Direct2D/DirectWrite: a pitch-black `#07080C` base, dark-matter `#10121A` cards with 1 px
  `#1F2433` edges, Windows 11 rounded corners, custom minimise/close pills, Segoe UI Variable with Cascadia Mono
  tabular figures, and in the top-right corner an ultra-faint (≤ 7.5 % alpha) spacetime grid dipping into a gravity
  well with a very low-alpha TON 618 blue glow along the header and bottom edge (dark-ink grid on Light, neutral
  glow on Mono). Settings carries the same grid in its sidebar and the glow along its top edges. It follows Dark,
  Light and Mono. Drag it by the header (Aero Snap moves it; it has a fixed size). It shows:
  * the TON 618 logo, **Buffer v1.0.0** (a **● REC 12:34** badge while recording), and the encoder line
    (`Intel Quick Sync · 720p60 · 6.0 Mbps`, plus `3 audio tracks` when on);
  * the status card: the **● Background Recording ❚❚** badge (slow breathing halo while capturing; click to **pause**,
    click **● Background Recording Paused ▶** to resume; also Waiting for game and Capture error), `buffered / window` time and a buffer meter;
  * the primary **● Record** button with its hotkey keycaps (`Alt` `F9`; a red **Stop recording 12:34** while recording);
  * three **Clip 1 / Clip 2 / Clip 3** pills, each with its length (`2m`, `30s`, `1m`) and hotkey keycaps
    (or "no hotkey"), so the keys are always visible;
  * a **Clip Gallery** row (`3 clips · newest today 14:02`) that opens the Gallery;
  * a **Start with Windows** switch (a `--minimized` shortcut in `shell:startup`), **Settings** and **Hide to tray** (Esc).
    Tab moves the keyboard focus, Enter or Space activates it.

  Opening the pad plays a short entrance (about 0.4 s): the logo's accretion disk turns once while the blocks fade
  in and rise a few pixels, top to bottom. It is drawn inside the same opaque window, the pad responds to clicks
  from the first frame, and it is skipped when Windows' animation effects are turned off.
  Hover, press and toggle transitions ease out (cubic, 150–200 ms) on a timer that exists only while something is
  moving; the halo runs at about 20 fps only while the hub is open, visible and recording. Everything except the
  pill, including the grid, is cached in one bitmap that is redrawn only when the window or its contents change,
  so idle frames cost nothing and halo frames are a single blit plus a few shapes (no blur effects). Hide and X
  destroy the window and every Direct2D/DirectWrite object. Recording never stops. Launching `Buffer.exe` again
  while it runs (a named mutex, `Local\Buffer_SingleInstance`), or clicking the tray icon, brings the running hub to
  the front and the new copy exits: never two copies fighting over the hotkeys. `--minimized`
  never shows it. A tray icon appears; recording starts immediately.
* **Themes**: **Dark** (default, the full-colour TON 618 palette), **Singularity Mono** (pure black, neutral greys and
  a silver `#E2E8F0` accretion glow, applied to the hub, popup, Quick Trim and Settings) and **Light** (Settings, the
  hub, the Clip Gallery and the tray menu; Quick Trim and the popup stay dark). A theme or accent change cross-fades
  in about 180 ms in Settings, the hub and the Gallery, live while you pick and again on Save.
* **First run** (no `config.json` yet): the app looks at the PC and configures itself:
  * GPUs and their dedicated VRAM (DXGI), system RAM, CPU topology (P/E cores), the primary monitor's
    resolution and aspect ratio, and which hardware H.264 encoder sits on the GPU driving that monitor.
  * **Gaming PC / laptop** (GPU with ≥ 4 GB VRAM and ≥ 16 GB RAM): 1080p60, 10 Mbps, 120 s.
    **Thin / integrated** (≤ 2 GB VRAM or integrated graphics): 720p60, 4.5 Mbps, 120 s.
    In between: 900p60, 7 Mbps, 90 s. Without any hardware encoder: 720p30, 4 Mbps (CPU encoding).
    It never upscales, gives ultrawide screens a bit more bitrate, and the width always follows the
    monitor's own aspect ratio (16:9, 16:10, 21:9…), so there are no black bars. The webcam starts off.
  * If the default hotkey is taken (Alt+F10 is also NVIDIA ShadowPlay's), it quietly picks a free one
    (Ctrl+Alt+F10, Alt+F9, …).
  * The Control Hub opens with a **welcome card** (below the Clip Gallery row, until you press **Got it**): what it
    picked ("Tuned for this PC: Intel Quick Sync · 720p60 · 4.5 Mbps"), the Clip 1 and Record keys as keycaps and where clips go.
    Started with `--minimized` or `--wrap`, it shows the same as a small popup instead. Settings > **Auto-Tune for
    My PC** runs the same detection later.
  * The clip folder (and any missing parent folders) is created at startup and again right before every save
    and recording, so a deleted or not-yet-synced folder never makes a save fail.
* **Hybrid graphics** (Optimus / AMD switchable laptops): capture binds to the GPU that actually scans
  out the monitor. If DXGI lists the panel under the other GPU too, that one is tried and skipped
  (`DXGI_ERROR_UNSUPPORTED`). The encoder on that same GPU is preferred (NVENC, AMD AMF or Quick Sync),
  so frames never cross GPUs. Any other hardware encoder comes next, then Microsoft's software encoder.
  If Windows put the app itself on the GPU that can't capture the screen (common when NVIDIA Control Panel
  is set to "High-performance" for everything), every candidate fails. The app then sets its own entry in
  Windows Settings > Display > Graphics to "Power saving" (`HKCU\Software\Microsoft\DirectX\UserGpuPreferences`,
  for Buffer.exe only, never for games) and restarts itself once (`--gpu-switched`).
* **Self-healing capture**: a once-a-second health check catches a GPU reset (driver update, TDR,
  sleep/resume), the screen moving to the other GPU (Advanced Optimus / MUX switch), capture failing for
  15 s, or the encoder going silent for 8 s. It then rebuilds the video pipeline, retrying with backoff
  (2 s up to 30 s). Footage already in the buffer is kept when the new stream matches the old one.
* **Safe fallback**: if the tuned settings won't start (an encoder rejecting the size or rate), it
  retries once at 720p30, 4 Mbps and saves that.
* **Alt+F10** (or your hotkey) saves the last 120 s (a full run) to `%USERPROFILE%\Videos\Replays\Replay_YYYY-MM-DD_HH-MM-SS.mp4`
  (short clips end in `_30s`; a name that already exists gets ` (2)`, so saves in the same second never overwrite each other).
  Pressing a save hotkey while another save is still being written queues it (one deep) with the footage from the
  moment you pressed it.
  A popup appears at the top-right corner for 2.5 s: a small Event-Horizon card (dark-matter fill, rounded
  corners and 1 px edge from Windows 11, accent hairline) with the TON 618 emblem, "Last N seconds clipped!", the
  file name and size, and an accent bar that drains. The window itself is opaque (no layered window); its content
  fades up from the card colour while sliding in, and fades back and drifts up on exit. The emblem's accretion
  disk turns only while the popup slides in (0.6 s) and fades out; in between it is a still bitmap. The card is
  drawn once per popup; frames only blit it and draw the emblem and the bar. The popup never takes focus from
  the game (clicking it dismisses it early), and it is excluded from screen capture, so it never shows up in your
  own clips. It runs on its own thread, and the window, every Direct2D object and the thread are all gone when it
  finishes. Failed saves show a red popup and flash the tray icon red.
  Recording never stops for a save.
* Tray icon: the TON 618 logo in your accent colour, or your custom icon. It turns grey and faded while paused.
  Click: opens the Control Hub. Right-click (drawn in the current theme, with each hotkey on the right):
  **Open Buffer** / Save last 2 min / Save last 30 s / Save last 1 min (Clip 1–3) / **Start Recording** (Stop Recording) /
  **Pause Background Recording** (Resume Background Recording) / **Clip Gallery** / Open last clip (Quick Trim) / Open Replays folder / Settings… / Exit.
* **Pause instead of Exit**: pausing stops screen capture, video and audio encoding and the webcam, the same
  zero-cost idle that game-only recording uses (measured on an i7-1255U: about 36 % of one core while capturing
  720p60, 1.6 % paused with the Hub closed). The clips already in the buffer are kept, so you can still save them, and recording
  picks up instantly on Resume. A pause lasts until you resume or restart the app; launches always record.
* **Quick Trim** opens instead of a media player: after a save (with `open_after_save`), from the tray's
  "Open last clip", and from the Clip Gallery's **Trim** button or a double-click (its **Discord** button opens it
  and starts Copy for Discord right away). Borderless Event-Horizon window (Direct2D, same chrome as the hub), created
  on demand. The player, worker thread and every Direct2D object are released when you close it. Its timer runs
  only while the clip plays or a hover transition is moving.
  * Hardware-decoded preview with Play/Pause. A precision timeline: keyframe ticks every 3 s (taller every 15 s),
    an accent selection rail and **photon-ring handles** (black core, crisp white ring, accent halo) that grow on
    hover and snap magnetically to the keyframes (the recorder's keyframe interval, so lossless trims start exactly
    where you put them; the tick lights up while snapped). Hold **Alt** while dragging to place them freely. The
    preview follows the handle you drag and loops the selection. The readout uses tabular monospace figures:
    `00:14.20 → 00:28.50   14.30 s` and a size chip, `≈ 8.2 MB · fits Discord` in green when the selection is
    sent as-is (≤ 19 MB, the margin under Discord's 20 MB), amber `will shrink` when it will be re-encoded.
    Keys: Space play/pause, I / O set start/end at the playhead,
    ← → step 1 s (Shift: 0.1 s), Home jumps to start, M next marker, Ctrl+S Save Trim, Ctrl+C Copy for Discord, Esc closes.
  * **Save Trim**: lossless stream copy (Media Foundation re-wraps the existing H.264/AAC packets, with no re-encoding),
    so it takes well under a second, saved as `<clip>_trim.mp4`. A copy has to start on a keyframe (one every 3 s),
    so it can start up to 3 s before your Start handle; the window tells you when it does.
  * **Copy for Discord**: puts the clip on the clipboard as a file (`CF_HDROP`), so Ctrl+V in Discord attaches it.
    If the selection is over 19 MB, it is first re-encoded on the GPU (NVENC / AMF / Quick Sync, CPU if none) into `<clip>_discord.mp4`,
    with a bitrate calculated to land under Discord's 20 MB free limit. Resolution drops to 720p/540p/… and
    60 fps to 30 fps as needed, and it retries smaller if the encoder overshoots. The cut is frame-exact.
    A selection already under 19 MB is copied losslessly. Closing the window cancels the job and deletes the partial file.
  * **Share Full Quality (Link)**: see **Sharing a link** below. The button shows the upload's progress
    (`Uploading 42 % · Cancel`); pressing it again cancels. A selection is first cut losslessly, so only that part
    is uploaded.
  * **Markers**: bookmarks from a recording (small accent pips) and the AI highlight (a brighter, glowing gold pip)
    are drawn on the timeline from the clip's `.json`; **M** jumps to the next one. Nothing is ever cut for you:
    the highlight is only a marker. When AI Integration is on, a freshly saved clip's markers appear as soon as
    the worker finishes (Quick Trim looks again every 2 s for a few minutes).
  * **Copy YouTube Title/Tags** appears when the clip has an upload pack (`<clip>_youtube.txt`) and copies it
    (3 title ideas, description with hashtags, comma-separated tags) as text.
  * "Open in player" is still there for the default media player.
* **Clip Gallery**: every clip and recording (per-game folders included), newest first, in a borderless
  Direct2D window (opaque, follows Dark / Light / Mono). Open it from the hub, the tray menu or Settings.
  * Filter chips: **All**, **Today**, **This week**, **Recordings** and your most-clipped games.
  * Each card: a 16:9 thumbnail (from the Windows shell's own thumbnail cache, loaded lazily on a background thread
    for the cards you can see, so Buffer has no video decoder of its own), the length, kind, date and size.
  * Actions on every card, with tooltips: **Play** (default player), **Trim** (Quick Trim; also Enter or a
    double-click), **Reveal in Explorer**, **Copy for Discord** (up to 20 MB, as in Quick Trim), **Share Full
    Quality (Link)** (Litterbox / Catbox / your webhook, after the one-time plain-English consent prompt) and
    **Delete** (asks first, then moves the file to the Recycle Bin).
  * Keys: arrows, Home / End, Enter, Del, Esc. The list refreshes every 2 s while open; closing it frees everything.
* **Settings** is a custom-drawn native window (Dark, Light or Singularity Mono, in your accent colour) that exists only while it's
  open. Fonts, brushes, GDI+ and icons are all freed on close. A sidebar switches between four pages, plus a
  **Clip Gallery** button:
  * **General & Hotkeys** (opens first): the **Record** key, **Clip 1–3** keys each with its own length in seconds,
    **Open in Quick Trim after saving**, **Save into a subfolder per game**, **Stop recording when the game closes**;
    **Open Clip Gallery** / Open folder; and **Install (optional)**: "Optional: copies Buffer to
    %LOCALAPPDATA%\Buffer and adds a Start Menu shortcut (no admin required; portable mode still works)."
  * **Video & Audio**: resolution, FPS, bitrate, **Auto-Tune for My PC**, only record fullscreen games; game and
    mic volume and devices, with **Mono mic** and **Separate game and mic tracks** under a collapsed **Advanced**.
  * **Webcam & Appearance**: corner, size, border and rounded corners beside a **16:9 screen mock** that places the
    live camera exactly as in your clips (or a "Camera off" / "Camera unavailable" frame) and updates as you
    drag; **Theme: Dark / Light / Mono**, accent swatches (Quasar Cyan `#38BDF8`, Accretion Gold `#F59E0B`,
    Quasar Violet `#A855F7` and a few more) or a custom colour, **Custom icon…** / Default.
  * **Sharing & AI**: the AI switch, provider (OpenRouter / Gemini / local Ollama), the DPAPI-encrypted key and
    **Test Setup** up front; link type and your Discord webhook; and a collapsed **AI Outputs** (naming preset and
    custom prompt, YouTube & Shorts upload pack, chapters, plus what auto-naming, highlight markers and notes do).
  * Auto-Tune only moves the Video controls; nothing changes until you press Save.
  * Theme and accent changes cross-fade in about 180 ms (an opaque child window blends a snapshot of the old look
    into the new one; no layered window) and preview live on the hub, the Gallery and the tray menu; Cancel puts
    them back. Sliders are Buffer's own control: the thumb follows the cursor exactly while you drag, and glides
    to its step on release. On Save everything except resolution/FPS/bitrate applies instantly; those three
    restart the encoder, which clears the buffer. Cancel discards the changes.
  While Settings is open, Buffer's hotkeys are paused so the hotkey boxes can capture them.
  `Buffer.exe --settings` opens it at launch.
* `Buffer.exe --console` shows a live log window. The same log is always written to `buffer.log`.
* Autostart: the hub's **Start with Windows** switch (`shell:startup\Buffer.lnk`, with `--minimized`). An old
  `ReplayBuffer.lnk` from before the rename is replaced by `Buffer.lnk` on the first launch.

### Clip keys 1–3 (`hotkey`/`buffer_seconds`, `short_clip_hotkey`/`short_clip_seconds`, `clip3_hotkey`/`clip3_seconds`)

Each clip key saves its own length from one shared replay buffer; the buffer keeps as many seconds as the
longest of the three. Defaults: **Alt+F10** 120 s, **Alt+F11** 30 s, **Alt+F12** 60 s (set in Settings > General &
clipping, or `CLIP_NOW` / `CLIP_SHORT` / `CLIP_3` on the pipe). They are Alt+F-keys rather than bare 1/2/3 so
they don't steal those keys from games and chat. A shorter clip saves only the newest N seconds of the same
replay buffer. Nothing extra is kept in memory: it's the
same pointer snapshot as a full save, and the muxer starts at the newest keyframe at or before "end − 30 s",
so a short clip runs 30–33 s. The popup says "Last 30 seconds clipped!". In Settings, Backspace in the
Record, Clip key 2 or Clip key 3 box turns that hotkey off; two keys can't share a combination.

### Separate audio tracks (`separate_audio_tracks`)

Off by default: one AAC track with game and microphone mixed, which every player and site handles. When it's
on (Settings > Video & Audio > Advanced > Separate game and mic tracks; needs both sources on), every clip and recording gets
three AAC tracks, encoded by the same audio thread:

| track | handler name | enabled | use |
|---|---|---|---|
| 1 | `Game + Mic` | yes (default) | what players, browsers and Discord play |
| 2 | `Game` | no | editors: the game sound alone |
| 3 | `Mic` | no | editors: your voice alone, to mute or level it |

All three share one alternate group, so players play only the mix, while Premiere, DaVinci Resolve, CapCut
and ffmpeg list all three (in an editor, mute track 1 and use 2 and 3). The cost is two more AAC encoders
(a fraction of a percent of CPU) and two more audio streams in the buffer (160 kbps × 120 s ≈ 2.4 MB each).
In **Quick Trim**, Save Trim keeps all three tracks (still with only the mix enabled). **Copy for Discord**
sends the clip as it is when it fits; otherwise the re-encode keeps just the mix. `ai_worker.py` only reads
a video frame, so it works the same with either layout.

### Normal Recording (direct to disk, alongside the replay buffer)

**Alt+F9** (`record_hotkey`), the Hub's **Start Recording** button, the tray menu or the pipe's `RECORD_START`
start a recording; the same again stops it. It is saved as `Videos\Replays\Rec_YYYY-MM-DD_HH-MM-SS.mp4`
and a popup shows its length and size.

* **No second capture, no second encode.** The replay buffer and the recording share one Desktop Duplication
  capture and one hardware H.264/AAC encode: every encoded packet the buffer receives is also handed (as a
  pointer) to one writer thread, which runs at below-normal priority on the E-cores with EcoQoS, sleeps
  between packets and writes 1 MB blocks. Clip Now keeps working while you record.
* Samples go straight into the file; only their sizes and offsets stay in memory (about 20 bytes a frame,
  ~4 MB for an hour at 60 fps). The index (`moov`) is written when you stop, with 64-bit offsets past 4 GB.
* A recording starts at the newest keyframe already in the buffer, so it includes up to 3 s from just before
  you pressed the key and loses nothing after it.
* Pauses (yours, or game-only idling) become cuts in the file, as in replays. Changing resolution, FPS or
  bitrate, or a GPU switch that changes the stream, finishes the current file. Exit (and the wrapped game
  exiting) finish it properly too. If the app is killed mid-recording, the file has no index and won't play.
* **Bookmarks**: **Alt+F8** (`bookmark_hotkey`, or `BOOKMARK` on the pipe) marks the current moment with a soft
  chime. When the recording finishes, the marks are written to `Rec_….json` (`"bookmarks": [12.5, 98.0]`, seconds
  from the start of the file) and Quick Trim shows them as pips on the timeline. Outside a recording the key does
  nothing (the log says so).
* **Stops with the game** (`stop_recording_on_game_exit`, on by default): Buffer remembers the app in front when
  the recording starts (or the `--wrap` game) and finishes the file when that process exits. The popup says so.
* **Auto-chapters** (`ai_chapters_on_recording`, AI Integration): `Rec_…_chapters.txt` with YouTube chapters
  (`00:00 Intro`, `03:12 Boss fight`, …: first at 00:00, at least 3, at least 10 s apart; your bookmarks count as
  chapter starts).
* `on_clip_saved_cmd` and AI naming run for finished recordings only with `run_ai_on_normal_recording: true`
  (default off, so long sessions aren't renamed unless you ask).

### Steam: start and stop with the game (`--wrap`)

Put this in the game's Steam **Properties > General > Launch Options** (with the path to your `Buffer.exe`):

```
"C:\Path\To\Buffer.exe" --minimized --wrap %command%
```

Steam then starts Buffer, which starts the game first (everything after `--wrap`, untouched, at normal
priority, in the game's folder, before any of Buffer's own background tuning applies, so the game inherits
none of it), then starts capture minimised in the tray. One thread waits on the game's process handle
(`WaitForSingleObject`, no polling); when the game exits, Buffer finishes any recording and exits. Steam shows
the game as running until then. If Buffer is already running (e.g. Start with Windows), the second copy only
starts the game and waits for it, and the running one keeps recording. If capture can't start, Buffer shows no
popup over the game; it waits for the game quietly and the reason is in `buffer.log`. With `only_record_games`
on, nothing is captured until the game's window is fullscreen in front.

## config.json (next to the exe, read at startup)

Created on first run with auto-tuned values. If the exe's folder isn't writable (e.g. Program Files), config
and log live in `%LOCALAPPDATA%\Buffer` instead. The defaults below apply when a key is missing. You never need to
edit it: everything, including AI Integration and sharing, is in Settings.

| key | default | meaning |
|---|---|---|
| `output_height` | 720 | Encode height; width follows the screen aspect (1920×1200 → 1152×720). `0` = native. |
| `fps` | 60 | 30 or 60 (10–240 allowed). |
| `video_bitrate_kbps` | 6000 | H.264 CBR. RAM used ≈ bitrate × buffer_seconds / 8 (6000 × 120 → ~90 MB). |
| `buffer_seconds` | 120 | Clip key 1 length (5–600); the buffer keeps the longest of the three clip lengths. Replay length (fits a full Geometry Dash run). Clips start on a keyframe (one every 3 s), so they run up to 3 s longer. |
| `hotkey` | `Alt+F10` | Any key of a full-size keyboard, alone or with `Ctrl`, `Alt`, `Shift`, `Win`: `A`–`Z`, `0`–`9`, `F1`–`F24`, `Esc`, `Tab`, `CapsLock`, `Space`, `Enter`, `Backspace`, `Menu`, the punctuation keys by their US character (`` ` `` `-` `=` `[` `]` `\` `;` `'` `,` `.` `/`, plus `OEM102`), `PrintScreen`, `ScrollLock`, `Pause`, `Break`, `Insert`, `Delete`, `Home`, `End`, `PageUp`, `PageDown`, `Up`, `Down`, `Left`, `Right`, the numpad (`NumLock`, `Num0`–`Num9`, `NumDiv`, `NumMul`, `NumSub`, `NumAdd`, `NumDec`), and media / browser / launch keys (`PlayPause`, `NextTrack`, `PrevTrack`, `MediaStop`, `VolUp`, `VolDown`, `Mute`, `BrowserBack`, `BrowserForward`, `BrowserRefresh`, `BrowserSearch`, `BrowserHome`, `Mail`, `App1`, `App2`, …). Common spellings such as `Del`, `PgUp`, `Escape`, `Numpad5` or `MediaPlayPause` work too. The numpad Enter is the same key as Enter to Windows; the laptop `Fn` key is never seen by Windows. |
| `monitor` | -1 | `-1` = the primary monitor; `0`, `1`, … = a specific display. |
| `capture_system_audio` | true | Game/system sound (WASAPI loopback of the output device). |
| `capture_microphone` | true | Microphone. |
| `output_device`, `mic_device` | `""` | A specific device (its Windows endpoint id; pick it in Settings > Video & Audio). `""` = the Windows default, which follows changes (headphones plugged in). A pinned device that is unplugged falls back to the default until it comes back. |
| `mono_mic` | true | Downmix the mic to mono: when one channel is (nearly) silent the live one is used, else both are averaged, and the result goes to both ears. |
| `system_volume`, `mic_volume` | 1.0 | Mix gains. |
| `audio_bitrate_kbps` | 160 | AAC: 96, 128, 160 or 192. |
| `output_folder` | `""` | Empty = `Videos\Replays`. Use `/` or `\\` in paths. |
| `organize_by_game` | false | Save into `Videos\Replays\<GameName>\` (the `--wrap` game, else the app in front, e.g. `GeometryDash`); the desktop and Explorer stay in the main folder. |
| `beep` | false | Also play a system sound on save (the tray flash is the default signal). |
| `open_after_save` | true | Open each finished clip in the Quick Trim window (only after the file is fully written and closed). With the popup on, it opens as the popup finishes. Also a toggle in Settings. |
| `save_overlay` | true | Spinning-icon "clipped!" popup on save (otherwise the tray icon flashes). |
| `show_console` | false | Same as `--console`. |
| `webcam_enabled` | false | Overlay the default webcam. |
| `webcam_corner` | `bottom-right` | `top-left`, `top-right`, `bottom-left` or `bottom-right`. |
| `webcam_scale` | 0.22 | Overlay width as a fraction of the video width (0.05–0.6). |
| `webcam_border_width` | 2 | Accent-coloured border around the webcam, in output pixels (0 = none, max 20; the Settings slider goes to 8). |
| `webcam_rounded` | true | Rounded webcam corners. |
| `accent_color` | `#38BDF8` | `#RRGGBB` or `#RGB` (default: Quasar Cyan). Colour of the TON 618 logo's accretion disk, the UI accents, the webcam border and the tray icon. |
| `theme` | `dark` | `dark`, `light` (Settings, the hub, the Clip Gallery and the tray menu; the popup and Quick Trim stay dark) or `mono` (Singularity Mono: pure black, neutral greys, silver `#E2E8F0` accent). `dark_mode` is kept in step for older builds. |
| `dark_mode` | true | Dark Settings window, including the Windows 11 dark title bar. |
| `only_record_games` | false | Record only while a fullscreen or borderless-fullscreen window is in front (see below). |
| `custom_icon` | `""` | Path to a `.png` or `.ico` (any WIC-readable image) for the tray, windows and save popup. Empty = the built-in TON 618 logo in the accent colour. Set from Settings > Custom icon. |
| `on_clip_saved_cmd` | `""` | Command run after each successful save, once the MP4 is closed. `{clip_path}` becomes the quoted full path. Runs hidden (`CREATE_NO_WINDOW`), at below-normal priority, in the exe's folder; the recorder never waits for it. For AI clip names use **AI Integration** instead (below). |
| `enable_ipc_pipe` | false | Listen on `\\.\pipe\Buffer` for local commands (see **Control pipe** below). Off = no thread, no pipe. |
| `record_hotkey` | `Alt+F9` | Starts/stops Normal Recording (same key names as `hotkey`; `""` = none, use the Hub or tray). |
| `run_ai_on_normal_recording` | false | Also run `on_clip_saved_cmd`, and AI naming, when a Normal Recording finishes. |
| `bookmark_hotkey` | `Alt+F8` | Marks a moment during a Normal Recording (see **Normal Recording**). `""` = none. |
| `stop_recording_on_game_exit` | true | Finish a Normal Recording when the game it started with exits. |
| `short_clip_hotkey` | `Alt+F11` | Clip key 2 (see **Clip keys 1–3**). `""` = none. |
| `short_clip_seconds` | 30 | Clip key 2 length (5–600). Clips start on a keyframe, so they can run up to 3 s longer. |
| `clip3_hotkey` | `Alt+F12` | Clip key 3. `""` = none. |
| `clip3_seconds` | 60 | Clip key 3 length (5–600). |
| `separate_audio_tracks` | false | Three audio tracks (mix, game, mic) instead of one mix. Needs both audio sources on. Changing it restarts audio only. |
| `ai_enabled` | false | AI Integration on/off (see **AI Integration**). Off = Buffer starts nothing and nothing leaves your PC. |
| `ai_provider` | `openrouter` | `openrouter`, `gemini` or `ollama`. |
| `ai_preset` | `general` | `general`, `youtube`, `geometry_dash`, `bug_report` or `custom` (older configs' `ai_game_mode` is read too). |
| `ai_custom_prompt` | `""` | Extra instructions for the `custom` preset (up to 400 characters). |
| `ai_generate_upload_pack` | true | Also write `<clip>_youtube.txt` (3 titles, description + hashtags, tags). Always on with the `youtube` preset. |
| `ai_chapters_on_recording` | false | Write `<recording>_chapters.txt` for Normal Recordings. |
| `ai_model` | `""` | Model id; empty = the provider's default (`google/gemini-2.5-flash`, `gemini-2.5-flash`, `gemma3:4b`). |
| `ai_key_dpapi` | `""` | The API key, encrypted with Windows DPAPI for your user account (only you, on this PC, can decrypt it). Set it in Settings. |
| `share_target` | `litterbox` | Where **Share Full Quality (Link)** uploads: `litterbox` (72 h, ≤ 1 GB), `catbox` (long-term, ≤ 200 MB) or `webhook`. |
| `share_consent` | false | Set once you accept the first-time sharing dialog. |
| `share_webhook_dpapi` | `""` | Your Discord webhook URL, DPAPI-encrypted like the API key. Set it in Settings > Sharing & AI. |

### Control pipe (`enable_ipc_pipe`)

One low-priority thread serves `\\.\pipe\Buffer`, one client at a time, newline-terminated ASCII commands,
one reply line each. Only your own Windows account (and SYSTEM) can connect, and remote clients are refused.

| command | reply |
|---|---|
| `CLIP_NOW` | `OK saving` (the exact hotkey save path), or `BUSY save in progress` |
| `CLIP_SHORT` | `OK saving last 30 s` (Clip key 2), or `BUSY save in progress` |
| `CLIP_3` | `OK saving last 60 s` (Clip key 3), or `BUSY save in progress` |
| `PAUSE` / `RESUME` | `OK paused` / `OK recording` (the same as the Hub pill / tray item) |
| `RECORD_START` | `OK recording C:\...\Rec_....mp4` (or `OK already recording ...`, `ERR capture is not running`) |
| `RECORD_STOP` | `OK stopping C:\...\Rec_....mp4` (the file is finished in the background) or `OK not recording` |
| `BOOKMARK` | `OK bookmark at 312.4 s`, or `ERR not recording` |
| `STATUS` | `{"state":"recording","recording":true,"paused":false,"saving":false,"buffer_seconds":120,"buffered_seconds":87.5,"normal_recording":true,"record_seconds":312.4,"record_file":"C:\\...\\Rec_....mp4","hotkey":"Alt+F10","record_hotkey":"Alt+F9","short_clip_hotkey":"Alt+F11","short_clip_seconds":30,"clip3_hotkey":"Alt+F12","clip3_seconds":60,"separate_audio_tracks":false,"last_clip":"C:\\...\\Replay_....mp4"}` (`state`: recording, paused, waiting_for_game or capture_error) |

PowerShell example:

```powershell
$p = New-Object IO.Pipes.NamedPipeClientStream(".", "Buffer", [IO.Pipes.PipeDirection]::InOut); $p.Connect(2000)
$w = New-Object IO.StreamWriter($p); $w.AutoFlush = $true; $r = New-Object IO.StreamReader($p)
$w.WriteLine("STATUS"); $r.ReadLine(); $p.Dispose()
```

### AI Integration (optional, off by default)

Names each saved clip after the game, the level or map and what happens, marks its highlight and, if you want,
writes upload notes. Everything is in **Settings > AI Integration (optional)**; no `config.json`, `setx` or
PowerShell needed.

1. Switch on **Enable AI Integration**.
2. **Provider**:
   * **OpenRouter**: a key from openrouter.ai (pay per use, many models).
   * **Google Gemini (Free Tier)**: a free key from Google AI Studio (aistudio.google.com → Get API key).
   * **Local Ollama (Offline / No Key)**: runs on your own PC, nothing goes to the internet. Install Ollama from
     ollama.com, then `ollama pull gemma3:4b` (any vision model works; set `ai_model` to use another).
3. **Preset**:
   * **General Gaming (Any Game)** → `EldenRing_Stormveil_BossKill_2026-12-18_14-02-11.mp4`.
   * **YouTube / Shorts Creator Mode**: the same, and always the upload pack, written with Shorts-style hooks.
   * **Geometry Dash (Level & % Tracking)** → `GeometryDash_Bloodbath_87pct_Fail_2026-12-18_14-02-11.mp4`.
   * **Bug Report / Tutorial Notes**: also `<clip>_notes.md` (what happened, steps with timestamps, observed /
     expected), for QA or tutorial makers.
   * **Custom Prompt** adds your own instructions (the naming and file formats stay).
4. **YouTube & Shorts upload pack** (on by default): `<clip>_youtube.txt` with 3 title ideas, a description with
   hashtags and comma-separated tags. Quick Trim's **Copy YouTube Title/Tags** copies it.
   **Auto-chapters for Normal Recordings**: see **Normal Recording**.
5. **API key**: paste it into the masked box and press **Save**. It is encrypted with Windows DPAPI
   (`CryptProtectData`, tied to your Windows account) before it is written to `config.json`, never shown again
   and never written to a log. **Clear** removes it.
6. **Test Setup** looks for Python 3 and FFmpeg (also where a fresh winget install puts them, before you
   sign out and in again) and checks your key, or that Ollama is running, without sending any image. If Python or
   FFmpeg is missing, **Install Python & FFmpeg** opens PowerShell with `winget install -e --id Python.Python.3.12`
   and `winget install -e --id Gyan.FFmpeg` (it asks first; the packages' license agreements are accepted with winget's `--accept-package-agreements`).

How it runs: after each save Buffer starts `python -I ai_worker.py "<clip>"` hidden, at below-normal priority.
The decrypted key and the settings are passed **only in that child process's environment block**
(`BUFFER_AI_KEY`, `BUFFER_AI_PROVIDER`, `BUFFER_AI_PRESET`, …), never on its command line, so other programs
listing processes can't see it. `ai_worker.py` (Python standard library only, no `pip install`) grabs 6 small
frames across the clip with FFmpeg (16 for a recording), sends just those frames to the provider you chose in one
request, and writes, next to the video:

| file | contents |
|---|---|
| `<name>.json` | game, level/map, event, one-line summary, `highlight_sec`, provider/model, and any `bookmarks` |
| `<name>_youtube.txt` | upload pack (when on) |
| `<name>_notes.md` | Bug Report / Tutorial Notes preset |
| `<name>_chapters.txt` | recordings with auto-chapters on |

The files are written first under the clip's current name (so an open Quick Trim shows the highlight right
away), then the clip and its files are renamed together. If Quick Trim still has the clip open, the rename waits
(up to 10 minutes) for it to close. The video is never re-encoded, cut or deleted, and if anything fails it keeps
its name. Recordings are renamed only with `run_ai_on_normal_recording`. The log is `ai_worker.log` next to the
script.

With OpenRouter and Gemini, each clip's frames go to that provider (and are billed to your key where it isn't
free). While the switch is off, Buffer never starts the worker. You can also run `python ai_worker.py --test` or
`python ai_worker.py <clip>` yourself; without Buffer it reads `OPENROUTER_API_KEY` or `GEMINI_API_KEY` from the
environment. The older `on_clip_saved_cmd` setup keeps working (Buffer then doesn't start the worker a second
time).
### Sharing a link: Share Full Quality (Link)

**Copy for Discord (<=20 MB)** never leaves your PC. When a clip is bigger, or you want it at full quality,
**Share Full Quality (Link)** (Quick Trim, or **Link** on a Clip Gallery card) uploads it and copies a direct
`.mp4` link to the clipboard; paste it in Discord and it plays right in the chat.

* **Nothing uploads automatically.** Only that button uploads, and only the clip (or the selected part) you
  pressed it for. The first time, a dialog explains that the upload is anonymous (no account) and that anyone
  with the link can watch it, and lets you choose where the link lives:
  1. **Temporary link: 72 hours, up to 1 GB** (Litterbox, the default),
  2. **Long-term link: up to 200 MB** (Catbox, removed after 2 years without a view); a bigger clip goes to a 72-hour Litterbox link instead and the
     status line says so,
  3. **My Discord webhook**: posts the clip to your own channel (Server Settings > Integrations > Webhooks).
     The URL is stored DPAPI-encrypted (Settings > Sharing & AI). Discord's own upload size limit for the server applies.
  The choice is remembered; Settings > Sharing & AI changes it.
* The upload runs on a background thread over HTTPS (WinHTTP, TLS 1.2/1.3), streamed in 256 KB pieces with the
  percentage on the button. Pressing the button again or closing Quick Trim cancels it. When it finishes, the link
  is on the clipboard and a short TON 618 chime plays. Network errors, timeouts and size limits are shown in plain
  words, and **Copy for Discord** still works offline.
* Litterbox and Catbox are free community services run by others: Buffer has no control over them and they can
  be slow or down. They can see and store your IP address. Don't upload anything you wouldn't post publicly.

### Install / uninstall (`%LOCALAPPDATA%\Buffer`, no admin)

* **Install to Windows**, from the hub's banner (shown when Buffer runs from Downloads, the Desktop, a temp
  folder or a read-only folder) or from Settings > General & Hotkeys > **Install**: saves your settings, copies `Buffer.exe`,
  `ai_worker.py` and `LICENSE` to `%LOCALAPPDATA%\Buffer`, creates the Start Menu shortcut
  (`%APPDATA%\Microsoft\Windows\Start Menu\Programs\Buffer.lnk`) and `Videos\Replays`, points an existing
  Start with Windows shortcut at the installed copy, then closes and starts again from there. Installing a newer
  `Buffer.exe` the same way updates it (there is no automatic updater: Buffer never goes online on its own).
* **Uninstall** (Settings > General & Hotkeys > Install): removes the Start Menu and Start with Windows shortcuts, Buffer's own
  graphics-preference entry, and the `%LOCALAPPDATA%\Buffer` folder (a moment after Buffer exits). Your clips in
  `Videos\Replays` are kept.
* From a script: `Buffer.exe --install` and `Buffer.exe --uninstall` (add `--quiet` to skip the confirmation).
  If Buffer is already running, exit it from the tray first.
### Logo and icons

* **Built-in: TON 618.** The logo is a procedural black hole (`src\ton618.h`, no image files): a pitch-black
  `#050608` singularity with a 1 px photon ring, a tilted relativistic accretion disk (brighter on the side
  turning towards you), gravitational lensing arcs above and below, and a faint polar jet. Each size is drawn
  on its own with 4× supersampling, so it stays readable at 16 px in the tray. The tray (and its greyed paused
  version), the Hub, Settings, Quick Trim and the save popup draw it at runtime in your accent colour;
  the save popup turns its disk only while sliding in and out.
* The exe's own icon in Explorer is `assets\ton618.ico` (16–64 px + 256 px PNG, Quasar Cyan), fixed at compile time.
* **Custom**: Settings > Webcam & Appearance > **Custom icon…** takes any `.png` or `.ico`. It's saved as `custom_icon`
  and used as-is (not recoloured) in the same places; no rebuild needed. **Default** goes back to TON 618.
### Staying out of the game's way

* The whole process runs at below-normal priority under EcoQoS (Windows efficiency mode). On hybrid
  Intel CPUs (e.g. the i7-1255U's 2 P-cores + 8 E-cores) its default CPU set is the E-cores. That also covers
  Media Foundation's own worker threads, so the game keeps the P-cores. The log's `CPU:` line shows what
  was applied. Capture, audio, encoder-event, webcam, save and trim threads are all below-normal with
  no MMCSS boost. If a frame is ever late, it's repeated rather than delaying the game.
* Quick Sync runs its fastest / lowest-power preset (`AVEncCommonQualityVsSpeed = 0`), CBR, no B-frames,
  with a keyframe every 3 s (`GOP = 3 × fps`).
* The live loop only captures, encodes into memory and keeps the RAM ring buffer. MP4 muxing, file
  writing, the popup, trimming, Discord transcodes and preview playback all happen only after you
  press the hotkey or open a clip.

### Game-only recording (`only_record_games`)

The app checks the foreground window 4 times a second. A window covering the whole captured monitor
counts, whether it's exclusive fullscreen, borderless windowed or fullscreen video. Maximized app
windows, the desktop and the taskbar don't count. Recording resumes about 0.5 s after a game takes
focus and pauses about 2 s after it loses focus, so a quick Alt+Tab doesn't cut anything.
While paused, desktop duplication is released and the encoder, webcam (light off) and audio mixing
all stop. The capture threads measured 0.00 % CPU and the whole process about 1 % of one core (the audio
devices stay open, so nothing is missed when the game comes back). The ring buffer keeps what was recorded and cuts the paused stretch
out, so a saved clip plays straight through from before the pause to after it, with audio in sync.
The log names the app that triggered each resume.

### Webcam overlay

The camera opens at its smallest native mode that still covers the overlay, at about 30 fps,
preferring uncompressed NV12/YUY2. On this laptop's ACER FHD camera that's 640×360 NV12 passed
straight through: no MJPEG decode and no CPU color conversion. The frame is uploaded to a small
GPU texture. After the `VideoProcessorBlt` that scales the desktop to NV12, a tiny pixel shader
(`src/overlay.hlsl`, compiled at build time into the exe) draws the camera straight into the encoder
surface's Y and UV planes. It converts colours from BT.601 to BT.709 and draws the rounded corners
and the accent border with an anti-aliased signed-distance mask. That's two small draws covering only
the overlay rectangle, with no CPU work per frame. Frames come through
Media Foundation's async reader, so no thread waits on the camera. If the camera is unplugged or
busy, the overlay disappears and the app retries every 5 s. The camera's privacy light stays on
while the overlay is enabled.

Audio follows the Windows default devices (if you plug in headphones, it switches over on its own) unless you
pin a specific device in Settings > Video & Audio; a pinned device that disappears falls back to the default and is picked
up again within 2 s of coming back.

## Build

Requires Visual Studio Build Tools (C++ workload + Windows SDK). Run `build.bat` (`build.bat path\to\out.exe` writes the exe elsewhere). The output is a
single statically linked `Buffer.exe` (static CRT, `/MT`; it links only Windows' own system DLLs such as
Direct3D 11, Media Foundation, Direct2D/DirectWrite, DWM, Crypt32 (DPAPI), WinHTTP (used only by Share) and
WinMM (the chime)), under 1 MB: the capture / encode / mux files are compiled for speed (`/O2`), the UI for size (`/O1 /Gw`). If `assets\ton618.ico` is missing, `build.bat`
first compiles `tools\make_ton618_icon.cpp` and renders it (plus `assets\ton618.png`, a 512 px preview). To share
it, send just the exe: it creates its own `config.json` (auto-tuned) on the other PC's first run.

**Exact steps and flags** (x64, MSVC from Visual Studio 2022 Build Tools, Windows 10/11 SDK), as `build.bat` runs them
from a `vcvars64` prompt:

```bat
rc  /nologo /fo build\app.res src\app.rc
fxc /nologo /T vs_5_0 /E vsmain /O3 /Vn g_overlayVS /Fh build\overlay_vs.h src\overlay.hlsl
fxc /nologo /T ps_5_0 /E psmain /O3 /Vn g_overlayPS /Fh build\overlay_ps.h src\overlay.hlsl

set CF=/nologo /c /std:c++20 /EHsc /W3 /MT /DUNICODE /D_UNICODE /Ibuild /Fobuild\obj\
cl %CF% /O2     src\audio.cpp src\video.cpp src\mp4.cpp src\remux.cpp src\webcam.cpp
cl %CF% /O1 /Gw (every other src\*.cpp)

link /nologo /OUT:Buffer.exe build\obj\*.obj build\app.res /SUBSYSTEM:WINDOWS /MANIFEST:EMBED ^
     /MANIFESTINPUT:src\app.manifest /OPT:REF /OPT:ICF ^
     d3d11.lib dxgi.lib mfplat.lib mf.lib mfreadwrite.lib mfuuid.lib wmcodecdspuuid.lib comctl32.lib gdi32.lib ^
     ole32.lib oleaut32.lib avrt.lib winmm.lib user32.lib shell32.lib dwmapi.lib uxtheme.lib gdiplus.lib ^
     comdlg32.lib shlwapi.lib shcore.lib mfplay.lib windowscodecs.lib advapi32.lib d2d1.lib dwrite.lib ^
     crypt32.lib winhttp.lib
```

The embedded manifest (`src\app.manifest`) also opts into Windows' segment heap, which hands memory freed by the
on-demand windows back to the system (Windows 10 2004 and later; older builds ignore it).
`/MT` links the C runtime statically, so the exe needs no Visual C++ Redistributable; `dumpbin /dependents
Buffer.exe` lists only Windows system DLLs. MSVC embeds a build timestamp and a PDB GUID, so two builds are not
byte-identical; compare a download against `SHA256SUMS.txt` on the release instead of rebuilding.

The repository's `.gitignore` keeps `config.json`, logs, clips, build output and zips out of git, so your
settings, paths, clips and keys can't be committed by accident.

## License

MIT, see `LICENSE`.

## Known Limitations & Notes

* **Capture**: Desktop Duplication captures the whole monitor and doesn't draw the mouse cursor. That's usually what
  you want for games. While the screen is on the UAC or lock screen (the secure desktop), the last frame repeats.
  Exclusive-fullscreen games are captured through Windows' fullscreen optimizations; borderless mode is the most reliable.
* **Intel UHD / DWM**: every Buffer window is an ordinary opaque window (no layered or per-pixel-transparent
  windows), drawn by Direct2D's software rasterizer, so the UI never touches the game's GPU. Some Intel UHD
  drivers leak kernel handles for each hardware Direct2D device that is created and dropped, which is why the UI
  avoids them. Desktop Duplication can stall after a driver update or sleep/resume; the health check rebuilds
  capture on its own (see **Self-healing capture**).
* **Unsigned exe**: `Buffer.exe` isn't code-signed, so Windows SmartScreen may say *"Windows protected your PC"*
  on first run (**More info → Run anyway**). Check the download first: `Get-FileHash .\Buffer.exe` (or
  `certutil -hashfile Buffer.exe SHA256`) must match `SHA256SUMS.txt` on the release page.
* **Third-party hosts**: Share Full Quality (Link) uploads to Litterbox (up to 1 GB; Buffer always asks for the longest expiry, 72 hours) or Catbox
  (up to 200 MB; kept until 2 years pass without a view, or Catbox removes it; you can't delete an anonymous upload yourself), or to your own Discord webhook.
  Those services are run by others, under their own rules and retention; Buffer has no control over them.
* **Network use**: `Buffer.exe` makes no network calls unless you press Share Full Quality (Link). The optional
  AI Integration (`ai_worker.py`) contacts only the provider you chose (OpenRouter or Google Gemini; Ollama stays
  on your PC), and only after you switch it on. **Install Python & FFmpeg** runs `winget` only when you press it.
* **Window size**: the Hub and Quick Trim have a fixed size, so Windows Snap moves them between monitors but does
  not tile or resize them.
