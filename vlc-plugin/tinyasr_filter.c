/*
 * tinyasr_filter.c — VLC 3.0.x Audio Filter Plugin for Real-Time AI Subtitles
 *
 * Preserved working audio path:
 *   - Placed at SUBCAT_AUDIO_AFILTER (upstream of VLC aout volume/mute/softvol).
 *   - Accepts VLC_CODEC_FL32 with AOUT_FMTS_IDENTICAL + aout_FormatPrepare().
 *   - DoWork() returns p_block completely untouched (bit-identical playback).
 *   - Zero mutexes, zero heap allocations, zero socket I/O in DoWork().
 *   - Frees libvlccore-allocated pointers via msvcrt!free (prevents 0xc0000374).
 *
 * v0.2 engineering improvements:
 *   - C11 <stdatomic.h> acquire/release memory ordering on SPSC ring buffer.
 *   - Proper TCP reconnect on oversized/truncated subtitle frames.
 *   - Worker auto-restart with backoff if worker crashes/exits mid-session.
 *   - Zero hard-coded machine paths: resolves worker via VLC option,
 *     %LOCALAPPDATA%\TinyASR-VLC\worker_path.txt, or DLL-relative paths.
 *   - Exposes threads / beam / low-cpu options in VLC Preferences (defaults preserved).
 */

#ifdef HAVE_CONFIG_H
# include "config.h"
#endif

#ifndef MODULE_STRING
# define MODULE_STRING "tinyasr"
#endif

#ifdef _WIN32
# ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
# endif
# include <winsock2.h>
# include <ws2tcpip.h>
# include <windows.h>
# ifdef _MSC_VER
#  pragma comment(lib, "ws2_32.lib")
# endif
typedef SOCKET sock_t;
# define INVALID_SOCK INVALID_SOCKET
# define close_sock closesocket
static inline int tinyasr_wsapoll(struct pollfd *fds, unsigned long nfds, int timeout) {
    return WSAPoll(fds, (ULONG)nfds, timeout);
}
# define poll tinyasr_wsapoll
#endif

#include <vlc_common.h>
#include <vlc_plugin.h>
#include <vlc_aout.h>
#include <vlc_filter.h>
#include <vlc_block.h>
#include <vlc_playlist.h>
#include <vlc_input.h>
#include <vlc_vout.h>
#include <vlc_vout_osd.h>
#include <vlc_subpicture.h>

#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#ifndef _WIN32
# include <sys/socket.h>
# include <arpa/inet.h>
# include <unistd.h>
# include <fcntl.h>
typedef int sock_t;
# define INVALID_SOCK (-1)
# define close_sock close
#endif

#define TINYASR_DEFAULT_HOST    "127.0.0.1"
#define TINYASR_DEFAULT_PORT    47890
#define TINYASR_TARGET_RATE     16000
#define TINYASR_DEFAULT_THREADS 2
#define TINYASR_DEFAULT_BEAM    4

/* Lock-free SPSC ring buffer size (power of 2: ~4.096 s @ 16 kHz mono = 256 KB) */
#define RING_CAP   65536u
#define RING_MASK  (RING_CAP - 1u)
#define DRAIN_MAX  1600u /* 100 ms per TCP packet */

/* Wire protocol packet types (matches asr-worker/src/main.rs) */
#define PKT_PCM_F32   0x01
#define PKT_PAUSE     0x02
#define PKT_RESUME    0x03
#define PKT_RESET     0x04
#define PKT_SHUTDOWN  0x05

struct filter_sys_t {
    filter_t *p_filter;
    bool   enabled;
    int    port;
    int    threads;
    int    beam;
    bool   low_cpu;
    char  *lang;
    char  *worker_path;

    /* Audio-thread-only state */
    double   resample_pos;
    uint32_t sample_rate_in;
    uint16_t channels_in;
    mtime_t  last_pts;
    mtime_t  last_reset_ms;

    /* Cross-thread atomics */
    atomic_bool     stop_thread;
    atomic_bool     in_flush;
    atomic_bool     pending_reset;
    atomic_uint_fast64_t latest_pts_us;

    /* Lock-free SPSC ring buffer: DoWork produces ring_w, IoThread consumes ring_r */
    float pcm_ring[RING_CAP];
    atomic_uint_fast32_t ring_w;
    atomic_uint_fast32_t ring_r;

    vlc_mutex_t  osd_lock;
    vlc_thread_t io_thread;
    bool         thread_started;
};

static int  Open (vlc_object_t *);
static void Close(vlc_object_t *);
static block_t *DoWork(filter_t *, block_t *);
static void Flush(filter_t *);
static void *IoThread(void *data);

vlc_module_begin()
    set_shortname("TinyASR")
    set_description("TinyASR real-time AI subtitles (auto-start, pre-mute, lock-free, auto-OSD)")
    set_category(CAT_AUDIO)
    set_subcategory(SUBCAT_AUDIO_AFILTER)
    set_capability("audio filter", 0)
    add_bool("tinyasr-enable", true, "Enable TinyASR live subtitles",
             "Auto-start TinyASR worker and show live subtitles inside VLC", false)
    add_integer("tinyasr-port", TINYASR_DEFAULT_PORT, "TinyASR worker port",
                "Localhost TCP port where vlc-tinyasr-worker listens", false)
    add_string("tinyasr-lang", "en", "Recognition language",
               "ISO language code passed to TinyASR (e.g. en, ru, uk)", false)
    add_string("tinyasr-worker-path", "", "TinyASR worker executable",
               "Optional full path to vlc-tinyasr-worker.exe (leave empty for auto-detection)", false)
    add_integer_with_range("tinyasr-threads", TINYASR_DEFAULT_THREADS, 1, 16,
                           "CPU inference threads",
                           "Number of CPU threads used by the TinyASR worker", false)
    add_integer_with_range("tinyasr-beam", TINYASR_DEFAULT_BEAM, 1, 8,
                           "Beam width",
                           "Full-context decode beam width (1 = fastest, 4 = default)", false)
    add_bool("tinyasr-low-cpu", false, "Low CPU mode",
             "Use greedy decoding on mid-sentence refreshes and full beam at sentence end", false)
    set_callbacks(Open, Close)
vlc_module_end()

/*
 * VLC 3.0.24 on Windows uses msvcrt.dll, whereas MinGW-w64 WinLibs UCRT uses
 * api-ms-win-crt-heap-l1-1-0.dll. Always free libvlccore-allocated pointers
 * with msvcrt!free to prevent STATUS_HEAP_CORRUPTION (0xc0000374).
 */
static void vlc_crt_free(void *ptr)
{
    if (!ptr)
        return;
#ifdef _WIN32
    typedef void (__cdecl *msvcrt_free_fn)(void *);
    static msvcrt_free_fn fn = NULL;
    if (!fn) {
        HMODULE h = GetModuleHandleA("msvcrt.dll");
        if (h)
            fn = (msvcrt_free_fn)(void *)GetProcAddress(h, "free");
    }
    if (fn) {
        fn(ptr);
        return;
    }
#endif
    free(ptr);
}

#ifdef _WIN32
static bool file_exists(const char *path)
{
    if (!path || !*path)
        return false;
    DWORD attrs = GetFileAttributesA(path);
    return attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY);
}

/* Strip trailing whitespace / CR / LF from a line read out of worker_path.txt */
static void trim_trailing(char *s)
{
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == '\r' || s[len - 1] == '\n' ||
                       s[len - 1] == ' '  || s[len - 1] == '\t')) {
        s[--len] = '\0';
    }
}

/*
 * Resolves vlc-tinyasr-worker.exe without hard-coded user paths:
 *   1. Explicit VLC preference `tinyasr-worker-path`
 *   2. %LOCALAPPDATA%\TinyASR-VLC\worker_path.txt (written by Install_TinyASR_VLC.bat)
 *   3. Locations relative to this plugin DLL (portable or dev layout)
 *   4. %LOCALAPPDATA%\TinyASR-VLC\vlc-tinyasr-worker.exe
 */
static bool resolve_worker_path(const char *configured, char *out, size_t out_cap)
{
    if (configured && *configured && file_exists(configured)) {
        snprintf(out, out_cap, "%s", configured);
        return true;
    }

    char local_app[MAX_PATH];
    DWORD la_len = GetEnvironmentVariableA("LOCALAPPDATA", local_app, MAX_PATH);
    if (la_len > 0 && la_len < MAX_PATH) {
        char cfg_file[MAX_PATH];
        snprintf(cfg_file, sizeof(cfg_file), "%s\\TinyASR-VLC\\worker_path.txt", local_app);
        FILE *f = fopen(cfg_file, "r");
        if (f) {
            char line[MAX_PATH];
            if (fgets(line, sizeof(line), f)) {
                trim_trailing(line);
                if (file_exists(line)) {
                    fclose(f);
                    snprintf(out, out_cap, "%s", line);
                    return true;
                }
            }
            fclose(f);
        }

        char installed_worker[MAX_PATH];
        snprintf(installed_worker, sizeof(installed_worker),
                 "%s\\TinyASR-VLC\\vlc-tinyasr-worker.exe", local_app);
        if (file_exists(installed_worker)) {
            snprintf(out, out_cap, "%s", installed_worker);
            return true;
        }
    }

    HMODULE hm = NULL;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)&resolve_worker_path, &hm) && hm) {
        char dll_path[MAX_PATH];
        DWORD n = GetModuleFileNameA(hm, dll_path, MAX_PATH);
        if (n > 0 && n < MAX_PATH) {
            char *slash = strrchr(dll_path, '\\');
            if (slash) {
                *slash = '\0';
                const char *rel_candidates[] = {
                    "%s\\vlc-tinyasr-worker.exe",
                    "%s\\tinyasr\\vlc-tinyasr-worker.exe",
                    "%s\\..\\tinyasr\\vlc-tinyasr-worker.exe",
                    "%s\\..\\..\\tinyasr\\vlc-tinyasr-worker.exe",
                };
                for (size_t i = 0; i < sizeof(rel_candidates) / sizeof(rel_candidates[0]); i++) {
                    char cand[MAX_PATH];
                    snprintf(cand, sizeof(cand), rel_candidates[i], dll_path);
                    if (file_exists(cand)) {
                        snprintf(out, out_cap, "%s", cand);
                        return true;
                    }
                }
            }
        }
    }

    out[0] = '\0';
    return false;
}

static void spawn_worker_hidden(filter_sys_t *p_sys)
{
    filter_t *p_filter = p_sys->p_filter;
    char exe_path[MAX_PATH];
    if (!resolve_worker_path(p_sys->worker_path, exe_path, sizeof(exe_path))) {
        msg_Warn(p_filter,
                 "TinyASR worker executable not found. Run Install_TinyASR_VLC.bat or set tinyasr-worker-path.");
        return;
    }

    char cmdline[1024];
    snprintf(cmdline, sizeof(cmdline),
             "\"%s\" --port %d --lang %s --threads %d --beam %d%s",
             exe_path,
             p_sys->port,
             (p_sys->lang && *p_sys->lang) ? p_sys->lang : "en",
             p_sys->threads,
             p_sys->beam,
             p_sys->low_cpu ? " --low-cpu" : "");

    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    ZeroMemory(&pi, sizeof(pi));

    if (CreateProcessA(NULL, cmdline, NULL, NULL, FALSE,
                       CREATE_NO_WINDOW | DETACHED_PROCESS,
                       NULL, NULL, &si, &pi)) {
        msg_Info(p_filter, "TinyASR auto-started worker: %s", cmdline);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    } else {
        msg_Warn(p_filter, "TinyASR failed to start worker (Win32 error %lu)", GetLastError());
    }
}
#endif

static sock_t connect_worker(const char *host, int port)
{
#ifdef _WIN32
    static atomic_bool wsa_init = false;
    if (!atomic_load_explicit(&wsa_init, memory_order_relaxed)) {
        WSADATA wsa;
        if (WSAStartup(MAKEWORD(2, 2), &wsa) == 0)
            atomic_store_explicit(&wsa_init, true, memory_order_relaxed);
    }
#endif
    sock_t s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCK)
        return INVALID_SOCK;

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &addr.sin_addr) != 1) {
        close_sock(s);
        return INVALID_SOCK;
    }

    if (connect(s, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close_sock(s);
        return INVALID_SOCK;
    }

#ifdef _WIN32
    int nodelay = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&nodelay, sizeof(nodelay));
    DWORD rcv_timeout = 20;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&rcv_timeout, sizeof(rcv_timeout));
    DWORD snd_timeout = 200;
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&snd_timeout, sizeof(snd_timeout));
#endif
    return s;
}

static playlist_t *hold_playlist(vlc_object_t *p_obj)
{
    vlc_object_t *cur = p_obj;
    while (cur != NULL) {
        if (cur->obj.object_type && strcmp(cur->obj.object_type, "playlist") == 0) {
            return (playlist_t *)vlc_object_hold(cur);
        }
        cur = cur->obj.parent;
    }
    return NULL;
}

static vlc_tick_t osd_duration_for_text(const char *text)
{
    size_t len = strlen(text);
    /* 2.5 s minimum, +45 ms per character, capped at 6.0 s */
    uint64_t us = 2500000ULL + (uint64_t)len * 45000ULL;
    if (us > 6000000ULL)
        us = 6000000ULL;
    return (vlc_tick_t)us;
}

static void show_vlc_osd(filter_sys_t *p_sys, const char *text)
{
    if (!p_sys ||
        atomic_load_explicit(&p_sys->stop_thread, memory_order_acquire) ||
        atomic_load_explicit(&p_sys->in_flush, memory_order_acquire))
        return;

    vlc_mutex_lock(&p_sys->osd_lock);
    if (atomic_load_explicit(&p_sys->stop_thread, memory_order_acquire) ||
        atomic_load_explicit(&p_sys->in_flush, memory_order_acquire) ||
        !p_sys->p_filter) {
        vlc_mutex_unlock(&p_sys->osd_lock);
        return;
    }

    playlist_t *p_pl = hold_playlist(VLC_OBJECT(p_sys->p_filter));
    if (p_pl) {
        input_thread_t *p_input = playlist_CurrentInput(p_pl);
        if (p_input) {
            if (!atomic_load_explicit(&p_sys->in_flush, memory_order_acquire) &&
                !atomic_load_explicit(&p_sys->stop_thread, memory_order_acquire)) {
                vout_thread_t **pp_vout = NULL;
                size_t i_vout = 0;
                if (input_Control(p_input, INPUT_GET_VOUTS, &pp_vout, &i_vout) == VLC_SUCCESS) {
                    for (size_t i = 0; i < i_vout; i++) {
                        if (i == 0 && pp_vout[i]) {
                            if (text && text[0] != '\0') {
                                vout_OSDText(pp_vout[i], VOUT_SPU_CHANNEL_OSD,
                                             SUBPICTURE_ALIGN_BOTTOM,
                                             osd_duration_for_text(text), text);
                            } else {
                                vout_OSDText(pp_vout[i], VOUT_SPU_CHANNEL_OSD,
                                             SUBPICTURE_ALIGN_BOTTOM, 1000, " ");
                            }
                        }
                        if (pp_vout[i])
                            vlc_object_release(pp_vout[i]);
                    }
                    vlc_crt_free(pp_vout);
                }
            }
            vlc_object_release(p_input);
        }
        vlc_object_release(p_pl);
    }

    vlc_mutex_unlock(&p_sys->osd_lock);
}

static bool send_all(sock_t s, const uint8_t *buf, size_t n)
{
    size_t sent = 0;
    while (sent < n) {
        int r = send(s, (const char *)(buf + sent), (int)(n - sent), 0);
        if (r <= 0)
            return false;
        sent += (size_t)r;
    }
    return true;
}

static bool send_packet_io(sock_t s, uint8_t type, uint64_t pts_us,
                           const void *payload, uint32_t len)
{
    uint8_t header[13];
    header[0] = type;
    memcpy(header + 1, &pts_us, 8);
    memcpy(header + 9, &len, 4);
    if (!send_all(s, header, sizeof(header)))
        return false;
    if (len > 0 && payload != NULL) {
        if (!send_all(s, (const uint8_t *)payload, len))
            return false;
    }
    return true;
}

/*
 * Returns:
 *   1  = exact n bytes read
 *   0  = nothing available yet (clean timeout with 0 bytes read)
 *  -1  = fatal error, disconnect, or truncated mid-frame timeout (must reconnect)
 */
static int recv_exact_io(sock_t s, uint8_t *buf, size_t n, filter_sys_t *p_sys, bool allow_empty_timeout)
{
    size_t got = 0;
    int retries = 0;
    while (got < n && !atomic_load_explicit(&p_sys->stop_thread, memory_order_acquire)) {
        int r = recv(s, (char *)(buf + got), (int)(n - got), 0);
        if (r > 0) {
            got += (size_t)r;
            retries = 0;
        } else if (r == 0) {
            return -1;
        } else {
#ifdef _WIN32
            int err = WSAGetLastError();
            if (err == WSAETIMEDOUT || err == WSAEWOULDBLOCK) {
                if (got == 0 && allow_empty_timeout)
                    return 0;
                if (++retries > 25) /* >500 ms stalled mid-frame -> reconnect */
                    return -1;
                continue;
            }
#endif
            return -1;
        }
    }
    return (got == n) ? 1 : -1;
}

/* Single background thread: owns TCP socket, drains PCM ring, auto-restarts worker, shows OSD */
static void *IoThread(void *data)
{
    filter_sys_t *p_sys = (filter_sys_t *)data;
    filter_t *p_filter = p_sys->p_filter;
    float drain_buf[DRAIN_MAX];
    char *text_buf = NULL;
    size_t text_cap = 0;
    sock_t s = INVALID_SOCK;
    mtime_t next_spawn_ms = 0;
    mtime_t spawn_backoff_ms = 2000;

    while (!atomic_load_explicit(&p_sys->stop_thread, memory_order_acquire)) {
        if (s == INVALID_SOCK) {
            s = connect_worker(TINYASR_DEFAULT_HOST, p_sys->port);
            if (s == INVALID_SOCK) {
                mtime_t now_ms = mdate() / 1000;
                if (now_ms >= next_spawn_ms) {
#ifdef _WIN32
                    spawn_worker_hidden(p_sys);
#endif
                    next_spawn_ms = now_ms + spawn_backoff_ms;
                    if (spawn_backoff_ms < 30000)
                        spawn_backoff_ms *= 2;
                }
                Sleep(300);
                continue;
            }
            spawn_backoff_ms = 2000;
            next_spawn_ms = 0;
            msg_Info(p_filter, "TinyASR connected to worker on %s:%d (v0.2 lock-free, auto-OSD)",
                     TINYASR_DEFAULT_HOST, p_sys->port);
        }

        /* 1. Forward seek/reset if requested */
        if (atomic_exchange_explicit(&p_sys->pending_reset, false, memory_order_acq_rel)) {
            uint_fast32_t w_snap = atomic_load_explicit(&p_sys->ring_w, memory_order_acquire);
            atomic_store_explicit(&p_sys->ring_r, w_snap, memory_order_release);
            uint64_t pts = (uint64_t)atomic_load_explicit(&p_sys->latest_pts_us, memory_order_relaxed);
            if (!send_packet_io(s, PKT_RESET, pts, NULL, 0)) {
                close_sock(s);
                s = INVALID_SOCK;
                continue;
            }
        }

        /* 2. Drain lock-free PCM ring buffer to worker */
        uint_fast32_t r = atomic_load_explicit(&p_sys->ring_r, memory_order_relaxed);
        uint_fast32_t w = atomic_load_explicit(&p_sys->ring_w, memory_order_acquire);
        uint32_t avail = (uint32_t)(w - r);
        bool sent_any = false;
        while (avail > 0 && !atomic_load_explicit(&p_sys->stop_thread, memory_order_acquire)) {
            uint32_t n = avail > DRAIN_MAX ? DRAIN_MAX : avail;
            for (uint32_t i = 0; i < n; i++) {
                drain_buf[i] = p_sys->pcm_ring[(r + i) & RING_MASK];
            }
            r += n;
            atomic_store_explicit(&p_sys->ring_r, r, memory_order_release);
            avail -= n;
            sent_any = true;
            uint64_t pts = (uint64_t)atomic_load_explicit(&p_sys->latest_pts_us, memory_order_relaxed);
            if (!send_packet_io(s, PKT_PCM_F32, pts, drain_buf, (uint32_t)(n * sizeof(float)))) {
                close_sock(s);
                s = INVALID_SOCK;
                break;
            }
        }
        if (s == INVALID_SOCK)
            continue;

        /* 3. Non-blocking poll for subtitle reply frame: [u32 len_le][utf8 bytes] */
        uint8_t len_buf[4];
        int rc = recv_exact_io(s, len_buf, 4, p_sys, true);
        if (rc == 1) {
            uint32_t text_len = 0;
            memcpy(&text_len, len_buf, 4);
            if (text_len > 65536) {
                msg_Warn(p_filter, "TinyASR oversized reply (%u bytes); reconnecting", text_len);
                close_sock(s);
                s = INVALID_SOCK;
                continue;
            }
            if ((size_t)text_len + 1 > text_cap) {
                size_t new_cap = (size_t)text_len + 1;
                if (new_cap < 512)
                    new_cap = 512;
                char *nb = (char *)realloc(text_buf, new_cap);
                if (!nb) {
                    close_sock(s);
                    s = INVALID_SOCK;
                    continue;
                }
                text_buf = nb;
                text_cap = new_cap;
            }
            int body_rc = (text_len == 0) ? 1 : recv_exact_io(s, (uint8_t *)text_buf, text_len, p_sys, false);
            if (body_rc == 1) {
                text_buf[text_len] = '\0';
                show_vlc_osd(p_sys, text_buf);
            } else {
                close_sock(s);
                s = INVALID_SOCK;
                continue;
            }
        } else if (rc == -1) {
            close_sock(s);
            s = INVALID_SOCK;
            continue;
        } else if (!sent_any) {
            Sleep(10);
        }
    }

    free(text_buf);
    if (s != INVALID_SOCK) {
        close_sock(s);
    }
    return NULL;
}

/*
 * Safe replacement for VLC's inline var_InheritString():
 * VLC's header frees empty strings ("") using the plugin's CRT free() (UCRT),
 * which crashes (0xc0000374) because libvlccore.dll allocates on msvcrt.dll!
 */
static char *vlc_inherit_string_safe(vlc_object_t *p_obj, const char *name)
{
    vlc_value_t val;
    val.psz_string = NULL;
    if (var_Inherit(p_obj, name, VLC_VAR_STRING, &val) != VLC_SUCCESS)
        return NULL;
    if (val.psz_string && val.psz_string[0] == '\0') {
        vlc_crt_free(val.psz_string);
        return NULL;
    }
    return val.psz_string;
}

static int Open(vlc_object_t *p_this)
{
    filter_t *p_filter = (filter_t *)p_this;

    /* PRESERVED WORKING AUDIO NEGOTIATION (matches VLC audiobargraph_a.c):
     * Enforce identical FL32 input/output formats so VLC's aout never
     * misinterprets frame sizes, channel counts, or sample rates. */
    if (p_filter->fmt_in.audio.i_format != VLC_CODEC_FL32)
        return VLC_EGENERIC;

    if (!AOUT_FMTS_IDENTICAL(&p_filter->fmt_in.audio, &p_filter->fmt_out.audio)) {
        p_filter->fmt_out.audio = p_filter->fmt_in.audio;
    }
    p_filter->fmt_in.audio.i_format = VLC_CODEC_FL32;
    p_filter->fmt_out.audio.i_format = VLC_CODEC_FL32;
    aout_FormatPrepare(&p_filter->fmt_in.audio);
    aout_FormatPrepare(&p_filter->fmt_out.audio);

    filter_sys_t *p_sys = calloc(1, sizeof(*p_sys));
    if (!p_sys)
        return VLC_ENOMEM;

    p_sys->p_filter = p_filter;
    p_sys->enabled = var_InheritBool(p_filter, "tinyasr-enable");
    p_sys->port = (int)var_InheritInteger(p_filter, "tinyasr-port");
    p_sys->threads = (int)var_InheritInteger(p_filter, "tinyasr-threads");
    p_sys->beam = (int)var_InheritInteger(p_filter, "tinyasr-beam");
    p_sys->low_cpu = var_InheritBool(p_filter, "tinyasr-low-cpu");
    p_sys->lang = vlc_inherit_string_safe(VLC_OBJECT(p_filter), "tinyasr-lang");
    p_sys->worker_path = vlc_inherit_string_safe(VLC_OBJECT(p_filter), "tinyasr-worker-path");
    p_sys->sample_rate_in = p_filter->fmt_in.audio.i_rate;
    p_sys->channels_in = aout_FormatNbChannels(&p_filter->fmt_in.audio);
    p_sys->last_pts = VLC_TS_INVALID;
    p_sys->last_reset_ms = 0;

    atomic_init(&p_sys->stop_thread, false);
    atomic_init(&p_sys->in_flush, false);
    atomic_init(&p_sys->pending_reset, false);
    atomic_init(&p_sys->latest_pts_us, 0);
    atomic_init(&p_sys->ring_w, 0);
    atomic_init(&p_sys->ring_r, 0);

    vlc_mutex_init(&p_sys->osd_lock);

    if (p_sys->enabled) {
        if (vlc_clone(&p_sys->io_thread, IoThread, p_sys, VLC_THREAD_PRIORITY_LOW) == 0) {
            p_sys->thread_started = true;
        }
    }

    p_filter->p_sys = p_sys;
    p_filter->pf_audio_filter = DoWork;
    p_filter->pf_flush = Flush;
    return VLC_SUCCESS;
}

static void Flush(filter_t *p_filter)
{
    filter_sys_t *p_sys = (filter_sys_t *)p_filter->p_sys;
    if (!p_sys)
        return;

    atomic_store_explicit(&p_sys->in_flush, true, memory_order_release);
    p_sys->resample_pos = 0.0;
    p_sys->last_pts = VLC_TS_INVALID;

    mtime_t now_ms = mdate() / 1000;
    if (now_ms - p_sys->last_reset_ms >= 200) {
        p_sys->last_reset_ms = now_ms;
        atomic_store_explicit(&p_sys->pending_reset, true, memory_order_release);
    }

    atomic_store_explicit(&p_sys->in_flush, false, memory_order_release);
}

/*
 * REAL-TIME AUDIO THREAD (PRESERVED):
 * Zero mutexes, zero heap allocations, zero socket calls.
 * Always returns p_block untouched immediately.
 */
static block_t *DoWork(filter_t *p_filter, block_t *p_block)
{
    filter_sys_t *p_sys = (filter_sys_t *)p_filter->p_sys;
    if (!p_sys || !p_sys->enabled || !p_block ||
        atomic_load_explicit(&p_sys->in_flush, memory_order_acquire))
        return p_block;

    if (p_sys->sample_rate_in == 0 || p_block->i_nb_samples == 0 || !p_block->p_buffer)
        return p_block;

    const float *samples = (const float *)p_block->p_buffer;
    const size_t ch = p_sys->channels_in > 0 ? p_sys->channels_in : 1;
    const size_t frames = p_block->i_nb_samples;

    if (p_sys->last_pts != VLC_TS_INVALID && p_block->i_pts != VLC_TS_INVALID) {
        mtime_t diff = p_block->i_pts - p_sys->last_pts;
        if (diff < -250000 || diff > 1000000) {
            p_sys->resample_pos = 0.0;
            mtime_t now_ms = mdate() / 1000;
            if (now_ms - p_sys->last_reset_ms >= 250) {
                p_sys->last_reset_ms = now_ms;
                atomic_store_explicit(&p_sys->pending_reset, true, memory_order_release);
            }
        }
    }
    p_sys->last_pts = p_block->i_pts;
    if (p_block->i_pts != VLC_TS_INVALID) {
        atomic_store_explicit(&p_sys->latest_pts_us, (uint64_t)p_block->i_pts, memory_order_relaxed);
    }

    const double ratio = (double)p_sys->sample_rate_in / (double)TINYASR_TARGET_RATE;
    if (ratio <= 0.0)
        return p_block;

    if (p_sys->resample_pos < 0.0 || p_sys->resample_pos > ratio)
        p_sys->resample_pos = 0.0;

    uint_fast32_t w = atomic_load_explicit(&p_sys->ring_w, memory_order_relaxed);
    uint_fast32_t r = atomic_load_explicit(&p_sys->ring_r, memory_order_acquire);
    uint32_t free_space = RING_CAP - (uint32_t)(w - r);

    double pos = p_sys->resample_pos;
    while (pos < (double)frames && free_space > 0) {
        size_t idx = (size_t)pos;
        if (idx >= frames)
            break;
        float sum = 0.0f;
        for (size_t c = 0; c < ch; c++) {
            sum += samples[idx * ch + c];
        }
        p_sys->pcm_ring[w & RING_MASK] = sum / (float)ch;
        w++;
        free_space--;
        pos += ratio;
    }
    atomic_store_explicit(&p_sys->ring_w, w, memory_order_release);

    p_sys->resample_pos = pos - (double)frames;
    if (p_sys->resample_pos < 0.0)
        p_sys->resample_pos = 0.0;

    return p_block;
}

static void Close(vlc_object_t *p_this)
{
    filter_t *p_filter = (filter_t *)p_this;
    filter_sys_t *p_sys = (filter_sys_t *)p_filter->p_sys;
    if (!p_sys)
        return;

    atomic_store_explicit(&p_sys->stop_thread, true, memory_order_release);
    atomic_store_explicit(&p_sys->in_flush, true, memory_order_release);

    if (p_sys->thread_started) {
        vlc_join(p_sys->io_thread, NULL);
    }

    vlc_mutex_lock(&p_sys->osd_lock);
    p_sys->p_filter = NULL;
    vlc_mutex_unlock(&p_sys->osd_lock);

    vlc_mutex_destroy(&p_sys->osd_lock);
    vlc_crt_free(p_sys->lang);
    vlc_crt_free(p_sys->worker_path);
    free(p_sys);
}
