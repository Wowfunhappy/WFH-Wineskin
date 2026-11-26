#!/bin/bash
# CPU-only specialization proof/rejection fixtures. Shader bytes are read from
# the installed game at runtime; no engine DLL or game file is modified.
set -eu
repo=$(cd "$(dirname "$0")/../../.." && pwd)
tests=${WINESKIN_TEST_ROOT:-/Users/Jonathan/WineskinTests}
out="$tests/d3d12"
build="$repo/build/wine64"
cc="$repo/WineskinSupport/toolchain/build/clang/bin/clang"
mkdir -p "$out"
cd "$build"
for source in flat-specialize shader_sm4; do
    if [ "$source" = shader_sm4 ]; then
        input="$repo/dlls/wined3d/shader_sm4.c"
    else
        input="$repo/WineskinSupport/tests/d3d12/flat-specialize.c"
    fi
    "$cc" -c -o "$out/flat-$source.o" "$input" \
        -Iinclude -I"$repo/include" -I"$repo/include/msvcrt" -I"$repo/libs/vkd3d/include" \
        -D_UCRT -D__WINESRC__ -D__WINE_PE_BUILD -target x86_64-windows \
        --no-default-config -fno-strict-aliasing -ffunction-sections -O2 -Wall -Werror
done
"$build/tools/winegcc/winegcc" --winebuild "$build/tools/winebuild/winebuild" \
    -o "$out/flat-specialize.exe" --wine-objdir . --cc-cmd="$cc" -b x86_64-windows \
    -mconsole "$out/flat-flat-specialize.o" "$out/flat-shader_sm4.o" \
    libs/vkd3d/x86_64-windows/libvkd3d.a \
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
"$engine/bin/wine" "$out/flat-specialize.exe" "$@" > "$out/flat-specialize.log" 2>&1
rc=$?
set -e
cat "$out/flat-specialize.log"
echo "Flat specialization fixture exit status: $rc"
exit "$rc"
