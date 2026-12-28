"""The home app's state, and its encoding into the home program's mailboxes
(lua/home, docs/home-app.md#mailboxes).

Zone ids are 1-60 in the lamp's order: front panel 1-28, outer ring 29-48,
back ring 49-60. Lists here are indexed from 0 (zone id - 1). Colours are
five linear drive levels 0..1: red, green, blue, cool white, warm white.
"""

import copy
import math

ZONES = 60
CHANNELS = 5
PALETTE_SIZE = 16
EFFECTS = ("still", "breathe", "candle", "spin", "rainbow")

# Sections of the lamp: (key, label, zone ids).
SECTIONS = (
    ("center", "Front centre", range(27, 29)),
    ("middle", "Front middle", range(19, 27)),
    ("edge", "Front edge", range(1, 19)),
    ("outer", "Outer ring", range(29, 49)),
    ("back", "Back ring", range(49, 61)),
)
SECTION_OF = {zid: key for key, _, ids in SECTIONS for zid in ids}

WARM_WHITE = [0.0, 0.0, 0.0, 0.0, 1.0]

DEFAULT_STATE = {
    "sunrise_demo": False,  # transient demo mode
    "demo_speed": 120,      # solar-time multiplier
    "override": False,      # manual control instead of the sunrise schedule
    "power": True,
    "brightness": 40,       # perceptual percent; see level()
    "effect": "still",
    "speed": 30,            # percent
    "transition": 0.8,      # seconds for taps; drags send their own
    "paint": [WARM_WHITE] * ZONES,
    "sections": {key: {"on": True, "level": 100} for key, _, _ in SECTIONS},
    "preset": "warm",       # the quick preset last applied, or None
    "favorites": [],        # [{"name": str, "scene": {paint, sections, effect, speed, brightness}}]
}

MAX_FAVORITES = 24


def default_state():
    return copy.deepcopy(DEFAULT_STATE)


def to_linear(percent):
    """Perceptual percent (as on the sliders) to linear drive."""
    return max(0.0, min(1.0, percent / 100.0)) ** 2.2


def zone_colors(state):
    """The colour of every zone: paint scaled by its section's level."""
    out = []
    for i in range(ZONES):
        sec = state["sections"][SECTION_OF[i + 1]]
        k = to_linear(sec["level"]) if sec["on"] else 0.0
        out.append([v * k for v in state["paint"][i]])
    return out


def _q(c):
    return tuple(max(0, min(4095, round(v * 4095))) for v in c)


def _distance(a, b):
    # Compare in a roughly perceptual space so dim colours aren't all merged.
    return sum((math.sqrt(x / 4095) - math.sqrt(y / 4095)) ** 2 for x, y in zip(a, b))


def palette(colors, size=PALETTE_SIZE):
    """(palette, index per zone) with at most `size` colours.

    Colours are quantized to 12 bits. If there are too many, the closest
    pair is merged into their zone-weighted mean until they fit.
    """
    q = [_q(c) for c in colors]
    groups = []          # [colour, [zone indices]] in order of first use
    where = {}
    for i, c in enumerate(q):
        if c not in where:
            where[c] = len(groups)
            groups.append([c, []])
        groups[where[c]][1].append(i)
    while len(groups) > size:
        best = None
        for a in range(len(groups)):
            for b in range(a + 1, len(groups)):
                d = _distance(groups[a][0], groups[b][0])
                if best is None or d < best[0]:
                    best = (d, a, b)
        _, a, b = best
        na, nb = len(groups[a][1]), len(groups[b][1])
        mixed = tuple(round((x * na + y * nb) / (na + nb)) for x, y in zip(groups[a][0], groups[b][0]))
        groups[a] = [mixed, groups[a][1] + groups[b][1]]
        del groups[b]
    index = [0] * len(colors)
    for n, (_, zones) in enumerate(groups):
        for i in zones:
            index[i] = n
    return [g[0] for g in groups], index


def mailboxes(state, fade):
    """The home program's mailbox values for this state."""
    pal, index = palette(zone_colors(state))
    hexes = ["".join(f"{v:03x}" for v in c) for c in pal]
    out = {
        "override": bool(state["override"] or state["sunrise_demo"]),
        "sunrise_demo": state["sunrise_demo"],
        "demo_speed": state["demo_speed"],
        "power": bool(state["power"]),
        "brightness": float(to_linear(state["brightness"])),
        "effect": state["effect"],
        "speed": float(max(0, min(100, state["speed"])) / 100),
        "fade": float(max(0.0, min(30.0, fade))),
        "map": "".join(f"{i:x}" for i in index),
    }
    for p in range(4):
        out[f"pal{p + 1}"] = "".join(hexes[p * 4:p * 4 + 4])
    return out


# ---- validation of changes from clients ----

def _number(v, lo, hi):
    if isinstance(v, bool) or not isinstance(v, (int, float)) or not math.isfinite(v):
        raise ValueError("not a number")
    return max(lo, min(hi, float(v)))


def _color(v):
    if not isinstance(v, list) or len(v) != CHANNELS:
        raise ValueError("a colour is 5 numbers")
    return [_number(x, 0, 1) for x in v]


def _paint(v):
    if not isinstance(v, list) or len(v) != ZONES:
        raise ValueError(f"paint is {ZONES} colours")
    return [_color(c) for c in v]


def _sections(v):
    if not isinstance(v, dict):
        raise ValueError("sections is an object")
    out = {}
    for key, _, _ in SECTIONS:
        s = v.get(key, {})
        out[key] = {"on": bool(s.get("on", True)), "level": _number(s.get("level", 100), 0, 100)}
    return out


def _scene(v):
    if not isinstance(v, dict):
        raise ValueError("a favorite's scene is an object")
    out = {"paint": _paint(v["paint"]), "sections": _sections(v["sections"])}
    if "effect" in v:
        out["effect"] = _effect(v["effect"])
    if "speed" in v:
        out["speed"] = _number(v["speed"], 0, 100)
    if "brightness" in v:
        out["brightness"] = _number(v["brightness"], 0, 100)
    return out


def _favorites(v):
    if not isinstance(v, list) or len(v) > MAX_FAVORITES:
        raise ValueError(f"at most {MAX_FAVORITES} favorites")
    return [{"name": str(f["name"])[:40], "scene": _scene(f["scene"])} for f in v]


def _effect(v):
    if v not in EFFECTS:
        raise ValueError(f"effect is one of {', '.join(EFFECTS)}")
    return v


def _preset(v):
    return None if v is None else str(v)[:40]


VALIDATORS = {
    "override": bool,
    "sunrise_demo": bool,
    "demo_speed": lambda v: _number(v, 1, 600),
    "power": bool,
    "brightness": lambda v: _number(v, 0, 100),
    "effect": _effect,
    "speed": lambda v: _number(v, 0, 100),
    "transition": lambda v: _number(v, 0, 10),
    "paint": _paint,
    "sections": _sections,
    "preset": _preset,
    "favorites": _favorites,
}


def validate(changes):
    """Checked and normalized changes; raises ValueError."""
    if not isinstance(changes, dict):
        raise ValueError("changes must be an object")
    out = {}
    for k, v in changes.items():
        if k not in VALIDATORS:
            raise ValueError(f"unknown setting {k!r}")
        if VALIDATORS[k] is bool and not isinstance(v, bool):
            raise ValueError(f"{k} must be true or false")
        try:
            out[k] = VALIDATORS[k](v)
        except (KeyError, TypeError) as e:
            raise ValueError(f"{k}: malformed ({e})")
        except ValueError as e:
            raise ValueError(f"{k}: {e}")
    return out


def load(saved):
    """A state from saved JSON, falling back to defaults for anything invalid."""
    state = default_state()
    if isinstance(saved, dict):
        for k, v in saved.items():
            if k == "sunrise_demo":
                continue
            try:
                state.update(validate({k: v}))
            except ValueError:
                pass
    return state
