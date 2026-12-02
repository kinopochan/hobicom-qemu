# rom/

`sdboot.bin` … ほびこん (Artix-7 版) の起動 ROM (16KB の窓に入る sdboot + IOCS)。
`-bios rom/sdboot.bin` で渡す。

- ソース: hobicom-sdk の `firmware/` (<https://github.com/kinopochan/hobicom-sdk>)
- ライセンス: 0BSD (中の FatFs は ChaN 氏の FatFs License、`../LICENSES/FatFs.txt`)

ROM は SD カードのルートの `HOBICOM.SYS` を DDR3 の `0x20000000` に読んで実行する。
プログラムからは `trapa #32` で IOCS を呼べる (機能の一覧は hobicom-sdk の `iocs.h`)。
