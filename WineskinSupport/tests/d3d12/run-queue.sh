#!/bin/bash
# Build against this checkout; keep binaries, logs and prefix in WineskinTests.
set -eu
repo=$(cd "$(dirname "$0")/../../.." && pwd)
tests=${WINESKIN_TEST_ROOT:-/Users/Jonathan/WineskinTests}
out="$tests/d3d12"
build="$repo/build/wine64"
cc="$repo/WineskinSupport/toolchain/build/clang/bin/clang"
mode=${1:-baseline}
probe=${2:-queue}
case "$probe" in
    queue|features|clear|triangle|textured|null-descriptors|depth|depth-only|formats|constants|indexed|nonuniform|arrays|sdffont|multisample|vertex-fetch|cube|instanced|mips|restart|primitives|compute|heap|removal|texture-heap|present) ;;
    *) echo "unknown probe: $probe" >&2; exit 2 ;;
esac
case "$mode" in
    baseline|--reuse-experimental) ;;
    --experimental)
        . "$repo/WineskinSupport/scripts/env.sh"
        make -C "$build" -j"$WS_JOBS" dlls/d3d12/all dlls/wined3d/all dlls/d3d11/all dlls/dxgi/all
        ;;
    *) echo "usage: $0 [baseline|--experimental|--reuse-experimental] [probe] (see README.md)" >&2; exit 2 ;;
esac
mkdir -p "$out"
cd "$build"
"$cc" -c -o "$out/$probe.o" "$repo/WineskinSupport/tests/d3d12/$probe.c" \
    -Iinclude -I"$repo/include" -I"$repo/include/msvcrt" \
    -D_MSVCR_VER=0 -D__WINE_PE_BUILD -target x86_64-windows \
    --no-default-config -fno-strict-aliasing -O2 -Wall -Werror
"$build/tools/winegcc/winegcc" --winebuild "$build/tools/winebuild/winebuild" \
    -o "$out/$probe.exe" --wine-objdir . --cc-cmd="$cc" -b x86_64-windows \
    -mconsole "$out/$probe.o" libs/dxguid/x86_64-windows/libdxguid.a \
    libs/uuid/x86_64-windows/libuuid.a \
    dlls/user32/x86_64-windows/libuser32.a \
    libs/winecrt0/x86_64-windows/libwinecrt0.a \
    libs/compiler-rt/x86_64-windows/libcompiler-rt.a \
    dlls/msvcrt/x86_64-windows/libmsvcrt.a \
    dlls/kernel32/x86_64-windows/libkernel32.a \
    dlls/ntdll/x86_64-windows/libntdll.a --no-default-config
engine="$repo/build/engine/Contents/Resources/Engine"
if [ "$mode" = --experimental ]; then
    mkdir -p "$out/engine"
    /usr/bin/rsync -a "$engine/" "$out/engine/"
    engine="$out/engine"
    # Existing Wine service processes may still map the previous DLL inode.
    for probe_module in d3d12 wined3d d3d11 dxgi; do
        target="$engine/lib/wine/x86_64-windows/$probe_module.dll"
        cp "$build/dlls/$probe_module/x86_64-windows/$probe_module.dll" "$target.tmp.$$"
        mv -f "$target.tmp.$$" "$target"
    done
elif [ "$mode" = --reuse-experimental ]; then
    engine="$out/engine"
    [ -x "$engine/bin/wine" ] && [ -f "$engine/lib/wine/x86_64-windows/d3d12.dll" ] || {
        echo "No isolated experimental engine; run --experimental first." >&2; exit 2;
    }
fi
unpacked=$("$tests/bin/libcache" "$engine")
export WINEPREFIX="$out/staged-prefix"
export DYLD_FALLBACK_LIBRARY_PATH="${unpacked:+$unpacked:}$engine/lib:/usr/lib"
export WINEDLLOVERRIDES='mshtml=;winemenubuilder.exe=d'
export WINEDEBUG="${WINEDEBUG:-err+all,+d3d12}"
log="$out/$probe.log"
dll=d3d12.dll
if [ "$mode" != baseline ]; then
    export WINEPREFIX="$out/gl-prefix"
    export WINESKIN_D3D12_GL=1
    log="$out/$probe-gl.log"
else
    unset WINESKIN_D3D12_GL
fi
if [ "$probe" = present ]; then
    . "$tests/perf/guilock.sh"
    gui_lock_take
    trap gui_lock_give EXIT
fi
set +e
if [ "$probe" = nonuniform ] || [ "$probe" = arrays ] || [ "$probe" = sdffont ] || [ "$probe" = multisample ] || [ "$probe" = vertex-fetch ] || [ "$probe" = cube ] || [ "$probe" = instanced ]; then
    fixture=${WINESKIN_PENNY_EXE:-"$tests/games/PennysBigBreakaway/Penny's Big Breakaway/PennysBigBreakaway.exe"}
    "$engine/bin/wine" "$out/$probe.exe" "$dll" "Z:$fixture" > "$log" 2>&1
else
    "$engine/bin/wine" "$out/$probe.exe" "$dll" > "$log" 2>&1
fi
rc=$?
set -e
cat "$log"
echo "$probe probe exit status: $rc"
exit "$rc"
