//! vlc-tinyasr-worker — Real-time offline TinyASR transcription worker for VLC.
//!
//! Receives pre-mute 16 kHz mono f32 PCM frames from the VLC audio filter plugin
//! over localhost TCP (127.0.0.1:47890 by default), runs Silero VAD + TinyASR
//! streaming inference in a bounded queue off VLC's playback thread, and writes
//! live subtitle updates to a text file + stdout JSONL.
//!
//! Wire protocol (little-endian, matches `vlc-plugin/tinyasr_filter.c`):
//!   [u8 type][u64 pts_us][u32 payload_len][payload bytes...]
//! Types:
//!   0x01 PKT_PCM_F32   — raw mono f32 PCM at 16 kHz
//!   0x02 PKT_PAUSE     — pause transcription
//!   0x03 PKT_RESUME    — resume transcription
//!   0x04 PKT_RESET     — clear audio buffer & reset session (seek/flush)
//!   0x05 PKT_SHUTDOWN  — stop worker cleanly

use clap::Parser;
use serde::Serialize;
use std::collections::VecDeque;
use std::fs::{self, File};
use std::io::{self, Read, Write};
use std::net::{TcpListener, TcpStream};
use std::path::PathBuf;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex};
use std::thread;
use std::time::{Duration, Instant};

const PKT_PCM_F32: u8 = 0x01;
const PKT_PAUSE: u8 = 0x02;
const PKT_RESUME: u8 = 0x03;
const PKT_RESET: u8 = 0x04;
const PKT_SHUTDOWN: u8 = 0x05;

const SAMPLE_RATE: usize = 16_000;
const CHUNK_SAMPLES: usize = 1_600; // 100 ms per chunk
const MAX_BUFFER_SAMPLES: usize = SAMPLE_RATE * 10; // bounded 10s ring buffer

#[derive(Parser, Debug)]
#[command(name = "vlc-tinyasr-worker", version, about)]
struct Args {
    /// Localhost TCP port to listen on for PCM from VLC audio filter
    #[arg(long, default_value_t = 47890)]
    port: u16,

    /// Path to TinyASR quantized model (.tzf)
    #[arg(long, default_value = "models/model.tzf")]
    model: PathBuf,

    /// Path to Silero VAD ONNX model (silero_vad.onnx)
    #[arg(long, default_value = "models/silero_vad.onnx")]
    vad: PathBuf,

    /// Recognition language ISO code (e.g. en, de, fr, es)
    #[arg(long, default_value = "en")]
    lang: String,

    /// Path to write the latest live subtitle text for VLC Lua OSD
    #[arg(long)]
    subtitle_out: Option<PathBuf>,

    /// Number of CPU threads for inference
    #[arg(long, default_value_t = 4)]
    threads: usize,

    /// Run without loading models (IPC / audio-pipeline dry-run mode)
    #[arg(long, default_value_t = false)]
    dry_run: bool,
}

#[derive(Serialize)]
struct SubtitleEvent {
    pts_ms: u64,
    text: String,
    is_final: bool,
    latency_ms: u64,
}

struct SharedState {
    pcm_queue: VecDeque<f32>,
    last_pts_us: u64,
    paused: bool,
    reset_requested: bool,
}

impl SharedState {
    fn new() -> Self {
        Self {
            pcm_queue: VecDeque::with_capacity(MAX_BUFFER_SAMPLES),
            last_pts_us: 0,
            paused: false,
            reset_requested: false,
        }
    }

    fn push_pcm(&mut self, samples: &[f32], pts_us: u64) {
        self.last_pts_us = pts_us;
        for &s in samples {
            if self.pcm_queue.len() >= MAX_BUFFER_SAMPLES {
                self.pcm_queue.pop_front();
            }
            self.pcm_queue.push_back(s);
        }
    }

    fn clear(&mut self) {
        self.pcm_queue.clear();
        self.reset_requested = true;
    }
}

fn default_subtitle_path() -> PathBuf {
    let temp = std::env::var("TEMP").unwrap_or_else(|_| r"C:\Windows\Temp".to_string());
    PathBuf::from(temp).join("vlc_tinyasr_live.txt")
}

/// Resolve a model path relative to CWD first, then relative to the worker executable.
/// This allows launching `vlc-tinyasr-worker.exe` from any working directory (including VLC).
fn resolve_model_path(path: &PathBuf) -> PathBuf {
    if path.exists() {
        return path.clone();
    }
    if let Ok(exe) = std::env::current_exe() {
        if let Some(exe_dir) = exe.parent() {
            // Check: <exe_dir>/models/<name>, <exe_dir>/<name>, <exe_dir>/../../models/<name>
            let file_name = path.file_name().unwrap_or_default();
            let candidates = [
                exe_dir.join(path),
                exe_dir.join("models").join(file_name),
                exe_dir.join(file_name),
                exe_dir.join("..").join("..").join("models").join(file_name),
                exe_dir.join("..").join("models").join(file_name),
            ];
            for c in candidates {
                if c.exists() {
                    return c;
                }
            }
        }
    }
    path.clone()
}

fn write_subtitle(
    path: &PathBuf,
    ev: &SubtitleEvent,
    reply_tx: &Arc<Mutex<Option<TcpStream>>>,
) {
    if let Ok(json) = serde_json::to_string(ev) {
        println!("{json}");
        let _ = io::stdout().flush();
    }
    if let Ok(mut f) = File::create(path) {
        let _ = f.write_all(ev.text.as_bytes());
    }
    // Push subtitle update straight back to VLC plugin over the same TCP connection:
    //   [u32 len_le][utf8 bytes]
    if let Ok(mut guard) = reply_tx.lock() {
        if let Some(stream) = guard.as_mut() {
            let bytes = ev.text.as_bytes();
            let len_bytes = (bytes.len() as u32).to_le_bytes();
            let ok = stream.write_all(&len_bytes).is_ok()
                && (bytes.is_empty() || stream.write_all(bytes).is_ok())
                && stream.flush().is_ok();
            if !ok {
                *guard = None;
            }
        }
    }
}

fn handle_client(
    mut stream: TcpStream,
    state: Arc<Mutex<SharedState>>,
    reply_tx: Arc<Mutex<Option<TcpStream>>>,
    shutdown: Arc<AtomicBool>,
) {
    let _ = stream.set_nodelay(true);
    if let Ok(cloned) = stream.try_clone() {
        if let Ok(mut g) = reply_tx.lock() {
            *g = Some(cloned);
        }
    }

    let mut header = [0u8; 13];
    let mut payload = Vec::<u8>::with_capacity(8192);

    while !shutdown.load(Ordering::Relaxed) {
        if let Err(e) = stream.read_exact(&mut header) {
            if e.kind() != io::ErrorKind::UnexpectedEof {
                eprintln!("[ipc] read header error: {e}");
            }
            break;
        }

        let pkt_type = header[0];
        let pts_us = u64::from_le_bytes(header[1..9].try_into().unwrap());
        let len = u32::from_le_bytes(header[9..13].try_into().unwrap()) as usize;

        if len > 1024 * 1024 {
            eprintln!("[ipc] rejecting oversized packet ({len} bytes)");
            break;
        }

        payload.resize(len, 0);
        if len > 0 {
            if let Err(e) = stream.read_exact(&mut payload) {
                eprintln!("[ipc] read payload error: {e}");
                break;
            }
        }

        let mut guard = state.lock().unwrap();
        match pkt_type {
            PKT_PCM_F32 => {
                let n = payload.len() / 4;
                let mut samples = Vec::with_capacity(n);
                for chunk in payload.chunks_exact(4) {
                    samples.push(f32::from_le_bytes(chunk.try_into().unwrap()));
                }
                guard.push_pcm(&samples, pts_us);
            }
            PKT_PAUSE => {
                guard.paused = true;
                eprintln!("[ipc] paused");
            }
            PKT_RESUME => {
                guard.paused = false;
                eprintln!("[ipc] resumed");
            }
            PKT_RESET => {
                guard.clear();
                eprintln!("[ipc] buffer reset (seek/flush)");
            }
            PKT_SHUTDOWN => {
                eprintln!("[ipc] shutdown requested");
                shutdown.store(true, Ordering::Relaxed);
                break;
            }
            other => {
                eprintln!("[ipc] unknown packet type: 0x{other:02x}");
            }
        }
    }

    // Clear stale subtitle stream handle on disconnect
    if let Ok(mut g) = reply_tx.lock() {
        *g = None;
    }
    eprintln!("[ipc] client disconnected (waiting for next VLC connection)");
}

fn load_tinyasr_models(
    model_path: &PathBuf,
    vad_path: &PathBuf,
    threads: usize,
) -> Result<tinyasr::Models, Box<dyn std::error::Error>> {
    let asr_bytes = fs::read(model_path)?;
    let vad_bytes = fs::read(vad_path)?;
    let files = tinyasr::Files {
        asr: &asr_bytes,
        vad: &vad_bytes,
    };
    let mut models = tinyasr::Models::load(files)?;
    models.set_threads(threads);
    Ok(models)
}

fn format_words(words: &[tinyasr::Word]) -> String {
    let mut out = String::new();
    for w in words {
        if !out.is_empty() && !w.join {
            out.push(' ');
        }
        out.push_str(&w.text);
    }
    out
}

fn main() -> Result<(), Box<dyn std::error::Error>> {
    let args = Args::parse();
    let sub_path = args.subtitle_out.clone().unwrap_or_else(default_subtitle_path);

    eprintln!(
        "vlc-tinyasr-worker starting on 127.0.0.1:{} (lang={}, threads={}, sub_out={})",
        args.port,
        args.lang,
        args.threads,
        sub_path.display()
    );

    let model_path = resolve_model_path(&args.model);
    let vad_path = resolve_model_path(&args.vad);

    let models = if args.dry_run {
        eprintln!("[mode] dry-run enabled — skipping TinyASR model load");
        None
    } else if model_path.exists() && vad_path.exists() {
        eprintln!(
            "[model] loading TinyASR from {} and VAD from {}",
            model_path.display(),
            vad_path.display()
        );
        Some(load_tinyasr_models(&model_path, &vad_path, args.threads)?)
    } else {
        eprintln!(
            "[model] model files not found ({} / {}). Run scripts/download_models.ps1 or pass --dry-run.",
            model_path.display(),
            vad_path.display()
        );
        None
    };

    let state = Arc::new(Mutex::new(SharedState::new()));
    let reply_tx: Arc<Mutex<Option<TcpStream>>> = Arc::new(Mutex::new(None));
    let shutdown = Arc::new(AtomicBool::new(false));

    // Start TCP IPC listener for VLC audio filter plugin
    let listener = TcpListener::bind(("127.0.0.1", args.port))?;
    eprintln!("[ipc] listening on 127.0.0.1:{}", args.port);

    let state_ipc = Arc::clone(&state);
    let reply_ipc = Arc::clone(&reply_tx);
    let shutdown_ipc = Arc::clone(&shutdown);
    thread::spawn(move || {
        for incoming in listener.incoming() {
            if shutdown_ipc.load(Ordering::Relaxed) {
                break;
            }
            if let Ok(stream) = incoming {
                let s = Arc::clone(&state_ipc);
                let r = Arc::clone(&reply_ipc);
                let sd = Arc::clone(&shutdown_ipc);
                thread::spawn(move || handle_client(stream, s, r, sd));
            }
        }
    });

    // Processing loop (runs independently of VLC's playback thread)
    let mut chunk = Vec::<f32>::with_capacity(CHUNK_SAMPLES);
    let target_langs = [args.lang.as_str()];
    let mut session = models
        .as_ref()
        .map(|m| tinyasr::Session::new(m, &target_langs, tinyasr::Options::default()));
    let mut committed_text = String::new();

    while !shutdown.load(Ordering::Relaxed) {
        chunk.clear();
        let (pts_us, paused, did_reset) = {
            let mut guard = state.lock().unwrap();
            let reset = guard.reset_requested;
            guard.reset_requested = false;
            if !guard.paused && guard.pcm_queue.len() >= CHUNK_SAMPLES {
                for _ in 0..CHUNK_SAMPLES {
                    if let Some(s) = guard.pcm_queue.pop_front() {
                        chunk.push(s);
                    }
                }
            }
            (guard.last_pts_us, guard.paused, reset)
        };

        if did_reset {
            committed_text.clear();
            if let Some(m) = models.as_ref() {
                session = Some(tinyasr::Session::new(m, &target_langs, tinyasr::Options::default()));
            }
            write_subtitle(
                &sub_path,
                &SubtitleEvent {
                    pts_ms: pts_us / 1000,
                    text: String::new(),
                    is_final: true,
                    latency_ms: 0,
                },
                &reply_tx,
            );
        }

        if paused || chunk.is_empty() {
            thread::sleep(Duration::from_millis(15));
            continue;
        }

        let t0 = Instant::now();
        if let Some(sess) = session.as_mut() {
            for ev in sess.push(&chunk) {
                match ev {
                    tinyasr::Event::Commit(words) => {
                        let s = format_words(&words);
                        if !s.is_empty() {
                            committed_text = s.clone();
                            write_subtitle(
                                &sub_path,
                                &SubtitleEvent {
                                    pts_ms: pts_us / 1000,
                                    text: s,
                                    is_final: true,
                                    latency_ms: t0.elapsed().as_millis() as u64,
                                },
                                &reply_tx,
                            );
                        }
                    }
                    tinyasr::Event::Replace(words) => {
                        let s = format_words(&words);
                        committed_text = s.clone();
                        write_subtitle(
                            &sub_path,
                            &SubtitleEvent {
                                pts_ms: pts_us / 1000,
                                text: s,
                                is_final: true,
                                latency_ms: t0.elapsed().as_millis() as u64,
                            },
                            &reply_tx,
                        );
                    }
                    tinyasr::Event::Partial { open, tail } => {
                        let mut combined = Vec::with_capacity(open.len() + tail.len());
                        combined.extend_from_slice(&open);
                        combined.extend_from_slice(&tail);
                        let partial = format_words(&combined);
                        let display = if partial.is_empty() {
                            committed_text.clone()
                        } else {
                            partial
                        };
                        if !display.is_empty() {
                            write_subtitle(
                                &sub_path,
                                &SubtitleEvent {
                                    pts_ms: pts_us / 1000,
                                    text: display,
                                    is_final: false,
                                    latency_ms: t0.elapsed().as_millis() as u64,
                                },
                                &reply_tx,
                            );
                        }
                    }
                    tinyasr::Event::Language(code) => {
                        eprintln!("[tinyasr] switched language: {code}");
                    }
                    tinyasr::Event::Eou { at, p } => {
                        eprintln!("[tinyasr] eou at={at:.2}s p={p:.2}");
                    }
                }
            }
        } else if args.dry_run {
            let rms = (chunk.iter().map(|s| s * s).sum::<f32>() / chunk.len() as f32).sqrt();
            if rms > 0.01 {
                write_subtitle(
                    &sub_path,
                    &SubtitleEvent {
                        pts_ms: pts_us / 1000,
                        text: format!("[dry-run] speech energy rms={rms:.3}"),
                        is_final: false,
                        latency_ms: t0.elapsed().as_millis() as u64,
                    },
                    &reply_tx,
                );
            }
        }
    }

    if let Some(sess) = session.as_mut() {
        for ev in sess.finish() {
            if let tinyasr::Event::Commit(words) | tinyasr::Event::Replace(words) = ev {
                let s = format_words(&words);
                if !s.is_empty() {
                    write_subtitle(
                        &sub_path,
                        &SubtitleEvent {
                            pts_ms: 0,
                            text: s,
                            is_final: true,
                            latency_ms: 0,
                        },
                        &reply_tx,
                    );
                }
            }
        }
    }

    eprintln!("vlc-tinyasr-worker stopped.");
    Ok(())
}
