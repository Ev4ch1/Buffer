# Buffer v1.0.1

Fixes AI naming with OpenRouter, and shows what the AI is doing.

## Fixed

* AI naming with OpenRouter: the default model in v1.0.0 was retired by OpenRouter, so clips kept their date names.
  The new default is `google/gemini-3.5-flash-lite`, and **Test Setup** now also checks that the model is available.
* The Clip Gallery shows the names the AI gives your clips.
* Quick Trim keeps working when the AI renames the clip you have open.
* A failed upload to a link host shows a plain message.

## New

* **Live AI progress**: gallery cards and Quick Trim show each step while a clip is being named. The bar is an
  estimate while waiting for the provider.
* **AI details** for each clip: game, level, what happens, best moment, title ideas to copy, tags, model, time, tokens,
  and cost when the provider reports it.
* Stop a run, try again after a failure (with the reason), or run the AI on older clips.
* A popup with the new name, or why naming failed.
* A **Model** box in Settings > Sharing & AI. Leave it empty for the recommended model.

## Updating

Close Buffer, then replace **both** `Buffer.exe` and `ai_worker.py`. If you used Install to Windows, run the new
`Buffer.exe` and press **Settings > Install to Windows** again; your installed settings are kept.

---

# Buffer v1.0.0

The first public release: a replay buffer for Windows in one statically linked, sub-1 MB `Buffer.exe`
(no installer, no runtimes, no admin rights, no account).

## Highlights

* **Background Recording**: the last few minutes stay in memory, encoded once on the GPU (NVENC, AMD AMF or
  Intel Quick Sync). Pause and resume it from the mini pad or the tray; pausing stops capture and encoding entirely.
* **Record** (**Alt+F9**): a full recording straight to disk, sharing the same encoded stream (no second encode).
* **Three independent clip keys**: **Clip 1 / 2 / 3** on **Alt+F10 / Alt+F11 / Alt+F12**, saving the last
  120 s / 30 s / 60 s by default. Every length is editable in Settings > General & Hotkeys (5–600 s).
* **Clip Gallery**: newest first, filters (Today, This week, Recordings, per game), lazily loaded thumbnails from
  Windows' own thumbnail cache. Per clip: Play, Trim (Quick Trim), Reveal, **Copy for Discord (<=20 MB)**,
  **Share Full Quality (Link)** and Delete (to the Recycle Bin, after a confirmation).
* **Share Full Quality (Link)**, opt-in: Litterbox (72 h, up to 1 GB), Catbox (up to 200 MB, removed after 2 years without a view) or your own Discord webhook, only after a
  one-time consent prompt and only when you press the button.
* **Optional AI Integration** (`ai_worker.py`, off by default): clip names, highlight markers, YouTube titles,
  notes and chapters with OpenRouter, Google Gemini or local Ollama. Keys are DPAPI-encrypted for your Windows user.
* **Optional Install to Windows**: copies Buffer to `%LOCALAPPDATA%\Buffer` and adds a Start Menu shortcut
  (no admin required); portable mode keeps working from any folder.
* **UI**: the mini pad, a sidebar Settings window (General & Hotkeys, Video & Audio, Webcam & Appearance,
  Sharing & AI), Dark / Light / Mono themes with a 180 ms cross-fade, a live 16:9 webcam placement preview.
  All windows are opaque (no layered windows) and drawn in software, which keeps them stable on Intel UHD graphics.

## Downloads

| File | What |
|---|---|
| `Buffer-Share.zip` | `Buffer.exe`, `README.md`, `ai_worker.py`, `LICENSE` |
| `Buffer.exe` | the app on its own |
| `SHA256SUMS.txt` | SHA-256 of `Buffer.exe`, `ai_worker.py` and the zip |

Verify before running: `Get-FileHash .\Buffer.exe` (PowerShell) must match `SHA256SUMS.txt`. The exe is not
code-signed, so Windows SmartScreen may ask once (**More info → Run anyway**).

## Notes

* Offline by default: `Buffer.exe` uses the network only for Share Full Quality (Link); the AI worker only talks
  to the provider you enable. Litterbox and Catbox are third-party hosts with their own retention rules.
* Requires Windows 10 or 11 (x64). Hardware H.264 encoding is used when available, with a software fallback.
* See **Known Limitations & Notes** and **Build** in `README.md` for details and the exact compiler flags.
