<p align="center"><img src="assets/ton618.png" width="120" alt="Buffer logo"></p>

# Buffer

**A replay buffer for Windows in a single file under 1 MB.** Buffer keeps the last few minutes of your game in memory.
Press a key and they're saved as an MP4, with sound. No account, no overlay, no admin rights.

**[Download the latest release](https://github.com/Ev4ch1/Buffer/releases/latest)** · [Guide](docs/GUIDE.md) · Windows 10 / 11 (x64)

<p align="center"><img src="docs/images/mini-pad.png" width="480" alt="Buffer's main window: status, Record button, three clip keys and the Clip Gallery"></p>

## Features

* **Three clip keys**, each with its own length from 5 to 600 seconds.
* **Full recordings** at the same time, from the same hardware encode (NVENC, AMD AMF or Intel Quick Sync).
* **Clip Gallery and Quick Trim**: find, cut and share clips without opening a video editor.
* **Copy for Discord (<=20 MB)**: shrinks a clip on your PC so it fits Discord's free limit.
* **Light on your game**: runs at low priority, and can record only while a fullscreen game is open.
* **Also included**: webcam overlay, separate game and mic tracks, bookmarks, and Dark, Light and Mono themes.

| Clip Gallery | Quick Trim |
|---|---|
| ![Clip Gallery with demo clips](docs/images/clip-gallery.png) | ![Quick Trim with a demo clip](docs/images/quick-trim.png) |

## Quick start

1. Download `Buffer.exe` from the [latest release](https://github.com/Ev4ch1/Buffer/releases/latest) and run it. It picks settings for your PC and starts recording in the background.
2. Play. Use these keys, which you can change in Settings:

| Key | What it does |
|---|---|
| **Alt+F10** | Save the last 2 minutes |
| **Alt+F11** | Save the last 30 seconds |
| **Alt+F12** | Save the last minute |
| **Alt+F9** | Start or stop a full recording |

Clips go to `Videos\Replays`. Closing the window leaves Buffer running in the tray.

**Windows may warn you on first run**, because the exe isn't code-signed. Click **More info > Run anyway**. To check the
download first, compare `Get-FileHash .\Buffer.exe` with `SHA256SUMS.txt` on the release page.

## Privacy

Buffer works offline. It goes online only when you press **Share Full Quality (Link)**, which uploads that one clip to
Litterbox, Catbox or your own Discord webhook. AI clip naming is optional, off by default, and uses the provider you choose
(or Ollama on your own PC).

## Good to know

* Buffer records the whole monitor and doesn't capture the mouse cursor.
* Borderless mode is the most reliable for games.

The [guide](docs/GUIDE.md) covers every setting, Steam launch options, AI naming, the control pipe for scripts, and all
[known limitations](docs/GUIDE.md#known-limitations--notes).

## Build

Install Visual Studio Build Tools (C++ workload and Windows SDK), then run `build.bat`. The exact flags are in the
[guide](docs/GUIDE.md#build).

## How it was made

I came up with Buffer, decided how it should work and look, and tested it. Most of the C++ was written with Claude. I'm
still learning C++, so deep Win32 fixes may take me a while to review, but bug reports and pull requests are welcome.

So far it's only been tested on a laptop with Intel graphics. Reports from NVIDIA and AMD users are especially useful.

## License

[MIT](LICENSE)
