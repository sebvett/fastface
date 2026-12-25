# PAM Cutover Snippets for `pam_fastface.so`

`fastface-pam-ctl` (or System Settings) writes all of this for you. Use these snippets only to wire PAM by hand.

> **Safety first**
> - Do **not** edit `/etc/pam.d/*` until `fastfaced` and `fastface verify` work reliably end-to-end.
> - If irlume is installed, disable `irlume-reconcile.path` **only** at the moment you switch PAM over to `pam_fastface.so`, so it does not overwrite your PAM configuration.
> - Always back up `/etc/pam.d/<service>` first and keep an active root shell open while testing `sudo` / `polkit-1` / screen lock changes.

`pam_fastface.so` returns `PAM_IGNORE` on failure, timeout, missing daemon, or remote/SSH sessions (`PAM_RHOST`, `SSH_CONNECTION`, `SSH_TTY`, `SSH_CLIENT`, or `PAM_TTY=ssh*`), so PAM falls through to password authentication.

## Module Options

See also `man pam_fastface`.

| Option | Default | Description |
| --- | --- | --- |
| `factors=<list>` | `face`; installed as `face,hand` for `sudo` and `polkit-1` | Steps, all required, in any order: `face` (always required), `finger`, `hand` (raised beside the face), `turn` (of the head), `enter`. All but `enter` are checked by root from hardware; `enter` comes from the HUD and only proves presence. `hand` needs the palm model (`fastface-fetch-models`) |
| `timeout=<ms>` | `2500` | Time allowed (`100..60000`); at least `8000` is used with `turn` |
| `socket=<path>` | `/run/fastface/fastfaced.sock` | Unix socket path for `fastfaced` |
| `no_hud` | off | Do not connect to `fastface-hud.sock` (used for lockscreen `kde-face`) |
| `kwallet_hook` | off | Set `PAM_AUTHTOK` to the KWallet passphrase sealed by `fastface seal-wallet` |
| `no_ssh_bypass` | off | Disable the SSH/remote session bypass (not recommended) |
| `debug` | off | Emit debug messages to `LOG_AUTHPRIV` syslog |
| `confirm`, `gesture_confirm` | off | Legacy forms of `factors=face,enter` and `factors=face,hand`; `factors=` overrides them |
| `race_fprintd` | | Retired and ignored. Use `factors=face,finger` to require a fingerprint as well |

---

## Pre-cutover Checklist

1. Install the RPMs (see the README). From a source checkout, `sudo ./deploy/install.sh` installs and also does all the PAM wiring, so there is nothing left to do by hand.
2. Fetch the models and start the daemon:
   ```bash
   sudo fastface-fetch-models
   sudo systemctl enable --now fastfaced.service
   ```
3. Set up your face and test it, before touching `/etc/pam.d/*`:
   ```bash
   fastface setup
   fastface verify
   pkexec /usr/libexec/fastface-enroll-helper install-setup "$HOME/.local/share/fastface"
   ```
4. Only when ready for cutover, back up the PAM files (and, with irlume, stop it rewriting them):
   ```bash
   sudo cp -a /etc/pam.d /etc/pam.d.pre-fastface
   sudo systemctl disable --now irlume-reconcile.path
   ```

---

## `/etc/pam.d/sudo`

Place at the top of the `auth` stack:

```pam
auth    sufficient  pam_fastface.so factors=face,hand timeout=30000
```

Test in a **second** terminal with `sudo -k true` while keeping your root shell open. `factors=face,enter` can be used instead if you prefer pressing Enter, though it only proves presence because software running as the user can fake a key press.

## `/etc/pam.d/polkit-1`

Place before `auth include system-auth` (or existing password module):

```pam
auth    sufficient  pam_fastface.so factors=face,hand timeout=30000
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

Do not add `finger` here: `kscreenlocker_greet` already runs `/etc/pam.d/kde-fingerprint` in parallel for fingerprint unlock. `no_hud` skips connecting to `fastface-hud.sock` because Wayland's `ext-session-lock-v1` hides regular layer-shell overlays on the lockscreen.

In KDE Plasma 6.8+, enable the `Face` authenticator system-wide via `/etc/xdg/kscreenlockerrc`:

```ini
# Managed by fastface
[Authenticators]
Face=true
```

## `/etc/pam.d/plasmalogin` (graphical login)

Place before the password `auth` line (add `kwallet_hook` after `fastface seal-wallet`):

```pam
auth    [success=1 default=ignore]  pam_fastface.so timeout=4000
```

`[success=1 default=ignore]` skips the password module while still running the keyring/wallet modules below it.

> Note: Without `kwallet_hook`, a face login will not automatically unlock an encrypted KWallet.

---

## High-Security Profiles (`glintr100.onnx` & Dark-IR Warning)

- **Larger recognition backbone (opt-in):** For twin/close-relative or large multi-user deployments where identity separation matters more than latency, override `--rec-model` in `fastfaced.service` with `glintr100.onnx` (`260 MB`, ~24.2 GFLOPs, ~63 ms/frame live vs. ~5 ms for `w600k_mbf.onnx`). Set up your face again after changing models.
- **Dark IR-only fallback warning:** When ambient RGB luminance drops below `20.0`, `fastface` falls back to IR-only recognition + temporal PAD, disabling cross-spectral RGB/IR consistency checks. On high-security `sudo`/`polkit-1` profiles, keep the raised hand step (`factors=face,hand`) or add a fingerprint (`factors=face,hand,finger`), and rely on password/fingerprint fallback in pitch-dark environments.

---

## Rollback

```bash
# If fastface-pam-ctl made the changes: sudo /usr/libexec/fastface-pam-ctl disable
# By hand: remove kde-face + kscreenlockerrc and restore from the backup
sudo rm -f /etc/pam.d/kde-face /etc/xdg/kscreenlockerrc
sudo cp -a /etc/pam.d.pre-fastface/{sudo,polkit-1,kde,plasmalogin} /etc/pam.d/
sudo systemctl disable --now fastfaced.service
# Re-enable irlume-reconcile.path only if reverting to irlume
sudo systemctl enable --now irlume-reconcile.path
```
