# fastface security audit

Internal audit, 25 December 2026, covering the code after 0.2.0. No outside firm has reviewed fastface. Two internal code reviews on 25 December 2026 by two different AI models found no critical or high-severity problems. Their main findings (one hand approving two requests, cancelled attempts not counting, a password clearing the wrong user's lockout, PAM rules lost on Fedora, lines left behind after RPM removal) are fixed.

## What has been tested

| Test | Result |
| --- | --- |
| Two other people, live (21 December 2026, before stricter check) | 177 of 177 rejected; best 0.231 (limit 0.42, owner 0.690 to 0.770) |
| Phone video of owner, bright room, infrared flash on | No face in 148 infrared pictures |
| Phone video of owner, dim room, infrared flash on | No face in 148 infrared pictures |
| Phone video of owner, raised exposure (experiment, not in product) | Passed liveness 3 times in 8 |
| Head turn step, simulated flat prints | None passed |

## What has not been tested

Real printed photos and masks are untested. Printed photos reflect infrared like a face, so the flash does not stop them. The head turn step is untested on real prints or masks and does not cover masks or bent prints. Only one laptop was tested.

## How a face is accepted

Accepting takes 3 pictures in a row with colour, or 5 in the dark, each showing one matching, live face in the same place. A missing or busy colour camera is refused, not treated as dark.

Where supported, an infrared flash (added after 0.2.0) is on by default: the infrared light turns on every other picture and the unlit one is subtracted, cancelling room and screen light. Without it, a phone picture can be visible in infrared.

The passive check uses hand-written rules, not a trained model, comparing infrared with colour and checking texture, glare and small movements; a blink helps but is never required. On the one laptop tested, infrared and colour share one viewpoint; nothing in the passive check measures depth, and calibration only checks face placement in both pictures. The optional head turn step uses shape: turning moves the nose against the eyes and mouth, which a flat picture cannot do.

Each user's cameras are remembered at setup and no others are used. `/etc/fastface/cameras.conf` can limit cameras by USB id, though an id is self-reported and does not prove a camera is genuine.

Five rejected faces lock face unlock for that user. Cancelled attempts count too: every 2.5 s of a rejected face is one; seeing nobody does not count. Lockout ends when that user enters their password for `sudo` or at the login screen, or sets up their face again; the lock screen and admin prompts cannot end it. Passwords always work, any PAM error falls back to passwords, and remote sessions never use the camera.

## Who can ask the daemon for what

`fastfaced` runs as user `fastface`, not root, with no capabilities, a system call filter, camera-only access and a read-only system. The kernel identifies callers. A user can check only themselves; only root can install or delete a face, clear a lockout or receive the wallet passphrase. Enrolment uses a small root helper after polkit authentication.

`fastface-pam-ctl` adds one line to `sudo`, admin prompt and login files before the password step, and removes it leaving other rules intact. An optional Rust PAM module is not installed.

## sudo and admin prompts

By default, `sudo` and admin prompts need the face and a raised hand. The daemon checks the hand from the camera, so a same-user program cannot fake it. One hand approves one request: for 10 s after approval, it must be seen lowered for a quarter of a second (a second in the dark) before counting again. Other steps are head turn, fingerprint or Enter. A same-user program can fake Enter or replace the overlay showing the command.

## Stored data

Templates are numbers, not pictures, mode `0600`, optionally TPM-sealed through `systemd-creds`. Running `sudo fastface seal-templates --in /var/lib/fastface/templates/USER.fftpl` writes `USER.fftpl.cred` beside it; the daemon then uses only the sealed file, while the unsealed file stays until deleted. Model downloads check pinned SHA-256 hashes; the daemon does not re-check them.

## Known weaknesses

- Printed photos and masks are untested; passive checks use no trained model or depth.
- Any local user can keep `fastfaced` busy, forcing password fallback for everybody.
- The RPM repository is unsigned, relying on HTTPS and GitHub.
- "Skip on SSH" in System Settings has no effect; remote sessions always skip face unlock unless `no_ssh_bypass` is set in PAM.
- A same-user program can fake Enter or replace the approval overlay.
- Model hashes are not re-checked on load, `seal-templates` leaves the unsealed file behind, and USB ids are self-reported.
- `fastfaced` is C with C++ ONNX Runtime and no outside review.

## Comparison with irlume

`fastface` uses 17.8 MB of models against 604 MB for `irlume` 0.16.0, whose cold unlock was measured once at 3.365 s. `irlume`'s learned 343 MB liveness model is probably stronger against prints, and its larger recognition model separates similar people better.

## What to do next

- Test printed photos and masks.
- Train a small liveness model.
- Sign the RPM packages.
- Limit how long one caller can occupy `fastfaced`.
