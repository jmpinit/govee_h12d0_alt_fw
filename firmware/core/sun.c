#include "sun.h"

#include <math.h>

#define PI 3.14159265358979323846
#define RAD (PI / 180.0)
#define DAY_MS 86400000LL

/*
 * The FR3091E-C's FPU is single precision, so double trig is software and
 * slow (~0.3 ms per sun_position). Time and the fast-moving mean angles are
 * computed and reduced in double; the trig runs in float, which is accurate
 * to well under a second of sunrise time.
 */

struct sun {
    float decl;         /* radians */
    float eot_min;      /* equation of time, minutes */
};

#define RADF ((float)RAD)

static double norm360(double a)
{
    a = fmod(a, 360.0);
    return a < 0 ? a + 360.0 : a;
}

static struct sun sun_at(int64_t utc_ms)
{
    double jd = (double)utc_ms / 86400000.0 + 2440587.5;
    double td = (jd - 2451545.0) / 36525.0;
    float l0 = (float)norm360(280.46646 + td * (36000.76983 + td * 0.0003032));
    float m = (float)norm360(357.52911 + td * (35999.05029 - 0.0001537 * td));
    float omega = (float)norm360(125.04 - 1934.136 * td);
    float t = (float)td;
    float e = 0.016708634f - t * (0.000042037f + 0.0000001267f * t);
    float mr = m * RADF;
    float c = sinf(mr) * (1.914602f - t * (0.004817f + 0.000014f * t)) +
              sinf(2 * mr) * (0.019993f - 0.000101f * t) + sinf(3 * mr) * 0.000289f;
    float lambda = l0 + c - 0.00569f - 0.00478f * sinf(omega * RADF);
    float eps0 = 23.0f + (26.0f + (21.448f - t * (46.815f + t * (0.00059f - t * 0.001813f))) / 60.0f) / 60.0f;
    float eps = (eps0 + 0.00256f * cosf(omega * RADF)) * RADF;
    struct sun s;
    s.decl = asinf(sinf(eps) * sinf(lambda * RADF));
    float y = tanf(eps / 2);
    y *= y;
    float l0r = l0 * RADF;
    s.eot_min = 4.0f / RADF *
                (y * sinf(2 * l0r) - 2 * e * sinf(mr) + 4 * e * y * sinf(mr) * cosf(2 * l0r) -
                 0.5f * y * y * sinf(4 * l0r) - 1.25f * e * e * sinf(2 * mr));
    return s;
}

void sun_position(double lat, double lon, int64_t utc_ms, double *elevation, double *azimuth)
{
    struct sun s = sun_at(utc_ms);
    float minutes = (float)((((utc_ms % DAY_MS) + DAY_MS) % DAY_MS) / 60000.0);
    float tst = minutes + s.eot_min + 4.0f * (float)lon;    /* true solar time */
    float ha = (tst / 4.0f - 180.0f) * RADF;                /* hour angle */
    float la = (float)lat * RADF;
    float cz = sinf(la) * sinf(s.decl) + cosf(la) * cosf(s.decl) * cosf(ha);
    if (cz > 1) {
        cz = 1;
    } else if (cz < -1) {
        cz = -1;
    }
    float zen = acosf(cz);
    if (elevation) {
        *elevation = 90.0 - zen / RADF;
    }
    if (azimuth) {
        float den = cosf(la) * sinf(zen);
        double az;
        if (fabsf(den) < 1e-6f) {
            az = lat > 0 ? 180.0 : 0.0;
        } else {
            float ca = (sinf(la) * cz - sinf(s.decl)) / den;
            if (ca > 1) {
                ca = 1;
            } else if (ca < -1) {
                ca = -1;
            }
            az = acosf(ca) / RADF;
            az = ha > 0 ? norm360(az + 180.0) : norm360(540.0 - az);
        }
        *azimuth = az;
    }
}

/* Midnight (UTC ms) that starts the local mean solar day containing utc_ms. */
static int64_t solar_day_start(double lon, int64_t utc_ms)
{
    int64_t shift = (int64_t)(lon * 240000.0);              /* 4 min per degree */
    int64_t local = utc_ms + shift;
    int64_t day = local >= 0 ? local / DAY_MS : (local - DAY_MS + 1) / DAY_MS;
    return day * DAY_MS - shift;
}

/* UTC midnight of the calendar date of the local mean solar day containing utc_ms. */
static int64_t solar_date_utc(double lon, int64_t utc_ms)
{
    return solar_day_start(lon, utc_ms) + (int64_t)(lon * 240000.0);
}

int64_t sun_noon(double lat, double lon, int64_t utc_ms)
{
    (void)lat;
    int64_t base = solar_date_utc(lon, utc_ms);
    int64_t t = base + DAY_MS / 2 - (int64_t)(lon * 240000.0);
    for (int i = 0; i < 2; i++) {
        struct sun s = sun_at(t);
        t = base + (int64_t)((720.0 - 4.0 * lon - s.eot_min) * 60000.0);
    }
    return t;
}

bool sun_crossing(double lat, double lon, int64_t utc_ms, double elevation, bool rising, int64_t *out_ms)
{
    int64_t noon = sun_noon(lat, lon, utc_ms);
    int64_t t = noon;
    float la = (float)lat * RADF;
    float sin_el = sinf((float)elevation * RADF);
    for (int i = 0; i < 4; i++) {
        struct sun s = sun_at(t);
        float ch = (sin_el - sinf(la) * sinf(s.decl)) / (cosf(la) * cosf(s.decl));
        if (ch > 1 || ch < -1) {
            return false;
        }
        double ha_min = acosf(ch) / RADF * 4.0;
        /* Noon for the declination at t, then offset by the hour angle. */
        int64_t base = solar_date_utc(lon, utc_ms);
        double noon_min = 720.0 - 4.0 * lon - s.eot_min;
        double ev_min = noon_min + (rising ? -ha_min : ha_min);
        t = base + (int64_t)(ev_min * 60000.0);
    }
    *out_ms = t;
    return true;
}
