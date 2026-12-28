"""The host's time zone as a POSIX TZ string, which the lamp's C library understands."""

import os


def local_zone_name():
    tz = os.environ.get("TZ", "").lstrip(":")
    if tz and "/" in tz and not tz.startswith("/"):
        return tz
    path = os.path.realpath("/etc/localtime")
    marker = "zoneinfo/"
    return path.split(marker, 1)[1] if marker in path else None


def posix_tz(zone=None):
    """The POSIX TZ rule from the footer of the zone's TZif (v2+) file, e.g.
    "America/New_York" -> "EST5EDT,M3.2.0,M11.1.0". None if unavailable."""
    zone = zone or local_zone_name()
    if not zone:
        return None
    for base in ("/usr/share/zoneinfo", "/var/db/timezone/zoneinfo"):
        path = os.path.join(base, zone)
        if os.path.isfile(path):
            with open(path, "rb") as f:
                data = f.read()
            if not data.startswith(b"TZif") or data[4:5] in (b"\0", b"1"):
                return None
            footer = data.rstrip(b"\n").rsplit(b"\n", 1)[-1].decode("ascii", "replace")
            return footer or None
    return None
