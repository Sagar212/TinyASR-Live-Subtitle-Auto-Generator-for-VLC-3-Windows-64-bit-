# VLC-TinyASR-Live-Subtitles

Real-time offline AI subtitle plugin architecture for **VLC Media Player 3.0.24** on **Windows 11 64-bit**, using **TinyASR** (`dkaraush/tinyasr`).

## Key Findings from Environment & Repository Verification

1. **Installed VLC**: `C:\Program Files\VideoLAN\VLC\vlc.exe` — **VLC 3.0.24** (64-bit). No `sdk/` directory is bundled in the default Windows installation.
2. **TinyASR repository**: The requested `mtkresearch/TinyASR` repository does not exist. The real open-source TinyASR Rust crate is **[dkaraush/tinyasr](https://github.com/dkaraush/tinyasr)** (`tinyasr = "0.1.0"` on crates.io), which provides INT4 quantized Zipformer models (~30–38 MiB) and built-in Silero VAD.
3. **VLC-Whisper repository**: `ruediger/VLC-Whisper` was not found on GitHub.
4. **Pre-mute audio capture**: In VLC 3.0.x, **audio filter** plugins (`SUBCAT_AUDIO_AFILTER`) execute **before** the `aout` volume/mute/softvol stage, so decoded PCM is captured even when VLC volume is 0% or muted.
5. **Toolchain**: Rust `1.101.0` (`x86_64-pc-windows-msvc`) and MSVC 2022 Build Tools (`14.44.35207`) are installed.

## Architecture

```text
VLC Decoder
   └─> libtinyasr_plugin.dll (VLC audio filter, PRE-MUTE)
          └─> Non-blocking TCP 127.0.0.1:47890 (binary PCM f32 @ 16 kHz mono)
                 └─> vlc-tinyasr-worker.exe (Rust + TinyASR + Silero VAD)
                        └─> %TEMP%\vlc_tinyasr_live.txt + stdout JSONL
                               └─> tinyasr_sub.lua (VLC OSD subtitle display)
```

## Project Layout

- `Cargo.toml` — Workspace manifest
- `asr-worker/` — Rust transcription worker (`vlc-tinyasr-worker`)
- `vlc-plugin/tinyasr_filter.c` — Native VLC 3.0.x audio filter plugin (captures decoded PCM before mute/volume)
- `vlc-plugin/CMakeLists.txt` — CMake build file for `libtinyasr_plugin.dll`
- `vlc-plugin/tinyasr_sub.lua` — VLC Lua extension for displaying live OSD subtitles
- `scripts/build.ps1` — Builds the Rust worker (AVX2-enabled) and optionally the VLC C plugin
- `scripts/download_models.ps1` — Instructions for placing `model.tzf` and `silero_vad.onnx` in `models/`
- `scripts/install.ps1` / `scripts/uninstall.ps1` — Install/uninstall helpers for VLC 3.0.24

## Build & Run

```powershell
# 1. Build the Rust worker
.\scripts\build.ps1

# 2. Download TinyASR model files into models/
.\scripts\download_models.ps1 -Language en

# 3. Install the Lua extension (and C plugin once built with VLC 3.0 SDK)
.\scripts\install.ps1

# 4. Run the worker in dry-run mode to test IPC
.\target\release\vlc-tinyasr-worker.exe --dry-run
```
