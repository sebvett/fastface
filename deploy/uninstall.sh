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

LATEST_BACKUP="$(ls -1dt /var/lib/fastface/pam-backup-* 2>/dev/null | head -n 1 || true)"
if [[ -n "$LATEST_BACKUP" && -d "$LATEST_BACKUP" ]]; then
    echo "[2/3] Restoring PAM configs from $LATEST_BACKUP..."
    for f in sudo polkit-1 kde plasmalogin; do
        if [[ -f "$LATEST_BACKUP/$f" ]]; then
            cp -a "$LATEST_BACKUP/$f" "/etc/pam.d/$f"
            echo "  -> restored /etc/pam.d/$f"
        elif [[ -f "/usr/lib/pam.d/$f" ]] && grep -qs "pam_fastface\.so" "/etc/pam.d/$f"; then
            rm -f "/etc/pam.d/$f"
            echo "  -> removed /etc/pam.d/$f"
        fi
        # Never leave fastface behind, nor take password login away.
        if grep -qs "pam_fastface\.so" "/etc/pam.d/$f"; then
            sed -i '/pam_fastface\.so/d' "/etc/pam.d/$f"
            echo "  -> removed fastface from /etc/pam.d/$f"
        fi
    done
    if [[ -f "$LATEST_BACKUP/kde-face" ]]; then
        cp -a "$LATEST_BACKUP/kde-face" /etc/pam.d/kde-face
        echo "  -> restored /etc/pam.d/kde-face"
    elif [[ -f /etc/pam.d/kde-face ]] && grep -q "pam_fastface\.so" /etc/pam.d/kde-face 2>/dev/null; then
        rm -f /etc/pam.d/kde-face
        echo "  -> removed /etc/pam.d/kde-face"
    fi
    if [[ -f "$LATEST_BACKUP/kscreenlockerrc" ]]; then
        cp -a "$LATEST_BACKUP/kscreenlockerrc" /etc/xdg/kscreenlockerrc
        echo "  -> restored /etc/xdg/kscreenlockerrc"
    elif [[ -f /etc/xdg/kscreenlockerrc ]] && grep -q "^# Managed by fastface" /etc/xdg/kscreenlockerrc 2>/dev/null; then
        rm -f /etc/xdg/kscreenlockerrc
        echo "  -> removed /etc/xdg/kscreenlockerrc"
    fi
else
    echo "[2/3] No PAM backup found in /var/lib/fastface/pam-backup-*" >&2
    if [[ -f /etc/pam.d/kde-face ]] && grep -q "pam_fastface\.so" /etc/pam.d/kde-face 2>/dev/null; then
        rm -f /etc/pam.d/kde-face
        echo "  -> removed /etc/pam.d/kde-face"
    fi
    if [[ -f /etc/xdg/kscreenlockerrc ]] && grep -q "^# Managed by fastface" /etc/xdg/kscreenlockerrc 2>/dev/null; then
        rm -f /etc/xdg/kscreenlockerrc
        echo "  -> removed /etc/xdg/kscreenlockerrc"
    fi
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
