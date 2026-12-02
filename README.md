# hobicom-qemu

FPGA で作っている自作コンピューター **ほびこん (hobicom)** を、QEMU で動かすためのエミュレーター。
実機がなくても、ほびこん向けのプログラムを Linux や Windows で動かせる。

- CPU: SH-2 互換 (QEMU の sh4 ターゲットを SH-2 として使う)。`-smp` で 1〜32 個
- 画面: 320×240 (640×480 に 2 倍で出す。実機の VGA と同じ)
- 音: YM2413 互換 FM 音源 / SN76489 互換 PSG / PCM / DAC
- 入力: キーボードとマウス (CH9350 経由の USB HID) / ファミコン互換パッド 2 台 (USB ゲームパッド)
- そのほか: SD カード (SPI)、W5500 イーサネット、UART 2 本、DDR3 (既定 512MB)

ほびこん向けのプログラムの作り方は [hobicom-sdk](https://github.com/kinopochan/hobicom-sdk) を見てほしい。

## ビルド

QEMU 9.2.3 のソースに `patch/files/` を被せてビルドする。

### Linux (WSL2 も)

```sh
sudo apt install git python3 python3-pip meson ninja-build \
    libglib2.0-dev libsdl2-dev libpixman-1-dev libslirp-dev mtools

git clone --depth=1 --branch v9.2.3 https://github.com/qemu/qemu.git qemu-src
tools/apply-patch.sh qemu-src
cd qemu-src
mkdir build && cd build
../configure --target-list=sh4eb-softmmu --enable-sdl --enable-slirp \
    --disable-docs --disable-gtk
ninja qemu-system-sh4eb
```

### Windows

- **ビルド済みのもの:** [Releases](https://github.com/kinopochan/hobicom-qemu/releases) の
  `qemu-hobicom-win64-*.zip`。`qemu-system-sh4eb.exe` と DLL 一式、起動 ROM の `sdboot.bin`、
  起動の例の `hobicom.bat` が入っている。`sd.img` を同じフォルダに置いて `hobicom.bat` を動かす
- GitHub Actions の `Build Windows EXE` も、push のたびに同じものを artifact として作る
- 手元でビルドするときは MSYS2 の UCRT64 シェルで `bash build_local.sh qemu-src`。
  必要なパッケージは `.github/workflows/build-win.yml` の install の並びを参照

## 動かす

```sh
# SD カードのイメージを作る (HOBICOM.SYS = 起動するプログラム。mtools を使う)
tools/mksd.sh sd.img HOBICOM.SYS [ほかのファイルやディレクトリ ...]

# 起動
qemu-system-sh4eb -M hobicom -bios rom/sdboot.bin \
    -drive if=sd,format=raw,file=sd.img -display sdl \
    -audiodev sdl,id=snd -machine hobicom,audiodev=snd
```

起動 ROM (`rom/sdboot.bin`) が SD カードのルートの `HOBICOM.SYS` を読んで実行する。

よく使うオプション:

| オプション | 説明 |
|---|---|
| `-smp N` | CPU の数 (1〜32、既定 1)。CPU ごとにホストのスレッドで並列に動く |
| `-m SIZE` | DDR3 の容量 (16M〜512M の 2 のべき、既定 512M) |
| `-serial stdio` | UART1 を端末につなぐ (2 本目の `-serial` は UART2) |
| `-nic user,model=hobicom-w5500` | W5500 イーサネット (slirp)。tap / socket も使える |
| `-display none` | 画面なし |
| `-icount shift=5,sleep=on` | CPU の速さを実機に近づける |

もっと詳しいこと (メモリマップ、作りの説明など) は [`HOBICOM_QEMU.md`](HOBICOM_QEMU.md)。
古い Cyclone V 版のほびこん (`-M hobicom-zero`) の話も混ざっている。

## ライセンス

- `patch/files/` の改変とほびこん用のコード: GPL v2 (or later)、QEMU に合わせる (`LICENSE`)
- emu2413: MIT / emu76489: 0BSD / 美咲フォント / 起動 ROM (0BSD、FatFs を含む)

それぞれの出どころと全文の場所は [`NOTICE.md`](NOTICE.md)。
