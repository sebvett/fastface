#!/bin/sh
# Compares the C and the Rust PAM module (see pam_diff.c). Run it as root in a throwaway container
# with gcc, make, pam-devel, rust and cargo, never on a real system: it adds users and replaces
# /usr/bin/fprintd-verify and /usr/bin/loginctl. For example, from the repository:
#
#   podman run --rm --network none -v "$PWD:/src" --security-opt label=disable -w /src <image> \
#       tests/pam_diff/run.sh [table|steps|random|panic|libpam|threads|speed|valgrind] ...
set -eu
cd "$(dirname "$0")/../.."
if [ ! -f /run/.containerenv ] && [ ! -f /.dockerenv ]; then
    echo "only in a throwaway container" >&2
    exit 1
fi
if [ -e /run/fastface ] || [ -e /etc/fedora-release ] && [ -d /run/host/etc ]; then
    echo "this looks like a toolbox, not a throwaway container" >&2
    exit 1
fi
[ $# -gt 0 ] || set -- table steps random panic libpam threads speed valgrind

make -s build/pam_fastface.so pam-rs
T=$(mktemp -d)
gcc -O1 -g -Wall -Wextra -std=gnu11 -rdynamic -o "$T/pam_diff" tests/pam_diff/pam_diff.c -ldl

useradd -M -u 990 fastface 2>/dev/null || true
useradd -M -u 1999 other
for i in 0 1 2 3; do
    useradd -M -u $((2000 + i)) "w$i"
    install -d -m 0700 -o "w$i" "/run/user/$((2000 + i))"
done
install -d -m 0777 /tmp/ff /run/fastface
cp "$T/pam_diff" /usr/bin/fprintd-verify
cp "$T/pam_diff" /usr/bin/loginctl
C="$PWD/build/pam_fastface.so"
RS="$PWD/build/pam_fastface_rs.so"

for part; do
    case "$part" in
    table | steps) "$T/pam_diff" "$C" "$RS" "$part" 4 ;;
    table:*) "$T/pam_diff" "$C" "$RS" table 1 "${part#table:}" ;;
    random) "$T/pam_diff" "$C" "$RS" random 4 "${SEED:-1}" "${COUNT:-500}" ;;
    *) . "tests/pam_diff/$part.sh" ;;
    esac
done
