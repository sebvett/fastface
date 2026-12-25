#!/usr/bin/env bash
# Build the Debian/Ubuntu or Arch packages from this checkout, for the system it runs on:
#   packaging/build-package.sh deb|arch OUTPUT_DIR
# Run it in a container or CI job that has the build dependencies. It installs nothing and
# publishes nothing. makepkg refuses to run as root.
set -euo pipefail

KIND="${1:-}"
OUT="${2:-}"
if [[ ! "$KIND" =~ ^(deb|arch)$ || -z "$OUT" ]]; then
    echo "Usage: $0 deb|arch OUTPUT_DIR" >&2
    exit 2
fi
REPO="$(cd "$(dirname "$0")/.." && pwd)"
mkdir -p "$OUT"
OUT="$(cd "$OUT" && pwd)"

NAME="$(awk '/^Name:/ {print $2; exit}' "$REPO/packaging/fastface.spec")"
VERSION="$(awk '/^Version:/ {print $2; exit}' "$REPO/packaging/fastface.spec")"
case "$KIND" in
    deb)  theirs="$(sed -nE '1s/^[^(]*\(([^-)]+)-.*/\1/p' "$REPO/packaging/debian/changelog")" ;;
    arch) theirs="$(sed -n 's/^pkgver=//p' "$REPO/packaging/arch/PKGBUILD")" ;;
esac
if [[ "$theirs" != "$VERSION" ]]; then
    echo "ERROR: packaging/$KIND says version $theirs, the spec says $VERSION" >&2
    exit 1
fi

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
SRC="$WORK/$NAME-$VERSION"
mkdir "$SRC"
tar -C "$REPO" --exclude=./.git --exclude=./.claude --exclude=./build --exclude=./models \
    --exclude=./data --exclude=./exports --exclude=./public --exclude=./dist -cf - . | tar -C "$SRC" -xf -

case "$KIND" in
deb)
    cp -a "$SRC/packaging/debian" "$SRC/debian"
    # Each release links against its own libraries, so its packages get their own version.
    . /etc/os-release
    sed -i "1s/-\([0-9]*\)) [a-z]*;/-\1~$ID${VERSION_ID:-$VERSION_CODENAME}) ${VERSION_CODENAME:-unstable};/" "$SRC/debian/changelog"
    # Debian 13's layer-shell-qt (6.3) lacks calls the overlay needs: only the core there.
    profile=()
    if [[ "$ID${VERSION_ID:-}" == debian13 ]]; then profile=(-Ppkg.fastface.core); fi
    (cd "$SRC" && dpkg-buildpackage -b -us -uc "${profile[@]}")
    find "$WORK" -maxdepth 1 -type f -exec cp -t "$OUT" {} +   # .deb, .ddeb, .changes, .buildinfo
    ;;
arch)
    mkdir "$WORK/pkg"
    cp "$SRC"/packaging/arch/* "$WORK/pkg/"
    tar -C "$WORK" -czf "$WORK/pkg/$NAME-$VERSION.tar.gz" "$NAME-$VERSION"
    (cd "$WORK/pkg" && PKGDEST="$OUT" makepkg --noconfirm)
    ;;
esac
ls -l "$OUT"
