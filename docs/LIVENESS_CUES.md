# Three possible liveness cues, measured on recordings

**Status:** measurements only. Nothing here accepts or refuses anybody, and no code in `src/` uses it. The tool is `tools/cue_replay.c`.

**What this can show:** the recordings hold one person, without glasses, in two rooms, and videos of the same person on a phone. There are no prints, masks, glasses or other people. So a cue can be found present and steady on this one person, or ruled out. Nothing here shows that a cue tells a real face from a fake, and no number below is a threshold.

| Cue | Result |
|---|---|
| Light reflected in both eyes | Promising. Always there in the bright room; in the dim room often spoiled by overexposure |
| Uneven light across the face | Inconclusive. Steady from middle to edge of the face, but nothing flat to compare with, and the nose is not the brightest part |
| Infrared detail softer on skin | Drop on this camera. Cannot be separated from light direction and optics |

## Recordings used

Flash clips alternate lit and unlit infrared pictures. A lit picture is measured with the mean of its two unlit neighbours taken away, and the extra black level of lit pictures (about 24 to 26 levels here) taken away too. The first and last pictures have no neighbour and are not counted. The clips last 2.6 to 20 seconds and pictures within a clip are not independent: treat each clip as one observation, not as 19.

| Clip | Lit | Exposure changed | No face in lit minus unlit | Over 5% of face clipped | Measured |
|---|---|---|---|---|---|
| Owner, bright, both cameras | 21 | 2 | 0 | 0 | 19 |
| Owner, dim, both cameras | 21 | 1 | 0 | 13 | 7 |
| Owner, bright, infrared only | 18 | 1 | 0 | 15 | 2 |
| Owner, dim, infrared only | 18 | 1 | 0 | 14 | 3 |
| Phone, bright | 148 | 4 | 144 | - | 0 |
| Phone, dim | 148 | 0 | 148 | - | 0 |

The eyes were 35 to 41 pixels apart. The owner's dim clip was usable from 0.4 to 0.7 s, overexposed before that and from 1.0 to 2.3 s, and usable again after that, while the camera turned itself down.

**These clips were recorded with the colour camera started first.** That order is known to overexpose the first lit pictures, and the daemon now starts the infrared camera first. So the overexposure below may be worse than in real use. Record the dim room again in the daemon's order before judging a cue by it.

**The phone clips give no result for any cue.** The phone's face is missing from the lit pictures and from lit minus unlit in every picture. The colour camera did find it (144 and 138 pictures), so the tool can look at that place in the infrared picture (`-c`). There the "skin" is 10 to 11 levels bright, against 72 or more for the owner, and what light there is lies anywhere. The figures marked "phone" below only describe that. They are not a test of the cues.

## 1. Light reflected in both eyes

Height of the brightest point near each eye over a ring 4 to 6 pixels around it, as a part of cheek brightness. "No-eye places" is the same search on both cheeks, the forehead and between the eyes.

| | Bright, median (quarters; all) | Dim, median (quarters; all) |
|---|---|---|
| Eye on the left of the picture | 2.32 (1.54 to 2.54; 1.32 to 2.92) | 0.47 (0.45 to 1.05; 0.43 to 1.11) |
| Eye on the right of the picture | 1.26 (1.20 to 1.46; 1.08 to 1.82) | 0.42 (0.39 to 0.95; 0.30 to 0.98) |
| No-eye places | 0.15 (0.11 to 0.19; 0.01 to 0.27) | 0.14 (0.12 to 0.18; 0.07 to 0.25) |
| Weaker eye against the strongest no-eye place | 6.5 times (4.6 to 8.3 in all) | 3.2 times (1.8 to 5.3 in all) |
| Unlit pictures, grey levels | 2 (0 to 3 in all) | 2 (1 to 3 in all) |
| Pictures measured | 19 | 7 |

- In both rooms, in every measured picture, both eyes had a point stronger than any no-eye place. Unlit, there was nothing beyond 3 levels.
- The points were 3 to 7 pixels in size in the bright room, within 0.09 eye distances of the detected eyes.
- **Failure: overexposure.** In the dim room 13 of 20 faces were too clipped to measure, and all 14 eye points in the other 7 were clipped themselves, so their true height is unknown and they spread to 13 to 18 pixels. In the bright room 9 of 38 were clipped. With infrared alone only 5 of 34 faces could be measured, and in one of those an eye point was weaker than a no-eye place.
- The two eyes differ by almost a factor of two in the bright room, so they should not be expected to match.
- Phone: both eyes over half of "skin" in 7 of 123 and 0 of 89 pictures. No-eye places did the same in 83 of 492 and 40 of 356, so this is stray light, not an eye reflection. In 41 more pictures there was too little light to measure.

Not known: whether glossy paper, or eyes printed with a white dot, look the same. A printed dot also reflects the camera's light and disappears when unlit, so "lit only" does not rule it out.

## 2. Uneven light across the face

Brightness in small patches on a line across the cheeks, at half an eye distance below the eyes. Inner cheeks (0.4 eye distances from the middle) are 1.

| Place | Bright, lit minus unlit (all) | Dim (all) | Bright, colour | Bright, unlit infrared |
|---|---|---|---|---|
| Nose tip | 0.72 (0.63 to 0.78) | 0.75 (0.73 to 0.80) | 0.98 | 0.91 |
| 0.6 out, left / right | 0.89 / 0.83 | 0.82 / 0.85 | 1.24 / 1.18 | 1.41 / 1.33 |
| 0.8 out, left / right | 0.66 / 0.66 (0.54 to 0.70) | 0.55 / 0.59 (0.53 to 0.64) | 1.27 / 1.26 | 1.45 / 1.50 |
| 1.0 out, left / right (may be hair or behind) | 0.32 / 0.30 | 0.20 / 0.26 | 1.17 / 0.98 | 1.17 / 1.00 |
| Pictures measured | 19 | 3 | 18 | 19 |

- **The camera's light falls off towards the edge of the face, alike on both sides and in both rooms.** The room's own light on the same skin does the opposite, so skin colour alone does not explain it.
- **The nose is not brighter than the cheeks**, as the idea assumed: it is about a quarter darker. Nose against outer cheeks is 1.09 (0.92 to 1.26) bright and 1.32 (1.28 to 1.36) dim. Any later test should compare inner with outer cheeks.
- Lens shading is a small part. The furthest patch at 0.8 is about 52 pixels from the middle of the picture; even a lens seeing 90 degrees would lose about 5% there, against 34% measured. The beam shape of the infrared light is not known.
- The black level matters little: 20, 24 or 28 levels give 0.69, 0.66 and 0.64 at 0.8 in the bright room.
- **It depends on exact face points.** With the points from the colour picture, about 2 pixels different, the right side at 0.8 goes from 0.66 to 0.54 and nose against outer cheeks from 1.09 to 1.27.
- **It depends on head angle or place.** Left against right was 1.00 bright and 0.93 dim, but 0.59 in the two usable infrared-only dim pictures.
- **Failure: clipping.** Only 3 of 20 dim faces and 3 of 34 with infrared alone could be measured. Three dim pictures are too few for a spread.
- Phone: values from 0.01 to 3.7 at 0.8 out. A screen's glass is not a stand-in for paper.

Not known: how even flat or bent paper looks. A photo of a face has its own shading printed in, which may copy the fall-off, so a flat blank sheet is not enough as a test. Whether the camera's grey levels are proportional to light is not known either.

## 3. Infrared detail softer on skin

Colour is brought to the infrared picture's scale by averaging the same patch of the scene. Detail is split into three bands (blur widths 0.7 to 1.4, 1.4 to 2.8 and 2.8 to 5.6 pixels) and divided by local brightness. Noise is left out by keeping only detail that repeats in the next lit picture. The figure is infrared detail over colour detail, finest band against coarsest: lower means softer infrared.

| Region | Bright, lit minus unlit | Dim, lit minus unlit | Bright, lit | Bright, unlit |
|---|---|---|---|---|
| Forehead | 1.54 (1.38 to 1.73) | 1.17 (1.07 to 1.32) | 0.99 | 1.34 |
| Cheeks | 0.57 (0.51 to 0.62) | 0.81 (0.74 to 1.05) | 0.55 | 1.15 |
| Eyes and brows | 2.63 (2.20 to 3.23) | 1.36 (1.33 to 1.76) | 2.47 | 0.94 |
| Below the chin (clothes, mostly) | 1.18, one pair only | too noisy | 1.19 | 1.03 |
| Background | too noisy | too noisy | too noisy | too noisy |
| Forehead / eyes and brows | 0.61 | 0.86 | 0.38 | **1.44** |
| Cheeks / eyes and brows | 0.21 | 0.58 | 0.22 | **1.24**, 3 pairs |
| Forehead / below the chin | 1.17, one pair only | too noisy | 0.83 | **1.30** |
| Cheeks / below the chin | 0.51, one pair only | too noisy | 0.46 | **1.14**, 3 pairs |

13 neighbouring pairs in the bright room (2 more left out for movement over 1.5 pixels) and 5 in the dim one. Unlit in the dim room is too dark to measure. In the bright room the forehead's finest band was too noisy in 4 pairs lit minus unlit, and the cheeks' in 10 pairs unlit.

- **The effect turns round with the light.** In the lit pictures forehead and cheeks look softer than the eyes and the clothes (0.22 to 0.83), in the unlit ones sharper (1.14 to 1.44): same skin, same lens, same seconds. Scattering alone would not turn round. A likely reason is that light from the front hides fine relief and light from the side shows it. (The unlit pictures may contain some visible light.)
- **Skin does not agree with itself.** In the bright room the forehead looks sharper in infrared and the cheeks softer.
- **The two pictures do not show the same detail.** In the bright room the two finer bands on skin match colour with a correlation of -0.15 to 0.12, so a ratio between them does not compare the sharpness of one thing. This is not bad alignment: the best match around the eyes is in place in the bright room and 1 pixel off in the dim one.
- **The control failed.** The background reflects too little infrared to measure in every picture, so the camera's own blur difference, focus and sharpening cannot be taken out.

This does not show that skin does not scatter infrared. It shows that this camera, at 35 to 41 pixels between the eyes, cannot measure it separately.

## Recordings that would settle it

Same laptop, flash mode, both cameras, 5 s each after 3 s of settling, plus one cold start each to catch overexposure. Bright and dim room for every line. Keep the picture lists. Repeat each line three times, taking the face or print away in between, since one clip counts once.

| Recording | Eyes | Light fall | Detail |
|---|---|---|---|
| Matte print of the owner's face, life size, held flat | yes | yes | yes |
| The same print bent round a cylinder about as wide as a head | | yes | |
| Glossy print, flat, then slowly tilted | yes | yes | |
| Matte print from an infrared picture, with the eye points in it | yes | yes | |
| Laser and inkjet versions of the matte print (their inks differ in infrared) | yes | yes | yes |
| Blank matte sheet filling the picture (lens and light shape) | | yes | |
| Sheet with fine printed texture at face distance, beside the face | | | yes |
| Owner at 35, 50, 70 and 100 cm; prints at the same distances | yes | yes | yes |
| Owner looking at the camera, at each screen corner, and down at the keyboard | yes | | |
| Owner with half-closed eyes, and blinking | yes | | |
| Owner with glasses, clear and coated | yes | yes | |
| Owner with the head turned 15 and 30 degrees each way | yes | yes | |
| Owner at the left and right edge of the picture | | yes | |
| Owner with a lamp from the front, then from the side | | yes | yes |
| At least three other people, including darker skin and a beard | yes | yes | |
| Cut-out eyes in a print, and a mask, if one can be had | yes | yes | |

For cue 3 the textured sheet with the lamp in both places comes first. If the sheet turns round as skin does here, no more recordings are needed.

## Run it again

```
toolbox run -c fedora-toolbox-44 make build/cue_replay
build/cue_replay selftest
C=~/.local/share/fastface-dev/captures/2026-12-24-flash-face/both_flash
build/cue_replay measure ${C}_ir.raw ${C}_rgb.raw $C.list
```

`-v` prints every lit picture, `-c` takes the face's place from the colour picture, `-b 24` fixes the black level. With only an infrared file it leaves out what needs colour. The self-test checks each measuring function on made-up pictures with known answers. It runs without cameras or models; `measure` needs the face models and ONNX Runtime, which the toolbox does not have, so run it outside.
