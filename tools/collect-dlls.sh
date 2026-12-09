#!/bin/bash
# collect-dlls.sh -- MSYS2 でビルドした exe が使う DLL を、exe と同じ場所に集める。
#
#   tools/collect-dlls.sh <exe> <出力ディレクトリ>
#
# exe が import する DLL を再帰的にたどって $MINGW_PREFIX/bin (UCRT64 なら /ucrt64/bin) から集める。
# (固定リストだと libintl/libiconv/libpcre2/libffi のような推移的依存が漏れ、
#  逆に要らないものが混じる。)
# $MINGW_PREFIX/bin に無いもの (KERNEL32 等の Windows システム DLL) は自動的に除外される。
set -e

[ $# -eq 2 ] || { echo "使い方: $0 <exe> <出力ディレクトリ>" >&2; exit 2; }
EXE=$1
OUT=$2
BIN=${MINGW_PREFIX:?MSYS2 の UCRT64 / MINGW64 シェルで動かしてください}/bin

mkdir -p "$OUT"
cp "$EXE" "$OUT/"

queue=("$EXE")
seen=" "
add() {   # $1 = DLL 名。$BIN にあれば写してたどる列に積む
    local dep=$1
    [ -f "$BIN/$dep" ] || return 1
    case "$seen" in *" $dep "*) return 0 ;; esac
    seen="$seen$dep "
    cp "$BIN/$dep" "$OUT/" && echo "  $dep"
    queue+=("$BIN/$dep")
}
walk() {
    while [ ${#queue[@]} -gt 0 ]; do
        f="${queue[0]}"; queue=("${queue[@]:1}")
        for dep in $(objdump -p "$f" 2>/dev/null | sed -n 's/^\s*DLL Name: //p'); do
            add "$dep" || true
        done
    done
}
walk

# import には出ず、実行時に LoadLibrary で読まれる DLL (2026-12-09)。
# MSYS2 の SDL2 は sdl2-compat (中身は SDL3 を読む薄い層) に替わったので、SDL3.dll が要る。
# 入れ忘れると起動時に「failed loading SDL3 library」で止まる (ほびこん伺かから)。
if [ -f "$OUT/SDL2.dll" ] && grep -aq 'sdl2-compat' "$OUT/SDL2.dll"; then
    add SDL3.dll || { echo "注意: SDL2.dll が sdl2-compat なのに $BIN/SDL3.dll がありません" >&2; exit 1; }
    walk
fi

if ! ls "$OUT"/libslirp-0.dll >/dev/null 2>&1; then
    echo "注意: libslirp-0.dll が exe から import されていません (-netdev user が使えない)" >&2
    exit 1
fi
