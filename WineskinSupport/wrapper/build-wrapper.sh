#!/bin/bash
# build-wrapper.sh -- build the launcher and assemble build/WFH Wineskin.app around build/engine: a blank
# wrapper with its Windows environment already made. Copy it, rename the copy after the program it will
# hold, and open it.
#
# The wrapper is stored with HFS+ compression, which Finder's copy and "ditto --hfsCompression" keep and
# cp, zip and tar do not: a copy made with those works the same and takes about three times the space.
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
. "$HERE/../scripts/build-log.sh"
build_log_open
. "$HERE/../scripts/env.sh"
ENGINE="$WS_REPO/build/engine"
APP="$WS_REPO/build/WFH Wineskin.app"
[ -x "$ENGINE/Contents/Resources/Engine/bin/wine" ] || { echo "no engine at $ENGINE; run build.sh first" >&2; exit 1; }
echo "### wrapper"
mkdir -p "$HERE/build"
"$WS_HOST_CC" $(ws_host_cflags x86_64) $(ws_host_ldflags x86_64) -fobjc-arc -O2 -Wall -Wno-deprecated-declarations \
    "$HERE/src/main.m" -framework Cocoa -framework ApplicationServices -o "$HERE/build/Wineskin"

rm -rf "$APP"
ditto "$ENGINE" "$APP"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/SharedSupport"
cp "$HERE/build/Wineskin" "$APP/Contents/MacOS/Wineskin"
cp "$HERE/Info.plist" "$APP/Contents/Info.plist"
/usr/libexec/PlistBuddy -c "Set :CFBundleShortVersionString $(cat "$WS_REPO/VERSION" | awk '{print $3}')" "$APP/Contents/Info.plist"
cp "$HERE/Wineskin.icns" "$APP/Contents/Resources/Wineskin.icns"
# The blank wrapper's icon, kept for a program that has none of its own.
cp "$HERE/Wineskin.icns" "$APP/Contents/Resources/Blank.icns"
# The Windows environment, made now so that a wrapper opens ready. Its copies of the engine's modules are
# hard links to them (setupapi), so the wrapper holds each module once.
echo "### prefix"
"$APP/Contents/MacOS/Wineskin" --create-prefix || { echo "the prefix could not be created; see $APP/Contents/SharedSupport/Logs" >&2; exit 1; }
rm -rf "$APP/Contents/SharedSupport/Logs"
# Compressed in place: ditto keeps the hard links.
rm -rf "$APP.compressing"
ditto --hfsCompression "$APP" "$APP.compressing"
rm -rf "$APP"
mv "$APP.compressing" "$APP"
# Compressing a file gives it a new modification time, and Wine updates a prefix whose record of
# wine.inf's time differs from the file's.
stat -f %m "$APP/Contents/Resources/Engine/share/wine/wine.inf" > "$APP/Contents/SharedSupport/prefix/.update-timestamp"
du -sh "$APP"
echo "### wrapper assembled -> $APP"
