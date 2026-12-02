#!/bin/bash
# hobicom QEMU ローカル Windows ビルドスクリプト (MSYS2 MinGW64 で実行)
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
mkdir -p dist
cp qemu-system-sh4eb.exe dist/

# exe が import する DLL を再帰的にたどって /mingw64/bin から集める。
# (固定リストだと libintl/libiconv/libpcre2/libffi のような推移的依存が漏れ、
#  逆に libgcc_s_seh 等の不要物が混じる。)
# /mingw64/bin に無いもの (KERNEL32 等の Windows システム DLL) は自動的に除外される。
collect_dlls() {
    local queue=("$1") seen=" " f dep
    while [ ${#queue[@]} -gt 0 ]; do
        f="${queue[0]}"; queue=("${queue[@]:1}")
        for dep in $(objdump -p "$f" 2>/dev/null | sed -n 's/^\s*DLL Name: //p'); do
            [ -f "/mingw64/bin/$dep" ] || continue
            case "$seen" in *" $dep "*) continue ;; esac
            seen="$seen$dep "
            cp "/mingw64/bin/$dep" dist/ && echo "  $dep"
            queue+=("/mingw64/bin/$dep")
        done
    done
}
collect_dlls dist/qemu-system-sh4eb.exe

if ! ls dist/libslirp-0.dll >/dev/null 2>&1; then
    echo "  注意: libslirp-0.dll は exe から import されていません (-netdev user が使えない可能性)"
fi

echo "=== 完成! $QEMU_SRC/build-win/dist/ に出力されました ==="
ls dist/
