Real-time, **100% offline** AI subtitle auto-generator for **VLC Media Player 3.0.x (Windows 11 64-bit)** powered by [TinyASR](https://github.com/dkaraush/tinyasr) and Silero VAD.

## Highlights
- **Captures pre-mute audio** directly from VLC's audio filter chain (works at **0% volume** or **muted**)
- **100% offline & local** — no internet, no API keys, no microphone, no system loopback
- **Lightweight** — ~55 MB RAM, ~100–250 ms latency, AVX2-optimized Rust worker
- **Auto-start & auto-display** — worker launches silently in the background; subtitles render natively inside VLC
- **Lock-free audio path** — zero playback blocking, seek/fast-forward safe

## Downloads
- **Ready-to-use Release (Windows 64-bit):** `VLC-TinyASR-Live-Subtitles-v0.1.0-win64.zip` (34.5 MB — includes plugin DLL, Rust worker, TinyASR + Silero VAD models, and one-click installer)
- **Source Code:** Included in this repository (`asr-worker/`, `vlc-plugin/`, `scripts/`, `Cargo.toml`, `LICENSE`) or GitHub's auto-generated *Source code (zip / tar.gz)* below

## Quick Install (3 Steps)
1. Extract `VLC-TinyASR-Live-Subtitles-v0.1.0-win64.zip`.
2. Double-click **`Install_TinyASR_VLC.bat`** → click **Yes**.
3. Open VLC → **Tools → Preferences → All → Audio → Filters** → check **TinyASR** → **Save** → restart VLC.

*(If extracted outside `j:\Git repo\VLC-TinyASR-Live-Subtitles`, set `tinyasr-worker-path` under **Audio → Filters → TinyASR**.)*

## Requirements
- Windows 11 (64-bit)
- VLC Media Player **3.0.x** (64-bit) installed at `C:\Program Files\VideoLAN\VLC\`

## Uninstall
Double-click **`Uninstall_TinyASR_VLC.bat`**.
