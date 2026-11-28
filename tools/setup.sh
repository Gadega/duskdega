#!/usr/bin/env bash
# Duskdega setup: fetches every upstream source at the exact commit we build against,
# then applies our patches. Run from the repository root (Linux, WSL or Git Bash).
#
#   ./tools/setup.sh
#
# Result:
#   dusklight/        TwilitRealm/dusklight + aurora submodule, patched
#   .ps3-sdk/<dep>/   third-party sources the PS3 build compiles (melee-ps3, abseil, tracy patched)
#
# The PS3 SDK itself is NOT fetched here (it is ~1.7 GB); see README.md.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DEPS="$ROOT/.ps3-sdk"
PATCHES="$ROOT/patches"
mkdir -p "$DEPS"

# name url commit
pin() {
    local dir="$1" url="$2" rev="$3"
    if [ ! -d "$dir/.git" ]; then
        echo ">> clone $url"
        git clone --quiet "$url" "$dir"
    fi
    git -C "$dir" fetch --quiet origin "$rev" 2>/dev/null || true
    git -C "$dir" checkout --quiet "$rev"
}

patch_into() {
    local dir="$1" patch="$2"
    if git -C "$dir" apply --reverse --check "$patch" 2>/dev/null; then
        echo "   $(basename "$patch") already applied"
    else
        git -C "$dir" apply --whitespace=nowarn "$patch"
        echo "   applied $(basename "$patch")"
    fi
}

# --- the game (decompilation + Dusklight) --------------------------------------
pin "$ROOT/dusklight" https://github.com/TwilitRealm/dusklight.git 77705f8
git -C "$ROOT/dusklight" submodule update --quiet --init extern/aurora extern/borealis
git -C "$ROOT/dusklight/extern/aurora" checkout --quiet 3227d76
git -C "$ROOT/dusklight/extern/borealis" checkout --quiet 4ac5e70
patch_into "$ROOT/dusklight" "$PATCHES/dusklight.patch"
patch_into "$ROOT/dusklight/extern/aurora" "$PATCHES/aurora.patch"

# --- GX -> RSX foundation -------------------------------------------------------
pin "$DEPS/melee-ps3" https://github.com/Mayo1970/melee-ps3.git 401e6a2
patch_into "$DEPS/melee-ps3" "$PATCHES/melee-ps3.patch"

# --- third-party libraries ------------------------------------------------------
pin "$DEPS/abseil"   https://github.com/abseil/abseil-cpp.git 4447c7562e3bc702ade25105912dce503f0c4010
patch_into "$DEPS/abseil" "$PATCHES/abseil.patch"
pin "$DEPS/tracy"    https://github.com/wolfpld/tracy.git     30997d5ca6bb632cc10807a1da8a6d3de0aeeb3c
patch_into "$DEPS/tracy" "$PATCHES/tracy.patch"
pin "$DEPS/fmt"      https://github.com/fmtlib/fmt.git        407c905e45ad75fc29bf0f9bb7c5c2fd3475976f
pin "$DEPS/json"     https://github.com/nlohmann/json.git     55f93686c01528224f448c19128836e7df245f72
pin "$DEPS/xxhash"   https://github.com/Cyan4973/xxHash.git   e626a72bc2321cd320e953a0ccf1584cad60f363
pin "$DEPS/cxxopts"  https://github.com/jarro2783/cxxopts.git 44380e5a44706ab7347f400698c703eb2a196202
pin "$DEPS/sdl"      https://github.com/libsdl-org/SDL.git    8e37db5e797b6167f3a00d697d816a684bd259c7
pin "$DEPS/imgui"    https://github.com/ocornut/imgui.git     4806a1924ff6181180bf5e4b8b79ab4394118875
pin "$DEPS/zstd"     https://github.com/facebook/zstd.git     f8745da6ff1ad1e7bab384bd1f9d742439278e99

RMLUI=RmlUi-f00a0fee38391b2f927114e11bea18dc0a7dba1e
if [ ! -d "$DEPS/$RMLUI" ]; then
    echo ">> download RmlUi (headers only)"
    curl -fsSL "https://github.com/mikke89/RmlUi/archive/f00a0fee38391b2f927114e11bea18dc0a7dba1e.tar.gz" \
        | tar -xz -C "$DEPS"
fi

mkdir -p "$DEPS/webgpu-headers"
cp -r "$ROOT/third_party/webgpu-headers/webgpu" "$DEPS/webgpu-headers/"

echo
echo "Sources ready. Next: put the PS3 SDK in .ps3-sdk/ and build (README.md, 'Building')."
