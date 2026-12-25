#!/bin/bash
# fastface-pam-ctl on this distribution's own PAM files, with real sudo logins: nobody may be
# locked out, and no rule an administrator has added may get lost. Changes /etc/pam.d and adds
# a user, so only in a throwaway container, as root, from the repository:
#   podman run --rm -v "$PWD:/src:ro" --security-opt label=disable -w /src fedora:latest tests/pam_ctl.sh
set -u
if [ ! -f /run/.containerenv ] && [ ! -f /.dockerenv ] || [ -d /run/host/etc ]; then
    echo "only in a throwaway container" >&2
    exit 1
fi
if command -v dnf >/dev/null; then dnf -q -y install sudo polkit gcc pam-devel util-linux shadow-utils /usr/bin/su >/dev/null 2>&1
elif command -v apt-get >/dev/null; then export DEBIAN_FRONTEND=noninteractive; apt-get -qq update >/dev/null 2>&1; apt-get -qq -y install sudo polkitd gcc libpam0g-dev >/dev/null 2>&1
elif command -v pacman >/dev/null; then pacman -Sy --noconfirm --needed sudo polkit gcc >/dev/null 2>&1; fi

CTL="$(cd "$(dirname "$0")/.." && pwd)/deploy/fastface-pam-ctl"
FEDORA=0; [ -f /etc/pam.d/password-auth ] && [ -f /etc/pam.d/postlogin ] && FEDORA=1
MODS="$(dirname "$(find / -xdev -name pam_deny.so 2>/dev/null | head -n 1)")"
SO="$MODS/pam_fastface.so"
failed=0
ok() { local what="$1"; shift; if "$@"; then echo "[PASS] $what"; else echo "[FAIL] $what"; failed=1; fi; }
useradd -m tester; echo 'tester:right' | chpasswd; echo 'tester ALL=(ALL) ALL' > /etc/sudoers.d/tester; chmod 0440 /etc/sudoers.d/tester
mkdir -p /var/lib/fastface/models; echo x > /var/lib/fastface/models/palm_detection_mediapipe_2023feb.onnx
can() { [ "$(su tester -c "sudo -k; echo $1 | sudo -S -p '' id -u" 2>/dev/null)" = 0 ]; }
cannot() { ! can "$1"; }
files() { (cd /etc/pam.d && md5sum sudo polkit-1 plasmalogin kde-face 2>/dev/null); }
same() { [ "$(files)" = "$1" ]; }
has() { grep -q "$2" "/etc/pam.d/$1" 2>/dev/null; }
hasnt() { ! has "$1" "$2"; }
none() { ! grep -rq fastface /etc/pam.d; }
module() { case "$1" in broken) echo junk > "$SO" ;; yes) cp "$MODS/pam_permit.so" "$SO" ;; no) cp "$MODS/pam_deny.so" "$SO" ;; gone) rm -f "$SO" ;; esac; }
ctl() { bash "$CTL" "$@" >/tmp/ctl.log 2>&1; }

ok "the password works to begin with" can right
ok "a wrong one does not" cannot wrong
stock="$(files)"

module broken
ok "enable sudo" ctl enable sudo
ok "module cannot be loaded: password works" can right
ok "module cannot be loaded: a wrong one does not" cannot wrong
on="$(files)"; ctl enable sudo
ok "enabling twice is the same" same "$on"
module no; ok "face refused: password works" can right
module no; ok "face refused: a wrong one does not" cannot wrong
module yes; ok "face accepted" can wrong
ok "disable" ctl disable
ok "disabling puts every file back" same "$stock"
ctl disable; ok "disabling twice changes nothing" same "$stock"
ctl enable sudo; module gone; ok "module gone: password works" can right
module broken; ctl disable

# An administrator's own rule; a stand-in for a security key.
KEY='auth required pam_listfile.so onerr=fail item=user sense=allow file=/etc/key'
echo tester > /etc/key
add_key() { awk -v r="$KEY" '!d && /^[ \t]*(-?auth|@include[ \t]+[^ \t]*auth)/ { print r; d = 1 } { print }' /etc/pam.d/sudo > /tmp/x && cat /tmp/x > /etc/pam.d/sudo; }
add_key; own="$(files)"
ctl enable sudo
ok "a rule added before enabling stays" has sudo pam_listfile
module yes; ok "with it: face accepted" can wrong
: > /etc/key; ok "its refusal counts, whatever the face says" cannot wrong
ok "... and whatever the password" cannot right
echo tester > /etc/key
module broken; ctl disable
ok "disabling keeps it" same "$own"
sed -i '/pam_listfile/d' /etc/pam.d/sudo
ctl enable sudo; add_key; ctl enable sudo; ctl factors face,turn
ok "a rule added while enabled survives another enable" has sudo pam_listfile
ctl disable
ok "... and disabling" has sudo pam_listfile
ok "which takes fastface out" none
ok "the password still works" can right
sed -i '/pam_listfile/d' /etc/pam.d/sudo; add_key; own="$(files)"; ctl disable
ok "disabling when it is off changes nothing" same "$own"
sed -i '/pam_listfile/d' /etc/pam.d/sudo

ctl enable sudo; echo '# mine' >> /etc/pam.d/polkit-1; echo "$KEY" >> /etc/pam.d/polkit-1; ctl disable
ok "a rule added for admin prompts survives" has polkit-1 pam_listfile
ok "without fastface" none
if [ -f /usr/lib/pam.d/polkit-1 ]; then rm -f /etc/pam.d/polkit-1; else sed -i '/pam_listfile/d;/^# mine$/d' /etc/pam.d/polkit-1; fi

if [ "$FEDORA" = 1 ]; then
    # What versions up to 0.2.0 wrote.
    rm -rf /var/lib/fastface/pam-backup-*; b=/var/lib/fastface/pam-backup-20260101-000000; mkdir -p $b; cp -a /etc/pam.d/sudo $b/; stock="$(files)"
    printf '#%%PAM-1.0\nauth       sufficient                   %s factors=face,hand timeout=30000\nauth       include      password-auth\naccount    include      system-auth\npassword   include      system-auth\nsession    optional     pam_keyinit.so revoke\nsession    required     pam_limits.so\nsession    include      system-auth\n' "$SO" > /etc/pam.d/sudo
    printf '#%%PAM-1.0\nauth       sufficient                   %s factors=face,hand timeout=30000\nauth       include      password-auth\naccount    include      system-auth\npassword   include      system-auth\nsession    include      system-auth\n' "$SO" > /etc/pam.d/polkit-1
    old="$(files)"; cp /etc/pam.d/sudo /tmp/old-sudo
    ctl disable; ok "an older version's files: disabling puts the originals back" same "$stock"
    cp /tmp/old-sudo /etc/pam.d/sudo; ctl enable sudo; module broken
    ok "an older version's files: enabling again" can right
    ok "... has one fastface line" test "$(grep -c pam_fastface /etc/pam.d/sudo)" = 1
    ctl disable

    cat > /tmp/login.c <<'C'
#include <security/pam_appl.h>
#include <stdlib.h>
#include <string.h>
static int talk(int n, const struct pam_message **m, struct pam_response **r, void *pw) {
    *r = calloc((size_t)n, sizeof(**r));
    for (int i = 0; i < n; i++) if (m[i]->msg_style == PAM_PROMPT_ECHO_OFF) (*r)[i].resp = strdup(pw);
    return PAM_SUCCESS;
}
int main(int c, char **v) {
    struct pam_conv conv = { talk, v[2] }; pam_handle_t *h; (void)c;
    if (pam_start(v[1], "tester", &conv, &h)) return 2;
    return pam_authenticate(h, 0) != PAM_SUCCESS;
}
C
    gcc -o /tmp/login /tmp/login.c -lpam
    printf 'auth     [success=done ignore=ignore default=bad] pam_selinux_permit.so\nauth        substack      password-auth\n-auth        optional      pam_gnome_keyring.so\nauth        include       postlogin\naccount     include       password-auth\nsession     include       password-auth\n' > /usr/lib/pam.d/plasmalogin
    stock="$(files)"
    ok "enable everything" ctl enable
    ok "login: password works" /tmp/login plasmalogin right
    ok "login: a wrong one does not" eval '! /tmp/login plasmalogin wrong'
    module yes; ok "login: face accepted" /tmp/login plasmalogin wrong
    module no; ok "login: face refused, password works" /tmp/login plasmalogin right
    ok "login: face refused, a wrong one does not" eval '! /tmp/login plasmalogin wrong'
    module yes; ok "lock screen: face accepted" /tmp/login kde-face wrong
    module no; ok "lock screen: face refused" eval '! /tmp/login kde-face right'
    on="$(files)"; ctl enable; ok "enabling everything twice is the same" same "$on"
    ctl disable; ok "disabling everything puts every file back" same "$stock"
    ctl enable; echo "$KEY" >> /etc/pam.d/plasmalogin; ctl disable
    ok "a rule added for login survives" has plasmalogin pam_listfile
    ok "... without fastface" none
    rm -f /etc/pam.d/plasmalogin /usr/lib/pam.d/plasmalogin
    ok "without plasmalogin the rest can be enabled" ctl enable
    ok "... sudo" has sudo pam_fastface
    ok "... and no login file is made up" test ! -e /etc/pam.d/plasmalogin
    ctl disable
else
    module broken
    on="$(files)"
    ok "enabling everything is refused" eval '! ctl enable all'
    ok "... and changes nothing" same "$on"
fi
[ "$failed" = 0 ] && echo "all passed"
exit "$failed"
