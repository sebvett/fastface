#!/usr/bin/env bash
set -euo pipefail

if [[ $EUID -ne 0 ]]; then
    echo "Run as root: sudo $0" >&2
    exit 1
fi

echo "[1/3] Stopping & disabling fastfaced.service..."
systemctl disable --now fastfaced.service 2>/dev/null || true

# Must precede removing the Face config: older KDE greeters crash on a stale saved method.
"$(dirname "$0")/fastface-pam-ctl" forget-face \
    || echo "WARNING: could not reset saved Face unlock method" >&2

echo "[2/3] Taking fastface out of the PAM files..."
if ! "$(dirname "$0")/fastface-pam-ctl" disable; then
    # E.g. the module is gone already. Never leave fastface behind; the password stays.
    for f in sudo polkit-1 kde plasmalogin; do
        if grep -qs "pam_fastface\.so" "/etc/pam.d/$f"; then sed -i '/pam_fastface\.so/d' "/etc/pam.d/$f"; fi
    done
    if grep -qs "pam_fastface\.so" /etc/pam.d/kde-face; then rm -f /etc/pam.d/kde-face; fi
    if grep -qs "^# Managed by fastface" /etc/xdg/kscreenlockerrc; then rm -f /etc/xdg/kscreenlockerrc; fi
fi

echo "[3/3] Re-enabling irlume units..."
for u in irlumed.socket irlumed.service irlume-reconcile.path irlume-reconcile.timer; do
    systemctl enable --now "$u" 2>/dev/null || true
done

if command -v restorecon >/dev/null 2>&1; then
    restorecon -Rv /etc/pam.d/sudo /etc/pam.d/polkit-1 /etc/pam.d/kde /etc/pam.d/plasmalogin >/dev/null 2>&1 || true
    if [[ -f /etc/pam.d/kde-face ]]; then
        restorecon -v /etc/pam.d/kde-face >/dev/null 2>&1 || true
    fi
    if [[ -f /etc/xdg/kscreenlockerrc ]]; then
        restorecon -v /etc/xdg/kscreenlockerrc >/dev/null 2>&1 || true
    fi
fi

echo "Rollback complete."
