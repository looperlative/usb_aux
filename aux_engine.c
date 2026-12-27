// Copyright (C) 2026 Robert Amstadt
// SPDX-License-Identifier: GPL-3.0-only

// aux_engine.c - drift-compensated USB audio outputs for the usb_aux pedal.
//
// A ring per USB interface, filled by the audio thread and drained by a writer
// thread that resamples to the interface's own clock, plus a discovery thread
// for hotplug. The device calls go through a table (aux_sink_ops_t) so offline
// tests can fake the hardware.
//
// Clocking
//
// jackd runs off the on-board codec's clock, so the rate frames arrive at in
// aux_engine_push() is the system clock and everything else has to follow it. A
// USB audio device runs off its own crystal, typically 50 to 300ppm away, which
// over an hour is hundreds of milliseconds - far too much to ignore. Since a
// class compliant device cannot be slaved to an external word clock, each writer
// thread instead resamples: an 8 point Lagrange interpolator whose rate is
// trimmed by a critically damped PI controller watching the ring fill level.
// Holding the fill at a target means consuming input at exactly the rate the
// audio thread produces it, which is the definition of staying in sync. The
// correction is applied over seconds and clamped to +/-1000ppm, so the residual
// pitch modulation is inaudible.
//
// Logging
//
// To stderr, which is mod-host's log. Only events that made an audible glitch
// are logged, plus one line each for a device arriving, leaving, or failing to
// open. Steady state resampler activity is normal operation and stays silent;
// ring fill and the current correction are in the stats file instead.

#define _GNU_SOURCE
#include <sched.h>

#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <alsa/asoundlib.h>

#include "aux_engine.h"

#define LOG_PREFIX "usb_aux: "

// ALSA period and buffer: 48 frames, which is one full-speed USB packet (1ms),
// and four of them.
//
// A buffer of 4 x 128, 10.7ms, looks reasonable but costs about twice what it looks
// like: snd-usb-audio sizes its URB queue to the ALSA buffer (endpoint.c,
// nurbs = urbs_per_period * buffer_periods), and those URBs hold audio that
// has already left the buffer but not yet been played. Measured on a Burr-Brown
// CODEC, 4 x 128 meant a device delay of 900 to 1000 frames, about 20ms. A
// period of one packet gives one URB per period and keeps both halves small:
// 192 frames of buffer plus at most 192 in flight, about 8ms.
//
// The writer then wakes every millisecond, at SCHED_FIFO 60 on an RT kernel,
// which is cheap. A device that refuses 48 gets whatever
// set_period_size_near() offers; the render buffer is sized for the worst
// case.
#define AUX_PERIOD_FRAMES   48
#define AUX_PERIODS         4
#define AUX_MAX_PERIOD      2048   // render buffer limit
#define AUX_MAX_BUFFER      2048   // keeps target + buffer inside the ring

// Bytes per frame at the widest format and channel count we accept.
#define AUX_MAX_FRAME_BYTES (AUX_ENGINE_MAX_CHANNELS * 4)

// Ring size is the drift and scheduling headroom, not the latency: the writer
// thread aims to keep only latency_ms worth of frames in here. 8192 frames is
// 170ms at 48kHz, which is far more than a writer should ever be held off for,
// so hitting the end means something is genuinely wrong. Must be a power of
// two.
#define AUX_RING_FRAMES     8192
#define AUX_RING_MASK       (AUX_RING_FRAMES - 1)

#define AUX_RATIO_LIMIT     0.001  // +/- 1000ppm

// PI gains. The loop is second order: a ratio error of r drains the ring at
// 48000*r frames per second, so with adj = kp*e + ki*integral(e) the fill error
// obeys
//
//     e'' + (48000 * kp) e' + (48000 * ki) e = 0
//
// giving a natural frequency of sqrt(48000 * ki) and a damping ratio of
// 48000 * kp / (2 * wn). Solving for wn = 0.3 rad/s and critical damping:
//
//     ki = wn^2 / 48000,  kp = 2 * wn / 48000
//
// Critical damping matters more than speed here. Under-damped gains still hold
// sync, but they hunt: at 300ppm the fill swings by over 100 frames, which is
// survivable at the default 10ms target and underflows outright at a 3ms one.
// wn = 0.3 settles in about fifteen seconds and keeps the correction close to
// the actual crystal error once there, so the residual pitch modulation stays
// well under a cent and is inaudible.
//
// These gains are stiff on the proportional side: an 80 frame fill error alone
// is enough to reach the clamp. That would be fine if frames arrived one
// at a time, because the measured fill would be smooth. Here they arrive in
// bursts, one per JACK cycle, and the raw fill is a sawtooth as tall as a cycle - sampled once per device period, on a clock that drifts
// against it, so it aliases down into slow wander the loop follows. Measured
// against a fake device, that was a 200ppm standard deviation on the ratio, a
// slow but real pitch wobble.
//
// So the controller does not see the raw fill. fill_estimate() adds back the
// frames the producer has made since its last burst, from the burst's
// timestamp, which turns the sawtooth into the ramp it stands for; and a one
// pole low-pass, far faster than the loop, takes out the scheduling jitter
// that is left. Same fake device, same loop, with 200us of jitter on the
// producer: under 20ppm standard deviation, which is 0.03 cents.
#define AUX_FILL_TAU        0.05   // seconds; the loop's own time constant is ~3s

#define AUX_PI_WN           0.3
#define AUX_PI_KP           ((2.0 * AUX_PI_WN) / (double)AUX_ENGINE_RATE)
#define AUX_PI_KI           ((AUX_PI_WN * AUX_PI_WN) / (double)AUX_ENGINE_RATE)

// Never log a glitch line for the same device more often than this.
#define AUX_GLITCH_SECONDS  10

// Interpolator width: eight taps, so the output sits between taps 3 and 4 with
// three points of context on each side.
//
// Four point cubic is the obvious choice here and is measurably not good
// enough. Because the resample ratio sits near 1.0, the interpolation phase
// creeps slowly across the whole 0..1 range, so the kernel's response error
// does not arrive as a constant maskable noise floor - it comes out as a slow
// shimmer on high frequency content. Worst case error against an ideal sine,
// measured offline on the real interpolator at a 100ppm ratio:
//
//                 1kHz     5kHz     10kHz
//     4 taps     -110dB    -54dB    -31dB
//     6 taps     -138dB    -75dB    -41dB
//     8 taps     -138dB    -96dB    -51dB
//    10 taps     -138dB   -117dB    -60dB
//
// Eight is the knee: 5kHz is transparent and 10kHz has real margin, for about
// 5.4M multiplies a second per stereo bus. That is under 1% of a core, and it
// is spent in the writer thread, never in the audio thread.
#define AUX_TAPS            8
#define AUX_CENTRE          3

// Engine sample range: 24 bit signed.
#define AUX_SAMPLE_MAX      ((aux_sample_t)0x7fffff)
#define AUX_SAMPLE_MIN      ((aux_sample_t)-0x800000)

// Cards we have given up on, either because they would not open or because
// they failed once running. Without this, discovery would re-adopt a card that
// cannot be driven once a second forever, logging as it went. Cleared when the
// card stops appearing in a scan, so unplugging and replugging is a retry.
#define AUX_MAX_CARDS       32

#define ALL_BUSES           ((1 << AUX_ENGINE_NUM_BUSES) - 1)

typedef struct {
    // One frame is AUX1 L, AUX1 R, AUX2 L, AUX2 R, whichever buses this ring's
    // card carries, so the buses stay in lockstep on a 4-channel card.
    aux_sample_t frames[AUX_RING_FRAMES][AUX_ENGINE_FRAME_CHANNELS];

    // Free running frame counts, deliberately not masked. Fill is the unsigned
    // difference (write - read), which stays correct across wrap and avoids
    // the full/empty ambiguity that masked indices have. Accessed only through
    // __atomic builtins, hence not volatile.
    unsigned int write __attribute__((aligned(64)));

    // The producer's write index and the time it was published, packed into
    // one word so the consumer always reads a matching pair: index in the top
    // 32 bits, CLOCK_MONOTONIC microseconds (wrapping) in the bottom 32. And
    // the size of that burst. Producer-written, so on the producer's line.
    uint64_t     stamp;
    unsigned int burst;

    unsigned int read __attribute__((aligned(64)));

    // Frames the audio thread had to drop. Written by the audio thread only.
    unsigned int overruns;
} aux_ring_t;

typedef struct aux_sink {
    aux_engine_t*    engine;
    int              index;     // also the bit in engine->active
    int              in_use;    // claimed; only discovery sets, only the writer clears

    int              card;
    int              device;
    char             name[64];

    void*            pcm;
    aux_pcm_config_t cfg;

    // Which buses this card carries, and the output channel each starts on.
    // Written before in_use is set, read by anyone who sees in_use set.
    int              bus_mask;
    int              bus_offset[AUX_ENGINE_NUM_BUSES];

    int              latency_ms;   // what target_fill was computed from
    int              target_fill;  // frames the PI controller aims to hold

    // Resampler. hist[] holds AUX_TAPS consecutive input frames; the output
    // sits at fractional position phase between hist[AUX_CENTRE] and the tap
    // after it. ratio is input frames consumed per output frame, nominally 1.
    aux_sample_t     hist[AUX_TAPS][AUX_ENGINE_FRAME_CHANNELS];
    double           phase;
    double           ratio;
    double           integ;
    double           fill_lp;      // low-passed fill_estimate(), what the PI sees

    unsigned char*   buf;          // one period, AUX_MAX_PERIOD * AUX_MAX_FRAME_BYTES

    // Only discovery and aux_engine_stop() touch these, never both at once.
    pthread_t        tid;
    int              thread_started;
    int              stop;

    // Written by the writer thread, read by the others. Monotonic for the life
    // of the engine, across devices coming and going in this slot, so health
    // checks can take plain differences.
    unsigned int     underflows;   // frames of silence emitted
    unsigned int     xruns;
    int              device_delay; // frames, from the last snd_pcm_delay()
    unsigned int     fill_min;
    unsigned int     fill_max;
    int              ratio_ppm;
    unsigned int     resyncs;
} aux_sink_t;

struct aux_engine {
    aux_ring_t*           rings;   // [AUX_ENGINE_MAX_SINKS], 64-byte aligned
    aux_sink_t            sinks[AUX_ENGINE_MAX_SINKS];

    // Bit n is set while sink n has a writer draining its ring. The audio
    // thread reads this and nothing else when no device is present, so the
    // cost of the plugin on a machine without a USB card is one load and one
    // branch per cycle.
    int                   active;

    int                   latency_ms;   // requested; writers follow it
    int                   writer_priority;
    char*                 stats_path;
    int                   stats_failed; // logged once, then quiet
    int                   log_glitches;

    const aux_sink_ops_t* ops;
    void*                 ops_ctx;

    // Written by both the discovery and writer threads; single byte flags
    // that are only ever set or cleared, so the overlap is benign.
    char                  failed[AUX_MAX_CARDS];

    // The card that last failed while trying to carry each bus, or -1. Feeds
    // the "failed" status until another card takes the bus or this one is
    // unplugged.
    int                   bus_failed_card[AUX_ENGINE_NUM_BUSES];

    pthread_t             discovery;
    int                   discovery_started;
    pthread_mutex_t       lock;
    pthread_cond_t        cond;   // CLOCK_MONOTONIC; wakes discovery to stop
    int                   stop;

    // Health log state, discovery thread only.
    unsigned int          last_overruns[AUX_ENGINE_MAX_SINKS];
    unsigned int          last_underflows[AUX_ENGINE_MAX_SINKS];
    unsigned int          last_xruns[AUX_ENGINE_MAX_SINKS];
    unsigned int          pending_overruns[AUX_ENGINE_MAX_SINKS];
    unsigned int          pending_underflows[AUX_ENGINE_MAX_SINKS];
    unsigned int          pending_xruns[AUX_ENGINE_MAX_SINKS];
    time_t                last_logged[AUX_ENGINE_MAX_SINKS];
};

static const char* const bus_names[AUX_ENGINE_NUM_BUSES] = { "AUX1", "AUX2" };

static void mark_failed(aux_engine_t* e, int card)
{
    if (card >= 0 && card < AUX_MAX_CARDS) {
        e->failed[card] = 1;
    }
}

static int clamp_latency(int ms)
{
    if (ms < AUX_ENGINE_LATENCY_MIN) {
        return AUX_ENGINE_LATENCY_MIN;
    }
    if (ms > AUX_ENGINE_LATENCY_MAX) {
        return AUX_ENGINE_LATENCY_MAX;
    }
    return ms;
}

static inline uint32_t monotonic_us(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);

    return (uint32_t)((uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u);
}

// --- ring, producer side ---------------------------------------------------

static inline aux_sample_t to_sample(float x)
{
    float v = x * 8388608.0f;

    // Clamp rather than let it wrap: a wrapped sample inverts polarity and is
    // far more audible than a clipped one.
    if (v > (float)AUX_SAMPLE_MAX) {
        v = (float)AUX_SAMPLE_MAX;
    } else if (v < (float)AUX_SAMPLE_MIN) {
        v = (float)AUX_SAMPLE_MIN;
    }

    return (aux_sample_t)lrintf(v);
}

void aux_engine_push(aux_engine_t* e, const float* const in[AUX_ENGINE_FRAME_CHANNELS],
                     uint32_t n_frames)
{
    // Acquire pairs with the seq_cst or in claim_card(), so a newly active ring
    // is seen with its indices already reset.
    int active = __atomic_load_n(&e->active, __ATOMIC_ACQUIRE);

    if (active == 0) {
        return;
    }

    // vDSO on aarch64 and x86-64 Linux, so a counter read, not a syscall.
    uint32_t now_us = monotonic_us();

    for (int n = 0; n < AUX_ENGINE_MAX_SINKS; n++) {
        if ((active & (1 << n)) == 0) {
            continue;
        }

        aux_ring_t* r = &e->rings[n];

        // We are the only writer, so our own index needs no synchronisation.
        unsigned int w = r->write;

        // Relaxed is enough for the fullness check. A stale (low) read index
        // only ever makes the ring look fuller than it is, so the worst case
        // is dropping a frame we could have kept - never overwriting one the
        // consumer still needs. Ordering of the frame data against the index
        // is carried by the release store below, which is the pairing the
        // consumer acquires on.
        unsigned int rd = __atomic_load_n(&r->read, __ATOMIC_RELAXED);
        unsigned int space = AUX_RING_FRAMES - (w - rd);
        uint32_t todo = n_frames < space ? n_frames : space;

        for (uint32_t i = 0; i < todo; i++) {
            aux_sample_t* f = r->frames[(w + i) & AUX_RING_MASK];

            for (int ch = 0; ch < AUX_ENGINE_FRAME_CHANNELS; ch++) {
                f[ch] = in[ch] ? to_sample(in[ch][i]) : 0;
            }
        }

        if (todo < n_frames) {
            __atomic_store_n(&r->overruns, r->overruns + (n_frames - todo), __ATOMIC_RELAXED);
        }

        // Release so the writer thread cannot see the index before the data.
        // Once per cycle rather than per frame: the writer cannot use a frame
        // before the cycle's last one has landed any sooner than this anyway.
        __atomic_store_n(&r->write, w + todo, __ATOMIC_RELEASE);

        __atomic_store_n(&r->burst, n_frames, __ATOMIC_RELAXED);
        __atomic_store_n(&r->stamp, ((uint64_t)(w + todo) << 32) | now_us, __ATOMIC_RELEASE);
    }
}

// --- ring, consumer side ---------------------------------------------------

static inline unsigned int ring_fill(aux_ring_t* r)
{
    unsigned int w = __atomic_load_n(&r->write, __ATOMIC_ACQUIRE);

    return w - r->read;
}

static inline int ring_pop(aux_ring_t* r, aux_sample_t* frame)
{
    unsigned int rd = r->read;

    if (__atomic_load_n(&r->write, __ATOMIC_ACQUIRE) == rd) {
        return 0;
    }

    memcpy(frame, r->frames[rd & AUX_RING_MASK],
           sizeof(aux_sample_t) * AUX_ENGINE_FRAME_CHANNELS);

    // Release so the audio thread cannot reuse the slot before we read it.
    __atomic_store_n(&r->read, rd + 1, __ATOMIC_RELEASE);

    return 1;
}

// The fill as the controller should see it: the frames published by the last
// burst, plus the ones the producer has made since then and will publish with
// the next. Those are extrapolated from the burst's timestamp at the nominal
// rate, and never by more than one burst, so a producer that has stopped
// (run() no longer called) reads as stopped rather than as a ring filling up.
static double fill_estimate(aux_ring_t* r)
{
    uint64_t stamp = __atomic_load_n(&r->stamp, __ATOMIC_ACQUIRE);
    unsigned int w = (unsigned int)(stamp >> 32);
    uint32_t elapsed_us = monotonic_us() - (uint32_t)stamp;
    double since = (double)elapsed_us * ((double)AUX_ENGINE_RATE / 1000000.0);
    double burst = (double)__atomic_load_n(&r->burst, __ATOMIC_RELAXED);

    if (since > burst) {
        since = burst;
    }

    return (double)(int)(w - r->read) + since;
}

// Only the indices. The overrun counter is left alone deliberately: it is
// monotonic for the life of the engine, so the health check can take plain
// differences without a device being unplugged and replugged making a counter
// go backwards and the subtraction wrap into a huge bogus delta.
static void ring_reset(aux_ring_t* r)
{
    __atomic_store_n(&r->read, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&r->write, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&r->stamp, (uint64_t)monotonic_us(), __ATOMIC_RELAXED);
    __atomic_store_n(&r->burst, 0u, __ATOMIC_RELAXED);
}

// --- resampler -------------------------------------------------------------

// Lagrange interpolation of one channel through the taps in h[], at fractional
// position t past h[AUX_CENTRE].
//
// Written as the plain definition rather than a table of precomputed magic
// constants: the loop bounds are constant so it unrolls, the denominators fold
// to compile time reciprocals, and there is nothing to get subtly wrong. Cost
// is about 30 multiplies per channel per output frame - irrelevant on a non-RT
// thread, and nowhere near the audio thread.
static inline double interp(const aux_sample_t h[AUX_TAPS], double t)
{
    double x = t + (double)AUX_CENTRE;
    double sum = 0.0;

    for (int k = 0; k < AUX_TAPS; k++) {
        double term = (double)h[k];

        for (int j = 0; j < AUX_TAPS; j++) {
            if (j != k) {
                term *= (x - (double)j) / (double)(k - j);
            }
        }

        sum += term;
    }

    return sum;
}

static inline aux_sample_t clamp_sample(double v)
{
    // The interpolator overshoots on full-scale input. Clamp rather than let
    // it wrap: a wrapped sample inverts polarity and is far more audible than
    // a clipped one.
    if (v > (double)AUX_SAMPLE_MAX) {
        return AUX_SAMPLE_MAX;
    }
    if (v < (double)AUX_SAMPLE_MIN) {
        return AUX_SAMPLE_MIN;
    }

    return (aux_sample_t)v;
}

// Pack one sample into the device's format. The engine works in 24 bit.
static inline void store(unsigned char* p, aux_format_t fmt, aux_sample_t v)
{
    switch (fmt) {
    case AUX_FMT_S32_LE: {
        int32_t s = (int32_t)((uint32_t)v << 8);

        p[0] = (unsigned char)(s & 0xff);
        p[1] = (unsigned char)((s >> 8) & 0xff);
        p[2] = (unsigned char)((s >> 16) & 0xff);
        p[3] = (unsigned char)((s >> 24) & 0xff);
        break;
    }

    case AUX_FMT_S24_3LE:
        p[0] = (unsigned char)(v & 0xff);
        p[1] = (unsigned char)((v >> 8) & 0xff);
        p[2] = (unsigned char)((v >> 16) & 0xff);
        break;

    default: {  // AUX_FMT_S16_LE
        int16_t s = (int16_t)(v >> 8);

        p[0] = (unsigned char)(s & 0xff);
        p[1] = (unsigned char)((s >> 8) & 0xff);
        break;
    }
    }
}

static int format_bytes(aux_format_t fmt)
{
    switch (fmt) {
    case AUX_FMT_S32_LE:  return 4;
    case AUX_FMT_S24_3LE: return 3;
    default:              return 2;
    }
}

static const char* format_name(aux_format_t fmt)
{
    switch (fmt) {
    case AUX_FMT_S32_LE:  return "S32_LE";
    case AUX_FMT_S24_3LE: return "S24_3LE";
    default:              return "S16_LE";
    }
}

static size_t frame_bytes(const aux_sink_t* s)
{
    return (size_t)format_bytes(s->cfg.format) * (size_t)s->cfg.channels;
}

// Render one period into s->buf. Returns the number of frames of silence that
// had to be emitted because the ring ran dry.
static int render(aux_sink_t* s)
{
    aux_ring_t* r = &s->engine->rings[s->index];
    int bytes = format_bytes(s->cfg.format);
    size_t fb = frame_bytes(s);
    int i;

    // Zero first: outputs beyond the buses this card carries stay silent, and
    // a dry ring leaves the rest of the period silent too. Holding the last
    // sample instead would put a DC step on the output for the length of the
    // dropout, which is worse than a gap. The controller sees the empty ring
    // and slows down, so a dropout recovers by itself.
    memset(s->buf, 0, (size_t)s->cfg.period_frames * fb);

    for (i = 0; i < s->cfg.period_frames; i++) {
        while (s->phase >= 1.0) {
            aux_sample_t frame[AUX_ENGINE_FRAME_CHANNELS];

            if (!ring_pop(r, frame)) {
                return s->cfg.period_frames - i;
            }

            memmove(s->hist[0], s->hist[1], sizeof(s->hist[0]) * (AUX_TAPS - 1));
            memcpy(s->hist[AUX_TAPS - 1], frame, sizeof(frame));

            s->phase -= 1.0;
        }

        unsigned char* out = s->buf + (size_t)i * fb;

        for (int b = 0; b < AUX_ENGINE_NUM_BUSES; b++) {
            if ((s->bus_mask & (1 << b)) == 0) {
                continue;
            }

            for (int c = 0; c < 2; c++) {
                aux_sample_t h[AUX_TAPS];
                int src = b * 2 + c;

                for (int k = 0; k < AUX_TAPS; k++) {
                    h[k] = s->hist[k][src];
                }

                store(out + (size_t)(s->bus_offset[b] + c) * (size_t)bytes, s->cfg.format,
                      clamp_sample(interp(h, s->phase)));
            }
        }

        s->phase += s->ratio;
    }

    return 0;
}

// Trim the resample ratio so the ring fill sits on its target. Called once per
// period, with the raw fill for the stats and the estimate for the loop.
static void control(aux_sink_t* s, unsigned int fill, double estimate)
{
    double dt = (double)s->cfg.period_frames / (double)AUX_ENGINE_RATE;

    s->fill_lp += (estimate - s->fill_lp) * (dt / (AUX_FILL_TAU + dt));

    double err = s->fill_lp - (double)s->target_fill;
    double limit = AUX_RATIO_LIMIT / AUX_PI_KI;

    s->integ += err * dt;

    // Anti-windup: the integrator alone must not be able to exceed the clamp.
    if (s->integ > limit) {
        s->integ = limit;
    } else if (s->integ < -limit) {
        s->integ = -limit;
    }

    double adj = AUX_PI_KP * err + AUX_PI_KI * s->integ;

    if (adj > AUX_RATIO_LIMIT) {
        adj = AUX_RATIO_LIMIT;
    } else if (adj < -AUX_RATIO_LIMIT) {
        adj = -AUX_RATIO_LIMIT;
    }

    s->ratio = 1.0 + adj;
    __atomic_store_n(&s->ratio_ppm, (int)(adj * 1000000.0), __ATOMIC_RELAXED);

    if (fill < s->fill_min) {
        s->fill_min = fill;
    }
    if (fill > s->fill_max) {
        s->fill_max = fill;
    }
}

static void set_target(aux_sink_t* s, int latency_ms)
{
    s->latency_ms = latency_ms;
    s->target_fill = latency_ms * AUX_ENGINE_RATE / 1000;

    if (s->target_fill > AUX_RING_FRAMES / 2) {
        s->target_fill = AUX_RING_FRAMES / 2;
    }
}

static int stopping(aux_sink_t* s)
{
    return __atomic_load_n(&s->stop, __ATOMIC_ACQUIRE);
}

// Write one period from buf, blocking. This is what paces the writer: ALSA
// holds us until the device has taken a period, so the loop runs at the
// device's rate and no separate timer is needed.
//
// Loops until the whole period is out. A blocking write can still come back
// short if a signal lands part way through, and dropping the remainder would
// be a glitch nothing accounted for. Returns -1 if the device has gone.
static int write_period(aux_sink_t* s, const unsigned char* buf)
{
    aux_engine_t* e = s->engine;
    size_t fb = frame_bytes(s);
    int done = 0;

    while (done < s->cfg.period_frames && !stopping(s)) {
        long n = e->ops->writei(s->pcm, buf + (size_t)done * fb,
                                (unsigned long)(s->cfg.period_frames - done));

        if (n > 0) {
            done += (int)n;
            continue;
        }

        if (n == -EPIPE) {
            __atomic_store_n(&s->xruns, s->xruns + 1, __ATOMIC_RELAXED);
            e->ops->prepare(s->pcm);
        } else if (n == -ESTRPIPE) {
            while (e->ops->resume(s->pcm) == -EAGAIN && !stopping(s)) {
                usleep(10000);
            }
            e->ops->prepare(s->pcm);
        } else if (n == -EAGAIN || n == -EINTR || n == 0) {
            continue;
        } else {
            fprintf(stderr, LOG_PREFIX "%s (hw:%d,%d) lost: %s\n",
                    s->name, s->card, s->device, strerror((int)-n));

            // Do not let discovery pick this card straight back up, and show
            // the buses it carried as failed. An unplug clears both on the
            // next scan that misses the card, so a genuine replug still works.
            mark_failed(e, s->card);
            for (int b = 0; b < AUX_ENGINE_NUM_BUSES; b++) {
                if (s->bus_mask & (1 << b)) {
                    __atomic_store_n(&e->bus_failed_card[b], s->card, __ATOMIC_RELAXED);
                }
            }
            return -1;
        }
    }

    return 0;
}

// Put the ring back on its target fill and restart the interpolator.
//
// Used at startup, after an xrun or overrun, and after a latency change: any
// event that left the fill nowhere near target. The alternative - letting the
// PI controller walk back from empty or full - takes tens of seconds at a
// 1000ppm rate limit, and spends all of it close to the edge where it glitches
// again. The discontinuity this costs has already been paid by whatever
// knocked the fill off target, so it is not logged.
//
// While the ring is short, the device is fed silence rather than left waiting.
// That matters most at startup. snd-usb-audio sizes its URB queue to match the
// ALSA buffer, so a starting device swallows roughly two buffers - the buffer
// itself, then as much again into URBs - before it holds steady. If
// the ring were primed with target + one buffer and the device took its fill
// from that, the second buffer would come out of the target too, and the
// controller would spend its first twenty seconds on the clamp winning it back.
// Filling the device's pipeline with silence instead means the ring is
// untouched by it, so the controller starts on target, and the total added
// latency is exactly ring target + whatever the device holds.
//
// Feeding silence also keeps a running device from underrunning while the ring
// refills, after an overrun reset or when the latency is turned up. Returns -1
// if the device has gone.
static int resync(aux_sink_t* s)
{
    aux_ring_t* r = &s->engine->rings[s->index];
    unsigned int need = (unsigned int)s->target_fill;

    memset(s->buf, 0, (size_t)s->cfg.period_frames * frame_bytes(s));

    while (!stopping(s) && ring_fill(r) < need) {
        if (write_period(s, s->buf) < 0) {
            return -1;
        }
    }

    s->resyncs++;

    // Discard anything beyond it, so we start exactly on target.
    unsigned int fill = ring_fill(r);

    if (fill > need) {
        // Sole consumer, so the read index can be advanced in one step.
        __atomic_store_n(&r->read, r->read + (fill - need), __ATOMIC_RELEASE);
    }

    for (int i = 0; i < AUX_TAPS && !stopping(s); i++) {
        aux_sample_t frame[AUX_ENGINE_FRAME_CHANNELS] = { 0 };

        while (!ring_pop(r, frame) && !stopping(s)) {
            usleep(1000);
        }

        memcpy(s->hist[i], frame, sizeof(frame));
    }

    s->phase = 0.0;
    s->ratio = 1.0;
    s->integ = 0.0;
    s->fill_lp = (double)s->target_fill;
    __atomic_store_n(&s->ratio_ppm, 0, __ATOMIC_RELAXED);

    return 0;
}

static void release(aux_sink_t* s)
{
    aux_engine_t* e = s->engine;

    // Stop the audio thread filling a ring nobody is draining. Atomic because
    // the other sink's writer, or discovery claiming the other sink, can be
    // updating the same word at the same time.
    __atomic_and_fetch(&e->active, ~(1 << s->index), __ATOMIC_SEQ_CST);

    if (s->pcm != NULL) {
        e->ops->close(s->pcm);
        s->pcm = NULL;
    }

    // Last, so discovery cannot reuse the sink before the teardown is done.
    __atomic_store_n(&s->in_use, 0, __ATOMIC_RELEASE);
}

static void* writer_thread(void* arg)
{
    aux_sink_t* s = arg;
    aux_engine_t* e = s->engine;
    aux_ring_t* r = &e->rings[s->index];

    // Priming happens here rather than in discovery so the ordering is simple:
    // the active bit is already set, so frames are arriving.
    int lost = resync(s) < 0;

    unsigned int last_overruns = __atomic_load_n(&r->overruns, __ATOMIC_RELAXED);
    unsigned int last_xruns = s->xruns;

    while (!lost && !stopping(s)) {
        int latency = __atomic_load_n(&e->latency_ms, __ATOMIC_RELAXED);

        if (latency != s->latency_ms) {
            set_target(s, latency);
            lost = resync(s) < 0;
            last_overruns = __atomic_load_n(&r->overruns, __ATOMIC_RELAXED);
            last_xruns = s->xruns;
            continue;
        }

        // Do not render unless a whole period of input is available.
        //
        // writei() only paces this loop while the device buffer is full. The
        // moment it has room - at startup, or after any hiccup - writes return
        // immediately and the loop free-runs, draining the ring far faster
        // than the audio thread fills it and emitting silence for the
        // shortfall. That silence is entirely self-inflicted: the frames were
        // going to arrive, just not yet. Waiting here instead defers the
        // write, and the device's own buffer covers the gap.
        //
        // The margin above one period covers the interpolator history and a
        // ratio slightly above 1.0.
        unsigned int want = (unsigned int)s->cfg.period_frames + AUX_TAPS;

        while (!stopping(s) && ring_fill(r) < want) {
            usleep(500);
        }

        if (stopping(s)) {
            break;
        }

        int silence = render(s);

        if (silence) {
            __atomic_store_n(&s->underflows, s->underflows + (unsigned int)silence,
                             __ATOMIC_RELAXED);
        }

        if (write_period(s, s->buf) < 0) {
            lost = 1;
            break;
        }

        // Re-prime only when the fill has been left somewhere the controller
        // cannot reasonably walk back from at its 1000ppm rate limit: an
        // overrun means the ring filled to 8192 frames, and an xrun means the
        // device stopped consuming for a while and the ring grew by however
        // long that was. Draining either through the resampler would take
        // minutes.
        //
        // Deliberately not on underflow. The input guard above is what
        // prevents those now, and re-priming on one would stall the writes for
        // the length of a whole prime while the device buffer drained - which
        // caused the next underflow, and the next. That feedback loop was
        // resyncing thirty times a second on real hardware whose clock was in
        // fact dead on 48kHz.
        unsigned int overruns = __atomic_load_n(&r->overruns, __ATOMIC_RELAXED);
        unsigned int xruns = s->xruns;

        if (overruns != last_overruns || xruns != last_xruns) {
            lost = resync(s) < 0;
            last_overruns = __atomic_load_n(&r->overruns, __ATOMIC_RELAXED);
            last_xruns = s->xruns;
            continue;
        }

        // For the stats only: what the device holds, URBs in flight included.
        long delay = e->ops->delay(s->pcm);

        if (delay >= 0) {
            __atomic_store_n(&s->device_delay, (int)delay, __ATOMIC_RELAXED);
        }

        control(s, ring_fill(r), fill_estimate(r));
    }

    release(s);

    return NULL;
}

// Normal threads are made explicitly SCHED_OTHER rather than inheriting:
// activate() may be called from a real-time thread, and neither discovery nor
// a fallback writer should run at whatever priority that happened to be.
static int start_thread(pthread_t* tid, int priority, void* (*fn)(void*), void* arg)
{
    pthread_attr_t attr;
    struct sched_param param;
    int rv = -1;

    if (pthread_attr_init(&attr) != 0) {
        return -1;
    }

    if (priority > 0) {
        param.sched_priority = priority;

        if (pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED) == 0 &&
            pthread_attr_setschedpolicy(&attr, SCHED_FIFO) == 0 &&
            pthread_attr_setschedparam(&attr, &param) == 0) {
            rv = pthread_create(tid, &attr, fn, arg);
        }

        pthread_attr_destroy(&attr);
        if (rv == 0) {
            return 0;
        }

        // Fall back to a normal thread rather than losing the output entirely.
        if (pthread_attr_init(&attr) != 0) {
            return -1;
        }
    }

    param.sched_priority = 0;
    if (pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED) == 0 &&
        pthread_attr_setschedpolicy(&attr, SCHED_OTHER) == 0 &&
        pthread_attr_setschedparam(&attr, &param) == 0) {
        rv = pthread_create(tid, &attr, fn, arg);
    }

    pthread_attr_destroy(&attr);

    return rv == 0 ? 0 : -1;
}

// --- discovery -------------------------------------------------------------

static int card_claimed(aux_engine_t* e, int card)
{
    for (int n = 0; n < AUX_ENGINE_MAX_SINKS; n++) {
        if (__atomic_load_n(&e->sinks[n].in_use, __ATOMIC_ACQUIRE) && e->sinks[n].card == card) {
            return 1;
        }
    }

    return 0;
}

static int carried_buses(aux_engine_t* e)
{
    int mask = 0;

    for (int n = 0; n < AUX_ENGINE_MAX_SINKS; n++) {
        if (__atomic_load_n(&e->sinks[n].in_use, __ATOMIC_ACQUIRE)) {
            mask |= e->sinks[n].bus_mask;
        }
    }

    return mask;
}

static int lowest_bus(int mask)
{
    for (int b = 0; b < AUX_ENGINE_NUM_BUSES; b++) {
        if (mask & (1 << b)) {
            return b;
        }
    }

    return -1;
}

static void claim_card(aux_engine_t* e, int card)
{
    char name[64];
    int device = -1;

    if (card_claimed(e, card)) {
        return;
    }

    if (card >= 0 && card < AUX_MAX_CARDS && e->failed[card]) {
        return;
    }

    // Not USB audio, or no playback PCM: the on-board card, MIDI-only devices,
    // webcam microphones. Skipped without a word, every scan.
    if (e->ops->probe(e->ops_ctx, card, &device, name, sizeof(name)) < 0) {
        return;
    }

    int free_buses = ALL_BUSES & ~carried_buses(e);

    if (free_buses == 0) {
        return;  // both buses already carried
    }

    aux_sink_t* s = NULL;

    for (int n = 0; n < AUX_ENGINE_MAX_SINKS; n++) {
        if (!__atomic_load_n(&e->sinks[n].in_use, __ATOMIC_ACQUIRE)) {
            s = &e->sinks[n];
            break;
        }
    }

    if (s == NULL) {
        return;
    }

    // A writer that lost its device has already released the sink, but its
    // thread still needs reaping before the slot is reused.
    if (s->thread_started) {
        pthread_join(s->tid, NULL);
        s->thread_started = 0;
    }

    s->card = card;
    s->device = device;
    snprintf(s->name, sizeof(s->name), "%s", name);

    const char* why = "unknown";

    if (e->ops->open(e->ops_ctx, card, device, &s->cfg, &s->pcm, &why) < 0) {
        s->pcm = NULL;
    } else if (s->cfg.channels < 2 || s->cfg.channels > AUX_ENGINE_MAX_CHANNELS) {
        why = "unsupported channel count";
    } else if (s->cfg.period_frames <= 0 || s->cfg.period_frames > AUX_MAX_PERIOD) {
        why = "period size too large";
    } else if (s->cfg.buffer_frames > AUX_MAX_BUFFER) {
        why = "buffer too large";
    } else {
        why = NULL;
    }

    if (why != NULL) {
        if (s->pcm != NULL) {
            e->ops->close(s->pcm);
            s->pcm = NULL;
        }

        mark_failed(e, card);
        __atomic_store_n(&e->bus_failed_card[lowest_bus(free_buses)], card, __ATOMIC_RELAXED);
        fprintf(stderr, LOG_PREFIX "cannot use %s (hw:%d,%d): %s\n", name, card, device, why);
        return;
    }

    // Routing; see aux_engine.h.
    s->bus_offset[0] = -1;
    s->bus_offset[1] = -1;

    if (s->cfg.channels >= 4 && free_buses == ALL_BUSES) {
        s->bus_mask = ALL_BUSES;
        s->bus_offset[0] = 0;
        s->bus_offset[1] = 2;
    } else {
        int b = lowest_bus(free_buses);

        s->bus_mask = 1 << b;
        s->bus_offset[b] = 0;
    }

    for (int b = 0; b < AUX_ENGINE_NUM_BUSES; b++) {
        if (s->bus_mask & (1 << b)) {
            __atomic_store_n(&e->bus_failed_card[b], -1, __ATOMIC_RELAXED);
        }
    }

    set_target(s, __atomic_load_n(&e->latency_ms, __ATOMIC_RELAXED));

    s->phase = 0.0;
    s->ratio = 1.0;
    s->integ = 0.0;
    s->device_delay = 0;
    s->fill_min = AUX_RING_FRAMES;
    s->fill_max = 0;
    __atomic_store_n(&s->ratio_ppm, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s->stop, 0, __ATOMIC_RELEASE);
    memset(s->hist, 0, sizeof(s->hist));

    ring_reset(&e->rings[s->index]);

    __atomic_store_n(&s->in_use, 1, __ATOMIC_RELEASE);

    // Set the active bit before starting the writer, so frames are already
    // arriving when the writer waits for its prime.
    __atomic_or_fetch(&e->active, 1 << s->index, __ATOMIC_SEQ_CST);

    if (start_thread(&s->tid, e->writer_priority, writer_thread, s) < 0) {
        fprintf(stderr, LOG_PREFIX "cannot start writer thread for %s\n", s->name);
        release(s);
        return;
    }
    s->thread_started = 1;

    char routes[48] = "";

    for (int b = 0; b < AUX_ENGINE_NUM_BUSES; b++) {
        if (s->bus_mask & (1 << b)) {
            size_t len = strlen(routes);

            snprintf(routes + len, sizeof(routes) - len, "%s%s on %d-%d", len ? ", " : "",
                     bus_names[b], s->bus_offset[b] + 1, s->bus_offset[b] + 2);
        }
    }

    fprintf(stderr, LOG_PREFIX "%s (hw:%d,%d): %s, %s %d ch, %d frame period, %d frame buffer,"
            " %d ms target\n",
            s->name, card, device, routes, format_name(s->cfg.format), s->cfg.channels,
            s->cfg.period_frames, s->cfg.buffer_frames, s->latency_ms);
}

static void scan(aux_engine_t* e)
{
    char seen[AUX_MAX_CARDS];
    int card = -1;

    memset(seen, 0, sizeof(seen));

    if (e->ops->next_card(e->ops_ctx, &card) >= 0) {
        while (card >= 0) {
            if (card < AUX_MAX_CARDS) {
                seen[card] = 1;
            }

            claim_card(e, card);

            if (e->ops->next_card(e->ops_ctx, &card) < 0) {
                break;
            }
        }
    }

    // Let a card we rejected try again if it is unplugged and returns, and
    // stop reporting its buses as failed while it is gone.
    for (int i = 0; i < AUX_MAX_CARDS; i++) {
        if (!seen[i]) {
            e->failed[i] = 0;

            for (int b = 0; b < AUX_ENGINE_NUM_BUSES; b++) {
                if (__atomic_load_n(&e->bus_failed_card[b], __ATOMIC_RELAXED) == i) {
                    __atomic_store_n(&e->bus_failed_card[b], -1, __ATOMIC_RELAXED);
                }
            }
        }
    }
}

// Once a second. Reports only glitches - frames the audio thread had to drop,
// frames of silence the writer had to invent, and device xruns. Anything else
// the resampler does is normal operation and is not logged.
static void check_health(aux_engine_t* e)
{
    time_t now = time(NULL);

    for (int n = 0; n < AUX_ENGINE_MAX_SINKS; n++) {
        aux_sink_t* s = &e->sinks[n];

        unsigned int ov = __atomic_load_n(&e->rings[n].overruns, __ATOMIC_RELAXED);
        unsigned int un = __atomic_load_n(&s->underflows, __ATOMIC_RELAXED);
        unsigned int xr = __atomic_load_n(&s->xruns, __ATOMIC_RELAXED);

        e->pending_overruns[n] += ov - e->last_overruns[n];
        e->pending_underflows[n] += un - e->last_underflows[n];
        e->pending_xruns[n] += xr - e->last_xruns[n];

        e->last_overruns[n] = ov;
        e->last_underflows[n] = un;
        e->last_xruns[n] = xr;

        if (e->pending_overruns[n] == 0 && e->pending_underflows[n] == 0 &&
            e->pending_xruns[n] == 0) {
            continue;
        }

        // Collapse to one line per device per interval, carrying the totals,
        // so a device that is glitching continuously cannot fill the log.
        if (e->last_logged[n] != 0 && now - e->last_logged[n] < AUX_GLITCH_SECONDS) {
            continue;
        }

        fprintf(stderr, LOG_PREFIX "%s GLITCH: overrun +%u (%u), underflow +%u frames (%u),"
                " xrun +%u (%u)\n",
                s->name,
                e->pending_overruns[n], ov,
                e->pending_underflows[n], un,
                e->pending_xruns[n], xr);

        e->pending_overruns[n] = 0;
        e->pending_underflows[n] = 0;
        e->pending_xruns[n] = 0;
        e->last_logged[n] = now;
    }
}

// Rewritten once a second, through a rename so a reader never sees half of it.
static void write_stats(aux_engine_t* e)
{
    char tmp[256];

    if (e->stats_path == NULL) {
        return;
    }

    snprintf(tmp, sizeof(tmp), "%s.tmp", e->stats_path);

    FILE* f = fopen(tmp, "w");

    if (f == NULL) {
        if (!e->stats_failed) {
            fprintf(stderr, LOG_PREFIX "cannot write %s: %s\n", tmp, strerror(errno));
            e->stats_failed = 1;
        }
        return;
    }

    int carried = carried_buses(e);

    for (int b = 0; b < AUX_ENGINE_NUM_BUSES; b++) {
        int failed_card = __atomic_load_n(&e->bus_failed_card[b], __ATOMIC_RELAXED);

        if (carried & (1 << b)) {
            continue;
        }
        if (failed_card >= 0) {
            fprintf(f, "%s: failed (card %d)\n", bus_names[b], failed_card);
        } else {
            fprintf(f, "%s: no device\n", bus_names[b]);
        }
    }

    for (int n = 0; n < AUX_ENGINE_MAX_SINKS; n++) {
        aux_sink_t* s = &e->sinks[n];

        if (!__atomic_load_n(&s->in_use, __ATOMIC_ACQUIRE)) {
            continue;
        }

        aux_ring_t* r = &e->rings[n];
        unsigned int fill = __atomic_load_n(&r->write, __ATOMIC_ACQUIRE) -
                            __atomic_load_n(&r->read, __ATOMIC_ACQUIRE);

        for (int b = 0; b < AUX_ENGINE_NUM_BUSES; b++) {
            if (s->bus_mask & (1 << b)) {
                fprintf(f, "%s: %s hw:%d,%d outputs %d-%d\n", bus_names[b], s->name,
                        s->card, s->device, s->bus_offset[b] + 1, s->bus_offset[b] + 2);
            }
        }

        // A device sitting on the +/-1000ppm clamp is not running at 48kHz and
        // will underflow or overrun sooner or later, whatever the fill says.
        int delay = __atomic_load_n(&s->device_delay, __ATOMIC_RELAXED);

        // Latency is what this engine adds, ring plus device; JACK's own
        // buffering on the way in comes on top, as it does for any output.
        fprintf(f, "  latency %.1f ms (ring %.1f + device %.1f)\n",
                (double)(fill + (unsigned int)delay) * 1000.0 / AUX_ENGINE_RATE,
                (double)fill * 1000.0 / AUX_ENGINE_RATE,
                (double)delay * 1000.0 / AUX_ENGINE_RATE);
        fprintf(f, "  %s %d ch, period %d, buffer %d, fill %u (target %d, min %u, max %u),"
                " correction %d ppm, overruns %u, underflow frames %u, xruns %u, resyncs %u\n",
                format_name(s->cfg.format), s->cfg.channels,
                s->cfg.period_frames, s->cfg.buffer_frames,
                fill, s->target_fill, s->fill_min, s->fill_max,
                __atomic_load_n(&s->ratio_ppm, __ATOMIC_RELAXED),
                __atomic_load_n(&r->overruns, __ATOMIC_RELAXED),
                __atomic_load_n(&s->underflows, __ATOMIC_RELAXED),
                __atomic_load_n(&s->xruns, __ATOMIC_RELAXED),
                s->resyncs);

        s->fill_min = fill;
        s->fill_max = fill;
    }

    if (fclose(f) != 0 || rename(tmp, e->stats_path) != 0) {
        if (!e->stats_failed) {
            fprintf(stderr, LOG_PREFIX "cannot write %s: %s\n", e->stats_path, strerror(errno));
            e->stats_failed = 1;
        }
        unlink(tmp);
        return;
    }

    e->stats_failed = 0;
}

static void* discovery_thread(void* arg)
{
    aux_engine_t* e = arg;

    pthread_mutex_lock(&e->lock);

    while (!e->stop) {
        pthread_mutex_unlock(&e->lock);

        scan(e);
        if (e->log_glitches) {
            check_health(e);
        }
        write_stats(e);

        pthread_mutex_lock(&e->lock);

        // A timed wait, not sleep(1), so aux_engine_stop() is not held up for
        // up to a second every time a pedalboard is switched.
        struct timespec deadline;

        clock_gettime(CLOCK_MONOTONIC, &deadline);
        deadline.tv_sec += 1;

        while (!e->stop) {
            if (pthread_cond_timedwait(&e->cond, &e->lock, &deadline) == ETIMEDOUT) {
                break;
            }
        }
    }

    pthread_mutex_unlock(&e->lock);

    return NULL;
}

// --- lifecycle -------------------------------------------------------------

aux_engine_t* aux_engine_create(const aux_engine_params_t* params,
                                const aux_sink_ops_t* ops, void* ops_ctx)
{
    aux_engine_t* e = calloc(1, sizeof(*e));

    if (e == NULL) {
        return NULL;
    }

    e->rings = aligned_alloc(64, sizeof(aux_ring_t) * AUX_ENGINE_MAX_SINKS);
    if (e->rings == NULL) {
        free(e);
        return NULL;
    }
    memset(e->rings, 0, sizeof(aux_ring_t) * AUX_ENGINE_MAX_SINKS);

    for (int n = 0; n < AUX_ENGINE_MAX_SINKS; n++) {
        aux_sink_t* s = &e->sinks[n];

        s->engine = e;
        s->index = n;
        s->buf = malloc((size_t)AUX_MAX_PERIOD * AUX_MAX_FRAME_BYTES);

        if (s->buf == NULL) {
            aux_engine_destroy(e);
            return NULL;
        }
    }

    for (int b = 0; b < AUX_ENGINE_NUM_BUSES; b++) {
        e->bus_failed_card[b] = -1;
    }

    e->latency_ms = clamp_latency(params->latency_ms);
    e->writer_priority = params->writer_priority;
    e->log_glitches = params->log_glitches;
    e->ops = ops;
    e->ops_ctx = ops_ctx;

    if (params->stats_path != NULL) {
        e->stats_path = strdup(params->stats_path);
    }

    pthread_condattr_t ca;

    pthread_mutex_init(&e->lock, NULL);
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&e->cond, &ca);
    pthread_condattr_destroy(&ca);

    return e;
}

int aux_engine_start(aux_engine_t* e)
{
    if (e->discovery_started) {
        return 0;
    }

    pthread_mutex_lock(&e->lock);
    e->stop = 0;
    pthread_mutex_unlock(&e->lock);

    if (start_thread(&e->discovery, 0, discovery_thread, e) < 0) {
        fprintf(stderr, LOG_PREFIX "cannot start discovery thread\n");
        return -1;
    }

    e->discovery_started = 1;

    return 0;
}

void aux_engine_stop(aux_engine_t* e)
{
    // Discovery first, so nothing claims a card while the writers wind down.
    if (e->discovery_started) {
        pthread_mutex_lock(&e->lock);
        e->stop = 1;
        pthread_cond_signal(&e->cond);
        pthread_mutex_unlock(&e->lock);

        pthread_join(e->discovery, NULL);
        e->discovery_started = 0;
    }

    // Every writer waits with a stop check at most a millisecond apart, or is
    // in a blocking write that the device finishes within a period, so this
    // takes a few milliseconds per card. Each writer releases its own sink,
    // which closes the device.
    for (int n = 0; n < AUX_ENGINE_MAX_SINKS; n++) {
        __atomic_store_n(&e->sinks[n].stop, 1, __ATOMIC_RELEASE);
    }

    for (int n = 0; n < AUX_ENGINE_MAX_SINKS; n++) {
        aux_sink_t* s = &e->sinks[n];

        if (s->thread_started) {
            pthread_join(s->tid, NULL);
            s->thread_started = 0;
        }
    }

    __atomic_store_n(&e->active, 0, __ATOMIC_SEQ_CST);

    // A restart is a fresh look at every card, the failed ones included.
    memset(e->failed, 0, sizeof(e->failed));
    for (int b = 0; b < AUX_ENGINE_NUM_BUSES; b++) {
        __atomic_store_n(&e->bus_failed_card[b], -1, __ATOMIC_RELAXED);
    }

    if (e->stats_path != NULL) {
        unlink(e->stats_path);
    }
}

void aux_engine_destroy(aux_engine_t* e)
{
    if (e == NULL) {
        return;
    }

    aux_engine_stop(e);

    for (int n = 0; n < AUX_ENGINE_MAX_SINKS; n++) {
        free(e->sinks[n].buf);
    }

    pthread_cond_destroy(&e->cond);
    pthread_mutex_destroy(&e->lock);
    free(e->stats_path);
    free(e->rings);
    free(e);
}

void aux_engine_set_latency_ms(aux_engine_t* e, int ms)
{
    __atomic_store_n(&e->latency_ms, clamp_latency(ms), __ATOMIC_RELAXED);
}

void aux_engine_get_status(aux_engine_t* e, aux_engine_status_t* out)
{
    out->glitches = 0;

    for (int b = 0; b < AUX_ENGINE_NUM_BUSES; b++) {
        out->state[b] = AUX_BUS_NO_DEVICE;
        out->ppm[b] = 0;
    }

    for (int n = 0; n < AUX_ENGINE_MAX_SINKS; n++) {
        aux_sink_t* s = &e->sinks[n];

        out->glitches += __atomic_load_n(&e->rings[n].overruns, __ATOMIC_RELAXED) +
                         __atomic_load_n(&s->underflows, __ATOMIC_RELAXED) +
                         __atomic_load_n(&s->xruns, __ATOMIC_RELAXED);

        if (!__atomic_load_n(&s->in_use, __ATOMIC_ACQUIRE)) {
            continue;
        }

        for (int b = 0; b < AUX_ENGINE_NUM_BUSES; b++) {
            if (s->bus_mask & (1 << b)) {
                out->state[b] = AUX_BUS_RUNNING;
                out->ppm[b] = __atomic_load_n(&s->ratio_ppm, __ATOMIC_RELAXED);
            }
        }
    }

    for (int b = 0; b < AUX_ENGINE_NUM_BUSES; b++) {
        if (out->state[b] == AUX_BUS_NO_DEVICE &&
            __atomic_load_n(&e->bus_failed_card[b], __ATOMIC_RELAXED) >= 0) {
            out->state[b] = AUX_BUS_FAILED;
        }
    }
}

// --- the real device: ALSA -------------------------------------------------

static int alsa_next_card(void* ctx, int* card)
{
    (void)ctx;
    return snd_card_next(card);
}

// First playback device on a card, or -1. This is what rejects USB capture-only
// hardware such as webcam microphones, and USB MIDI devices that also register
// a card.
static int alsa_first_playback_device(snd_ctl_t* ctl)
{
    snd_pcm_info_t* info;
    int device = -1;

    snd_pcm_info_alloca(&info);

    for (;;) {
        if (snd_ctl_pcm_next_device(ctl, &device) < 0 || device < 0) {
            return -1;
        }

        snd_pcm_info_set_device(info, (unsigned int)device);
        snd_pcm_info_set_subdevice(info, 0);
        snd_pcm_info_set_stream(info, SND_PCM_STREAM_PLAYBACK);

        if (snd_ctl_pcm_info(ctl, info) >= 0) {
            return device;
        }
    }
}

static int alsa_probe(void* ctx, int card, int* device, char* name, size_t name_len)
{
    char ctlname[32];
    snd_ctl_t* ctl;
    snd_ctl_card_info_t* info;

    (void)ctx;

    snprintf(ctlname, sizeof(ctlname), "hw:%d", card);
    if (snd_ctl_open(&ctl, ctlname, 0) < 0) {
        return -1;
    }

    snd_ctl_card_info_alloca(&info);
    if (snd_ctl_card_info(ctl, info) < 0) {
        snd_ctl_close(ctl);
        return -1;
    }

    // The driver name is the whole test. Everything the kernel binds to
    // snd-usb-audio reports "USB-Audio", and the on-board LooperlativeLP1 and
    // pisound cards report something else entirely, so no name blacklist is
    // needed to keep jackd's own card out of this.
    const char* driver = snd_ctl_card_info_get_driver(info);

    if (driver == NULL || strcmp(driver, "USB-Audio") != 0) {
        snd_ctl_close(ctl);
        return -1;
    }

    const char* cardname = snd_ctl_card_info_get_name(info);

    snprintf(name, name_len, "%s", cardname != NULL ? cardname : "unknown");
    *device = alsa_first_playback_device(ctl);

    snd_ctl_close(ctl);

    return *device < 0 ? -1 : 0;
}

// Open and configure hw:card,device. Deliberately not plughw or dmix: both
// insert their own buffering and rate conversion, which is exactly what this
// file is replacing.
static int alsa_open(void* ctx, int card, int device, aux_pcm_config_t* cfg,
                     void** handle, const char** why)
{
    static const struct {
        snd_pcm_format_t alsa;
        aux_format_t     ours;
    } formats[] = {
        { SND_PCM_FORMAT_S32_LE,  AUX_FMT_S32_LE },
        { SND_PCM_FORMAT_S24_3LE, AUX_FMT_S24_3LE },
        { SND_PCM_FORMAT_S16_LE,  AUX_FMT_S16_LE },
    };

    char devname[32];
    snd_pcm_t* pcm;
    snd_pcm_hw_params_t* hw;
    snd_pcm_sw_params_t* sw;
    int err;

    (void)ctx;

    snprintf(devname, sizeof(devname), "hw:%d,%d", card, device);

    err = snd_pcm_open(&pcm, devname, SND_PCM_STREAM_PLAYBACK, 0);
    if (err < 0) {
        *why = snd_strerror(err);
        return err;
    }

    snd_pcm_hw_params_alloca(&hw);

    if (snd_pcm_hw_params_any(pcm, hw) < 0) {
        *why = "no configurations";
        goto fail;
    }

    // We do our own resampling; do not let ALSA add any.
    snd_pcm_hw_params_set_rate_resample(pcm, hw, 0);

    if (snd_pcm_hw_params_set_access(pcm, hw, SND_PCM_ACCESS_RW_INTERLEAVED) < 0) {
        *why = "no interleaved access";
        goto fail;
    }

    unsigned int i;

    for (i = 0; i < sizeof(formats) / sizeof(formats[0]); i++) {
        if (snd_pcm_hw_params_set_format(pcm, hw, formats[i].alsa) >= 0) {
            break;
        }
    }
    if (i == sizeof(formats) / sizeof(formats[0])) {
        *why = "no usable sample format";
        goto fail;
    }
    cfg->format = formats[i].ours;

    if (snd_pcm_hw_params_set_rate(pcm, hw, AUX_ENGINE_RATE, 0) < 0) {
        *why = "no 48kHz";
        goto fail;
    }

    // The lowest channel count of 2 or more. Many multi-output interfaces only
    // offer their full width, so asking for exactly 2 would turn them away.
    unsigned int min = 2;
    unsigned int max = AUX_ENGINE_MAX_CHANNELS;
    unsigned int channels;

    if (snd_pcm_hw_params_set_channels_min(pcm, hw, &min) < 0 ||
        snd_pcm_hw_params_set_channels_max(pcm, hw, &max) < 0 ||
        snd_pcm_hw_params_set_channels_first(pcm, hw, &channels) < 0) {
        *why = "no 2 to 8 channel configuration";
        goto fail;
    }
    cfg->channels = (int)channels;

    snd_pcm_uframes_t period = AUX_PERIOD_FRAMES;

    if (snd_pcm_hw_params_set_period_size_near(pcm, hw, &period, NULL) < 0) {
        *why = "period size refused";
        goto fail;
    }

    unsigned int periods = AUX_PERIODS;

    snd_pcm_hw_params_set_periods_near(pcm, hw, &periods, NULL);

    if (snd_pcm_hw_params(pcm, hw) < 0) {
        *why = "hw params refused";
        goto fail;
    }

    snd_pcm_uframes_t buffer = 0;

    snd_pcm_hw_params_get_period_size(hw, &period, NULL);
    snd_pcm_hw_params_get_buffer_size(hw, &buffer);

    cfg->period_frames = (int)period;
    cfg->buffer_frames = (int)buffer;

    snd_pcm_sw_params_alloca(&sw);
    if (snd_pcm_sw_params_current(pcm, sw) >= 0) {
        // Start only once the buffer is full, so the device never begins from
        // a nearly empty buffer and xruns immediately.
        snd_pcm_sw_params_set_start_threshold(pcm, sw, buffer);
        snd_pcm_sw_params_set_avail_min(pcm, sw, period);
        snd_pcm_sw_params(pcm, sw);
    }

    *handle = pcm;

    return 0;

fail:
    snd_pcm_close(pcm);

    return -EINVAL;
}

static long alsa_writei(void* pcm, const void* buf, unsigned long frames)
{
    return (long)snd_pcm_writei((snd_pcm_t*)pcm, buf, (snd_pcm_uframes_t)frames);
}

static long alsa_delay(void* pcm)
{
    snd_pcm_sframes_t delay;
    int err = snd_pcm_delay((snd_pcm_t*)pcm, &delay);

    return err < 0 ? (long)err : (long)delay;
}

static int alsa_prepare(void* pcm)
{
    return snd_pcm_prepare((snd_pcm_t*)pcm);
}

static int alsa_resume(void* pcm)
{
    return snd_pcm_resume((snd_pcm_t*)pcm);
}

static void alsa_close(void* pcm)
{
    snd_pcm_close((snd_pcm_t*)pcm);
}

const aux_sink_ops_t aux_engine_alsa_ops = {
    alsa_next_card,
    alsa_probe,
    alsa_open,
    alsa_writei,
    alsa_delay,
    alsa_prepare,
    alsa_resume,
    alsa_close,
};
