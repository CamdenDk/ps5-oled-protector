#!/usr/bin/env bash
# Build PS5 OLED Protector (Linux / WSL).
#   ONIONHEN=~/onionhen PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk tools/build.sh
# Copies src/ into an OnionHEN source tree (github.com/aydencharles/onionHEN) as source/standby, builds the
# "standby" target and copies ps5-oled-protector.elf to OUT (default: ./dist).
set -e

HERE="$(cd "$(dirname "$0")/.." && pwd)"
TREE="${ONIONHEN:-$HOME/onionhen}"
SDK="${PS5_PAYLOAD_SDK:-/opt/ps5-payload-sdk}"
OUT="${OUT:-$HERE/dist}"
BUILD="$TREE/build-standby"
DEST="$TREE/source/standby"

[ -d "$TREE/source" ] || { echo "OnionHEN tree not found: $TREE (set ONIONHEN=...)"; exit 1; }
[ -d "$SDK" ] || { echo "PS5 payload SDK not found: $SDK (set PS5_PAYLOAD_SDK=...)"; exit 1; }

mkdir -p "$DEST" "$OUT"
rm -f "$DEST"/*.cpp "$DEST"/*.hpp
cp "$HERE"/src/*.cpp "$HERE"/src/*.hpp "$HERE/src/CMakeLists.txt" "$DEST/"
grep -q '^add_subdirectory(standby)' "$TREE/source/CMakeLists.txt" || echo 'add_subdirectory(standby)' >> "$TREE/source/CMakeLists.txt"
# Only the libraries are needed: leave the tree's own apps out (the bootstrapper also wants rsvg-convert).
sed -i -E 's/^add_subdirectory\((shellui|util|daemon|zhithemes|bootstrapper|unpacker)\)/# &  (not needed for PS5 OLED Protector)/' "$TREE/source/CMakeLists.txt"

[ -d /usr/lib/llvm-18/bin ] && export PATH="/usr/lib/llvm-18/bin:$PATH" && export LLVM_CONFIG=/usr/lib/llvm-18/bin/llvm-config
export PS5_PAYLOAD_SDK="$SDK"
mkdir -p "$TREE/.cache/dependencies"
[ -f "$TREE/.cache/dependencies/kstuff.elf" ] || : > "$TREE/.cache/dependencies/kstuff.elf"  # only OnionHEN's own bootstrapper embeds it

if [ ! -f "$BUILD/build.ninja" ]; then
	rm -rf "$BUILD"
	cmake -S "$TREE/source" -B "$BUILD" -G Ninja -DCMAKE_BUILD_TYPE=Release \
		-DCMAKE_TOOLCHAIN_FILE="$SDK/toolchain/prospero.cmake" \
		-DONIONHEN_KSTUFF_ELF="$TREE/.cache/dependencies/kstuff.elf" -DPS5_PAYLOAD_SDK="$SDK" \
		> /tmp/standby_configure.log 2>&1 || { tail -30 /tmp/standby_configure.log; exit 1; }
fi
if ! cmake --build "$BUILD" -j"$(nproc)" --target standby > /tmp/standby_build.log 2>&1; then
	grep -E "error:|undefined symbol|warning:" /tmp/standby_build.log | grep -v "^\[" | sort -u | head -30
	exit 1
fi
cp "$BUILD/bin/ps5-oled-protector.elf" "$OUT/ps5-oled-protector.elf"
sha256sum "$OUT/ps5-oled-protector.elf"
