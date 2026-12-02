# hobicom QEMU エミュレーター 解説書

QMTech Cyclone V FPGA上に実装したオリジナルコンピューター **ほびこん (hobicom)** の  
QEMUエミュレーターについて、実装内容・解決した問題・使い方をまとめたドキュメントです。

---

## 概要

ほびこんは「こんな機械があったら楽しいだろうな」から生まれたオリジナルの自作コンピューターです。  
このエミュレーターにより、FPGA実機なしでWindowsやLinux上で動作を体験できます。

### スペック（実機・エミュ共通）

| 項目 | 内容 |
|------|------|
| CPU | Aquarius SH-2互換 (40MHz) |
| RAM | 内部RAM 32KB / SDRAM 32MB |
| 表示 | 128×160 RGB565 LCD (5レイヤーコンポジター) |
| FM音源 | YM2413互換 (VM2413) |
| PCM | SDRAMからのPCM再生 (8kHz/16kHz, 8bit/16bit) |
| DAC | CPU直接書き込みDAC |
| 入力 | PS/2キーボード + ファミコン互換コントローラー (USBゲームパッド) |
| 外部記憶 | I2C EEPROM 24AA512 (64KB) |
| PS/2キーボード | Set2スキャンコード、割込みベクタ 0x43 (level=5) |

---

## 動作環境・ビルド

### Linux (WSL2含む) でのビルド

```bash
# 必要パッケージ (Ubuntu/Debian)
sudo apt install git python3 python3-pip meson ninja-build \
    libglib2.0-dev libsdl2-dev libpixman-1-dev

git clone --depth=1 --branch v9.2.3 https://github.com/qemu/qemu.git qemu-src
tools/apply-patch.sh qemu-src
cd qemu-src
mkdir build && cd build
../configure --target-list=sh4eb-softmmu --enable-sdl \
    --disable-docs --disable-gtk
ninja qemu-system-sh4eb
```

### Windows EXE (GitHub Actions CI)

このリポジトリの Actions 画面から  
`Build Windows EXE` ワークフローのartifactとして `qemu-hobicom-win64.zip` が生成されます。  
中身: `qemu-system-sh4eb.exe` + 必要DLL一式。

---

## 起動方法

### 基本コマンド

```bash
# Artix-7 版 (本流)。SD カードのルートの HOBICOM.SYS を起動 ROM (sdboot) が DDR3 に読んで動かす
qemu-system-sh4eb -M hobicom \
    -bios sdboot.bin \
    -drive if=sd,format=raw,file=sd.img \
    -serial stdio -display sdl

# 旧 Cyclone V 版 (zero)
qemu-system-sh4eb -M hobicom-zero \
    -bios firmware.bin \
    -drive file=fallback.bin,if=none,format=raw \
    -drive if=none,index=1,file=cart.bin,format=raw \
    -display sdl
```

SD イメージは `tools/mksd.sh sd.img HOBICOM.SYS [ほかのファイル ...]` で作る (使い方はスクリプトの冒頭)。

### オプション一覧 (Artix-7 版、`-M hobicom`)

| オプション | 説明 |
|-----------|------|
| `-M hobicom` | Artix-7 版のほびこん (`-M hobicom-zero` は旧 Cyclone V 版) |
| `-bios sdboot.bin` | 起動 ROM (必須)。このリポジトリの `rom/sdboot.bin`。ソースは hobicom-sdk の `firmware/` |
| `-drive if=sd,format=raw,file=sd.img` | SD カード (SPI0)。ルートの `HOBICOM.SYS` を DDR3 `0x20000000` に読んで起動 |
| `-serial stdio` | 1 本目: UART1 (`0x020000A0`)。CH9350 の生バイトと同じ口 |
| `-serial X -serial Y` | 2 本目: UART2 (`0x020000B0`、BASIC のシリアルプリンタ) |
| `-nic user,model=hobicom-w5500` | W5500 イーサネット (SPI1、割り込みはベクタ 0x44)。`user` (slirp) のほか tap / socket も使える |
| `-display sdl` | SDL画面表示 (640×480。320×240 を 2×2 で出す。実機の VGA と同じ) |
| `-display none` | 画面なし (自動試験など) |
| `-audiodev sdl,id=snd -machine hobicom,audiodev=snd` | SDL音声出力 |
| `-audiodev pa,id=snd -machine hobicom,audiodev=snd` | PulseAudio音声出力 |
| `-audiodev wav,id=snd,path=out.wav -machine hobicom,audiodev=snd` | WAV録音 |
| `-icount shift=5,sleep=on` | CPU速度を実機に近づける (後述) |
| `-smp N` | Artix-7 版の CPU の数 (1〜32、既定 1。kintex 実機は 8、RTL は 16 まで)。CPU ごとにホストのスレッドで並列に動く (MTTCG)。PORT.md「SMP 対応」 |
| `-accel tcg,thread=single` | CPU を 1 本のスレッドで順に回す (再現性を取りたいとき。`-icount` 指定時も自動でこうなる) |
| `-m SIZE` | Artix-7 版の DDR3 の実容量 (2 のべき 16M〜512M、既定 512M。kintex 実機は 256M) |

### CPU速度を実機に近づける (-icount)

デフォルトではQEMUはホストCPUの速度で実行される（実機より圧倒的に速い）。  
delay loopなど時間に依存する処理が実機と異なる動作になる。

```bash
qemu-system-sh4eb -M hobicom ... -icount shift=5,sleep=on
```

| shift値 | 仮想速度 | 実機40MHzとの比較 |
|---------|---------|-----------------|
| shift=4 | 16命令/μs = 16 MIPS | やや遅め |
| shift=5 | 32命令/μs = 32 MIPS | ほぼ近い（推奨） |
| shift=6 | 64命令/μs = 64 MIPS | やや速め |

`sleep=on` により仮想時間≈実時間に保たれるため、vblankタイマー(Artix-7 は 16.8ms = 59.5Hz、zero は 40ms)も実時間で正しく動作する。  
ゲームとして快適に使うなら外してもよい（ホスト速度で動く）。

### ドライブ割り当て (zero)

```
index=0  →  フォールバック用Cart ROM (0x0E000000)
            ファームウェアがI2C EEPROMを読めなかった場合に実行される
index=1  →  I2C EEPROM (24AA512) のイメージ
            ファームウェアが起動時にI2Cで読み込んで内部RAMにコピーして実行
```

### 起動フロー (zero)

```
Boot ROM (firmware.bin)
    ↓
i2c_init() でGPIO初期化
    ↓
I2C EEPROM (index=1) の先頭4バイトを読んでサイズ取得
    ↓ 成功 & サイズ ≤ 4KB         ↓ 失敗 or サイズ異常
EEPROMから内部RAMにコピー    Cart ROM (index=0) から内部RAMにコピー
    ↓                              ↓
         0x01000004 にジャンプして実行
```

### カートバイナリフォーマット (zero)

```
offset 0x00: uint32_t big-endian  コピーサイズ (バイト数, ヘッダー含む, ≤4096)
offset 0x04: _start               コード先頭 (0x01000004 にジャンプして実行)
```

---

## メモリマップ

| アドレス | サイズ | 内容 |
|---------|--------|------|
| 0x00000000 | 16KB | Boot ROM (firmware.bin) |
| 0x01000000 | 32KB | 内部RAM (カート実行・スタック・VBRテーブル) |
| 0x01007000 | - | VBRテーブル推奨位置 |
| 0x01008000 | - | 初期スタックポインタ |
| 0x0C000000 | 32MB | SDRAM |
| 0x0E000000 | 64KB | フォールバック Cart ROM |
| 0x10000000 | 4B | PS/2キーボード (read-only, [9]=ext [8]=up [7:0]=Set2スキャンコード) |
| 0x11000000 | 4B | FCコントローラー (read-only, 8bit, active-low, USBゲームパッドで操作) |
| 0x12000000 | 4B | 1msタイマー (read-only, 32-bit up-counter) |
| 0x13000000 | 4B | vblank状態 (read-only, bit0=vblank中) |
| 0x14000000 | 4B | GPIO_DIR (bit=1:出力, bit=0:入力Hi-Z) |
| 0x14000004 | 4B | GPIO_OUT (出力値) |
| 0x14000008 | 4B | GPIO_IN (読み取り値) |
| 0x20000000 | 4B | CPU DAC (16bit, 0x8000=無音, オフセットバイナリ) |
| 0x21000000 | 4B | PCM_CTRL |
| 0x21000004 | 4B | PCM_START (SDRAMワードアドレス) |
| 0x21000008 | 4B | PCM_END (SDRAMワードアドレス, exclusive) |
| 0x30000000 | 4B | VM2413 書き込み ({reg_addr[7:0], reg_data[7:0]}) |
| 0x40000000 | 20KB | VRAM Img0 (128×160, 8bpp) |
| 0x41000000 | 20KB | VRAM Img1 |
| 0x42000000 | 20KB | VRAM Img2 |
| 0x43000000 | 20KB | VRAM Img3 |
| 0x44000000 | - | VRAM Img0+1 16bitエイリアス |
| 0x45000000 | - | VRAM Img2+3 16bitエイリアス |
| 0x50000000 | - | TRAM Img0 (テキストRAM) |
| 0x51-53000000 | - | TRAM Img1-3 |
| 0x60000000 | - | VCR (ビデオコントロールレジスタ) |
| 0x60000000 | 4B | VCR 0x00: [1:0]=img_cfg, [3:2]=plane_mode |
| 0x60000080 | 4B | scroll_xy_img0: [7:0]=X, [15:8]=Y |
| 0x60000084 | 4B | scroll_xy_img1 |
| 0x60000088 | 4B | scroll_xy_img2 |
| 0x6000008C | 4B | scroll_xy_img3 |
| 0x61000000 | 1KB | Img0 パレット (256×4B, RGB565 in upper 16bit) |
| 0x62-64000000 | 1KB | Img1-3 パレット |

### PCM_CTRL ビット定義

| bit | 内容 |
|-----|------|
| 0 | play (1=再生開始) |
| 1 | loop (1=ループ) |
| 2 | rate (0=8kHz, 1=16kHz) |
| 3 | bit16 (0=8bit, 1=16bit) |
| 4 | playing (read-only, 再生中=1) |

### 割り込み

| 種類 | ベクタ | レベル | 周期 |
|------|--------|--------|------|
| vblank | 0x40 | 15 | 40ms (SPI転送14ms + vblank26ms) |
| 1msタイマー | 0x41 | 8 | 1ms |
| PS/2キーボード | 0x43 | 5 | make/break時 |

### GPIO ピン割り当て

| bit | 用途 |
|-----|------|
| 0 | SCL (I2C クロック) |
| 1 | SDA (I2C データ, 双方向) |
| 31 | LED |

---

## 実装上の工夫と解決した問題

### 1. SH-2物理アドレス変換

**問題:** QEMU SH-4はMMU無効時に `address & 0x1FFFFFFF` でマスクする。  
SH-2は32bitアドレスをそのまま使うため、0x40000000以降のVRAMが全て0番地にエイリアスされた。

**解決:** `target/sh4/helper.c` の `get_physical_address()` を修正。  
SH-2モード時は `*physical = address` でフルアドレスを使用。

---

### 2. SH-2特権命令の扱い

**問題:** SH-2にはMD(supervisor/user)ビットがなく、SH-4の `CHECK_PRIVILEGED` が  
`LDC VBR` などを弾いてしまい、VBR設定が silently NOP になって割り込みが届かなかった。

**解決:** `target/sh4/translate.c` で `CHECK_PRIVILEGED` をSH-2モード時にスキップ。

---

### 3. 割り込み優先度エンコーダ

**問題:** 1msタイマー(level=8)がvblank(level=15)の `sh2_ilevel` を上書きしていた。  
1ms中に40回発生するタイマー割り込みが毎回level=8で上書き→vblankが届かなかった。

**解決:** `level >= current sh2_ilevel` の場合のみ更新。  
割り込みdispatch後に `env->sh2_ilevel = 0` でリセット。

---

### 4. VRAM MMIOからRAMへの変更

**問題:** VRAMをMMIO実装したため、1バイト書き込みごとにコールバックが呼ばれて  
`vram_clear(20480B)` が極端に遅かった。

**解決:** `memory_region_init_ram()` に変更し、  
`memory_region_get_ram_ptr()` で実ポインタを直接取得してコンポジットに使用。

---

### 5. QEMU 9.x のオーディオAPIと named audiodev

**問題:** `qemu-system-sh4eb: no default audio driver available`  
QEMU 9.xでは `-audiodev` で作成したデバイスは「名前付き」で、デフォルトにならない。

**解決:** machine propertyに `audiodev` 文字列を追加し、  
`audio_state_by_name()` で名前引きして使用。  
起動時に `-audiodev sdl,id=snd -machine hobicom,audiodev=snd` と指定する。

---

### 6. vblankタイミング

実機のSPI転送時間・vblank期間を定数化:

```c
#define SPI_TRANSFER_NS   14000000LL   // SPI転送: 14ms
#define VBLANK_PERIOD_NS  40000000LL   // 総周期:   40ms (25fps)
#define VBLANK_ACTIVE_NS  (VBLANK_PERIOD_NS - SPI_TRANSFER_NS)  // vblank: 26ms
```

vblankタイマー発火→26ms後にvblank終了タイマー発火→14ms後に次のvblank、という構造。

---

### 7. I2C EEPROM (24AA512) エミュレーション

**GPIO実装:** ファームウェアはGPIOを3レジスタのオープンドレイン方式で使用。

```
0x14000000  GPIO_DIR: bit=1→出力(drive low), bit=0→入力(Hi-Z/プルアップ)
0x14000004  GPIO_OUT: 出力値
0x14000008  GPIO_IN:  読み取り値 (入力=1, 出力=OUTの値)
```

**実装:** QEMU内蔵の `bitbang_i2c` + `eeprom_at24c` を組み合わせ。  
GPIO DIR/OUTへの書き込みのたびに実効SCL/SDA値を計算してbitbang_i2cに渡す。

**ハマった点:** `bitbang_i2c_init()` が `current_addr` を初期化しないため、  
ゼロ初期化のままだと最初のI2Cトランザクションが必ずNACKになる。  
→ 初期化直後に `s->i2c_if.current_addr = -1;` を明示的に設定。

---

### 8. Windows EXE ビルド (GitHub Actions)

MSYS2 (当時は MinGW64、2026-12 から UCRT64) でのビルド時に発生した問題と対処:

| 問題 | 対処 |
|------|------|
| `mkvenv.py` の `file://` URIバグ | Windowsパス用にプレフィックス除去 |
| `diffutils` が見つからない | `pacman` インストールリストに追加 |
| `qemu-system-sh4eb` targetが見つからない | `ninja qemu-system-sh4eb.exe` を明示 |
| VSS `ConvertStringToBSTR` 再定義 | `--disable-guest-agent` を追加 |
| `qemu_ftruncate64` undefined reference | `ninja qemu-system-sh4eb.exe` でテスト除外 |
| シンボリックリンク権限エラー (WinError 1314) | Windowsの開発者モードを有効化 |

### ローカルWindowsビルド (MSYS2)

1. MSYS2 をインストールし、UCRT64 のシェルを開く
2. 必要パッケージをインストール (build-win.yml の install リスト参照)
3. QEMU 9.2.3 をクローン: `git clone --depth=1 --branch v9.2.3 https://github.com/qemu/qemu.git qemu-src`
4. `bash build_local.sh qemu-src` を実行

**注意:** Windowsの「開発者モード」が必要 (設定 → プライバシーとセキュリティ → 開発者向け)。

---

### 9. PS/2キーボード実装

**仕様:** 0x10000000 (read-only, 読み出しでクリア)

```
bit[9]: extended (0xE0プレフィックス付きキー)
bit[8]: up (1=break/キー離し, 0=make/キー押し)
bit[7:0]: Set2スキャンコード
```

割り込み: ベクタ=0x43、レベル=5。make/break 両方で発生。  
`ps2_reg == 0` が「データなし」の意味として使える（スキャンコード0x00はPS/2 Set2で未定義）。

**ハマった点:** `qemu_input_map_qcode_to_atset2[]` は `ui/input.h` (console.h経由) で既に宣言済み。  
重複 extern を追加すると `-Werror=redundant-decls` でビルドエラーになる。

---

### 10. FCコントローラー → USBゲームパッド移行

キーボードとの競合を避けるため、FCコントローラー入力をUSBゲームパッドポーリングに移行。

**SDL GameController API:** SDLデータベース登録済みコントローラーの場合。  
**Joystick API フォールバック:** 未登録コントローラー (セガサターンUSBパッドなど) 向け。
- 十字キー: ハットスイッチ0
- ボタン0 → FC A、ボタン1 → FC B
- 最後のボタン → FC START、その前 → FC SELECT

**2 台まで (Artix-7 版、2026-11-28):** 1 台目が PAD0 (`0x02000000`)、2 台目が PAD1 (`0x02000004`)。
つないだ順に空いているほうへ入り、片方を抜いても残ったほうは番号が変わらない (抜いたあとに差したものは空いたほうへ)。
zero 版は 1 台目だけ (`0x02000004`)。

**診断ログ (stderr):** 接続時に `pad0` / `pad1` とコントローラー名・ボタン数を表示。  
ボタン押下/解放のたびにボタン番号を出力するので未知のコントローラーのマッピング確認に使える。

**動作確認済み:** セガサターン公認USBパッド (十字キー・A・B・START)

**WSL版の注意:** WSL2はUSBデバイスに直接アクセスできないため、ゲームパッドはWindows EXE版でのみ動作する。

---

### 11. VCR plane_mode / スクロールレジスタ

**VCR 0x00 ビット割り当て変更:**

| ビット | 名前 | 内容 |
|--------|------|------|
| `[1:0]` | img_cfg | 16bitペアモード (変更なし) |
| `[3:2]` | plane_mode | **新規**: プレーン結合モード |

**plane_mode:**

| 値 | モード | 論理画面 |
|----|--------|---------|
| 0 | 独立 (デフォルト) | 各プレーン128×160 |
| 1 | 2枚横結合 | Img0+1→256×160、Img2+3→256×160 |
| 2 | 4枚縦横結合 | 全4プレーン→256×256 (Yラップ256) |

**スクロールレジスタ (VCR 0x80-0x8C):**

| オフセット | 内容 |
|-----------|------|
| 0x80 | scroll_xy_img0: [7:0]=X, [15:8]=Y |
| 0x84 | scroll_xy_img1 |
| 0x88 | scroll_xy_img2 |
| 0x8C | scroll_xy_img3 |

通常モード (plane_mode=0): X 7bit (0-127でラップ)  
結合モード (plane_mode=1/2): X 8bit (0-255でラップ)

---

## ファイル構成

```
hobicom_qemu/
├── patch/
│   └── files/
│       ├── hw/sh4/
│       │   ├── hobicom.c        ← メインエミュレーター実装
│       │   ├── hobicom_font.h   ← misaki gothic フォントデータ
│       │   ├── emu2413.c/h      ← YM2413エミュレーター (MIT)
│       │   ├── Kconfig          ← ビルド設定
│       │   └── meson.build      ← ビルドルール
│       ├── target/sh4/
│       │   ├── cpu.h            ← SH-2モードフラグ追加
│       │   ├── helper.c         ← 物理アドレス変換・割り込みディスパッチ修正
│       │   └── translate.c      ← CHECK_PRIVILEGED・未定義命令修正
│       └── python/scripts/
│           └── mkvenv.py        ← Windows file://URIバグ修正
├── .github/workflows/
│   └── build-win.yml            ← Windows EXE ビルドCI
└── HOBICOM_QEMU.md              ← このファイル
```

---

## ライセンス

- QEMU本体: GPL v2
- emu2413 (YM2413エミュレーター): MIT License (Mitsutaka Okazaki)
- emu76489 (SN76489エミュレーター): 0BSD
- hobicom固有コード: GPL v2 (QEMUに準拠)

詳しくは `NOTICE.md`。
