#!/usr/bin/env bash
set -euo pipefail

if [[ $EUID -ne 0 ]]; then
    echo "Run as root: sudo $0" >&2
    exit 1
fi

echo "[1/3] Stopping & disabling fastfaced.service..."
systemctl disable --now fastfaced.service 2>/dev/null || true

LATEST_BACKUP="$(ls -1dt /var/lib/fastface/pam-backup-* 2>/dev/null | head -n 1 || true)"
if [[ -n "$LATEST_BACKUP" && -d "$LATEST_BACKUP" ]]; then
    echo "[2/3] Restoring PAM configs from $LATEST_BACKUP..."
    for f in sudo polkit-1 kde plasmalogin; do
        if [[ -f "$LATEST_BACKUP/$f" ]]; then
            cp -a "$LATEST_BACKUP/$f" "/etc/pam.d/$f"
            echo "  -> restored /etc/pam.d/$f"
        fi
    done
else
    echo "[2/3] No PAM backup found in /var/lib/fastface/pam-backup-*" >&2
fi

echo "[3/3] Re-enabling irlume units..."
for u in irlumed.socket irlumed.service irlume-reconcile.path irlume-reconcile.timer; do
    systemctl enable --now "$u" 2>/dev/null || true
done

if command -v restorecon >/dev/null 2>&1; then
    restorecon -Rv /etc/pam.d/sudo /etc/pam.d/polkit-1 /etc/pam.d/kde /etc/pam.d/plasmalogin >/dev/null 2>&1 || true
fi

echo "Rollback complete."
