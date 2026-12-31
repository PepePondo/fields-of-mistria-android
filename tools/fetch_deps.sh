#!/usr/bin/env bash
# Fetch pinned open-source build dependencies into third_party/ (gitignored).
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"

# Build only. No controller code, layouts or APKs are downloaded at run time.
PORT_REV=f53cd56c99dae574f2f0895d2ce2b5beb85dbd3b
(
    mkdir -p "$ROOT/third_party/porthub"
    cd "$ROOT/third_party/porthub"
    if ! sha256sum -c "$ROOT/tools/porthub.sha256" >/dev/null 2>&1; then
        while read -r digest file; do
            mkdir -p "$(dirname "$file")"
            curl -fsSL --retry 3 "https://raw.githubusercontent.com/PepePondo/PortHub/$PORT_REV/$file" -o "$file.part"
            printf '%s  %s\n' "$digest" "$file.part" | sha256sum -c -
            mv "$file.part" "$file"
        done < "$ROOT/tools/porthub.sha256"
        sha256sum -c "$ROOT/tools/porthub.sha256"
    fi
    mkdir -p ../porthub-notices
    cp LICENSE ../porthub-notices/PortHub-GPL-3.0.txt
)

SDL_VER="3.4.8"
SDL_DIR="$ROOT/third_party/SDL3-${SDL_VER}"

if [ -f "$SDL_DIR/CMakeLists.txt" ]; then
    echo "SDL3 ${SDL_VER} already present at $SDL_DIR"
    exit 0
fi

mkdir -p "$ROOT/third_party"
URL="https://github.com/libsdl-org/SDL/releases/download/release-${SDL_VER}/SDL3-${SDL_VER}.tar.gz"
TMP="$ROOT/third_party/SDL3-${SDL_VER}.tar.gz"

echo "Downloading SDL3 ${SDL_VER} from ${URL}..."
curl -fL --retry 3 "$URL" -o "$TMP"
tar -xzf "$TMP" -C "$ROOT/third_party"
rm -f "$TMP"
echo "Extracted SDL3 ${SDL_VER} -> $SDL_DIR"
