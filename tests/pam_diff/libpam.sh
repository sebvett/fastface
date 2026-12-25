# Part of run.sh: both modules in a real PAM stack, with the password behind them.
gcc -Wall -Wextra -o "$T/login" tests/pam_diff/login.c -lpam
useradd -m ann
echo 'ann:right' | chpasswd
useradd -M tok
echo 'tok:TPTERI*SHLBI*765' | chpasswd # what the fake daemon sends as wallet token
(cd pam-rs && CARGO_TARGET_DIR="$T/panic" cargo build -q --release --offline --locked --features panic-test)
sock=/tmp/ff/real.sock
failed=0

# login_is <wanted output> <daemon script or -> <user> <password> <module> <control> <options> <pam_unix options>
login_is() {
    pid=
    rm -f "$sock"
    if [ "$2" != - ]; then
        "$T/pam_diff" serve "$sock" "$2" &
        pid=$!
        while [ ! -S "$sock" ]; do sleep 0.01; done
    fi
    printf 'auth %s %s socket=%s timeout=300 %s\nauth required pam_unix.so %s\n' "$6" "$5" "$sock" "$7" "$8" >/etc/pam.d/fftest
    got=$("$T/login" fftest "$3" "$4")
    [ -z "$pid" ] || { kill "$pid"; wait "$pid" 2>/dev/null || true; }
    if [ "$got" = "$1" ]; then
        echo "[PASS] $(basename "$5"): $2, $4, $6 $7: $got"
    else
        echo "[FAIL] $(basename "$5"): $2, $4, $6 $7: $got, not $1"
        failed=1
    fi
}

ask='[1:Password: ]'
for so in "$C" "$RS" "$T/panic/release/libpam_fastface_rs.so"; do
    login_is "auth=0 cred=0 end=0" "r ok" ann wrong "$so" sufficient "" ""
    login_is "${ask}auth=0 cred=0 end=0" "r nomatch" ann right "$so" sufficient "" ""
    login_is "${ask}auth=7 end=0" "r nomatch" ann wrong "$so" sufficient "" ""
    login_is "${ask}auth=0 cred=0 end=0" - ann right "$so" sufficient "" ""
    login_is "${ask}auth=7 end=0" - ann wrong "$so" sufficient "" ""
    login_is "${ask}auth=0 cred=0 end=0" "r" ann right "$so" sufficient "" ""
    login_is "${ask}auth=0 cred=0 end=0" "r ok" ann right "$so" sufficient "factors=enter" ""
    login_is "${ask}auth=0 cred=0 end=0" "r junk:900" ann right "$so" sufficient "" ""
    # The token reaches the next module as the password, and only when asked for.
    login_is "auth=0 cred=0 end=0" "r ok+" tok wrong "$so" required "kwallet_hook" "use_first_pass"
    login_is "${ask}auth=7 end=0" "r ok+" tok wrong "$so" required "" ""
done
login_is "${ask}auth=0 cred=0 end=0" "r ok" ann right "$so" sufficient "test_panic=auth" ""
login_is "${ask}auth=0 cred=0 end=0" "r ok" ann right "$so" sufficient "test_panic=loop factors=finger" ""
login_is "${ask}auth=0 cred=0 end=0" - ann right "$so" sufficient "test_panic=setcred" ""

# The real sudo, if the container has it.
if command -v sudo >/dev/null; then
    printf 'Defaults lecture=never\nann ALL=(ALL) ALL\n' >/etc/sudoers.d/ann
    for so in "$C" "$RS"; do
        for script in "r ok" "r nomatch"; do
            rm -f "$sock"
            "$T/pam_diff" serve "$sock" "$script" &
            pid=$!
            while [ ! -S "$sock" ]; do sleep 0.01; done
            printf 'auth sufficient %s socket=%s timeout=300\nauth required pam_unix.so\naccount required pam_permit.so\nsession required pam_permit.so\n' \
                "$so" "$sock" >/etc/pam.d/sudo
            # sudo reads the password only if the face did not do
            if [ "$script" = "r ok" ]; then pw=wrong; else pw=right; fi
            got=$(echo "$pw" | setpriv --reuid ann --regid ann --init-groups sudo -k -S -p ask: id -u 2>&1) || true
            kill "$pid"
            wait "$pid" 2>/dev/null || true
            case "$script:$got" in
            "r ok:0" | "r nomatch:ask:0") echo "[PASS] sudo with $(basename "$so"): $script: $got" ;;
            *) echo "[FAIL] sudo with $(basename "$so"): $script: $got"; failed=1 ;;
            esac
        done
    done
fi
[ "$failed" = 0 ]
