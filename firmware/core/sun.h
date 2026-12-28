#ifndef LAMP_SUN_H
#define LAMP_SUN_H

/*
 * Solar position and event times from the NOAA solar calculator equations
 * (Meeus, "Astronomical Algorithms"). Elevation is geometric: no atmospheric
 * refraction. The standard sunrise/sunset elevation of -0.833° accounts for
 * refraction and the sun's radius. Accuracy is about a minute for
 * latitudes within ±70°.
 */

#include <stdbool.h>
#include <stdint.h>

#define SUN_RISE_SET (-0.833)
#define SUN_CIVIL (-6.0)
#define SUN_NAUTICAL (-12.0)
#define SUN_ASTRONOMICAL (-18.0)

void sun_position(double lat, double lon, int64_t utc_ms, double *elevation, double *azimuth);

/* Solar noon of the local mean solar day containing utc_ms. */
int64_t sun_noon(double lat, double lon, int64_t utc_ms);

/*
 * When the sun crosses `elevation` rising (morning) or setting (evening)
 * during the local mean solar day containing utc_ms. False if it doesn't
 * (polar day or night).
 */
bool sun_crossing(double lat, double lon, int64_t utc_ms, double elevation, bool rising, int64_t *out_ms);

#endif
