# Counting pictures from before the unlock request

**Status:** built and installed on the development laptop. No real unlock has used it yet: the first five had no head start. The code is `early_check` in `src/fastfaced.c` and `ff_cam_ring_recent` in `src/cam_ring.c`.

## Why

With the infrared flash, a face check needs three lit pictures, one every 136 ms. With the cameras already running that took about 0.50 s after Plasma asks, against 0.13 s before the flash (dim room, 8 and 3 runs). When the screen of a locked session wakes, the cameras start, and what they saw before Plasma asked was thrown away.

How much of a head start they get varies. Of 35 checks with warm cameras logged on 2026-12-24, some of them timing tests, 13 had 5 ms or less and 22 had 0.7 to 8 s. With the screen still on, the key press that brings up the unlock prompt is the first sign of anybody, so there is no head start and this changes nothing.

## How

While the cameras warm up, the daemon only keeps recent pictures. When a request comes, it takes the two newest lit pictures from before it and checks them while the next one is on its way. A picture taken before the request but still being delivered joins them. It accepts if all of this holds:

1. At least three lit pictures in a row, the newest taken wholly after the request: its lit, its unlit and its colour image.
2. None is more than 500 ms older than the request.
3. Every one passes the checks a picture has to pass in any face check, and the three together reach the same score. The newest also reaches the liveness score by itself.
4. It is the same face in the same place throughout, and no picture is missing between them, going by the camera's own numbers.
5. The newest shows the face turned towards the screen.
6. Same user, same cameras, no suspend, no camera restart.

At the first picture that does not fit, the earlier ones are dropped and the check runs as before, on three new pictures. A new picture that did not fit is looked at again there. Stored pictures are used once, and the ones handed over are wiped.

`sudo` and polkit do not warm up, so they are unchanged. Requests that need a head turn or a raised hand never use early pictures, and neither do cameras without the flash or rooms too dark for the colour camera.

## Measured

Recordings played in real time through the daemon's own code (`build/early_replay`), cameras running for 0.8 s before the request, 14 request moments each:

| Recording | With earlier pictures | Without |
|---|---|---|
| Owner, bright room | 14 of 14, mean 255 ms, longest 324 ms | 14 of 14, mean 456 ms, longest 523 ms |
| Owner, dim room | 14 of 14, mean 234 ms, longest 324 ms | 14 of 14, mean 443 ms, longest 528 ms |
| Video of the owner on a phone, bright room | 0 of 31 | not run |
| Video of the owner on a phone, dim room | 0 of 31 | not run |

The recordings assume that an image arrives 45 ms after it was taken. In the phone recordings no face was found in the infrared pictures at all, so they say nothing about the later rules. Real unlocks are still to be measured: the log line `verify early` says how many stored pictures there were and why they were or were not used.
