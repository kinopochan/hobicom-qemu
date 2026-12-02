# ライセンスと第三者の成果物について

このリポジトリが含むものの出どころとライセンスの記録。

## QEMU への改変 (`patch/files/`)

- `patch/files/` は QEMU 9.2.3 のソースツリーに被せるファイルで、QEMU と一緒にビルドされる。
  QEMU に合わせて **GPL v2 (or later)**。全文は `LICENSE`
- QEMU のファイルを改変したもの (`hw/sd/sd.c`、`target/sh4/translate.c` など) は、
  元のファイルの著作権表示とライセンスのまま
- ほびこんのために足したファイル (`hw/sh4/hobicom.c`、`hw/sh4/hobicom_w5500.c` など) も GPL v2 (or later)。
  Copyright (C) 2026 Kinopo Kusabira (草片きのぽ)

## emu2413 (`patch/files/hw/sh4/emu2413.c` / `emu2413.h`)

- 元: **Mitsutaka Okazaki** 氏の emu2413 v1.5.9、<https://github.com/digital-sound-antiques/emu2413>
- ライセンス: MIT。全文は `LICENSES/emu2413-MIT.txt`

## emu76489 (`patch/files/hw/sh4/emu76489.c` / `emu76489.h`)

- 自前の実装。SN76489 のデータシートと公開されている仕様から書いたもの
- ライセンス: 0BSD (各ファイルの先頭)

## 美咲フォント (`patch/files/hw/sh4/hobicom_font.h`)

- 元: **門真なむ (Num Kadoma)** 氏の美咲フォント (2021-05-05 版)、<http://littlelimit.net/>
- ほびこん実機のテキスト用フォント ROM と同じデータを C の配列にしたもの
- ライセンス: 改変の有無・商用を問わず自由に利用・複製・再配布できる。無保証。全文は `LICENSES/misaki.txt`

## 起動 ROM (`rom/sdboot.bin`)

- ほびこん実機の起動 ROM (sdboot + IOCS)。ソースは **hobicom-sdk** の `firmware/`
  (<https://github.com/kinopochan/hobicom-sdk>)。ライセンスは 0BSD
- ChaN 氏の **FatFs** (<http://elm-chan.org/fsw/ff/>) を含む。FatFs License (1 条項 BSD 相当) で、
  バイナリで配るときの表示は不要だが、記録として全文を `LICENSES/FatFs.txt` に置く
