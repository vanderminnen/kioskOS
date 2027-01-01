#!/bin/sh
# Build the Chrome Kiosk ISO inside Debian 13 (trixie) as root.
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
BUILD="$ROOT/build"
OUT="$ROOT/dist"
NAME="chromekiosk-amd64.iso"

if [ "$(id -u)" -ne 0 ]; then
	echo "Run this script as root: sudo $0" >&2
	exit 1
fi

if [ ! -r /etc/os-release ] || ! grep -qi '^ID=debian' /etc/os-release; then
	echo "This build script must run on Debian. Use a Debian 13 VM or container." >&2
	exit 1
fi

if ! command -v lb >/dev/null 2>&1; then
	echo "Installing live-build..."
	apt-get update
	DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends live-build
fi

rm -rf "$BUILD/live-build"
mkdir -p "$BUILD/live-build" "$OUT"
cp -a "$ROOT/auto" "$ROOT/config" "$BUILD/live-build/"
# Stage the web dashboard source for the build hook to compile.
mkdir -p "$BUILD/live-build/config/includes.chroot/usr/local/src"
cp -f "$ROOT/web/kiosk-web.c" "$BUILD/live-build/config/includes.chroot/usr/local/src/kiosk-web.c"

cd "$BUILD/live-build"
echo "Building the live image. This downloads Debian packages and Google Chrome."
lb build 2>&1 | tee "$BUILD/build.log"

IMAGE=$(ls -1 "$BUILD/live-build/"*.hybrid.iso 2>/dev/null | head -n 1)
if [ -z "$IMAGE" ] || [ ! -f "$IMAGE" ]; then
	echo "Build did not produce a hybrid ISO" >&2
	exit 1
fi

mv -f "$IMAGE" "$OUT/$NAME"
( cd "$OUT" && sha256sum "$NAME" > SHA256SUMS )

echo
echo "ISO:     $OUT/$NAME"
echo "SHA256:  $(cut -d' ' -f1 "$OUT/SHA256SUMS")"
echo "Size:    $(du -h "$OUT/$NAME" | cut -f1)"
