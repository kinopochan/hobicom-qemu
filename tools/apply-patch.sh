#!/bin/sh
# apply-patch.sh -- QEMU 9.2.3 のソースツリーに、ほびこんの改変 (patch/files/) を被せる。
#
#   tools/apply-patch.sh <QEMU のソースツリー>
#
# patch/files/ の下は QEMU のツリーと同じ並びになっているので、そのまま上書きコピーする。
# 改変の正本は patch/files/ (QEMU 側のツリーで直接直したら、ここへ写し戻すこと)。
set -eu

[ $# -eq 1 ] || { echo "使い方: $0 <QEMU のソースツリー>" >&2; exit 2; }
DST=$1
SRC=$(cd "$(dirname "$0")/../patch/files" && pwd)

[ -f "$DST/VERSION" ] || { echo "$DST は QEMU のソースツリーではないようです" >&2; exit 2; }
case "$(cat "$DST/VERSION")" in
    9.2.3) ;;
    *) echo "注意: QEMU $(cat "$DST/VERSION") です (確かめてあるのは 9.2.3)" >&2 ;;
esac

cp -R "$SRC/." "$DST/"
echo "patch/files/ を $DST に被せました"
