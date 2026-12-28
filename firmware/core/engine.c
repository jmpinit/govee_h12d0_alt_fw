#include "engine.h"

#include <string.h>

#include "hal.h"
#include "util.h"
#include "zones_table.h"

const struct zone_info *const zones = zone_table;

struct fade {
    float from[CHANNELS], to[CHANNELS];
    int64_t t0, dur;
};

static struct fade fades[ZONE_COUNT];
static struct {
    float from, to;
    int64_t t0, dur;
} master = {1, 1, 0, 0};
static float max_level = 0.02f;
static const float (*override)[CHANNELS];
static uint64_t last_frame_us;

uint16_t engine_out[ZONE_COUNT][CHANNELS];
uint32_t engine_frames;
float engine_power_scale = 1.0f;

/*
 * The supplies' capacity isn't known, so cap the total drive: the sum over
 * every channel of every zone may not exceed the equivalent of two channels
 * fully on in every zone. Brighter requests are scaled down uniformly.
 */
#define POWER_BUDGET (2.0f * ZONE_COUNT)

static float clamp01(float v)
{
    return v < 0 ? 0 : v > 1 ? 1 : v;
}

static float progress(int64_t t0, int64_t dur, int64_t now)
{
    if (dur <= 0 || now >= t0 + dur) {
        return 1.0f;
    }
    if (now <= t0) {
        return 0.0f;
    }
    return (float)(now - t0) / (float)dur;
}

void engine_init(void)
{
    memset(fades, 0, sizeof(fades));
    master.from = master.to = 1;
    master.dur = 0;
}

void engine_get(unsigned zone, float out[CHANNELS])
{
    if (zone >= ZONE_COUNT) {
        return;
    }
    struct fade *f = &fades[zone];
    float p = progress(f->t0, f->dur, ptime_ms());
    for (int c = 0; c < CHANNELS; c++) {
        out[c] = f->from[c] + (f->to[c] - f->from[c]) * p;
    }
}

void engine_fade(unsigned zone, const float c[CHANNELS], int64_t dur_ms)
{
    if (zone >= ZONE_COUNT) {
        return;
    }
    struct fade *f = &fades[zone];
    float now[CHANNELS];
    engine_get(zone, now);
    for (int i = 0; i < CHANNELS; i++) {
        f->from[i] = now[i];
        f->to[i] = clamp01(c[i]);
    }
    f->t0 = ptime_ms();
    f->dur = dur_ms;
}

static float master_now(void)
{
    float p = progress(master.t0, master.dur, ptime_ms());
    return master.from + (master.to - master.from) * p;
}

void engine_level(float level, int64_t dur_ms)
{
    master.from = master_now();
    master.to = clamp01(level);
    master.t0 = ptime_ms();
    master.dur = dur_ms;
}

void engine_clear(void)
{
    static const float off[CHANNELS];
    for (unsigned z = 0; z < ZONE_COUNT; z++) {
        engine_fade(z, off, 0);
    }
    engine_level(1, 0);
}

void engine_override(const float (*colors)[CHANNELS])
{
    override = colors;
}

void engine_set_max_level(float level)
{
    max_level = clamp01(level);
}

bool engine_poll(void)
{
    uint64_t now_us = hal_micros();
    if (now_us - last_frame_us < ENGINE_FRAME_MS * 1000u) {
        return false;
    }
    last_frame_us = now_us;

    static float v[ZONE_COUNT][CHANNELS];
    float total = 0;
    float m = master_now();
    for (unsigned z = 0; z < ZONE_COUNT; z++) {
        if (override) {
            memcpy(v[z], override[z], sizeof(v[z]));
        } else {
            engine_get(z, v[z]);
            for (int c = 0; c < CHANNELS; c++) {
                v[z][c] *= m;
            }
        }
        for (int c = 0; c < CHANNELS; c++) {
            v[z][c] = clamp01(v[z][c]) * max_level;
            total += v[z][c];
        }
    }
    engine_power_scale = total > POWER_BUDGET ? POWER_BUDGET / total : 1.0f;
    for (unsigned z = 0; z < ZONE_COUNT; z++) {
        for (int c = 0; c < CHANNELS; c++) {
            engine_out[z][c] = (uint16_t)(v[z][c] * engine_power_scale * 65535.0f + 0.5f);
        }
        hal_led_set(z, engine_out[z]);
    }
    hal_led_show();
    engine_frames++;
    return true;
}
