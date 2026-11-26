#!/bin/bash
# Launch the prepared, isolated game copy; never update an engine while launching.
set -eu
tests=${WINESKIN_TEST_ROOT:-/Users/Jonathan/WineskinTests}
out="$tests/d3d12"
engine="$out/engine"
game="$out/penny"
label=${1:-"startup-$(date +%Y%m%d-%H%M%S)"}
case "$label" in
    ''|*[!a-zA-Z0-9_-]*) echo "invalid log label" >&2; exit 2 ;;
esac
if [ ! -x "$engine/bin/wine" ] || [ ! -f "$game/PennysBigBreakaway.exe" ]; then
    echo "The isolated engine or prepared game copy is missing; see README.md." >&2
    exit 1
fi
unpacked=$("$tests/bin/libcache" "$engine")
export WINEPREFIX="$out/gl-prefix"
if [ ! -f "$WINEPREFIX/system.reg" ]; then
    echo "Initialize the isolated prefix with a renderer probe before launching Penny." >&2
    exit 1
fi
# Keep standard shell-folder writes in the test prefix. Only unlink links;
# never touch their targets or copy the owner's folder contents.
penny_test_root=$(cd "$tests" && pwd -P)
penny_prefix_root=$(cd "$WINEPREFIX" && pwd -P)
penny_users_root=$(cd "$WINEPREFIX/drive_c/users" && pwd -P)
case "$penny_prefix_root" in
    "$penny_test_root"/d3d12/*) ;;
    *) echo "Refusing a prefix outside the test directory." >&2; exit 1 ;;
esac
case "$penny_users_root" in
    "$penny_prefix_root"/*) ;;
    *) echo "Refusing a user-folder tree outside the test prefix." >&2; exit 1 ;;
esac
for penny_user_dir in "$penny_users_root"/*; do
    [ -d "$penny_user_dir" ] && [ ! -L "$penny_user_dir" ] || continue
    for penny_folder in Desktop Documents Downloads Music Pictures Videos Templates; do
        penny_link="$penny_user_dir/$penny_folder"
        if [ -L "$penny_link" ]; then
            rm "$penny_link"
            mkdir "$penny_link"
        fi
    done
done
export WINESKIN_D3D12_GL=1
export WINESKIN_D3D12_BUFFER_CACHE_MB="${WINESKIN_D3D12_BUFFER_CACHE_MB:-128}"
export WINEDLLOVERRIDES="${WINEDLLOVERRIDES:-mshtml=;winemenubuilder.exe=d;winedbg.exe=d}"
export WINEDEBUG="${WINEDEBUG:-err+all,+d3d12}"
export DYLD_FALLBACK_LIBRARY_PATH="${unpacked:+$unpacked:}$engine/lib:/usr/lib"
if [ -f "$tests/silence/libsilence.dylib" ]; then
    export DYLD_INSERT_LIBRARIES="${DYLD_INSERT_LIBRARIES:+$DYLD_INSERT_LIBRARIES:}$tests/silence/libsilence.dylib"
fi
. "$tests/perf/guilock.sh"
gui_lock_take
trap gui_lock_give EXIT
cd "$game"
set +e
"$engine/bin/wine" PennysBigBreakaway.exe > "$out/penny-$label.log" 2>&1
rc=$?
set -e
echo "Penny exit status: $rc; log: $out/penny-$label.log"
exit "$rc"
