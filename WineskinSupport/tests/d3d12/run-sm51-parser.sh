#!/bin/bash
# Compile the actual frontend into a console-only unit fixture. No GPU device
# is created, and no engine DLL is replaced or globally staged.
set -eu
repo=$(cd "$(dirname "$0")/../../.." && pwd)
tests=${WINESKIN_TEST_ROOT:-/Users/Jonathan/WineskinTests}
out="$tests/d3d12"
build="$repo/build/wine64"
cc="$repo/WineskinSupport/toolchain/build/clang/bin/clang"
mkdir -p "$out"
cd "$build"
"$cc" -c -o "$out/sm51-parser.o" "$repo/WineskinSupport/tests/d3d12/sm51-parser.c" \
    -Iinclude -I"$repo/include" -I"$repo/include/msvcrt" -I"$repo/libs/vkd3d/include" \
    -D_UCRT -D__WINESRC__ -D__WINE_PE_BUILD -target x86_64-windows \
    --no-default-config -fno-strict-aliasing -ffunction-sections -O2 -Wall -Werror
"$build/tools/winegcc/winegcc" --winebuild "$build/tools/winebuild/winebuild" \
    -o "$out/sm51-parser.exe" --wine-objdir . --cc-cmd="$cc" -b x86_64-windows \
    -mconsole "$out/sm51-parser.o" libs/vkd3d/x86_64-windows/libvkd3d.a \
    libs/winecrt0/x86_64-windows/libwinecrt0.a \
    libs/compiler-rt/x86_64-windows/libcompiler-rt.a \
    dlls/ucrtbase/x86_64-windows/libucrtbase.a \
    dlls/kernel32/x86_64-windows/libkernel32.a \
    dlls/ntdll/x86_64-windows/libntdll.a --no-default-config
engine="$repo/build/engine/Contents/Resources/Engine"
unpacked=$("$tests/bin/libcache" "$engine")
export WINEPREFIX="$out/staged-prefix"
export DYLD_FALLBACK_LIBRARY_PATH="${unpacked:+$unpacked:}$engine/lib:/usr/lib"
export WINEDLLOVERRIDES='mshtml=;winemenubuilder.exe=d'
export WINEDEBUG="${WINEDEBUG:--all}"
set +e
"$engine/bin/wine" "$out/sm51-parser.exe" > "$out/sm51-parser.log" 2>&1
rc=$?
set -e
cat "$out/sm51-parser.log"
echo "SM5.1 parser fixture exit status: $rc"
exit "$rc"
