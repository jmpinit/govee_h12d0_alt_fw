#!/bin/sh
# Fetch the third-party sources the lamp firmware builds from, pinned by
# hash, into .deps/ (docs/lamp-firmware.md). Both hashes were checked against
# the publishers' own listings (lua.org/ftp, monocypher.org/download).
set -eu

repo_root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
deps="$repo_root/.deps"
mkdir -p "$deps"

fetch() {
    name=$1 url=$2 algo=$3 hash=$4
    if [ -d "$deps/$name" ]; then
        return
    fi
    tmp=$(mktemp -d)
    trap 'rm -rf "$tmp"' EXIT
    curl -sSfL -o "$tmp/src.tar.gz" "$url"
    actual=$(shasum -a "$algo" "$tmp/src.tar.gz" | cut -d' ' -f1)
    if [ "$actual" != "$hash" ]; then
        echo "hash mismatch for $url: $actual" >&2
        exit 1
    fi
    mkdir "$tmp/x"
    tar -xzf "$tmp/src.tar.gz" -C "$tmp/x"
    mv "$tmp/x/$name" "$deps/$name"
    rm -rf "$tmp"
    trap - EXIT
    echo "fetched $name"
}

fetch lua-5.4.7 https://www.lua.org/ftp/lua-5.4.7.tar.gz 256 \
    9fbf5e28ef86c69858f6d3d34eccc32e911c1a28b4120ff3e84aaa70cfbf1e30
fetch monocypher-4.0.2 https://monocypher.org/download/monocypher-4.0.2.tar.gz 512 \
    bf275d4c53ff94af6cdc723a4e002e9f080f4d1436c86c76bb37870b34807f1d7b32331d8ff8a1aeb369e946f3769021e03e63efac25b82efc5abf54dc084714

# The lamp's Lua: 64-bit integers (millisecond timestamps) and 32-bit floats
# (the Cortex-M33's FPU is single precision). luaconf.h selects the types
# unconditionally and lua.h includes it with quotes, so patch a copy.
if [ ! -d "$deps/lua-lamp" ]; then
    mkdir "$deps/lua-lamp"
    cp "$deps/lua-5.4.7/src/"*.c "$deps/lua-5.4.7/src/"*.h "$deps/lua-lamp/"
    sed -e 's/^#define LUA_INT_TYPE	LUA_INT_DEFAULT$/#define LUA_INT_TYPE	LUA_INT_LONGLONG/' \
        -e 's/^#define LUA_FLOAT_TYPE	LUA_FLOAT_DEFAULT$/#define LUA_FLOAT_TYPE	LUA_FLOAT_FLOAT/' \
        "$deps/lua-5.4.7/src/luaconf.h" > "$deps/lua-lamp/luaconf.h"
    if ! grep -q 'LUA_INT_TYPE	LUA_INT_LONGLONG' "$deps/lua-lamp/luaconf.h" ||
       ! grep -q 'LUA_FLOAT_TYPE	LUA_FLOAT_FLOAT' "$deps/lua-lamp/luaconf.h"; then
        echo "luaconf.h patch failed" >&2
        rm -rf "$deps/lua-lamp"
        exit 1
    fi
    echo "prepared lua-lamp"
fi
