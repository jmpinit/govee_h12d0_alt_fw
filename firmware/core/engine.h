#ifndef LAMP_ENGINE_H
#define LAMP_ENGINE_H

/*
 * The light engine: per-zone fades and a master level, interpolated natively
 * at the render rate, so programs only set targets. Colours are 5 linear
 * channels (red, green, blue, cool white, warm white), 0..1.
 */

#include <stdbool.h>
#include <stdint.h>

#define ZONE_COUNT 60
#define CHANNELS 5
#define ENGINE_FRAME_MS 20

struct zone_info {
    uint8_t chain, index;
    float angle, radius, x, y;
};
extern const struct zone_info *const zones;

void engine_init(void);

/* Program-time based (util.h ptime_ms). dur_ms <= 0 jumps immediately. */
void engine_fade(unsigned zone, const float c[CHANNELS], int64_t dur_ms);
void engine_level(float level, int64_t dur_ms);
void engine_get(unsigned zone, float out[CHANNELS]);
void engine_clear(void);

/*
 * A system pattern (setup mode, SAS colours) drawn instead of the program's
 * output, in absolute channel values. NULL releases it.
 */
void engine_override(const float (*colors)[CHANNELS]);

/* Global output cap from the config (0..1). */
void engine_set_max_level(float level);

/* Render if a frame is due. Returns true if it rendered. */
bool engine_poll(void);

/* Rendered output, for STATUS and the simulator. */
extern uint16_t engine_out[ZONE_COUNT][CHANNELS];
extern uint32_t engine_frames;
extern float engine_power_scale;    /* < 1 while the power limiter is active */

#endif
