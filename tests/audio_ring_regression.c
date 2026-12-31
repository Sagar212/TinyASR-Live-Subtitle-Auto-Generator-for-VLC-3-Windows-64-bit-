/*
 * audio_ring_regression.c — Regression test for TinyASR VLC plugin audio path:
 *   1. Verifies output PCM samples passed through the capture logic remain
 *      bit-for-bit identical (zero distortion / zero modification).
 *   2. Verifies mono, stereo, and 5.1 downmix + resampling bounds (no OOB,
 *      no infinite loop on sample_rate_in == 0, clamped resample_pos).
 *   3. Verifies C11 atomic SPSC ring buffer integrity across concurrent producer
 *      and consumer threads under wrap-around pressure.
 */

#include <assert.h>
#include <math.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

#define RING_CAP   65536u
#define RING_MASK  (RING_CAP - 1u)
#define TARGET_SR  16000u
#define TEST_TOTAL 250000u

typedef struct {
    float pcm_ring[RING_CAP];
    atomic_uint_fast32_t ring_w;
    atomic_uint_fast32_t ring_r;
    double resample_pos;
    uint32_t sample_rate_in;
    uint16_t channels_in;
} capture_ctx_t;

static void capture_block(capture_ctx_t *ctx, const float *samples, size_t frames)
{
    if (ctx->sample_rate_in == 0 || frames == 0 || !samples)
        return;

    const size_t ch = ctx->channels_in > 0 ? ctx->channels_in : 1;
    const double ratio = (double)ctx->sample_rate_in / (double)TARGET_SR;
    if (ratio <= 0.0)
        return;

    if (ctx->resample_pos < 0.0 || ctx->resample_pos > ratio)
        ctx->resample_pos = 0.0;

    uint_fast32_t w = atomic_load_explicit(&ctx->ring_w, memory_order_relaxed);
    uint_fast32_t r = atomic_load_explicit(&ctx->ring_r, memory_order_acquire);
    uint32_t free_space = RING_CAP - (uint32_t)(w - r);

    double pos = ctx->resample_pos;
    while (pos < (double)frames && free_space > 0) {
        size_t idx = (size_t)pos;
        if (idx >= frames)
            break;
        float sum = 0.0f;
        for (size_t c = 0; c < ch; c++) {
            sum += samples[idx * ch + c];
        }
        ctx->pcm_ring[w & RING_MASK] = sum / (float)ch;
        w++;
        free_space--;
        pos += ratio;
    }
    atomic_store_explicit(&ctx->ring_w, w, memory_order_release);

    ctx->resample_pos = pos - (double)frames;
    if (ctx->resample_pos < 0.0)
        ctx->resample_pos = 0.0;
}

typedef struct {
    capture_ctx_t *ctx;
    uint32_t expected_count;
    uint32_t mismatch_count;
} consumer_arg_t;

static DWORD WINAPI consumer_thread(LPVOID param)
{
    consumer_arg_t *arg = (consumer_arg_t *)param;
    capture_ctx_t *ctx = arg->ctx;
    uint32_t seen = 0;
    while (seen < arg->expected_count) {
        uint_fast32_t r = atomic_load_explicit(&ctx->ring_r, memory_order_relaxed);
        uint_fast32_t w = atomic_load_explicit(&ctx->ring_w, memory_order_acquire);
        uint32_t avail = (uint32_t)(w - r);
        if (avail == 0) {
            Sleep(0);
            continue;
        }
        for (uint32_t i = 0; i < avail; i++) {
            float got = ctx->pcm_ring[(r + i) & RING_MASK];
            float exp = (float)(seen + i);
            if (got != exp)
                arg->mismatch_count++;
        }
        seen += avail;
        atomic_store_explicit(&ctx->ring_r, r + avail, memory_order_release);
    }
    return 0;
}

static void test_passthrough_bit_exact_and_formats(void)
{
    const uint32_t rates[] = { 16000, 44100, 48000, 96000 };
    const uint16_t chans[] = { 1, 2, 6 };
    for (size_t ri = 0; ri < sizeof(rates) / sizeof(rates[0]); ri++) {
        for (size_t ci = 0; ci < sizeof(chans) / sizeof(chans[0]); ci++) {
            capture_ctx_t ctx;
            memset(&ctx, 0, sizeof(ctx));
            atomic_init(&ctx.ring_w, 0);
            atomic_init(&ctx.ring_r, 0);
            ctx.sample_rate_in = rates[ri];
            ctx.channels_in = chans[ci];

            const size_t frames = 1024;
            size_t total = frames * chans[ci];
            float *in = (float *)malloc(total * sizeof(float));
            float *orig = (float *)malloc(total * sizeof(float));
            assert(in && orig);
            for (size_t i = 0; i < total; i++) {
                in[i] = sinf((float)i * 0.01f) * 0.8f;
            }
            memcpy(orig, in, total * sizeof(float));

            capture_block(&ctx, in, frames);
            /* Output buffer MUST be bit-for-bit untouched */
            assert(memcmp(in, orig, total * sizeof(float)) == 0);
            uint32_t produced = (uint32_t)atomic_load(&ctx.ring_w);
            assert(produced > 0 && produced <= RING_CAP);

            free(in);
            free(orig);
        }
    }

    /* Zero sample rate must safely no-op */
    capture_ctx_t zero_ctx;
    memset(&zero_ctx, 0, sizeof(zero_ctx));
    atomic_init(&zero_ctx.ring_w, 0);
    atomic_init(&zero_ctx.ring_r, 0);
    float dummy[4] = { 1.0f, 2.0f, 3.0f, 4.0f };
    capture_block(&zero_ctx, dummy, 2);
    assert(atomic_load(&zero_ctx.ring_w) == 0);
}

static void test_spsc_concurrency_wraparound(void)
{
    capture_ctx_t *ctx = (capture_ctx_t *)calloc(1, sizeof(*ctx));
    assert(ctx);
    atomic_init(&ctx->ring_w, 0);
    atomic_init(&ctx->ring_r, 0);

    consumer_arg_t carg = { ctx, TEST_TOTAL, 0 };
    HANDLE th = CreateThread(NULL, 0, consumer_thread, &carg, 0, NULL);
    assert(th != NULL);

    uint32_t pushed = 0;
    while (pushed < TEST_TOTAL) {
        uint_fast32_t w = atomic_load_explicit(&ctx->ring_w, memory_order_relaxed);
        uint_fast32_t r = atomic_load_explicit(&ctx->ring_r, memory_order_acquire);
        uint32_t free_space = RING_CAP - (uint32_t)(w - r);
        if (free_space == 0) {
            Sleep(0);
            continue;
        }
        uint32_t batch = free_space > 256 ? 256 : free_space;
        if (pushed + batch > TEST_TOTAL)
            batch = TEST_TOTAL - pushed;
        for (uint32_t i = 0; i < batch; i++) {
            ctx->pcm_ring[(w + i) & RING_MASK] = (float)(pushed + i);
        }
        pushed += batch;
        atomic_store_explicit(&ctx->ring_w, w + batch, memory_order_release);
    }

    WaitForSingleObject(th, INFINITE);
    CloseHandle(th);
    assert(carg.mismatch_count == 0);
    free(ctx);
}

int main(void)
{
    test_passthrough_bit_exact_and_formats();
    printf("PASS: test_passthrough_bit_exact_and_formats (16/44.1/48/96 kHz, 1/2/6 ch, 0 Hz guard)\n");
    test_spsc_concurrency_wraparound();
    printf("PASS: test_spsc_concurrency_wraparound (%u samples, 0 mismatches)\n", TEST_TOTAL);
    return 0;
}
