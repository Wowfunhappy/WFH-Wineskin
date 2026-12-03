#!/bin/bash
# build-wrapper.sh -- build the launcher and assemble build/WFH Wineskin.app around build/engine: a blank
# wrapper with its Windows environment already made. Copy it, rename the copy after the program it will
# hold, and open it.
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
    "$HERE/src/main.m" "$HERE/src/profiles.m" "$WS_REPO/dlls/ntdll/unix/zstddeclib.c" -framework Cocoa -framework ApplicationServices \
    -o "$HERE/build/Wineskin"
# The window of "Compile cached shaders before startup" (src/progress.m), an agent application of its own.
"$WS_HOST_CC" $(ws_host_cflags x86_64) $(ws_host_ldflags x86_64) -fobjc-arc -O2 -Wall -Wno-deprecated-declarations \
    "$HERE/src/progress.m" -framework Cocoa -o "$HERE/build/Shader Progress"
# Nothing in the launcher names the tree it was built in or the person who built it.
/usr/bin/python "$HERE/../scripts/scrub-paths.py" "$HERE/build/Wineskin" > /dev/null
/usr/bin/python "$HERE/../scripts/scrub-paths.py" "$HERE/build/Shader Progress" > /dev/null

rm -rf "$APP"
ditto "$ENGINE" "$APP"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/SharedSupport"
cp "$HERE/build/Wineskin" "$APP/Contents/MacOS/Wineskin"
cp "$HERE/Info.plist" "$APP/Contents/Info.plist"
HELPER="$APP/Contents/Helpers/Shader Progress.app/Contents"
mkdir -p "$HELPER/MacOS"
cp "$HERE/build/Shader Progress" "$HELPER/MacOS/Shader Progress"
cp "$HERE/Shader Progress-Info.plist" "$HELPER/Info.plist"
/usr/libexec/PlistBuddy -c "Set :CFBundleShortVersionString $(cat "$WS_REPO/VERSION" | awk '{print $3}')" "$APP/Contents/Info.plist"
cp "$HERE/Wineskin.icns" "$APP/Contents/Resources/Wineskin.icns"
# The blank wrapper's icon, kept for a program that has none of its own.
cp "$HERE/Wineskin.icns" "$APP/Contents/Resources/Blank.icns"
# The Windows environment, made now so that a wrapper opens ready. It holds no copies of the engine's
# modules: a small file stands for each (setupapi; "engine files" in dlls/ntdll/unix/file.c).
echo "### prefix"
"$APP/Contents/MacOS/Wineskin" --create-prefix || { echo "the prefix could not be created; see $APP/Contents/SharedSupport/Logs" >&2; exit 1; }
rm -rf "$APP/Contents/SharedSupport/Logs"
# The prefix is everyone's: nothing in it may name the person or the place it was built by or in.
# - The Windows user's folder is empty: the launcher makes the folders programs expect in it
#   (ApplyProfile() in src/main.m). Wine's links to the builder's Documents, Music and so on go.
# - The registry's list of the fonts on the builder's Mac goes (Wine lists a Mac's fonts at each
#   start), and the wrapper's place on the builder's disk becomes /Applications.
# - The drive letters of the volumes mounted on the builder's Mac (and their device links) go; C: and Z:
#   stay. A wrapper's own letters come from the volumes mounted where it runs.
find "$APP/Contents/SharedSupport/prefix/dosdevices" -mindepth 1 ! -name 'c:' ! -name 'z:' -exec rm -f {} +
USERS="$APP/Contents/SharedSupport/prefix/drive_c/users"
rm -rf "$USERS/Wineskin"
mkdir "$USERS/Wineskin"
find "$USERS" -type l -delete
/usr/bin/python - "$APP" <<'PYTHON'
import os, re, sys
app = os.path.abspath(sys.argv[1])
prefix = os.path.join(app, 'Contents', 'SharedSupport', 'prefix')
here = ('Z:' + app.replace('/', '\\\\')).encode('utf-8')
there = ('Z:\\\\Applications\\\\' + os.path.basename(app)).encode('utf-8')
font_key = re.compile(br"\[.*Fonts")
mac_file = re.compile(br'"[^"]*"="Z:\\\\')
for name in ('system.reg', 'user.reg', 'userdef.reg'):
    path = os.path.join(prefix, name)
    with open(path, 'rb') as f:
        lines = f.read().split(b'\n')
    out = []
    fonts = False
    for line in lines:
        if line.startswith(b'['):
            fonts = bool(font_key.match(line))
        if fonts and mac_file.match(line) and here not in line:
            continue
        out.append(line.replace(here, there))
    with open(path, 'wb') as f:
        f.write(b'\n'.join(out))
PYTHON
BUILDER="$(id -un)"
if grep -rIl --exclude-dir=dosdevices -e "$BUILDER" "$APP/Contents/SharedSupport" "$APP/Contents/Info.plist" >/dev/null 2>&1 \
        || [ -n "$(find "$APP/Contents/SharedSupport" -type l ! -path '*/dosdevices/*' | head -1)" ]; then
    echo "the wrapper's prefix names its builder ($BUILDER):" >&2
    grep -rIl --exclude-dir=dosdevices -e "$BUILDER" "$APP/Contents/SharedSupport" "$APP/Contents/Info.plist" | head -5 >&2
    find "$APP/Contents/SharedSupport" -type l ! -path '*/dosdevices/*' | head -5 >&2
    exit 1
fi
du -sh "$APP"
echo "### wrapper assembled -> $APP"
