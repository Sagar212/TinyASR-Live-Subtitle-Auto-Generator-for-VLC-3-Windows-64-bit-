//! vlc-tinyasr-worker — Real-time offline TinyASR transcription worker for VLC.
//!
//! Receives pre-mute 16 kHz mono f32 PCM frames from the VLC audio filter plugin
//! over localhost TCP (127.0.0.1:47890 by default), runs Silero VAD + TinyASR
//! streaming inference in a bounded queue off VLC's playback thread, and pushes
//! live subtitle updates back over the same TCP socket (plus stdout JSONL and
//! optional file output).
//!
//! Wire protocol (little-endian, matches `vlc-plugin/tinyasr_filter.c`):
//!   Client -> Worker: [u8 type][u64 pts_us][u32 payload_len][payload bytes...]
//!     0x01 PKT_PCM_F32   — raw mono f32 PCM at 16 kHz
//!     0x02 PKT_PAUSE     — pause transcription
//!     0x03 PKT_RESUME    — resume transcription
//!     0x04 PKT_RESET     — clear audio buffer & reset session (seek/flush)
//!     0x05 PKT_SHUTDOWN  — stop worker cleanly
//!   Worker -> Client: [u32 utf8_len][utf8 bytes...]
//!     Empty text ("") clears the VLC OSD subtitle immediately.

use clap::Parser;
use serde::Serialize;
use std::collections::VecDeque;
use std::fs::{self, File};
use std::io::{self, Read, Write};
use std::net::{TcpListener, TcpStream};
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, AtomicU64, AtomicUsize, Ordering};
use std::sync::{Arc, Mutex, MutexGuard};
use std::thread;
use std::time::{Duration, Instant};

const PKT_PCM_F32: u8 = 0x01;
const PKT_PAUSE: u8 = 0x02;
const PKT_RESUME: u8 = 0x03;
const PKT_RESET: u8 = 0x04;
const PKT_SHUTDOWN: u8 = 0x05;

const SAMPLE_RATE: usize = 16_000;
const CHUNK_SAMPLES: usize = 1_600; // 100 ms per chunk
const MAX_BUFFER_SAMPLES: usize = SAMPLE_RATE * 10; // bounded 10 s queue
const MAX_PACKET_BYTES: usize = 1024 * 1024; // 1 MiB cap per TCP packet
const MAX_CLIENTS: usize = 4;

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

    /// Recognition language ISO code (e.g. en, ru, uk)
    #[arg(long, default_value = "en")]
    lang: String,

    /// Optional path to write the latest live subtitle text (disabled by default to avoid disk I/O)
    #[arg(long)]
    subtitle_out: Option<PathBuf>,

    /// Number of CPU threads for inference
    #[arg(long, default_value_t = 4)]
    threads: usize,

    /// Beam width for full-context re-decode (1 = greedy/fastest, 4 = default)
    #[arg(long, default_value_t = tinyasr::DEFAULT_BEAM)]
    beam: usize,

    /// Enable TinyASR low_cpu mode (greedy mid-sentence refreshes, full beam at sentence end)
    #[arg(long, default_value_t = false)]
    low_cpu: bool,

    /// Exit automatically after this many seconds with no connected VLC client (0 = never)
    #[arg(long, default_value_t = 180)]
    idle_timeout_secs: u64,

    /// Run without loading models (IPC / audio-pipeline dry-run mode)
    #[arg(long, default_value_t = false)]
    dry_run: bool,

    /// Offline benchmark mode: transcribe a 16 kHz mono 16-bit PCM WAV file and print metrics
    #[arg(long)]
    bench_wav: Option<PathBuf>,
}

#[derive(Serialize, Clone, Debug, PartialEq, Eq)]
struct SubtitleEvent {
    pts_ms: u64,
    text: String,
    is_final: bool,
    latency_ms: u64,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct PacketHeader {
    pkt_type: u8,
    pts_us: u64,
    payload_len: usize,
}

impl PacketHeader {
    fn decode(buf: &[u8; 13]) -> Self {
        let pkt_type = buf[0];
        let pts_us = u64::from_le_bytes([
            buf[1], buf[2], buf[3], buf[4], buf[5], buf[6], buf[7], buf[8],
        ]);
        let payload_len = u32::from_le_bytes([buf[9], buf[10], buf[11], buf[12]]) as usize;
        Self {
            pkt_type,
            pts_us,
            payload_len,
        }
    }
}

struct ReplyChannel {
    client_id: u64,
    stream: TcpStream,
}

struct SharedState {
    pcm_queue: VecDeque<f32>,
    last_pts_us: u64,
    paused: bool,
    reset_requested: bool,
    dropped_samples: u64,
    active_client_id: u64,
}

impl SharedState {
    fn new() -> Self {
        Self {
            pcm_queue: VecDeque::with_capacity(MAX_BUFFER_SAMPLES),
            last_pts_us: 0,
            paused: false,
            reset_requested: false,
            dropped_samples: 0,
            active_client_id: 0,
        }
    }

    fn activate_client(&mut self, client_id: u64) {
        if self.active_client_id != client_id {
            self.active_client_id = client_id;
            self.pcm_queue.clear();
            self.paused = false;
            self.reset_requested = true;
        }
    }

    fn push_pcm(&mut self, client_id: u64, samples: &[f32], pts_us: u64) {
        if client_id != self.active_client_id {
            return;
        }
        self.last_pts_us = pts_us;
        for &s in samples {
            if self.pcm_queue.len() >= MAX_BUFFER_SAMPLES {
                self.pcm_queue.pop_front();
                self.dropped_samples += 1;
            }
            self.pcm_queue.push_back(s);
        }
    }

    fn clear(&mut self, client_id: u64) {
        if client_id != self.active_client_id {
            return;
        }
        self.pcm_queue.clear();
        self.reset_requested = true;
    }
}

/// Prevents duplicate consecutive emissions and suppresses `Commit` -> identical `Partial` flicker.
#[derive(Default)]
struct SubtitleDeduper {
    last_text: String,
    last_final: bool,
    last_emitted_final_text: String,
}

impl SubtitleDeduper {
    fn reset(&mut self) {
        self.last_text.clear();
        self.last_final = false;
        self.last_emitted_final_text.clear();
    }

    fn should_emit(&mut self, text: &str, is_final: bool) -> bool {
        let trimmed = text.trim();
        if trimmed.is_empty() {
            // Allow an explicit empty clear once (e.g. seek/reset)
            if self.last_text.is_empty() && !is_final {
                return false;
            }
            let changed = !self.last_text.is_empty();
            self.reset();
            return changed && is_final;
        }

        // Exact same text and finality as previous emission
        if trimmed == self.last_text && is_final == self.last_final {
            return false;
        }

        // Suppress a non-final Partial that merely repeats the sentence just committed
        if !is_final && !self.last_emitted_final_text.is_empty() && trimmed == self.last_emitted_final_text {
            return false;
        }

        self.last_text.clear();
        self.last_text.push_str(trimmed);
        self.last_final = is_final;
        if is_final {
            self.last_emitted_final_text.clear();
            self.last_emitted_final_text.push_str(trimmed);
        }
        true
    }
}

fn lock_recover<T>(m: &Mutex<T>) -> MutexGuard<'_, T> {
    m.lock().unwrap_or_else(|e| e.into_inner())
}

/// Resolve a model path relative to CWD first, then relative to the worker executable.
/// This allows launching `vlc-tinyasr-worker.exe` from any working directory (including VLC).
fn resolve_model_path(path: &Path) -> PathBuf {
    if path.exists() {
        return path.to_path_buf();
    }
    if let Ok(exe) = std::env::current_exe() {
        if let Some(exe_dir) = exe.parent() {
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
    path.to_path_buf()
}

fn decode_pcm_f32_le(payload: &[u8], out: &mut Vec<f32>) -> usize {
    let aligned_len = payload.len() & !3;
    let dropped_bytes = payload.len() - aligned_len;
    out.clear();
    out.reserve(aligned_len / 4);
    for chunk in payload[..aligned_len].chunks_exact(4) {
        out.push(f32::from_le_bytes([chunk[0], chunk[1], chunk[2], chunk[3]]));
    }
    dropped_bytes
}

fn emit_subtitle(
    sub_path: Option<&Path>,
    ev: &SubtitleEvent,
    reply_tx: &Arc<Mutex<Option<ReplyChannel>>>,
) {
    if let Ok(json) = serde_json::to_string(ev) {
        println!("{json}");
        let _ = io::stdout().flush();
    }
    if let Some(path) = sub_path {
        if let Ok(mut f) = File::create(path) {
            let _ = f.write_all(ev.text.as_bytes());
        }
    }
    // Push subtitle update back to the active VLC plugin socket: [u32 len_le][utf8 bytes]
    let mut guard = lock_recover(reply_tx);
    if let Some(ch) = guard.as_mut() {
        let bytes = ev.text.as_bytes();
        let len_bytes = (bytes.len() as u32).to_le_bytes();
        let ok = ch.stream.write_all(&len_bytes).is_ok()
            && (bytes.is_empty() || ch.stream.write_all(bytes).is_ok())
            && ch.stream.flush().is_ok();
        if !ok {
            *guard = None;
        }
    }
}

fn handle_client(
    client_id: u64,
    mut stream: TcpStream,
    state: Arc<Mutex<SharedState>>,
    reply_tx: Arc<Mutex<Option<ReplyChannel>>>,
    shutdown: Arc<AtomicBool>,
    connected_clients: Arc<AtomicUsize>,
    last_activity_ms: Arc<AtomicU64>,
    epoch: Instant,
) {
    let _ = stream.set_nodelay(true);
    {
        let mut st = lock_recover(&state);
        st.activate_client(client_id);
    }
    if let Ok(cloned) = stream.try_clone() {
        let mut g = lock_recover(&reply_tx);
        *g = Some(ReplyChannel {
            client_id,
            stream: cloned,
        });
    }
    connected_clients.fetch_add(1, Ordering::SeqCst);
    last_activity_ms.store(epoch.elapsed().as_millis() as u64, Ordering::Relaxed);
    eprintln!("[ipc] client #{client_id} connected");

    let mut header_buf = [0u8; 13];
    let mut payload = Vec::<u8>::with_capacity(8192);
    let mut pcm_scratch = Vec::<f32>::with_capacity(2048);

    while !shutdown.load(Ordering::Relaxed) {
        if let Err(e) = stream.read_exact(&mut header_buf) {
            if e.kind() != io::ErrorKind::UnexpectedEof {
                eprintln!("[ipc] client #{client_id} read header error: {e}");
            }
            break;
        }

        let hdr = PacketHeader::decode(&header_buf);
        if hdr.payload_len > MAX_PACKET_BYTES {
            eprintln!(
                "[ipc] client #{client_id} rejecting oversized packet ({} bytes)",
                hdr.payload_len
            );
            break;
        }

        payload.resize(hdr.payload_len, 0);
        if hdr.payload_len > 0 {
            if let Err(e) = stream.read_exact(&mut payload) {
                eprintln!("[ipc] client #{client_id} read payload error: {e}");
                break;
            }
        }

        last_activity_ms.store(epoch.elapsed().as_millis() as u64, Ordering::Relaxed);

        match hdr.pkt_type {
            PKT_PCM_F32 => {
                let dropped_bytes = decode_pcm_f32_le(&payload, &mut pcm_scratch);
                if dropped_bytes > 0 {
                    eprintln!(
                        "[ipc] client #{client_id} warning: ignoring {dropped_bytes} misaligned PCM bytes"
                    );
                }
                let mut guard = lock_recover(&state);
                guard.push_pcm(client_id, &pcm_scratch, hdr.pts_us);
            }
            PKT_PAUSE => {
                let mut guard = lock_recover(&state);
                if guard.active_client_id == client_id {
                    guard.paused = true;
                    eprintln!("[ipc] client #{client_id} paused");
                }
            }
            PKT_RESUME => {
                let mut guard = lock_recover(&state);
                if guard.active_client_id == client_id {
                    guard.paused = false;
                    eprintln!("[ipc] client #{client_id} resumed");
                }
            }
            PKT_RESET => {
                let mut guard = lock_recover(&state);
                guard.clear(client_id);
                eprintln!("[ipc] client #{client_id} buffer reset (seek/flush)");
            }
            PKT_SHUTDOWN => {
                eprintln!("[ipc] client #{client_id} shutdown requested");
                shutdown.store(true, Ordering::Relaxed);
                break;
            }
            other => {
                eprintln!("[ipc] client #{client_id} unknown packet type: 0x{other:02x}");
            }
        }
    }

    // Only clear reply_tx if THIS client is still the active one (prevents race on track switch)
    {
        let mut g = lock_recover(&reply_tx);
        if g.as_ref().is_some_and(|ch| ch.client_id == client_id) {
            *g = None;
        }
    }
    connected_clients.fetch_sub(1, Ordering::SeqCst);
    last_activity_ms.store(epoch.elapsed().as_millis() as u64, Ordering::Relaxed);
    eprintln!("[ipc] client #{client_id} disconnected");
}

fn load_tinyasr_models(
    model_path: &Path,
    vad_path: &Path,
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

fn build_session_options(beam: usize, low_cpu: bool) -> tinyasr::Options {
    let t0 = Instant::now();
    tinyasr::Options {
        start_lang: String::new(),
        clock: Some(Box::new(move || t0.elapsed().as_secs_f64())),
        decode_rtf: 0.1,
        beam: beam.max(1),
        low_cpu,
    }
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

/// Minimal RIFF/WAVE parser for 16 kHz mono 16-bit PCM WAV files (used by --bench-wav).
fn parse_wav_pcm16_mono(bytes: &[u8]) -> Result<(u32, Vec<f32>), &'static str> {
    if bytes.len() < 44 || &bytes[0..4] != b"RIFF" || &bytes[8..12] != b"WAVE" {
        return Err("not a RIFF/WAVE file");
    }
    let mut pos = 12usize;
    let mut sample_rate = 0u32;
    let mut channels = 0u16;
    let mut bits = 0u16;
    while pos + 8 <= bytes.len() {
        let id = &bytes[pos..pos + 4];
        let size = u32::from_le_bytes([
            bytes[pos + 4],
            bytes[pos + 5],
            bytes[pos + 6],
            bytes[pos + 7],
        ]) as usize;
        let data_start = pos + 8;
        let data_end = data_start.saturating_add(size).min(bytes.len());
        if id == b"fmt " && data_end - data_start >= 16 {
            let fmt = u16::from_le_bytes([bytes[data_start], bytes[data_start + 1]]);
            if fmt != 1 {
                return Err("only uncompressed PCM WAV supported");
            }
            channels = u16::from_le_bytes([bytes[data_start + 2], bytes[data_start + 3]]);
            sample_rate = u32::from_le_bytes([
                bytes[data_start + 4],
                bytes[data_start + 5],
                bytes[data_start + 6],
                bytes[data_start + 7],
            ]);
            bits = u16::from_le_bytes([bytes[data_start + 14], bytes[data_start + 15]]);
        } else if id == b"data" {
            if channels != 1 || bits != 16 {
                return Err("benchmark WAV must be mono 16-bit PCM");
            }
            let raw = &bytes[data_start..data_end];
            let mut samples = Vec::with_capacity(raw.len() / 2);
            for ch in raw.chunks_exact(2) {
                let s = i16::from_le_bytes([ch[0], ch[1]]);
                samples.push(s as f32 / 32768.0);
            }
            return Ok((sample_rate, samples));
        }
        pos = data_end + (size & 1);
    }
    Err("data chunk not found in WAV")
}

fn run_benchmark(args: &Args, wav_path: &Path) -> Result<(), Box<dyn std::error::Error>> {
    let model_path = resolve_model_path(&args.model);
    let vad_path = resolve_model_path(&args.vad);
    if !model_path.exists() || !vad_path.exists() {
        return Err(format!(
            "Model files not found ({} / {})",
            model_path.display(),
            vad_path.display()
        )
        .into());
    }

    let wav_bytes = fs::read(wav_path)?;
    let (sr, samples) = parse_wav_pcm16_mono(&wav_bytes)?;
    if sr != SAMPLE_RATE as u32 {
        return Err(format!("Expected 16000 Hz WAV, got {sr} Hz").into());
    }

    let load_t0 = Instant::now();
    let models = load_tinyasr_models(&model_path, &vad_path, args.threads)?;
    let load_ms = load_t0.elapsed().as_millis();

    let langs = [args.lang.as_str()];
    let mut sess = tinyasr::Session::new(&models, &langs, build_session_options(args.beam, args.low_cpu));

    let mut chunk_latencies_ms = Vec::new();
    let mut emitted_raw = 0usize;
    let mut emitted_dedup = 0usize;
    let mut deduper = SubtitleDeduper::default();
    let mut final_lines = Vec::new();

    let run_t0 = Instant::now();
    for chunk in samples.chunks(CHUNK_SAMPLES) {
        let ct0 = Instant::now();
        let events = sess.push(chunk);
        chunk_latencies_ms.push(ct0.elapsed().as_secs_f64() * 1000.0);
        for ev in events {
            match ev {
                tinyasr::Event::Commit(w) | tinyasr::Event::Replace(w) => {
                    let s = format_words(&w);
                    if !s.is_empty() {
                        emitted_raw += 1;
                        if deduper.should_emit(&s, true) {
                            emitted_dedup += 1;
                        }
                        final_lines.push(s);
                    }
                }
                tinyasr::Event::Partial { open, tail } => {
                    let mut comb = Vec::with_capacity(open.len() + tail.len());
                    comb.extend_from_slice(&open);
                    comb.extend_from_slice(&tail);
                    let s = format_words(&comb);
                    if !s.is_empty() {
                        emitted_raw += 1;
                        if deduper.should_emit(&s, false) {
                            emitted_dedup += 1;
                        }
                    }
                }
                _ => {}
            }
        }
    }
    for ev in sess.finish() {
        if let tinyasr::Event::Commit(w) | tinyasr::Event::Replace(w) = ev {
            let s = format_words(&w);
            if !s.is_empty() {
                final_lines.push(s);
            }
        }
    }
    let total_ms = run_t0.elapsed().as_secs_f64() * 1000.0;
    let audio_ms = samples.len() as f64 / SAMPLE_RATE as f64 * 1000.0;
    let rtf = total_ms / audio_ms;
    let mean_chunk_ms = chunk_latencies_ms.iter().sum::<f64>() / chunk_latencies_ms.len().max(1) as f64;
    let max_chunk_ms = chunk_latencies_ms.iter().copied().fold(0.0f64, f64::max);

    println!(
        "BENCH threads={} beam={} low_cpu={} load_ms={} audio_s={:.2} total_ms={:.1} rtf={:.4} mean_chunk_ms={:.2} max_chunk_ms={:.2} events_raw={} events_dedup={}",
        args.threads, args.beam, args.low_cpu, load_ms, audio_ms / 1000.0, total_ms, rtf, mean_chunk_ms, max_chunk_ms, emitted_raw, emitted_dedup
    );
    println!("TRANSCRIPT: {}", final_lines.join(" "));
    Ok(())
}

fn main() -> Result<(), Box<dyn std::error::Error>> {
    let args = Args::parse();

    if let Some(ref wav_path) = args.bench_wav {
        return run_benchmark(&args, wav_path);
    }

    eprintln!(
        "vlc-tinyasr-worker starting on 127.0.0.1:{} (lang={}, threads={}, beam={}, low_cpu={}, idle_timeout={}s)",
        args.port, args.lang, args.threads, args.beam, args.low_cpu, args.idle_timeout_secs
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
        let m = load_tinyasr_models(&model_path, &vad_path, args.threads)?;
        eprintln!("[model] available languages: {:?}", m.langs());
        Some(m)
    } else {
        return Err(format!(
            "Required TinyASR model files not found: {} and/or {}. Place model.tzf and silero_vad.onnx in models/, or run with --dry-run.",
            model_path.display(),
            vad_path.display()
        )
        .into());
    };

    let state = Arc::new(Mutex::new(SharedState::new()));
    let reply_tx: Arc<Mutex<Option<ReplyChannel>>> = Arc::new(Mutex::new(None));
    let shutdown = Arc::new(AtomicBool::new(false));
    let connected_clients = Arc::new(AtomicUsize::new(0));
    let next_client_id = Arc::new(AtomicU64::new(1));
    let epoch = Instant::now();
    let last_activity_ms = Arc::new(AtomicU64::new(0));

    let listener = TcpListener::bind(("127.0.0.1", args.port))?;
    listener.set_nonblocking(true)?;
    eprintln!("[ipc] listening on 127.0.0.1:{}", args.port);

    let state_ipc = Arc::clone(&state);
    let reply_ipc = Arc::clone(&reply_tx);
    let shutdown_ipc = Arc::clone(&shutdown);
    let clients_ipc = Arc::clone(&connected_clients);
    let next_id_ipc = Arc::clone(&next_client_id);
    let activity_ipc = Arc::clone(&last_activity_ms);
    let accept_thread = thread::spawn(move || {
        while !shutdown_ipc.load(Ordering::Relaxed) {
            match listener.accept() {
                Ok((stream, _addr)) => {
                    if clients_ipc.load(Ordering::SeqCst) >= MAX_CLIENTS {
                        eprintln!("[ipc] rejecting connection: max clients ({MAX_CLIENTS}) reached");
                        continue;
                    }
                    let _ = stream.set_nonblocking(false);
                    let id = next_id_ipc.fetch_add(1, Ordering::Relaxed);
                    let s = Arc::clone(&state_ipc);
                    let r = Arc::clone(&reply_ipc);
                    let sd = Arc::clone(&shutdown_ipc);
                    let cc = Arc::clone(&clients_ipc);
                    let la = Arc::clone(&activity_ipc);
                    thread::spawn(move || handle_client(id, stream, s, r, sd, cc, la, epoch));
                }
                Err(e) if e.kind() == io::ErrorKind::WouldBlock => {
                    thread::sleep(Duration::from_millis(25));
                }
                Err(e) => {
                    eprintln!("[ipc] accept error: {e}");
                    thread::sleep(Duration::from_millis(50));
                }
            }
        }
    });

    let mut chunk = Vec::<f32>::with_capacity(CHUNK_SAMPLES);
    let target_langs = [args.lang.as_str()];
    let mut session = models
        .as_ref()
        .map(|m| tinyasr::Session::new(m, &target_langs, build_session_options(args.beam, args.low_cpu)));
    let mut deduper = SubtitleDeduper::default();
    let mut committed_text = String::new();
    let idle_limit_ms = args.idle_timeout_secs.saturating_mul(1000);
    let sub_out_ref = args.subtitle_out.as_deref();

    while !shutdown.load(Ordering::Relaxed) {
        if idle_limit_ms > 0 && connected_clients.load(Ordering::SeqCst) == 0 {
            let now_ms = epoch.elapsed().as_millis() as u64;
            let last_ms = last_activity_ms.load(Ordering::Relaxed);
            if now_ms.saturating_sub(last_ms) >= idle_limit_ms {
                eprintln!("[idle] no VLC client for {}s — exiting cleanly", args.idle_timeout_secs);
                shutdown.store(true, Ordering::Relaxed);
                break;
            }
        }

        chunk.clear();
        let (pts_us, paused, did_reset) = {
            let mut guard = lock_recover(&state);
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
                session = Some(tinyasr::Session::new(
                    m,
                    &target_langs,
                    build_session_options(args.beam, args.low_cpu),
                ));
            }
            if deduper.should_emit("", true) {
                emit_subtitle(
                    sub_out_ref,
                    &SubtitleEvent {
                        pts_ms: pts_us / 1000,
                        text: String::new(),
                        is_final: true,
                        latency_ms: 0,
                    },
                    &reply_tx,
                );
            }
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
                        if deduper.should_emit(&s, true) {
                            committed_text = s.clone();
                            emit_subtitle(
                                sub_out_ref,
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
                        if deduper.should_emit(&s, true) {
                            committed_text = s.clone();
                            emit_subtitle(
                                sub_out_ref,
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
                        if deduper.should_emit(&display, false) {
                            emit_subtitle(
                                sub_out_ref,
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
                let text = format!("[dry-run] speech energy rms={rms:.3}");
                if deduper.should_emit(&text, false) {
                    emit_subtitle(
                        sub_out_ref,
                        &SubtitleEvent {
                            pts_ms: pts_us / 1000,
                            text,
                            is_final: false,
                            latency_ms: t0.elapsed().as_millis() as u64,
                        },
                        &reply_tx,
                    );
                }
            }
        }
    }

    if let Some(sess) = session.as_mut() {
        for ev in sess.finish() {
            if let tinyasr::Event::Commit(words) | tinyasr::Event::Replace(words) = ev {
                let s = format_words(&words);
                if deduper.should_emit(&s, true) {
                    emit_subtitle(
                        sub_out_ref,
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

    let _ = accept_thread.join();
    eprintln!("vlc-tinyasr-worker stopped.");
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn deduper_suppresses_duplicates_and_commit_flicker() {
        let mut d = SubtitleDeduper::default();
        assert!(d.should_emit("Hello world", false));
        assert!(!d.should_emit("Hello world", false));
        assert!(!d.should_emit("  Hello world  ", false));
        assert!(d.should_emit("Hello world.", true));
        // Suppress identical partial right after commit
        assert!(!d.should_emit("Hello world.", false));
        // Allow genuine new speech
        assert!(d.should_emit("Next sentence", false));
        // Clear emits once
        assert!(d.should_emit("", true));
        assert!(!d.should_emit("", true));
        assert!(!d.should_emit("", false));
    }

    #[test]
    fn packet_header_decodes_little_endian() {
        let mut buf = [0u8; 13];
        buf[0] = PKT_PCM_F32;
        buf[1..9].copy_from_slice(&1_234_567u64.to_le_bytes());
        buf[9..13].copy_from_slice(&6_400u32.to_le_bytes());
        let h = PacketHeader::decode(&buf);
        assert_eq!(h.pkt_type, PKT_PCM_F32);
        assert_eq!(h.pts_us, 1_234_567);
        assert_eq!(h.payload_len, 6_400);
    }

    #[test]
    fn pcm_decode_reports_misaligned_bytes() {
        let mut bytes = Vec::new();
        bytes.extend_from_slice(&0.5f32.to_le_bytes());
        bytes.extend_from_slice(&(-0.25f32).to_le_bytes());
        bytes.extend_from_slice(&[0xAA, 0xBB]); // 2 stray bytes
        let mut out = Vec::new();
        let dropped = decode_pcm_f32_le(&bytes, &mut out);
        assert_eq!(dropped, 2);
        assert_eq!(out, vec![0.5f32, -0.25f32]);
    }

    #[test]
    fn shared_state_bounds_queue_and_isolates_clients() {
        let mut st = SharedState::new();
        st.activate_client(1);
        assert!(st.reset_requested);
        st.reset_requested = false;

        let big = vec![0.1f32; MAX_BUFFER_SAMPLES + 500];
        st.push_pcm(1, &big, 999);
        assert_eq!(st.pcm_queue.len(), MAX_BUFFER_SAMPLES);
        assert_eq!(st.dropped_samples, 500);

        // Switching to client 2 clears stale PCM and ignores client 1 packets
        st.activate_client(2);
        assert_eq!(st.pcm_queue.len(), 0);
        assert!(st.reset_requested);
        st.push_pcm(1, &[1.0, 2.0], 1000);
        assert_eq!(st.pcm_queue.len(), 0);
        st.push_pcm(2, &[0.5, -0.5], 2000);
        assert_eq!(st.pcm_queue.len(), 2);
    }

    #[test]
    fn format_words_respects_join_flag() {
        let ws = vec![
            tinyasr::Word { text: "Hello".into(), start: 0.0, end: 0.3, join: false },
            tinyasr::Word { text: "world".into(), start: 0.3, end: 0.6, join: false },
            tinyasr::Word { text: "!".into(), start: 0.6, end: 0.7, join: true },
        ];
        assert_eq!(format_words(&ws), "Hello world!");
    }

    #[test]
    fn wav_parser_reads_mono_pcm16() {
        let mut wav = Vec::new();
        wav.extend_from_slice(b"RIFF");
        wav.extend_from_slice(&40u32.to_le_bytes());
        wav.extend_from_slice(b"WAVE");
        wav.extend_from_slice(b"fmt ");
        wav.extend_from_slice(&16u32.to_le_bytes());
        wav.extend_from_slice(&1u16.to_le_bytes()); // PCM
        wav.extend_from_slice(&1u16.to_le_bytes()); // mono
        wav.extend_from_slice(&16000u32.to_le_bytes());
        wav.extend_from_slice(&32000u32.to_le_bytes());
        wav.extend_from_slice(&2u16.to_le_bytes());
        wav.extend_from_slice(&16u16.to_le_bytes());
        wav.extend_from_slice(b"data");
        wav.extend_from_slice(&4u32.to_le_bytes());
        wav.extend_from_slice(&0i16.to_le_bytes());
        wav.extend_from_slice(&16384i16.to_le_bytes());
        let (sr, samples) = parse_wav_pcm16_mono(&wav).unwrap();
        assert_eq!(sr, 16000);
        assert_eq!(samples.len(), 2);
        assert!((samples[1] - 0.5).abs() < 1e-4);
    }
}
