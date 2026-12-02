#!/bin/bash
# mksd.sh -- ほびこん (Artix-7) 用の SD カードイメージを作る。
#
# sdboot (ROM) はルートの HOBICOM.SYS を DDR3 0x20000000 に読んでジャンプする。
# その他の .SYS / データも入れておけば HOBICOM.SYS 自身がランチャなら選べる
# (docs/iocs.md の FS コールで読める)。
#
#   使い方:
#     (A) SD ルートを丸ごと:
#         tools/mksd.sh out.img SDROOT_DIR
#         SDROOT_DIR/ の中身をそのままイメージへ (サブディレクトリ構造を保持)。
#         SDROOT_DIR/HOBICOM.SYS が必須。
#         例: tools/mksd.sh sd.img /tmp/hbv/sdcard
#
#     (B) ブート .SYS + 追加ファイル/ディレクトリを個別指定:
#         tools/mksd.sh out.img BOOT.SYS [extra ...]
#         BOOT.SYS         ルートに HOBICOM.SYS として置かれる。
#         extra (ファイル)   大文字 8.3 名でルートに置かれる。
#         extra (ディレクトリ) その名前のサブディレクトリとしてツリーごと投入。
#         例: tools/mksd.sh sd.img firmware/HOBICOM.SYS firmware/*.SYS
#             tools/mksd.sh sd.img boot.sys assets/GAME
#
#   ファイル/ディレクトリ名はすべて大文字化される (FatFs 8.3 前提)。
#
# 依存: mtools (mformat / mcopy)。FatFs 側は 512B セクタ・FAT16/32 自動。
set -euo pipefail

IMG=${1:?usage: mksd.sh out.img (SDROOT_DIR | BOOT.SYS [extra ...])}
SRC=${2:?usage: mksd.sh out.img (SDROOT_DIR | BOOT.SYS [extra ...])}
shift 2
SIZE_MB=${MKSD_SIZE_MB:-64}   # 64MB → FAT16 / SDSC (doremi 参考実装と同じ土俵)

command -v mformat >/dev/null || { echo "mtools がありません (apt install mtools)"; exit 1; }

rm -f "$IMG"
dd if=/dev/zero of="$IMG" bs=1M count="$SIZE_MB" status=none

# スーパフロッピ (MBR なし)、FAT16。FatFs は sector 0 を VBR として扱える。
# -F (FAT32 強制) は付けない: 小容量で FAT32 にするとクラスタ数が
# 65525 未満になり FatFs が「FAT32 BPB なのに FAT16 相当」と見て
# FR_NO_FILESYSTEM を返す。
# クラスタ数を FAT16 上限 (65525) 未満に保つため、クラスタサイズを明示する。
# mtools 既定は容量に対して小さめ (64MB で 1KB→65536、128MB で 2KB→65536) を
# 選ぶので上限を超える。FatFs は n_clst>=65525 を FAT32 と判定し、FAT16 BPB と
# 食い違って FR_NO_FILESYSTEM を返す (= ブート ROM の "MOUNT NG")。
#   64MB→2KB(32768) / 128MB→4KB(32768) / 256MB→8KB(32768) / 512MB→16KB / 1GB→32KB
CLUSTER_OPT=(-c 4)                                        # 2KB (既定 64-127MB)
if   [ "$SIZE_MB" -ge 1024 ]; then CLUSTER_OPT=(-c 64)    # 32KB
elif [ "$SIZE_MB" -ge 512  ]; then CLUSTER_OPT=(-c 32)    # 16KB
elif [ "$SIZE_MB" -ge 256  ]; then CLUSTER_OPT=(-c 16)    # 8KB
elif [ "$SIZE_MB" -ge 128  ]; then CLUSTER_OPT=(-c 8)     # 4KB
fi
mformat -i "$IMG" "${CLUSTER_OPT[@]}" -v HOBICOM ::

# ディレクトリを大文字化ステージング経由でイメージへ。
# $1=コピー元ディレクトリ  $2="root" ならその中身をルートへ / "sub" なら
# ディレクトリごとサブディレクトリとして投入。
copy_dir() {
    local src=$1 how=$2 stage p d b up
    stage=$(mktemp -d)
    if [ "$how" = root ]; then
        cp -a "$src"/. "$stage"/
    else
        mkdir "$stage/$(basename "$src" | tr 'a-z' 'A-Z')"
        cp -a "$src"/. "$stage/$(basename "$src" | tr 'a-z' 'A-Z')"/
    fi
    # 深い方から順に各パス要素を大文字化 (-depth でパスがずれない)
    local paths=()
    mapfile -d '' paths < <(find "$stage" -mindepth 1 -depth -print0)
    for p in "${paths[@]}"; do
        d=$(dirname "$p"); b=$(basename "$p")
        up=$(printf '%s' "$b" | tr 'a-z' 'A-Z')
        if [ "$b" != "$up" ]; then mv -- "$p" "$d/$up"; fi
    done
    if [ -n "$(ls -A "$stage")" ]; then
        mcopy -s -Q -i "$IMG" "$stage"/* ::
    fi
    rm -rf "$stage"
}

if [ -d "$SRC" ]; then
    # --- モード A: SD ルート丸ごと ---
    [ -f "$SRC/HOBICOM.SYS" ] || { echo "SDROOT に HOBICOM.SYS が無い: $SRC"; exit 1; }
    [ $# -eq 0 ] || { echo "SDROOT_DIR 指定時は追加引数を取らない"; exit 1; }
    copy_dir "$SRC" root
    echo "  SDROOT <- $SRC/"
else
    # --- モード B: ブート .SYS + 追加 ---
    [ -f "$SRC" ] || { echo "BOOT ファイルが無い: $SRC"; exit 1; }
    mcopy -i "$IMG" -o "$SRC" ::HOBICOM.SYS
    echo "  HOBICOM.SYS <- $SRC"
    for f in "$@"; do
        if [ -d "$f" ]; then
            copy_dir "$f" sub
            echo "  $(basename "$f" | tr 'a-z' 'A-Z')/ <- $f/"
        elif [ -f "$f" ]; then
            b=$(basename "$f" | tr 'a-z' 'A-Z')
            [ "$b" = "HOBICOM.SYS" ] && continue   # ブートと二重登録しない
            mcopy -i "$IMG" -o "$f" "::$b"
            echo "  $b <- $f"
        else
            echo "  skip (無い): $f"
        fi
    done
fi

echo "done: $IMG (${SIZE_MB}MB, FAT)"
mdir -i "$IMG" -b -/ :: | sed 's|^|  |'
echo
echo "起動例:"
echo "  qemu-system-sh4eb -M hobicom -bios rom/sdboot.bin \\"
echo "    -drive if=sd,format=raw,file=$IMG -serial stdio -display sdl"
