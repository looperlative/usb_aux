// Copyright (C) 2026 Robert Amstadt
// SPDX-License-Identifier: GPL-3.0-only

// Looperlative USB Aux Out - LV2 sink that feeds two stereo buses to the
// outputs of a class-compliant USB audio device.
//
// This file is the LV2 glue; the device side is aux_engine.c.
//
// One engine per process. The engine claims the USB cards, and its rings are
// single producer, so two instances feeding one would corrupt them and two
// engines would fight over the cards. The first instance to activate owns the
// engine; any other reports "duplicate" on both status ports and ignores its
// input. Ownership is settled in activate() and given up in deactivate() or
// cleanup(), which are never called concurrently with run() on the same
// instance, so run() reads the owner flag without a lock.
//
// The port order is fixed now, because a pedalboard saved against this
// skeleton stores values by symbol and connections by port, and changing it
// later would orphan both.

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "lv2/core/lv2.h"

#include "aux_engine.h"

#define USB_AUX_URI "http://looperlative.com/plugins/usb_aux"

// Values reported on aux1_status / aux2_status. usb_aux.ttl declares the same
// numbers as scale points, so change both or neither.
typedef enum {
    STATUS_NO_DEVICE = 0,
    STATUS_RUNNING   = 1,
    STATUS_FAILED    = 2,
    STATUS_DUPLICATE = 3
} AuxStatus;

_Static_assert((int)STATUS_NO_DEVICE == (int)AUX_BUS_NO_DEVICE &&
               (int)STATUS_RUNNING == (int)AUX_BUS_RUNNING &&
               (int)STATUS_FAILED == (int)AUX_BUS_FAILED,
               "status values must match the engine's");

typedef enum {
    PORT_ENABLED     = 0,
    PORT_LATENCY_MS  = 1,
    PORT_AUX1_STATUS = 2,
    PORT_AUX2_STATUS = 3,
    PORT_AUX1_PPM    = 4,
    PORT_AUX2_PPM    = 5,
    PORT_GLITCHES    = 6,
    PORT_AUX1_L      = 7,
    PORT_AUX1_R      = 8,
    PORT_AUX2_L      = 9,
    PORT_AUX2_R      = 10
} PortIndex;

#define NUM_AUDIO_IN 4

// The writer threads run real-time, but below jackd (70) and mod-host's
// process threads (65), so a USB card can never hold up the audio graph.
#define WRITER_PRIORITY 60

// cat it over ssh: which card carries which bus, fill, correction, glitches.
#define STATS_PATH "/run/usb_aux.stats"

// Debugging is on while this file exists, checked once per pedalboard load.
// Off, the engine writes nothing to any filesystem in steady state: no stats
// file, no glitch log. Writes cost the audio graph measurably (a slow run of
// cycles once a second on the device), and none of it is needed to perform.
// The glitches port still counts either way.
#define DEBUG_FLAG "/data/config/usb_aux.debug"

typedef struct {
    // Control inputs.
    const float* enabled;
    const float* latency_ms;

    // Control outputs. Every one is lv2:connectionOptional, so each may be NULL.
    float* aux1_status;
    float* aux2_status;
    float* aux1_ppm;
    float* aux2_ppm;
    float* glitches;

    // AUX1 L, AUX1 R, AUX2 L, AUX2 R.
    const float* in[NUM_AUDIO_IN];

    bool owner;      // this instance drives the engine
    bool duplicate;  // activated while another instance owned it
    int  latency;    // last value passed to the engine
} UsbAux;

static pthread_mutex_t engine_lock = PTHREAD_MUTEX_INITIALIZER;
static aux_engine_t*   engine;        // non-NULL while an instance owns it
static UsbAux*         engine_owner;

static LV2_Handle
instantiate(const LV2_Descriptor*     descriptor,
            double                    rate,
            const char*               bundle_path,
            const LV2_Feature* const* features)
{
    (void)descriptor;
    (void)bundle_path;
    (void)features;

    // The engine resamples against a fixed 48 kHz, which is what jackd runs at
    // on both boards (S60jackd). Refuse anything else rather than play USB
    // audio at the wrong pitch.
    if (rate != 48000.0) {
        return NULL;
    }

    UsbAux* self = (UsbAux*)calloc(1, sizeof(UsbAux));
    return (LV2_Handle)self;
}

static void
connect_port(LV2_Handle instance, uint32_t port, void* data)
{
    UsbAux* self = (UsbAux*)instance;

    switch ((PortIndex)port) {
        case PORT_ENABLED:     self->enabled = (const float*)data; break;
        case PORT_LATENCY_MS:  self->latency_ms = (const float*)data; break;
        case PORT_AUX1_STATUS: self->aux1_status = (float*)data; break;
        case PORT_AUX2_STATUS: self->aux2_status = (float*)data; break;
        case PORT_AUX1_PPM:    self->aux1_ppm = (float*)data; break;
        case PORT_AUX2_PPM:    self->aux2_ppm = (float*)data; break;
        case PORT_GLITCHES:    self->glitches = (float*)data; break;
        case PORT_AUX1_L:
        case PORT_AUX1_R:
        case PORT_AUX2_L:
        case PORT_AUX2_R:
            self->in[port - PORT_AUX1_L] = (const float*)data;
            break;
    }
}

static int
latency_from_port(const UsbAux* self)
{
    float ms = self->latency_ms ? *self->latency_ms : (float)AUX_ENGINE_LATENCY_DEFAULT;

    return (int)(ms + 0.5f);
}

// Blocking is fine here: activate, deactivate and cleanup all run on mod-host's
// control thread, never the audio thread.
static void
activate(LV2_Handle instance)
{
    UsbAux* self = (UsbAux*)instance;

    pthread_mutex_lock(&engine_lock);

    if (engine_owner != NULL) {
        self->duplicate = true;
        fprintf(stderr, "usb_aux: another USB Aux Out is already running; this one does nothing\n");
    } else {
        bool debug = access(DEBUG_FLAG, F_OK) == 0;
        aux_engine_params_t params = {
            .latency_ms      = latency_from_port(self),
            .writer_priority = WRITER_PRIORITY,
            .stats_path      = debug ? STATS_PATH : NULL,
            .log_glitches    = debug,
        };

        engine = aux_engine_create(&params, &aux_engine_alsa_ops, NULL);

        if (engine != NULL && aux_engine_start(engine) == 0) {
            engine_owner = self;
            self->owner = true;
            self->latency = params.latency_ms;
        } else {
            aux_engine_destroy(engine);
            engine = NULL;
            fprintf(stderr, "usb_aux: cannot start the engine\n");
        }
    }

    pthread_mutex_unlock(&engine_lock);
}

static void
release_engine(UsbAux* self)
{
    pthread_mutex_lock(&engine_lock);

    if (self->owner) {
        // Stops discovery and every writer and closes the cards before
        // returning, so nothing of ours is left running once mod-host frees
        // this instance.
        aux_engine_destroy(engine);
        engine = NULL;
        engine_owner = NULL;
        self->owner = false;
    }

    self->duplicate = false;

    pthread_mutex_unlock(&engine_lock);
}

static void
put(float* port, float value)
{
    if (port) {
        *port = value;
    }
}

// No locks, no allocation and no syscalls: the engine calls here are a ring
// write and a handful of atomic loads.
static void
run(LV2_Handle instance, uint32_t n_samples)
{
    UsbAux* self = (UsbAux*)instance;

    if (!self->owner) {
        float status = self->duplicate ? (float)STATUS_DUPLICATE : (float)STATUS_NO_DEVICE;

        put(self->aux1_status, status);
        put(self->aux2_status, status);
        put(self->aux1_ppm, 0.0f);
        put(self->aux2_ppm, 0.0f);
        put(self->glitches, 0.0f);
        return;
    }

    int latency = latency_from_port(self);

    if (latency != self->latency) {
        self->latency = latency;
        aux_engine_set_latency_ms(engine, latency);
    }

    // Bypassed: keep the cards fed with silence rather than starving them, so
    // switching back on costs no xrun and no resync.
    static const float* const silence[NUM_AUDIO_IN] = { NULL, NULL, NULL, NULL };
    bool enabled = self->enabled == NULL || *self->enabled > 0.5f;

    aux_engine_push(engine, enabled ? self->in : silence, n_samples);

    aux_engine_status_t st;

    aux_engine_get_status(engine, &st);

    // aux_bus_state_t and AuxStatus share their values for the states the
    // engine reports (checked at the top of the file); STATUS_DUPLICATE is
    // ours alone.
    put(self->aux1_status, (float)st.state[0]);
    put(self->aux2_status, (float)st.state[1]);
    put(self->aux1_ppm, (float)st.ppm[0]);
    put(self->aux2_ppm, (float)st.ppm[1]);
    put(self->glitches, (float)st.glitches);
}

static void
deactivate(LV2_Handle instance)
{
    release_engine((UsbAux*)instance);
}

// A host may free an instance without deactivating it first.
static void
cleanup(LV2_Handle instance)
{
    release_engine((UsbAux*)instance);
    free(instance);
}

static const void*
extension_data(const char* uri)
{
    (void)uri;
    return NULL;
}

static const LV2_Descriptor descriptor = {
    USB_AUX_URI,
    instantiate,
    connect_port,
    activate,
    run,
    deactivate,
    cleanup,
    extension_data
};

LV2_SYMBOL_EXPORT
const LV2_Descriptor*
lv2_descriptor(uint32_t index)
{
    switch (index) {
        case 0:  return &descriptor;
        default: return NULL;
    }
}
