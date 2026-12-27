// Copyright (C) 2026 Robert Amstadt
// SPDX-License-Identifier: GPL-3.0-only

// aux_engine.h - sends two stereo buses to class-compliant USB audio outputs.
//
// The audio thread pushes finished frames into a lock-free single
// producer / single consumer ring, one writer thread per USB card drains its
// ring through a drift-compensating resampler into ALSA, and a discovery thread
// handles hotplug.
//
// Routing. A "sink" is one USB card. Each card is opened at the lowest channel
// count it offers that is 2 or more, up to AUX_ENGINE_MAX_CHANNELS.
//
//   * a card with 4+ outputs, claimed with both buses free, carries AUX1 on
//     outputs 1-2 and AUX2 on 3-4; any further outputs are silent
//   * otherwise a card carries the lowest free bus on outputs 1-2
//
// Assignment is sticky: unplugging a card frees the buses it carried, and the
// next card found claims the lowest free bus first.
//
// Threading. aux_engine_push() and aux_engine_get_status() are the only calls
// that may be made from the audio thread; neither blocks, locks or makes a
// syscall. Everything else is for the control thread (LV2 instantiate /
// activate / deactivate / cleanup), and aux_engine_start() / aux_engine_stop()
// must not overlap.

#ifndef AUX_ENGINE_H
#define AUX_ENGINE_H

#include <stddef.h>
#include <stdint.h>

#define AUX_ENGINE_RATE           48000

#define AUX_ENGINE_NUM_BUSES      2      // AUX1, AUX2
#define AUX_ENGINE_FRAME_CHANNELS 4      // AUX1 L, AUX1 R, AUX2 L, AUX2 R
#define AUX_ENGINE_MAX_SINKS      2      // never more cards than buses
#define AUX_ENGINE_MAX_CHANNELS   8      // widest card we will open

#define AUX_ENGINE_LATENCY_MIN    5      // ms; lower would underflow, as audio arrives in bursts
#define AUX_ENGINE_LATENCY_MAX    100
#define AUX_ENGINE_LATENCY_DEFAULT 10

// Engine samples are 24 bit signed in an int32, which is what the
// interpolator, clamp and format packing work on.
typedef int32_t aux_sample_t;

typedef enum {
    AUX_BUS_NO_DEVICE = 0,
    AUX_BUS_RUNNING   = 1,
    AUX_BUS_FAILED    = 2
} aux_bus_state_t;

typedef enum {
    AUX_FMT_S16_LE,
    AUX_FMT_S24_3LE,
    AUX_FMT_S32_LE
} aux_format_t;

// What the device was actually opened with.
typedef struct {
    aux_format_t format;
    int          channels;
    int          period_frames;
    int          buffer_frames;
} aux_pcm_config_t;

// The device seam. The engine reaches ALSA only through these, so the offline
// tests can drive the real writer and discovery code against
// fake cards. aux_engine_alsa_ops is the real thing.
//
// Return codes are 0 / positive on success and negative errno on failure, as
// ALSA's are; writei() returns -EPIPE for an xrun and -ESTRPIPE for a suspend.
typedef struct {
    // snd_card_next() semantics: *card = -1 starts the scan, -1 back ends it.
    int  (*next_card)(void* ctx, int* card);

    // 0 if the card is driven by snd-usb-audio and has a playback PCM, with
    // that PCM's device number and the card's name filled in. Negative for
    // anything else, which discovery skips without logging.
    int  (*probe)(void* ctx, int card, int* device, char* name, size_t name_len);

    // Open hw:card,device for playback at AUX_ENGINE_RATE, between 2 and
    // AUX_ENGINE_MAX_CHANNELS channels (lowest first), with *cfg filled in.
    // On failure *why says why, for the log.
    int  (*open)(void* ctx, int card, int device, aux_pcm_config_t* cfg,
                 void** pcm, const char** why);

    long (*writei)(void* pcm, const void* buf, unsigned long frames);
    // Frames written but not yet played, as snd_pcm_delay(); for the stats.
    long (*delay)(void* pcm);
    int  (*prepare)(void* pcm);
    int  (*resume)(void* pcm);
    void (*close)(void* pcm);
} aux_sink_ops_t;

extern const aux_sink_ops_t aux_engine_alsa_ops;

typedef struct {
    int         latency_ms;      // initial target; see aux_engine_set_latency_ms()
    int         writer_priority; // SCHED_FIFO priority, 0 for a normal thread
    const char* stats_path;      // rewritten once a second, NULL for none
    int         log_glitches;    // nonzero: log glitches to stderr, at most every 10 s
} aux_engine_params_t;

typedef struct {
    aux_bus_state_t state[AUX_ENGINE_NUM_BUSES];
    int             ppm[AUX_ENGINE_NUM_BUSES];  // correction on the bus's card
    unsigned int    glitches;  // overruns + underflow frames + xruns, all cards
} aux_engine_status_t;

typedef struct aux_engine aux_engine_t;

// Allocates; starts nothing and opens nothing. ops_ctx is passed back to the
// ops untouched. NULL on allocation failure.
aux_engine_t* aux_engine_create(const aux_engine_params_t* params,
                                const aux_sink_ops_t* ops, void* ops_ctx);

// Start the discovery thread, which claims cards as they appear. 0 on success.
int  aux_engine_start(aux_engine_t* e);

// Stop and join discovery, then every writer, and close every device. Returns
// with no engine threads left running. Safe to call when not started.
void aux_engine_stop(aux_engine_t* e);

// Stops it first if needed.
void aux_engine_destroy(aux_engine_t* e);

// Audio thread. One call per JACK cycle: in[] is AUX1 L, AUX1 R, AUX2 L,
// AUX2 R, and a NULL entry is silence. Never blocks; a full ring drops the
// frame and counts it as an overrun.
void aux_engine_push(aux_engine_t* e, const float* const in[AUX_ENGINE_FRAME_CHANNELS],
                     uint32_t n_frames);

// Audio thread. Clamped to AUX_ENGINE_LATENCY_MIN..MAX; each running writer
// resyncs onto the new target at its next period.
void aux_engine_set_latency_ms(aux_engine_t* e, int ms);

// Audio thread. A lock-free snapshot; fields may be a period apart.
void aux_engine_get_status(aux_engine_t* e, aux_engine_status_t* out);

#endif // AUX_ENGINE_H
