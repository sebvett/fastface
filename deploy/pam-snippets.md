# PAM Cutover Snippets for `pam_fastface.so`

> **Safety first**
> - Do **not** edit `/etc/pam.d/*` until `fastfaced` and `fastface-cli verify` work reliably end-to-end.
> - Do **not** disable `irlume-reconcile.path` before cutover. Disable it **only** at the moment you switch PAM over to `pam_fastface.so`, so it does not fight or overwrite your PAM configuration.
> - Always back up `/etc/pam.d/<service>` first and keep an active root shell open while testing `sudo` / `polkit-1` / screen lock changes.

`pam_fastface.so` returns `PAM_IGNORE` on error, timeout, missing daemon, or remote/SSH sessions (`PAM_RHOST`, `SSH_CONNECTION`, `SSH_TTY`, `SSH_CLIENT`, or `PAM_TTY=ssh*`), so PAM falls through cleanly to password authentication.

## Module Options

| Option | Default | Description |
| --- | --- | --- |
| `socket=<path>` | `/run/fastface/fastfaced.sock` | Unix socket path for `fastfaced` |
| `timeout=<ms>` | `2500` | Per-request verification deadline (`100..5000`) |
| `race_fprintd` | off | Race `/usr/bin/fprintd-verify` in parallel with face verification |
| `confirm` | off | Require explicit Enter confirmation via `fastface-hud` (e.g. `sudo`, `polkit-1`) |
| `factors=` | `face,hand` as installed (module alone: face only) | Steps for `sudo` and `polkit-1`. The face is always required; add any of `finger`, `hand`, `turn` (of the head) and `enter`, e.g. `face,hand` or `face,turn,enter`. All but `enter` are checked by root from hardware; `enter` comes from the HUD and only proves presence. Replaces `confirm` (= `face,enter`) and `gesture_confirm` (= `face,hand`) |
| `gesture_confirm` | off | Legacy, same as `factors=face,hand`. Approve by raising an open hand beside your face, checked by `fastfaced` from the camera. Replaces `confirm`; the HUD becomes display-only, so user-level software cannot approve. Needs the palm model (`fastface-fetch-models`) |
| `no_hud` | off | Skip connecting to `fastface-hud.sock` (used for lockscreen `kde-face`) |
| `no_ssh_bypass` | off | Disable automatic SSH/remote session bypass (not recommended) |
| `kwallet_hook` | off | Reserved for Phase 5 TPM-sealed keyring/KWallet `PAM_AUTHTOK` hook |
| `debug` | off | Emit debug messages to `LOG_AUTHPRIV` syslog |

---

## Pre-cutover Checklist

1. Install binaries and unit:
   - `fastfaced` -> `/usr/local/bin/fastfaced`
   - `pam_fastface.so` -> `/usr/lib64/security/pam_fastface.so` (or `/lib64/security/pam_fastface.so`)
   - `deploy/fastfaced.service` -> `/etc/systemd/system/fastfaced.service`
2. Enable and start daemon:
   ```bash
   sudo systemctl daemon-reload
   sudo systemctl enable --now fastfaced.service
   ```
3. Enroll and test via CLI (still before touching `/etc/pam.d/*` or `irlume-reconcile.path`):
   ```bash
   fastface-cli enroll "$USER"
   fastface-cli verify "$USER"
   ```
4. Only when ready for cutover, back up PAM files and disable `irlume-reconcile.path`:
   ```bash
   sudo cp -a /etc/pam.d /etc/pam.d.pre-fastface
   sudo systemctl disable --now irlume-reconcile.path
   ```

---

## `/etc/pam.d/sudo`

Place at the top of the `auth` stack:

```pam
auth    sufficient  pam_fastface.so timeout=2500 race_fprintd
```

Test in a **second** terminal with `sudo -k true` while keeping your root shell open.

## `/etc/pam.d/polkit-1`

Place before `auth include system-auth` (or existing password module):

```pam
auth    sufficient  pam_fastface.so timeout=2500 race_fprintd
```

## `/etc/pam.d/kde-face` (screen unlock)

In KDE Plasma 6.6+, `/etc/pam.d/kde` is the interactive password authenticator (`expectingPrompt = true`). If `pam_fastface.so` succeeds there without sending a PAM prompt, `kscreenlocker_greet` shows `NoPasswordUnlock.qml` (a single **Unlock** button) instead of unlocking immediately.

`kscreenlocker_greet` natively supports `/etc/pam.d/kde-face` as a non-interactive face authenticator running in parallel with `/etc/pam.d/kde` (password) and `/etc/pam.d/kde-fingerprint` (`fprintd`). Leave `/etc/pam.d/kde` and `/etc/pam.d/kde-fingerprint` completely stock and install `/etc/pam.d/kde-face`:

```pam
#%PAM-1.0
auth       [success=done default=bad]   pam_fastface.so no_hud timeout=4000
auth       required     pam_deny.so

account    required     pam_nologin.so
account    include      password-auth

password   include      password-auth

session    required     pam_selinux.so close
session    required     pam_loginuid.so
session    required     pam_selinux.so open
session    optional     pam_keyinit.so force revoke
session    required     pam_namespace.so
session    include      password-auth
session    include      postlogin
```

Do not pass `race_fprintd` here — `kscreenlocker_greet` already runs `/etc/pam.d/kde-fingerprint` in parallel for fingerprint unlock without `fprintd` contention. `no_hud` skips connecting to `fastface-hud.sock` because Wayland's `ext-session-lock-v1` hides regular layer-shell overlays on the lockscreen.

In KDE Plasma 6.8+, enable the `Face` authenticator system-wide via `/etc/xdg/kscreenlockerrc`:

```ini
# Managed by fastface
[Authenticators]
Face=true
```

## `/etc/pam.d/plasmalogin` (graphical login)

Place before the password `auth` line (add `kwallet_hook` once Phase 5 TPM unsealing is deployed):

```pam
auth    sufficient  pam_fastface.so timeout=2500 race_fprintd
```

> Note: Without Phase 5 `kwallet_hook`, passwordless login via face/fingerprint will not automatically unlock an encrypted KWallet.

---

## High-Security Profiles (`glintr100.onnx` & Dark-IR Warning)

- **Larger recognition backbone (opt-in):** For twin/close-relative or large multi-user deployments where identity separation matters more than latency, override `--rec-model` in `fastfaced.service` with `glintr100.onnx` (`260 MB`, ~24.2 GFLOPs, ~63 ms/frame live vs. ~5 ms for `w600k_mbf.onnx`).
- **Dark IR-only fallback warning:** When ambient RGB luminance drops below `20.0`, `fastface` falls back to IR-only recognition + temporal PAD, disabling cross-spectral RGB/IR consistency checks. On high-security `sudo`/`polkit-1` profiles, keep the raised hand step (`factors=face,hand`) and rely on password/fingerprint fallback in pitch-dark environments.

---

## Rollback

```bash
# Restore original PAM rules (remove kde-face + kscreenlockerrc and restore from backup)
sudo rm -f /etc/pam.d/kde-face /etc/xdg/kscreenlockerrc
sudo cp -a /etc/pam.d.pre-fastface/{sudo,polkit-1,kde,plasmalogin} /etc/pam.d/
sudo systemctl disable --now fastfaced.service
# Re-enable irlume-reconcile.path only if reverting to irlume
sudo systemctl enable --now irlume-reconcile.path
```
