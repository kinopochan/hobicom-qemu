#!/bin/bash
# hobicom QEMU ローカル Windows ビルドスクリプト (MSYS2 の UCRT64 シェルで実行)
#
#   bash build_local.sh [<QEMU 9.2.3 のソースツリー>]
#
# ソースツリーの既定は、このスクリプトと同じ場所の qemu-src/。用意のしかた:
#   git clone --depth=1 --branch v9.2.3 https://github.com/qemu/qemu.git qemu-src
#   (cd qemu-src && git submodule update --init --recursive)

set -e

HERE="$(cd "$(dirname "$0")" && pwd)"
QEMU_SRC="$(cd "${1:-$HERE/qemu-src}" && pwd)"

echo "=== パッチ適用 ==="
sh "$HERE/tools/apply-patch.sh" "$QEMU_SRC"

echo "=== ビルド ==="
mkdir -p "$QEMU_SRC/build-win"
cd "$QEMU_SRC/build-win"
../configure \
    --target-list=sh4eb-softmmu \
    --enable-sdl \
    --enable-slirp \
    --disable-docs \
    --disable-gtk \
    --disable-guest-agent
ninja qemu-system-sh4eb.exe

echo "=== DLL収集 ==="
bash "$HERE/tools/collect-dlls.sh" qemu-system-sh4eb.exe dist

echo "=== 完成! $QEMU_SRC/build-win/dist/ に出力されました ==="
ls dist/
