#!/usr/bin/env bash
set -euo pipefail

if [[ $EUID -ne 0 ]]; then
    echo "Run as root: sudo $0" >&2
    exit 1
fi

REPO_DIR="$(cd "$(dirname "$0")/.." && pwd)"
if [[ -n "${SUDO_USER:-}" ]]; then
    TARGET_USER="$SUDO_USER"
elif [[ -n "${PKEXEC_UID:-}" ]]; then
    TARGET_USER="$(getent passwd "$PKEXEC_UID" | cut -d: -f1)"
else
    TARGET_USER="$(logname 2>/dev/null || true)"
fi
if [[ -z "${TARGET_USER:-}" ]]; then
    echo "ERROR: could not determine target username (run via sudo/pkexec or set SUDO_USER)." >&2
    exit 1
fi
TARGET_HOME="$(getent passwd "$TARGET_USER" | cut -d: -f6)"
STAMP="$(date +%Y%m%d-%H%M%S)"
BACKUP_DIR="/var/lib/fastface/pam-backup-${STAMP}"

echo "[1/7] Installing binaries, HUD, PAM module, and models..."
install -d -m 0755 /usr/local/bin /usr/local/lib64/security /etc/systemd/user
install -d -m 0755 /var/lib/fastface /var/lib/fastface/models
install -d -m 0700 /var/lib/fastface/templates

install -m 0755 "$REPO_DIR/build/fastface" /usr/local/bin/fastface
install -m 0755 "$REPO_DIR/build/fastfaced" /usr/local/bin/fastfaced
install -m 0755 "$REPO_DIR/build/pam_fastface.so" /usr/local/lib64/security/pam_fastface.so
if [[ -f "$REPO_DIR/build/fastface-hud" ]]; then
    install -m 0755 "$REPO_DIR/build/fastface-hud" /usr/local/bin/fastface-hud
    install -m 0644 "$REPO_DIR/deploy/fastface-hud.service" /etc/systemd/user/fastface-hud.service
else
    echo "ERROR: $REPO_DIR/build/fastface-hud missing" >&2
    exit 1
fi
if [[ -f "$REPO_DIR/models/face_detection_yunet_2023mar.onnx" ]]; then
    install -m 0644 "$REPO_DIR/models/face_detection_yunet_2023mar.onnx" /var/lib/fastface/models/face_detection_yunet_2023mar.onnx
else
    echo "ERROR: $REPO_DIR/models/face_detection_yunet_2023mar.onnx missing" >&2
    exit 1
fi
if [[ -f "$REPO_DIR/models/w600k_mbf.onnx" ]]; then
    install -m 0644 "$REPO_DIR/models/w600k_mbf.onnx" /var/lib/fastface/models/w600k_mbf.onnx
else
    echo "ERROR: $REPO_DIR/models/w600k_mbf.onnx missing" >&2
    exit 1
fi

echo "[2/7] Migrating enrolled template & calibration for user '$TARGET_USER'..."
if [[ -f "$TARGET_HOME/.local/share/fastface/user.fftpl" ]]; then
    install -m 0600 "$TARGET_HOME/.local/share/fastface/user.fftpl" "/var/lib/fastface/templates/${TARGET_USER}.fftpl"
    echo "  -> /var/lib/fastface/templates/${TARGET_USER}.fftpl"
elif [[ -f "/var/lib/fastface/templates/${TARGET_USER}.fftpl" ]]; then
    echo "  -> keeping existing /var/lib/fastface/templates/${TARGET_USER}.fftpl"
else
    echo "  (warning: no user.fftpl found at $TARGET_HOME/.local/share/fastface/user.fftpl)"
fi
if [[ -f "$TARGET_HOME/.local/share/fastface/calibration.bin" ]]; then
    install -m 0600 "$TARGET_HOME/.local/share/fastface/calibration.bin" /var/lib/fastface/calibration.bin
    echo "  -> /var/lib/fastface/calibration.bin"
fi

echo "[3/7] Disabling conflicting irlume units (keeping irlume package installed for comparison)..."
for u in irlume-reconcile.path irlume-reconcile.timer irlume-reconcile.service irlumed.socket irlumed.service; do
    systemctl stop "$u" 2>/dev/null || true
    systemctl disable "$u" 2>/dev/null || true
done

echo "[4/7] Installing and restarting fastfaced.service..."
install -m 0644 "$REPO_DIR/deploy/fastfaced.service" /etc/systemd/system/fastfaced.service
systemctl daemon-reload
systemctl enable fastfaced.service
systemctl restart fastfaced.service
sleep 0.8
systemctl is-active --quiet fastfaced.service
/usr/local/bin/fastface status --user "$TARGET_USER"

EXISTING_BACKUP="$(ls -1d /var/lib/fastface/pam-backup-* 2>/dev/null | sort | head -n 1 || true)"
if [[ -n "$EXISTING_BACKUP" && -d "$EXISTING_BACKUP" ]]; then
    BACKUP_DIR="$EXISTING_BACKUP"
    echo "[5/7] Keeping existing pre-fastface PAM backup at $BACKUP_DIR..."
else
    echo "[5/7] Backing up /etc/pam.d/{sudo,polkit-1,kde,plasmalogin} to $BACKUP_DIR..."
    install -d -m 0700 "$BACKUP_DIR"
    for f in sudo polkit-1 kde plasmalogin; do
        if [[ -f "/etc/pam.d/$f" ]]; then
            cp -a "/etc/pam.d/$f" "$BACKUP_DIR/$f"
        fi
    done
fi

echo "[6/7] Installing fastface PAM configs..."
PAM_SUDO="/usr/local/lib64/security/pam_fastface.so race_fprintd confirm timeout=30000"
PAM_POLKIT="/usr/local/lib64/security/pam_fastface.so race_fprintd confirm timeout=30000"
PAM_KDE="/usr/local/lib64/security/pam_fastface.so timeout=4000"

cat > /etc/pam.d/sudo <<EOF
#%PAM-1.0
auth       sufficient                   $PAM_SUDO
auth       include      password-auth
account    include      system-auth
password   include      system-auth
session    optional     pam_keyinit.so revoke
session    required     pam_limits.so
session    include      system-auth
EOF

cat > /etc/pam.d/polkit-1 <<EOF
#%PAM-1.0
auth       sufficient                   $PAM_POLKIT
auth       include      password-auth
account    include      system-auth
password   include      system-auth
session    include      system-auth
EOF

cat > /etc/pam.d/kde <<EOF
#%PAM-1.0
auth       [success=1 default=ignore]   $PAM_KDE
auth       substack     password-auth
auth       optional     pam_permit.so
auth       include      postlogin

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
EOF

cat > /etc/pam.d/plasmalogin <<EOF
#%PAM-1.0
auth       [success=done ignore=ignore default=bad] pam_selinux_permit.so
auth       [success=1 default=ignore]   $PAM_KDE
auth       substack     password-auth
auth       optional     pam_permit.so
-auth      optional     pam_gnome_keyring.so
-auth      optional     pam_kwallet5.so
-auth      optional     pam_kwallet.so
-auth      optional     pam_oo7.so
auth       include      postlogin

account    required     pam_nologin.so
account    include      password-auth

password   include      password-auth

session    required     pam_selinux.so close
session    required     pam_loginuid.so
-session   optional     pam_ck_connector.so
session    required     pam_selinux.so open
session    optional     pam_keyinit.so force revoke
session    required     pam_namespace.so
session    include      password-auth
-session   optional     pam_gnome_keyring.so auto_start
-session   optional     pam_kwallet5.so auto_start
-session   optional     pam_kwallet.so auto_start
-session   optional     pam_oo7.so auto_start
session    include      postlogin
EOF

echo "[7/7] Relabeling SELinux contexts..."
if command -v restorecon >/dev/null 2>&1; then
    restorecon -Rv /usr/local/bin/fastface /usr/local/bin/fastfaced /usr/local/bin/fastface-hud /usr/local/lib64/security/pam_fastface.so /var/lib/fastface /etc/pam.d/sudo /etc/pam.d/polkit-1 /etc/pam.d/kde /etc/pam.d/plasmalogin /etc/systemd/system/fastfaced.service /etc/systemd/user/fastface-hud.service >/dev/null 2>&1 || true
fi

echo "Done! Backup saved at $BACKUP_DIR"
echo "Now enable the user HUD service: systemctl --user daemon-reload && systemctl --user enable --now fastface-hud.service"
echo "Rollback anytime with: sudo $REPO_DIR/deploy/uninstall.sh"
