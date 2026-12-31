# Third-Party Notices

Original project source code authored by **Sagar Jadhav** (VLC audio filter plugin `vlc-plugin/tinyasr_filter.c`, Rust worker wrapper `asr-worker/src/main.rs`, scripts, installer, and documentation) is licensed under the **MIT License**. See [LICENSE](LICENSE).

This project uses, dynamically links against, or distributes the following third-party open-source components:

---

## 1. Speech Recognition Engine & Models

### TinyASR (`dkaraush/tinyasr`)
- **Upstream repository:** https://github.com/dkaraush/tinyasr
- **Upstream license:** **Apache License 2.0** (relicensed from GPL-3.0-or-later)
- **Important note on crates.io `0.1.0`:** The earlier crates.io tarball `tinyasr = "0.1.0"` was published under `GPL-3.0-or-later` prior to the upstream relicensing to Apache-2.0. To consume TinyASR under **Apache-2.0**, build from the pinned Apache-2.0 Git commit of `https://github.com/dkaraush/tinyasr` (see `asr-worker/Cargo.toml`).
- **Apache-2.0 obligations:** Preserve upstream copyright notices, include a copy of the Apache License 2.0 (`https://www.apache.org/licenses/LICENSE-2.0`), preserve any upstream `NOTICE` file, and note any modifications (none made to TinyASR source).

### TinyASR Model Pack (`models/model.tzf` — `en-ru-uk.tzf`)
- **Source:** https://huggingface.co/TelegramMessenger/TinyASR
- **License:** **Apache License 2.0** (per upstream model card)
- **Obligations:** Preserve attribution and include a reference/copy of the Apache License 2.0 when redistributing the model file.

### Silero VAD (`models/silero_vad.onnx`)
- **Source:** https://github.com/snakers4/silero-vad
- **License:** **MIT License**
- **Obligations:** Preserve the Silero VAD copyright and MIT permission notice.

---

## 2. Media Player Integration & Compiler Runtime

### VideoLAN VLC Media Player 3.0.24 Plugin Headers & `libvlccore.dll`
- **Source:** https://www.videolan.org/vlc/
- **Headers used:** `vlc_common.h`, `vlc_plugin.h`, `vlc_aout.h`, `vlc_filter.h`, `vlc_vout_osd.h`, `vlc_playlist.h`, `vlc_input.h`, `vlc_subpicture.h`
- **License:** **GNU Lesser General Public License v2.1 or later (LGPL-2.1-or-later)**
- **Linking:** `libtinyasr_plugin.dll` **dynamically links** against the user's installed `libvlccore.dll` at runtime and does not statically link or bundle VLC. (The standalone VLC media player application is covered by GPL-2.0; see VLC's `COPYING.txt`.)

### MinGW-w64 `libgcc` (`-static-libgcc`)
- **License:** **GPL-3.0 with GCC Runtime Library Exception 3.1**
- **Notice:** The GCC Runtime Library Exception explicitly permits statically linking `libgcc` into MIT/Apache-2.0 binaries compiled with GCC without imposing GPL terms on the resulting plugin DLL.

---

## 3. Rust Crates (`Cargo.lock`)

All non-`tinyasr` Rust dependencies are permissively licensed:

| Crate | Version | License | Repository |
|---|---|---|---|
| `anstream` | `1.0.1` | MIT OR Apache-2.0 | https://github.com/rust-cli/anstyle |
| `anstyle` | `1.0.15` | MIT OR Apache-2.0 | https://github.com/rust-cli/anstyle |
| `anstyle-parse` | `1.0.1` | MIT OR Apache-2.0 | https://github.com/rust-cli/anstyle |
| `anstyle-query` | `1.1.6` | MIT OR Apache-2.0 | https://github.com/rust-cli/anstyle |
| `anstyle-wincon` | `3.0.12` | MIT OR Apache-2.0 | https://github.com/rust-cli/anstyle |
| `clap` | `4.6.10` | MIT OR Apache-2.0 | https://github.com/clap-rs/clap |
| `clap_builder` | `4.6.10` | MIT OR Apache-2.0 | https://github.com/clap-rs/clap |
| `clap_derive` | `4.6.9` | MIT OR Apache-2.0 | https://github.com/clap-rs/clap |
| `clap_lex` | `1.1.2` | MIT OR Apache-2.0 | https://github.com/clap-rs/clap |
| `colorchoice` | `1.0.6` | MIT OR Apache-2.0 | https://github.com/rust-cli/anstyle |
| `heck` | `0.5.0` | MIT OR Apache-2.0 | https://github.com/withoutboats/heck |
| `is_terminal_polyfill` | `1.70.2` | MIT OR Apache-2.0 | https://github.com/polyfill-rs/is_terminal_polyfill |
| `itoa` | `1.0.19` | MIT OR Apache-2.0 | https://github.com/dtolnay/itoa |
| `memchr` | `2.8.4` | Unlicense OR MIT | https://github.com/BurntSushi/memchr |
| `once_cell_polyfill` | `1.70.2` | MIT OR Apache-2.0 | https://github.com/polyfill-rs/once_cell_polyfill |
| `proc-macro2` | `1.0.113` | MIT OR Apache-2.0 | https://github.com/dtolnay/proc-macro2 |
| `quote` | `1.0.47` | MIT OR Apache-2.0 | https://github.com/dtolnay/quote |
| `serde` | `1.0.230` | MIT OR Apache-2.0 | https://github.com/serde-rs/serde |
| `serde_core` | `1.0.230` | MIT OR Apache-2.0 | https://github.com/serde-rs/serde |
| `serde_derive` | `1.0.230` | MIT OR Apache-2.0 | https://github.com/serde-rs/serde |
| `serde_json` | `1.0.158` | MIT OR Apache-2.0 | https://github.com/serde-rs/json |
| `strsim` | `0.11.1` | MIT | https://github.com/rapidfuzz/strsim-rs |
| `syn` | `3.0.14` | MIT OR Apache-2.0 | https://github.com/dtolnay/syn |
| `unicode-ident` | `1.0.27` | (MIT OR Apache-2.0) AND Unicode-3.0 | https://github.com/dtolnay/unicode-ident |
| `utf8parse` | `0.2.2` | Apache-2.0 OR MIT | https://github.com/alacritty/vte |
| `windows-link` | `0.101.0` | MIT OR Apache-2.0 | https://github.com/microsoft/windows-rs |
| `windows-sys` | `0.101.0` | MIT OR Apache-2.0 | https://github.com/microsoft/windows-rs |
| `zmij` | `1.0.23` | MIT | https://github.com/dtolnay/zmij |

Full license texts for permissive crates are included in their respective upstream repositories and crates.io packages.
