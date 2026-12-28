"""Sunrise times on the host, for choosing preview windows. Port of firmware/core/sun.c."""

import math

DAY_MS = 86400000


def _sun(utc_ms):
    jd = utc_ms / 86400000.0 + 2440587.5
    t = (jd - 2451545.0) / 36525.0
    l0 = (280.46646 + t * (36000.76983 + t * 0.0003032)) % 360.0
    m = math.radians(357.52911 + t * (35999.05029 - 0.0001537 * t))
    e = 0.016708634 - t * (0.000042037 + 0.0000001267 * t)
    c = (math.sin(m) * (1.914602 - t * (0.004817 + 0.000014 * t)) +
         math.sin(2 * m) * (0.019993 - 0.000101 * t) + math.sin(3 * m) * 0.000289)
    omega = math.radians(125.04 - 1934.136 * t)
    lam = math.radians(l0 + c - 0.00569 - 0.00478 * math.sin(omega))
    eps0 = 23.0 + (26.0 + (21.448 - t * (46.815 + t * (0.00059 - t * 0.001813))) / 60.0) / 60.0
    eps = math.radians(eps0 + 0.00256 * math.cos(omega))
    decl = math.asin(math.sin(eps) * math.sin(lam))
    y = math.tan(eps / 2) ** 2
    l0r = math.radians(l0)
    eot = 4 * math.degrees(y * math.sin(2 * l0r) - 2 * e * math.sin(m) +
                           4 * e * y * math.sin(m) * math.cos(2 * l0r) -
                           0.5 * y * y * math.sin(4 * l0r) - 1.25 * e * e * math.sin(2 * m))
    return decl, eot


def crossing(lat, lon, utc_ms, elevation=-0.833, rising=True):
    """UTC ms when the sun crosses `elevation` during the local mean solar day of utc_ms."""
    shift = int(lon * 240000.0)
    base = ((utc_ms + shift) // DAY_MS) * DAY_MS
    t = base + DAY_MS // 2 - shift
    for _ in range(4):
        decl, eot = _sun(t)
        la = math.radians(lat)
        ch = (math.sin(math.radians(elevation)) - math.sin(la) * math.sin(decl)) / (math.cos(la) * math.cos(decl))
        if abs(ch) > 1:
            return None
        ha_min = math.degrees(math.acos(ch)) * 4.0
        noon_min = 720.0 - 4.0 * lon - eot
        t = base + int((noon_min + (-ha_min if rising else ha_min)) * 60000.0)
    return t


def next_sunrise(lat, lon, now_ms):
    for day in range(0, 3):
        t = crossing(lat, lon, now_ms + day * DAY_MS)
        if t is not None and t > now_ms:
            return t
    return None
