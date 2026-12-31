/*
 * tinyasr_filter.c — VLC 3.0.x Audio Filter Plugin for Real-Time AI Subtitles
 *
 * Features:
 *   1. Captures decoded PCM audio BEFORE VLC's aout volume/mute/softvol stage
 *      (works at volume 0%, muted, or without audio hardware).
 *   2. Zero-glitch lock-free audio path: DoWork() ONLY writes resampled 16 kHz
 *      mono floats into a fixed SPSC ring buffer (no mutex, no malloc, no socket
 *      I/O on VLC's real-time audio thread).
 *   3. Automatically spawns `vlc-tinyasr-worker.exe` silently (CREATE_NO_WINDOW)
 *      if not already running, streams PCM from IoThread, and renders captions
 *      natively inside VLC via vout_OSDText().
 *   4. UCRT/MSVCRT heap-safe: frees libvlccore-allocated pointers via msvcrt!free.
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
# define poll(fds, nfds, timeout) WSAPoll((fds), (ULONG)(nfds), (timeout))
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

#define TINYASR_DEFAULT_HOST "127.0.0.1"
#define TINYASR_DEFAULT_PORT 47890
#define TINYASR_TARGET_RATE  16000
#define TINYASR_DEFAULT_WORKER "j:\\Git repo\\VLC-TinyASR-Live-Subtitles\\target\\release\\vlc-tinyasr-worker.exe"

/* Lock-free SPSC ring buffer size (power of 2: ~4 seconds @ 16 kHz mono = 256 KB) */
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
    sock_t sock;
    bool   enabled;
    volatile bool stop_thread;
    volatile bool in_flush;
    volatile bool pending_reset;
    volatile uint64_t latest_pts_us;
    int    port;
    char  *lang;
    char  *worker_path;
    double resample_pos;
    uint32_t sample_rate_in;
    uint16_t channels_in;
    mtime_t last_pts;
    mtime_t last_reset_ms;

    /* Lock-free SPSC ring buffer: DoWork produces, IoThread consumes */
    float pcm_ring[RING_CAP];
    volatile uint32_t ring_w;
    volatile uint32_t ring_r;

    vlc_mutex_t osd_lock;
    vlc_thread_t io_thread;
    bool thread_started;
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
    add_string("tinyasr-worker-path", TINYASR_DEFAULT_WORKER, "TinyASR worker executable",
               "Full path to vlc-tinyasr-worker.exe (auto-started if not running)", false)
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

static sock_t connect_worker(const char *host, int port)
{
#ifdef _WIN32
    static bool wsa_init = false;
    if (!wsa_init) {
        WSADATA wsa;
        if (WSAStartup(MAKEWORD(2, 2), &wsa) == 0)
            wsa_init = true;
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
    DWORD rcv_timeout = 20; /* short poll timeout so IoThread drains PCM smoothly */
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&rcv_timeout, sizeof(rcv_timeout));
#endif
    return s;
}

#ifdef _WIN32
static void spawn_worker_hidden(filter_t *p_filter, const char *exe_path, int port, const char *lang)
{
    if (!exe_path || !*exe_path)
        return;

    DWORD attrs = GetFileAttributesA(exe_path);
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        msg_Warn(p_filter, "TinyASR worker not found at: %s", exe_path);
        return;
    }

    char cmdline[1024];
    snprintf(cmdline, sizeof(cmdline), "\"%s\" --port %d --lang %s --threads 2",
             exe_path, port, (lang && *lang) ? lang : "en");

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
    }
}
#endif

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

static void show_vlc_osd(filter_sys_t *p_sys, const char *text)
{
    if (!p_sys || p_sys->stop_thread || p_sys->in_flush)
        return;

    vlc_mutex_lock(&p_sys->osd_lock);
    if (p_sys->stop_thread || p_sys->in_flush || !p_sys->p_filter) {
        vlc_mutex_unlock(&p_sys->osd_lock);
        return;
    }

    playlist_t *p_pl = hold_playlist(VLC_OBJECT(p_sys->p_filter));
    if (p_pl) {
        input_thread_t *p_input = playlist_CurrentInput(p_pl);
        if (p_input) {
            if (!p_sys->in_flush && !p_sys->stop_thread) {
                vout_thread_t **pp_vout = NULL;
                size_t i_vout = 0;
                if (input_Control(p_input, INPUT_GET_VOUTS, &pp_vout, &i_vout) == VLC_SUCCESS) {
                    for (size_t i = 0; i < i_vout; i++) {
                        if (i == 0 && pp_vout[i]) {
                            if (text && text[0] != '\0') {
                                vout_OSDText(pp_vout[i], VOUT_SPU_CHANNEL_OSD,
                                             SUBPICTURE_ALIGN_BOTTOM, 4000000, text);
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

static bool recv_exact_nonblock(sock_t s, uint8_t *buf, size_t n, volatile bool *stop)
{
    size_t got = 0;
    while (got < n && !(*stop)) {
        int r = recv(s, (char *)(buf + got), (int)(n - got), 0);
        if (r > 0) {
            got += (size_t)r;
        } else if (r == 0) {
            return false;
        } else {
#ifdef _WIN32
            int err = WSAGetLastError();
            if (err == WSAETIMEDOUT || err == WSAEWOULDBLOCK) {
                if (got == 0)
                    return false; /* no message ready yet */
                continue;
            }
#endif
            return false;
        }
    }
    return got == n;
}

/* Single background thread: owns the TCP socket, drains PCM ring, shows OSD */
static void *IoThread(void *data)
{
    filter_sys_t *p_sys = (filter_sys_t *)data;
    filter_t *p_filter = p_sys->p_filter;
    bool tried_spawn = false;
    float drain_buf[DRAIN_MAX];
    sock_t s = INVALID_SOCK;

    while (!p_sys->stop_thread) {
        if (s == INVALID_SOCK) {
            s = connect_worker(TINYASR_DEFAULT_HOST, p_sys->port);
            if (s == INVALID_SOCK) {
                if (!tried_spawn) {
                    tried_spawn = true;
#ifdef _WIN32
                    spawn_worker_hidden(p_filter, p_sys->worker_path, p_sys->port, p_sys->lang);
#endif
                }
                msleep(350000);
                continue;
            }
            msg_Info(p_filter, "TinyASR connected to worker on %s:%d (lock-free, auto-OSD)",
                     TINYASR_DEFAULT_HOST, p_sys->port);
        }

        /* 1. Forward seek/reset if requested */
        if (p_sys->pending_reset) {
            p_sys->pending_reset = false;
            p_sys->ring_r = p_sys->ring_w; /* drop stale buffered audio */
            if (!send_packet_io(s, PKT_RESET, p_sys->latest_pts_us, NULL, 0)) {
                close_sock(s);
                s = INVALID_SOCK;
                continue;
            }
        }

        /* 2. Drain lock-free PCM ring buffer to worker */
        uint32_t r = p_sys->ring_r;
        uint32_t w = p_sys->ring_w;
        uint32_t avail = (w - r);
        uint32_t sent_any = 0;
        while (avail > 0 && !p_sys->stop_thread) {
            uint32_t n = avail > DRAIN_MAX ? DRAIN_MAX : avail;
            for (uint32_t i = 0; i < n; i++) {
                drain_buf[i] = p_sys->pcm_ring[(r + i) & RING_MASK];
            }
            r += n;
            p_sys->ring_r = r;
            avail -= n;
            sent_any = 1;
            if (!send_packet_io(s, PKT_PCM_F32, p_sys->latest_pts_us,
                                drain_buf, (uint32_t)(n * sizeof(float)))) {
                close_sock(s);
                s = INVALID_SOCK;
                break;
            }
        }
        if (s == INVALID_SOCK)
            continue;

        /* 3. Non-blocking poll for any subtitle reply from worker */
        uint8_t len_buf[4];
        if (recv_exact_nonblock(s, len_buf, 4, &p_sys->stop_thread)) {
            uint32_t text_len = 0;
            memcpy(&text_len, len_buf, 4);
            if (text_len <= 65536) {
                char *text = (char *)malloc((size_t)text_len + 1);
                if (text) {
                    bool ok = (text_len == 0) ||
                              recv_exact_nonblock(s, (uint8_t *)text, text_len, &p_sys->stop_thread);
                    if (ok && !p_sys->stop_thread && !p_sys->in_flush) {
                        text[text_len] = '\0';
                        show_vlc_osd(p_sys, text);
                    }
                    free(text);
                }
            }
        } else if (!sent_any) {
            /* Nothing to send or receive; brief yield */
            Sleep(10);
        }
    }

    if (s != INVALID_SOCK) {
        close_sock(s);
    }
    return NULL;
}

static int Open(vlc_object_t *p_this)
{
    filter_t *p_filter = (filter_t *)p_this;

    /* Match VLC's audiobargraph_a.c exact pass-through negotiation:
     * force identical FL32 input/output formats so VLC's aout never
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
    p_sys->lang = var_InheritString(p_filter, "tinyasr-lang");
    p_sys->worker_path = var_InheritString(p_filter, "tinyasr-worker-path");
    p_sys->sample_rate_in = p_filter->fmt_in.audio.i_rate;
    p_sys->channels_in = aout_FormatNbChannels(&p_filter->fmt_in.audio);
    p_sys->sock = INVALID_SOCK;
    p_sys->last_pts = VLC_TS_INVALID;
    p_sys->last_reset_ms = 0;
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

    p_sys->in_flush = true;
    p_sys->resample_pos = 0.0;
    p_sys->last_pts = VLC_TS_INVALID;

    mtime_t now_ms = mdate() / 1000;
    if (now_ms - p_sys->last_reset_ms >= 200) {
        p_sys->last_reset_ms = now_ms;
        p_sys->pending_reset = true;
    }

    p_sys->in_flush = false;
}

/*
 * REAL-TIME AUDIO THREAD:
 * Zero mutexes, zero heap allocations, zero socket calls.
 * Always returns p_block untouched immediately.
 */
static block_t *DoWork(filter_t *p_filter, block_t *p_block)
{
    filter_sys_t *p_sys = (filter_sys_t *)p_filter->p_sys;
    if (!p_sys || !p_sys->enabled || !p_block || p_sys->in_flush)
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
                p_sys->pending_reset = true;
            }
        }
    }
    p_sys->last_pts = p_block->i_pts;
    if (p_block->i_pts != VLC_TS_INVALID) {
        p_sys->latest_pts_us = (uint64_t)p_block->i_pts;
    }

    const double ratio = (double)p_sys->sample_rate_in / (double)TINYASR_TARGET_RATE;
    if (ratio <= 0.0)
        return p_block;

    if (p_sys->resample_pos < 0.0 || p_sys->resample_pos > ratio)
        p_sys->resample_pos = 0.0;

    uint32_t w = p_sys->ring_w;
    uint32_t r = p_sys->ring_r;
    uint32_t free_space = RING_CAP - (w - r);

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
    p_sys->ring_w = w;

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

    p_sys->stop_thread = true;
    p_sys->in_flush = true;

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
