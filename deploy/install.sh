#!/usr/bin/env bash
set -euo pipefail

if [[ $EUID -ne 0 ]]; then
    echo "Run as root: sudo $0" >&2
    exit 1
fi

# The PAM files written below include these; elsewhere they would shut everybody out.
for f in password-auth system-auth postlogin; do
    if [[ ! -f "/etc/pam.d/$f" ]]; then
        echo "ERROR: this script is for Fedora's PAM layout (/etc/pam.d/$f is missing). Nothing was changed." >&2
        exit 1
    fi
done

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
install -d -m 0755 /usr/local/bin /usr/local/libexec /usr/local/lib64/security /etc/systemd/user /etc/sysusers.d
install -d -m 0755 /var/lib/fastface /var/lib/fastface/models
install -d -m 0700 /var/lib/fastface/templates /var/lib/fastface/secrets

# fastfaced runs as an unprivileged "fastface" account.
install -m 0644 "$REPO_DIR/deploy/fastface.sysusers" /etc/sysusers.d/fastface.conf
systemd-sysusers /etc/sysusers.d/fastface.conf

install -m 0755 "$REPO_DIR/build/fastface" /usr/local/bin/fastface
install -m 0755 "$REPO_DIR/build/fastfaced" /usr/local/bin/fastfaced
install -m 0755 "$REPO_DIR/build/pam_fastface.so" /usr/local/lib64/security/pam_fastface.so
# Enroll/delete go through this helper under pkexec (the daemon only accepts them from root).
install -m 0755 "$REPO_DIR/build/fastface-enroll-helper" /usr/local/libexec/fastface-enroll-helper
install -m 0755 "$REPO_DIR/deploy/fastface-pam-ctl" /usr/local/libexec/fastface-pam-ctl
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

for page in "$REPO_DIR"/man/*.1 "$REPO_DIR"/man/*.8; do
    install -D -m 0644 "$page" "/usr/local/share/man/man${page##*.}/${page##*/}"
done

# Palm detector for the raised hand, a default step for sudo (checked against the pinned hash).
if [[ -f "$REPO_DIR/models/palm_detection_mediapipe_2023feb.onnx" ]]; then
    if echo "78ff51c38496b7fc8b8ebdb6cc8c1abb02fa6c38427c6848254cdaba57fcce7c  $REPO_DIR/models/palm_detection_mediapipe_2023feb.onnx" | sha256sum -c --status; then
        install -m 0644 "$REPO_DIR/models/palm_detection_mediapipe_2023feb.onnx" /var/lib/fastface/models/palm_detection_mediapipe_2023feb.onnx
    else
        echo "ERROR: SHA-256 mismatch for models/palm_detection_mediapipe_2023feb.onnx" >&2
        exit 1
    fi
else
    echo "ERROR: $REPO_DIR/models/palm_detection_mediapipe_2023feb.onnx missing" >&2
    echo "       Run: FASTFACE_MODEL_DIR=models ./deploy/fastface-fetch-models" >&2
    exit 1
fi

echo "[2/7] Checking enrolled face data for user '$TARGET_USER'..."
# Only adopt templates from the user's home on a FIRST install. Afterwards the system
# store is changed only through "Set Up Face" / fastface-enroll-helper (password
# required); copying ~/.local/share on every install would let anyone with brief access
# to the unlocked session plant their own face for the next reinstall.
SYS_TPL="/var/lib/fastface/templates/${TARGET_USER}.fftpl"
if [[ -f "$SYS_TPL" || -f "$SYS_TPL.cred" ]]; then
    echo "  -> keeping existing enrolled templates (use Set Up Face to change them)"
elif [[ -f "$TARGET_HOME/.local/share/fastface/user.fftpl" && ! -L "$TARGET_HOME/.local/share/fastface/user.fftpl" ]]; then
    install -m 0600 "$TARGET_HOME/.local/share/fastface/user.fftpl" "$SYS_TPL"
    echo "  -> first install: adopted $TARGET_HOME/.local/share/fastface/user.fftpl"
else
    echo "  (not enrolled yet: open System Settings > Face Authentication > Set Up Face)"
fi
if [[ ! -f /var/lib/fastface/calibration.bin && -f "$TARGET_HOME/.local/share/fastface/calibration.bin" &&
      ! -L "$TARGET_HOME/.local/share/fastface/calibration.bin" ]]; then
    install -m 0644 "$TARGET_HOME/.local/share/fastface/calibration.bin" /var/lib/fastface/calibration.bin
    echo "  -> first install: adopted calibration"
fi
# The daemon no longer runs as root: it owns its template/secret stores and only reads
# calibration and models (root-owned, world-readable, not secret).
chown -R fastface:fastface /var/lib/fastface/templates /var/lib/fastface/secrets
[[ -f /var/lib/fastface/calibration.bin ]] && chmod 0644 /var/lib/fastface/calibration.bin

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

# Faces set up by older versions have no record of their cameras: add it once, now.
if [[ -f "$SYS_TPL" || -f "$SYS_TPL.cred" ]] && [[ ! -e "/var/lib/fastface/devices/${TARGET_USER}.cam" ]]; then
    if /usr/local/libexec/fastface-enroll-helper pin-cameras --user "$TARGET_USER"; then
        echo "  -> face unlock now uses only the cameras connected at this moment"
    else
        echo "  WARNING: could not remember the cameras; any suitable camera will be used" >&2
    fi
fi

EXISTING_BACKUP="$(ls -1d /var/lib/fastface/pam-backup-* 2>/dev/null | sort | head -n 1 || true)"
if [[ -n "$EXISTING_BACKUP" && -d "$EXISTING_BACKUP" ]]; then
    BACKUP_DIR="$EXISTING_BACKUP"
    echo "[5/7] Keeping existing pre-fastface PAM backup at $BACKUP_DIR..."
    # Back up any pre-existing non-fastface kde-face or kscreenlockerrc config if backup predates them.
    if [[ ! -f "$BACKUP_DIR/kde-face" && -f /etc/pam.d/kde-face ]] && ! grep -q "pam_fastface\.so" /etc/pam.d/kde-face 2>/dev/null; then
        cp -a /etc/pam.d/kde-face "$BACKUP_DIR/kde-face"
    fi
    if [[ ! -f "$BACKUP_DIR/kscreenlockerrc" && -f /etc/xdg/kscreenlockerrc ]] && ! grep -q "^# Managed by fastface" /etc/xdg/kscreenlockerrc 2>/dev/null; then
        cp -a /etc/xdg/kscreenlockerrc "$BACKUP_DIR/kscreenlockerrc"
    fi
else
    echo "[5/7] Backing up /etc/pam.d/{sudo,polkit-1,kde,kde-face,plasmalogin} to $BACKUP_DIR..."
    install -d -m 0700 "$BACKUP_DIR"
    for f in sudo polkit-1 kde kde-face plasmalogin; do
        if [[ -f "/etc/pam.d/$f" ]]; then
            cp -a "/etc/pam.d/$f" "$BACKUP_DIR/$f"
        fi
    done
    if [[ -f /etc/xdg/kscreenlockerrc ]]; then
        cp -a /etc/xdg/kscreenlockerrc "$BACKUP_DIR/kscreenlockerrc"
    fi
fi

echo "[6/7] Installing fastface PAM configs..."
# The chosen steps (fastface-pam-ctl factors ...), or the default: face and raised hand.
FACTORS="$(bash "$REPO_DIR/deploy/fastface-pam-ctl" factors-status)"
PAM_SUDO="/usr/local/lib64/security/pam_fastface.so factors=$FACTORS timeout=30000"
PAM_POLKIT="/usr/local/lib64/security/pam_fastface.so factors=$FACTORS timeout=30000"
PAM_KDE_FACE="/usr/local/lib64/security/pam_fastface.so no_hud timeout=4000"
PAM_LOGIN="/usr/local/lib64/security/pam_fastface.so timeout=4000"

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

# Keep /etc/pam.d/kde as stock password auth (migrate off older fastface/irlume installs if needed).
if grep -qE "pam_(fastface|irlume)\.so" /etc/pam.d/kde 2>/dev/null; then
    if [[ -f "$BACKUP_DIR/kde" ]] && ! grep -qE "pam_(fastface|irlume)\.so" "$BACKUP_DIR/kde" 2>/dev/null; then
        cp -a "$BACKUP_DIR/kde" /etc/pam.d/kde
    else
        cat > /etc/pam.d/kde <<EOF
#%PAM-1.0
auth       substack     password-auth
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
    fi
fi

cat > /etc/pam.d/kde-face <<EOF
#%PAM-1.0
auth       [success=done default=bad]   $PAM_KDE_FACE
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
EOF

cat > /etc/pam.d/plasmalogin <<EOF
#%PAM-1.0
auth       [success=done ignore=ignore default=bad] pam_selinux_permit.so
auth       [success=1 default=ignore]   $PAM_LOGIN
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

# Enable the native Face authenticator in KDE Plasma 6.8+ kscreenlocker.
install -d -m 0755 /etc/xdg
if [[ ! -f /etc/xdg/kscreenlockerrc ]] || grep -q "^# Managed by fastface" /etc/xdg/kscreenlockerrc 2>/dev/null; then
    cat > /etc/xdg/kscreenlockerrc <<EOF
# Managed by fastface
[Authenticators]
Face=true
EOF
elif command -v kwriteconfig6 >/dev/null 2>&1; then
    kwriteconfig6 --file /etc/xdg/kscreenlockerrc --group Authenticators --key Face true
elif ! grep -q "^\[Authenticators\]" /etc/xdg/kscreenlockerrc 2>/dev/null; then
    printf '\n[Authenticators]\nFace=true\n' >> /etc/xdg/kscreenlockerrc
fi

echo "[7/7] Relabeling SELinux contexts..."
if command -v restorecon >/dev/null 2>&1; then
    restorecon -Rv /usr/local/bin/fastface /usr/local/bin/fastfaced /usr/local/libexec/fastface-enroll-helper /usr/local/bin/fastface-hud /usr/local/lib64/security/pam_fastface.so /var/lib/fastface /etc/pam.d/sudo /etc/pam.d/polkit-1 /etc/pam.d/kde /etc/pam.d/kde-face /etc/pam.d/plasmalogin /etc/xdg/kscreenlockerrc /etc/systemd/system/fastfaced.service /etc/systemd/user/fastface-hud.service >/dev/null 2>&1 || true
fi

echo "Done! Backup saved at $BACKUP_DIR"
echo "Now enable the user HUD service: systemctl --user daemon-reload && systemctl --user enable --now fastface-hud.service"
echo "Rollback anytime with: sudo $REPO_DIR/deploy/uninstall.sh"
