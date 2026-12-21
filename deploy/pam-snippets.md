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

## `/etc/pam.d/kde` (screen unlock)

Place at the top of the `auth` stack (replace any previous `irlume` auth line):

```pam
auth    sufficient  pam_fastface.so timeout=2500 race_fprintd
```

## `/etc/pam.d/plasmalogin` (graphical login)

Place before the password `auth` line (add `kwallet_hook` once Phase 5 TPM unsealing is deployed):

```pam
auth    sufficient  pam_fastface.so timeout=2500 race_fprintd
```

> Note: Without Phase 5 `kwallet_hook`, passwordless login via face/fingerprint will not automatically unlock an encrypted KWallet.

---

## Rollback

```bash
# Restore original PAM rules (remove fastface lines or restore from backup)
sudo cp -a /etc/pam.d.pre-fastface/{sudo,polkit-1,kde,plasmalogin} /etc/pam.d/
sudo systemctl disable --now fastfaced.service
# Re-enable irlume-reconcile.path only if reverting to irlume
sudo systemctl enable --now irlume-reconcile.path
```
