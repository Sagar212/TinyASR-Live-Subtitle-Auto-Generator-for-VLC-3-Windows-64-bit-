# TinyASR Live Subtitle Auto-Generator for VLC 3 (Windows 64-bit)

Real-time, **100% offline** AI subtitles inside **VLC Media Player 3.0.x**. Works even when VLC volume is **0% or muted**, with **~55 MB RAM** and **~100–250 ms latency**.

## What's Inside This Package
- `Install_TinyASR_VLC.bat` — One-click installer
- `Uninstall_TinyASR_VLC.bat` — One-click uninstaller
- `vlc-plugin\build\libtinyasr_plugin.dll` — VLC 3.0.x pre-mute audio filter plugin
- `target\release\vlc-tinyasr-worker.exe` — Offline Rust TinyASR transcription worker
- `models\model.tzf` & `models\silero_vad.onnx` — TinyASR + Silero VAD models
- `README.md` & `LICENSE`

## Quick Start (3 Steps)
1. Double-click **`Install_TinyASR_VLC.bat`** → click **Yes** on the UAC prompt.
2. Open **VLC** → **Tools → Preferences → Show settings: All → Audio → Filters** → check **TinyASR** → **Save**.
3. **Restart VLC** and play any video — the worker starts silently and live subtitles appear automatically at the bottom of the video.

*(No PowerShell scripts, no internet, no manual worker startup.)*

## If Install or Subtitles Fail
1. **VLC version**: Make sure **64-bit VLC 3.0.x** is installed at `C:\Program Files\VideoLAN\VLC\`.
2. **Close VLC first**: The installer can't overwrite `libtinyasr_plugin.dll` while VLC is running.
3. **Click Yes on UAC**: Administrator permission is required to copy into `C:\Program Files\`.
4. **Keep folder together**: Don't move `vlc-tinyasr-worker.exe` or `models\` away from each other.
5. **Custom folder path**: `Install_TinyASR_VLC.bat` automatically registers your extracted folder path in `%LOCALAPPDATA%\TinyASR-VLC\worker_path.txt` (no hard-coded paths). You can also override `tinyasr-worker-path` under **Tools → Preferences → All → Audio → Filters → TinyASR**.
6. **Missing models**: Place `model.tzf` and `silero_vad.onnx` in `models\` (or run `scripts\download_models.ps1`).
7. **Audio crackling**: Try switching **Tools → Preferences → Audio → Output module** (e.g. `DirectX` vs `Windows Multimedia Device output`).

## Uninstall
Double-click **`Uninstall_TinyASR_VLC.bat`** → click **Yes** (removes plugin DLL, worker config, legacy Lua extension, and temp subtitle file).

## Credits & Third-Party Licenses
- Original project source code: **MIT License** (see [LICENSE](LICENSE)).
- **[TinyASR](https://github.com/dkaraush/tinyasr)** (engine) & **[TelegramMessenger/TinyASR](https://huggingface.co/TelegramMessenger/TinyASR)** (`en-ru-uk.tzf` model): **Apache-2.0** upstream *(note: crates.io `tinyasr = "0.1.0"` was published under GPL-3.0-or-later prior to relicensing)*.
- **[Silero VAD](https://github.com/snakers4/silero-vad)** (`silero_vad.onnx`): **MIT License**.
- **VideoLAN VLC 3.0.24 plugin headers**: **LGPL-2.1-or-later** (dynamically linked at runtime).
- Full dependency-by-dependency notices: [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md).
