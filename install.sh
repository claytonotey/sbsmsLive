#!/usr/bin/env bash
# Native Linux desktop build with the output monitor enabled.
set -euo pipefail
cd -- "$(dirname -- "$0")"
if ! command -v pkg-config >/dev/null || ! pkg-config --exists sdl2 libpulse; then
    echo 'SBSMS needs pkg-config, SDL2 and libpulse development files for this build.' >&2
    echo 'Check with pkg-config --modversion sdl2 libpulse' >&2
    exit 1
fi
target="$HOME/bin"
mkdir -p "$target"
out=$(mktemp "$target/.sbsms-1.2.0.XXXXXXXX")
trap 'rm -f -- "$out"' EXIT
# pkg-config emits compiler arguments for the two system libraries.
read -r -a libraries <<<"$(pkg-config --cflags --libs sdl2 libpulse)"
"${CXX:-g++}" -std=c++17 -O3 -march=native -DNDEBUG -pthread -DSBSMS_SDL -DSBSMS_PULSE \
    main.cpp player.cpp "${libraries[@]}" -o "$out"
chmod 755 "$out"
"$out" --help >/dev/null
mv -fT -- "$out" "$target/sbsms"
printf 'Installed SBSMS Live 1.2.0 in %s/sbsms\n' "$target"
