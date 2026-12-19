#!/bin/bash
# stage-engine.sh -- install the built Wine trees into build/engine, the skeleton of a wrapper app
# (Contents/Resources/Engine): the 64-bit tree first, then the 32-bit tree over it, plus the third-party
# libraries Wine loads at runtime and wine-mono.
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
. "$HERE/env.sh"
DEST="$WS_REPO/build/engine-dest"
ENGINE="$WS_REPO/build/engine"
echo "### stage engine"
rm -rf "$DEST" "$ENGINE"
make -C "$WS_REPO/build/wine64" -j"$WS_JOBS" install-lib DESTDIR="$DEST"
make -C "$WS_REPO/build/wine32" -j"$WS_JOBS" install-lib DESTDIR="$DEST"
mv "$DEST$WS_APP_ROOT" "$ENGINE"
rm -rf "$DEST"
cp "$WS_DEPS/lib/libfreetype.6.dylib" "$WS_DEPS/lib/libgnutls.30.dylib" "$ENGINE/Contents/Resources/Engine/lib/"
MONO_VERSION="$(sed -n 's/^#define WINE_MONO_VERSION "\(.*\)"$/\1/p' "$WS_REPO/dlls/mscoree/mscoree_private.h")"
MONO_TARBALL="$WS_SUPPORT/deps/work/src/wine-mono-$MONO_VERSION-x86.tar.xz"
[ -f "$MONO_TARBALL" ] || { echo "no $MONO_TARBALL; run deps/build_deps.sh" >&2; exit 1; }
mkdir -p "$ENGINE/Contents/Resources/Engine/share/wine/mono"
tar xJf "$MONO_TARBALL" -C "$ENGINE/Contents/Resources/Engine/share/wine/mono"
# The N.N-api folders are reference assemblies for compiling against other framework versions; nothing
# loads them at run time (103 MB).
rm -rf "$ENGINE/Contents/Resources/Engine/share/wine/mono/wine-mono-$MONO_VERSION/lib/mono/"*-api
# The media runtime (deps/build_media.sh): its libraries in lib/, GStreamer's plugins in
# lib/gstreamer-1.0 and its plugin scanner in libexec/gstreamer-1.0, where libgstreamer looks for them.
MEDIA="$WS_DEPS/lib/media-runtime.txt"
[ -f "$MEDIA" ] || { echo "no $MEDIA; run deps/build_deps.sh" >&2; exit 1; }
while read -r lib; do
    cp -L "$WS_DEPS/lib/$lib" "$ENGINE/Contents/Resources/Engine/lib/$lib"
done < "$MEDIA"
cp -R "$WS_DEPS/lib/gstreamer-1.0" "$ENGINE/Contents/Resources/Engine/lib/"
mkdir -p "$ENGINE/Contents/Resources/Engine/libexec/gstreamer-1.0"
cp "$WS_DEPS/libexec/gstreamer-1.0/gst-plugin-scanner" "$ENGINE/Contents/Resources/Engine/libexec/gstreamer-1.0/"
# notepad.exe, wordpad.exe, wmplayer.exe and winefile.exe are a small program that has macOS open the document
# (wrapper/src/macopen.c): built here with the build trees' tools, without the C runtime, and marked
# as one of Wine's own modules.
for pair in 64:x86_64 32:i386; do
    tree="$WS_REPO/build/wine${pair%%:*}"; arch="${pair##*:}"
    tools="$WS_REPO/build/wine64/tools"
    cc="$WS_TOOLCHAIN/clang/bin/clang"
    entry=entry; [ "$arch" = i386 ] && entry=entry@0
    out="$ENGINE/Contents/Resources/Engine/lib/wine/$arch-windows"
    ( cd "$tree"
      "$cc" -c -o "$tree/macopen.o" "$WS_SUPPORT/wrapper/src/macopen.c" -Iinclude -I"$WS_REPO/include" \
          -I"$WS_REPO/include/msvcrt" -D_MSVCR_VER=0 -D__WINE_PE_BUILD -DUNICODE -target $arch-windows \
          --no-default-config -fno-strict-aliasing -fno-builtin -Os -g0 -Wall
      "$tools/winegcc/winegcc" -o "$tree/macopen.exe" --winebuild "$tools/winebuild/winebuild" --wine-objdir . \
          --cc-cmd="$cc" -b $arch-windows -mwindows -nostartfiles -nodefaultlibs -Wl,--entry,$entry \
          "$tree/macopen.o" dlls/user32/$arch-windows/libuser32.a dlls/kernel32/$arch-windows/libkernel32.a \
          --no-default-config
      "$tools/winebuild/winebuild" --builtin "$tree/macopen.exe" )
    for name in notepad wordpad wmplayer winefile; do cp "$tree/macopen.exe" "$out/$name.exe"; done
done
# A clock and a game that no program asks for.
rm -f "$ENGINE/Contents/Resources/Engine/lib/wine/"*-windows/{clock,winemine}.exe
# The app profiles (WineskinSupport/profiles, applied by the launcher: wrapper/src/profiles.m).
mkdir -p "$ENGINE/Contents/Resources/Engine/share/wineskin/profiles"
for profile in "$WS_SUPPORT/profiles/"*.plist; do
    if [ -f "$profile" ]; then cp "$profile" "$ENGINE/Contents/Resources/Engine/share/wineskin/profiles/"; fi
done
# The Windows modules without their debug information, which is three quarters of their size and which
# a prefix would hold a second time; the build trees keep the modules that have it.
/usr/bin/python "$HERE/strip-pe.py" "$ENGINE/Contents/Resources/Engine/lib/wine/x86_64-windows" \
    "$ENGINE/Contents/Resources/Engine/lib/wine/i386-windows"
# Nothing in the engine names the tree it was built in or the person who built it.
/usr/bin/python "$HERE/scrub-paths.py" "$ENGINE/Contents/Resources/Engine"
# The modules, the .NET runtime and the locale data compressed, each file in place, against a
# dictionary of what the files of a directory share; ntdll reads them from a store of unpacked files
# in ~/Library/Caches ("packed files" in dlls/ntdll/unix/file.c).
/usr/bin/python "$HERE/pack-engine.py" "$ENGINE/Contents/Resources/Engine"
du -sh "$ENGINE"
echo "### engine staged -> $ENGINE"
