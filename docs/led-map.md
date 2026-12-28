# LED zone and colour map

Where each zone of each chain is, and which colour each channel is, mapped with a webcam. The result is
[hardware/layout.json](../hardware/layout.json), which the web app draws from.

## Colour channels

The five channels of every zone, in wire order, on all three chains:

| Channel | Colour |
|---|---|
| 0 | Red |
| 1 | Green |
| 2 | Blue |
| 3 | Cool white |
| 4 | Warm white |

Identified by lighting each channel alone on a whole chain. Red, green
and blue are unmistakable in the shots. Channel 3 is a neutral-to-bluish
white and channel 4 a yellowish white. The webcam saturates, so the
measured chromaticities in the layout file (`channel_colors_measured`)
are only a sanity check. Red, green and blue have the largest R, G and B
share, channel 3 is neutral, and channel 4 leans red.

## Zone layout

Angles are in degrees, 0° pointing right and increasing clockwise as
seen from the front: the side the front panel faces out of and the
camera's view into the open housing. Each band of zones is evenly spaced:
zone *k* of a band sits at `a0 + step × k`.

### Front panel: 28 zones in three concentric bands

| Zones | Band | Radius (disc = 1) | `a0` | `step` |
|---|---|---|---|---|
| 0–17 | Outer band, 18 zones | 0.63–1.0 | 270° (top) | −20° (counter-clockwise) |
| 18–25 | Middle band, 8 zones | 0.30–0.63 | 268° (top) | −45° (counter-clockwise) |
| 26–27 | Centre, two halves | 0–0.30 | 261° (26 = top half) | 180° |

Every zone fitted the even-spacing model (rms error 3.9° on the outer
band). The panel's LED clusters sit in concentric rings, and each zone is
an arc of those rings.

**Orientation caveat:** the front panel was mapped while lying LED-side
up beside the open housing, so these angles are in the panel's own
frame. Assembled, it's turned around and set into the housing's centre,
and the rotation between the two frames isn't known. The web app has a
rotation and mirror control for it, saved per browser. Measuring it
needs a mapping shot with the light assembled: light front zone 0 and
compare it with outer-ring zone 0.

### Outer ring: 20 zones

`a0` = 65° (lower right as seen from the front), step +18° (clockwise).
All 20 zones fit, rms error 3.2°. This is the upper rim of the housing,
around the front panel when assembled.

### Back ring: 12 zones

`a0` = 105° (bottom, just left of centre), step +30° (clockwise), the same
direction as the outer ring. This is the lower rim, which lights the
surface behind the light. Zones 4–6 shine behind the housing, out of the
camera's view. Zone 0 is mostly hidden behind the front panel, and zone
11's halo lands under it. The fit used the eight clearly visible zones,
and 7 matched within 40% of a step. The hidden zones' angles are
interpolated from the model, not measured.

The back ring's light falls on the floor below the rim, so seen from the
oblique camera its centre is displaced toward the camera. The fit searches
for that shift (`center_shift` in the layout, 0.3 of the ring radius).

### Checked with a pattern

Lighting every zone whose fitted angle points right of centre red and
the rest blue split all three chains cleanly at the same line. Splitting
top and bottom (far side green, near side warm white) did too. The same
pattern painted in the web app matched the light zone for zone.

Regenerate the firmware table after editing the layout with
`python3 scripts/gen_zones.py`.
