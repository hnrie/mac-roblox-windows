#!/bin/sh
set -e
cd "$(dirname "$0")"

libraries="-lntdll -lsynchronization -lbcrypt -lws2_32 -liphlpapi -lgdi32 -luser32 -lole32 -lshell32 -lwindowscodecs -luuid -ladvapi32 -lwinhttp -lcabinet -lcomctl32 -lwinmm -lavrt"
flags="-isystem third_party/webview2 -Isrc/include -Isrc/kernel -Isrc/web -Isrc/app -O2 -Wall -Wno-unused-function -Wno-format-truncation -Wno-array-bounds -std=gnu11 -mno-stackrealign"
sources=$(find src -path src/mac -prune -o \( -name '*.c' -o -name '*.S' \) -print)
headers=$(find src -name '*.h' -o -name '*.inc')
dev=
release=
for source in $sources; do
    name=${source##*/}
    dev="$dev build/dev/${name%.[cS]}.o"
    release="$release build/release/${name%.[cS]}.o"
done

mkdir -p build/dev build/release dist

for source in $sources; do
    name=${source##*/}
    for object in "build/dev/${name%.[cS]}.o" "build/release/${name%.[cS]}.o"; do
        for input in "$source" $headers; do
            if [ ! -f "$object" ] || [ "$input" -nt "$object" ]; then
                case $object in
                    build/dev/*) echo "-g $source -o $object" ;;
                    *) echo "$source -o $object" ;;
                esac
                break
            fi
        done
    done
done | xargs -r -P "$(nproc)" -L 1 gcc $flags -c

imports() {
    { echo "LIBRARY opengl32.dll"; echo "EXPORTS"
      nm $2 | sed -n 's/.* U \(__imp_\)\{0,1\}\(w\{0,1\}gl[A-Z][A-Za-z0-9]*\)$/\2/p' | sort -u; } > "$1/opengl32.def"
    dlltool -d "$1/opengl32.def" --output-delaylib "$1/libopengl32_when_used.a"
}

imports build/dev "$dev" & one=$!
imports build/release "$release" & two=$!
wait $one
wait $two
(cd src/app && windres dev.rc -O coff -o ../../build/dev/dev.res &&
    windres app.rc -O coff -o ../../build/release/app.res &&
    windres -DROBLOX_STUDIO app.rc -O coff -o ../../build/release/studio.res)
gcc -static -o build/RobloxTest.exe $dev build/dev/dev.res build/dev/libopengl32_when_used.a -ldelayimp $libraries & one=$!
gcc -mwindows -static -s -o build/Roblox.exe $release build/release/app.res build/release/libopengl32_when_used.a -ldelayimp $libraries & two=$!
gcc -mwindows -static -s -o build/RobloxStudio.exe $release build/release/studio.res build/release/libopengl32_when_used.a -ldelayimp $libraries & three=$!
wait $one
wait $two
wait $three
echo "built build/RobloxTest.exe, build/Roblox.exe and build/RobloxStudio.exe"
