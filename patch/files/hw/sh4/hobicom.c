/*
 * hobicom -- SH-2互換オリジナルコンピューター QEMUエミュレーター
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (C) 2026 Kinopo Kusabira (草片きのぽ)
 *
 * CPU:   Aquarius SH-2互換 (QEMU sh4ターゲットをSH-2モードで使用)
 * 表示:  128×160 RGB565 LCD (5レイヤーコンポジター、×4スケール)
 * 音声:  YM2413互換FM音源 (emu2413)、SN76489互換PSG (emu76489)、PCMプレイヤー、DAC直接
 * 入力:  PS/2キーボード (0x02000000) + FCコントローラー (USBゲームパッドポーリング)
 *
 * 起動:  qemu-system-sh4 -M hobicom -bios firmware.bin \
 *              -drive if=none,index=0,file=fallback.bin,format=raw
 *
 * Artix-7 版 (-M hobicom) の CPU の数とメモリ (2026-11、hobicom-artix docs/multi-cpu-plan.md):
 *   -smp N  … CPU の数 (1〜32、既定 1)。artix 実機は 1、kintex 実機は 8 (RTL の NCPU は 1〜16)
 *   -m SIZE … DDR3 の実容量 (2 のべき、16M〜512M、既定 512M)。kintex 実機は 256M。
 *             CPU 情報エリア +0x10 MEM_SIZE で見え、DDR3 窓 (512MB) は実容量で折り返す
 *   CPU ごとに別の実体: CPU 専用 RAM 64KB (0x01xx_xxxx、64KB で折り返す) / FPU / CORDIC /
 *   DMA (0x0B00_0300) / CPUID / vblank ラッチ (+0xE4)。全 CPU で 1 つ: 共有 RAM 64KB
 *   (0x0203_0000) / 起動メールボックス (0x0202_0000)。CPU1 以降は割り込み無し、ほかの I/O・
 *   画面・音は見えない (読むと 0)。BG (タイル) と漢字 ROM は 2026-11-01〜02 に外れた。
 *
 * メモリマップ (全ペリフェラルを 0x0??????? に統一):
 *   0x00000000  Boot ROM 4KB
 *   0x01000000  内部RAM 32KB (Artix-7 は CPU 専用 4KB) (フォールバックバイナリ初期値、実行時書き込み可)
 *   0x02000000  PS/2キーボード (read-only, [9]=ext [8]=up [7:0]=Set2スキャンコード)
 *   0x02000004  FCコントローラー (read-only, 8bit, active-HIGH: 1=押し)
 *   0x02000008  1msタイマー (read-only, 32-bit up-counter, 起動からの経過 ms)
 *   0x0200000C  1μsタイマー (read-only, 32-bit up-counter, 起動からの経過 μs, wrap ~71分)
 *   0x02000010  GPIO_DIR (I2C×2バス: [0:2]=ext SCL/SDA/SPD, [3:5]=int SCL/SDA/SPD)
 *   0x02000014  GPIO_OUT
 *   0x02000018  GPIO_IN
 *   0x0200001C  vblank状態 (read-only, bit0=vblank中)
 *   0x02000020-0x0200002F  SPI0 ch (SDカード)  +0=DATA +4=CS +8=STATUS +C=CTRL
 *   0x02000030-0x0200003F  SPI1 ch (W5500 予定) 同形
 *   0x02000040-0x0200004F  SPI2 ch (予備)       同形
 *   0x02000050-0x0200005F  SPI3 ch (予備)       同形
 *               DATA  : W=送信バイト[31:24] (即転送), R=受信バイト[31:24]
 *               CS    : bit0 1=assert(Low) / 0=deassert(High)
 *               STATUS: bit0=busy (QEMU は常時 0)
 *               CTRL  : [15:8]=CLKDIV, [1:0]=MODE[CPOL,CPHA] (リセット時=0)
 *                       SCK = clk_cpu / (2*(CLKDIV+1))
 *                       QEMU では値保存のみ (SCK/MODE 実効化はしない)
 *   0x02000060  FPU wrapper v2 (32B / 6 reg)
 *               +0x00 OPA / +0x04 OPB / +0x08 OPC / +0x0C CTL
 *               +0x10 RESULT / +0x14 STATUS  (+0x18-0x1F reserved)
 *               CTL[3:0]=op (0..15), CTL[6:4]=rmode/sub-op, CTL[8]=unsigned
 *               op: 0 fadd / 1 fsub / 2 fmul / 3 fdiv / 4 fsqrt
 *                   5..8 fma family / 9 fsgnj / 10 fcmp / 11 fmax
 *                   12 fclass / 13 fcvt_i2f / 14 fcvt_f2i
 *   0x02000080  CORDIC (+0 X, +4 Y, +8 Z, +C CTRL)
 *               X,Y: Q2.30 signed / Z: brads (2^32 = 2π)
 *               CTRL bit0=mode (0=rotate/sin-cos, 1=vector/atan2)
 *   0x02000090  RNG_RAW  (R: ジッタ生エントロピーのスナップショット, シード用途)
 *   0x02000094  RNG_LFSR (RW; R=32-step進めた新状態, W=シード, 0→1昇格)
 *               実機と QEMU で同じシードから同じ列が出る契約 (procedural/replay 用)
 *               Galois LFSR x^32+x^22+x^2+x+1, taps 0x80200003, reset=0xACE1_ACE1
 *   0x020000A0  UART DATA   (W: TX byte[7:0], R: RX byte; empty=0xFF)
 *   0x020000A4  UART STATUS [0]=tx_ready, [1]=rx_avail
 *   0x020000A8  UART BAUD   (divider, QEMUでは値保存のみ)
 *   0x020000C0  KBD (Artix-7): CH9350 ハードウェアパーサ kbd_wb。32bit 8 本
 *               +00 DATA(R) +04 STATUS(R) +08 CONTROL(W) +0C INDEX(W)
 *               +10 KEYMAP(R) +14 MOUSE(R) +18 MMEVT(R) +1C MMCUR(R)
 *   0x03000000  CPU DACレジスタ (16bit オフセットバイナリ, 0x8000=無音)
 *   0x03000004  PCM_CTRL
 *   0x03000008  PCM_START
 *   0x0300000C  PCM_END
 *   0x0300002C  PCM_POS (Artix-7, R): 再生位置 = PCM_START 相対の 32bit 語オフセット
 *   0x03000010  VM2413 FM音源 (DATO[15:0]={reg_addr,reg_data})
 *   0x03000014  SN76489 PSG (DATO[15:0]={first_byte,second_byte})
 *   0x03000040  AUDIO_CTRL [1:0]=route_mode, [2]=clear pulse
 *   0x03000044-0x03000054  Biquad 段A係数 (b0,b1,b2,a1,a2 Q2.14)
 *   0x03000058-0x03000068  Biquad 段B係数
 *   0x04000000  VRAM Img0 (128×160 bytes, 8bpp)
 *   0x05000000  VRAM Img1
 *   0x06000000  VRAM Img2
 *   0x07000000  VRAM Img3
 *   0x08000000  VRAM Img0+1 16bitエイリアス
 *   0x09000000  VRAM Img2+3 16bitエイリアス
 *   0x0A000000  TRAM Plane0 (テキストRAM, 32bit/entry) [17:16]=plane選択
 *   0x0A010000  TRAM Plane1
 *   0x0A020000  TRAM Plane2
 *   0x0A030000  TRAM Plane3
 *   0x0B000000  VCR (ビデオコントロールレジスタ + DMAレジスタ)
 *   0x0B010000  Img0パレット (256×4bytes, RGB565 in upper 16bit)
 *   0x0B020000  Img1パレット
 *   0x0B030000  Img2パレット
 *   0x0B040000  Img3パレット
 *   0x0C000000  SDRAM 32MB
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "cpu.h"
#include "hw/boards.h"
#include "hw/loader.h"
#include "hw/qdev-properties.h"
#include "sysemu/block-backend-io.h"
#include "hw/sysbus.h"
#include "exec/memory.h"
#include "exec/address-spaces.h"
#include "sysemu/reset.h"
#include "sysemu/runstate.h"
#include "ui/console.h"
#include "ui/pixel_ops.h"
#include "qemu/timer.h"
#include "qemu/main-loop.h"
#include "ui/input.h"
#include "net/net.h"
#include "qemu/guest-random.h"
#include "fpu/softfloat.h"
#include "exec/memattrs.h"
#include "audio/audio.h"
#include "hw/i2c/bitbang_i2c.h"
#include "hw/nvram/eeprom_at24c.h"
#include "hw/ssi/ssi.h"
#include "hw/sd/sd.h"
#include "hw/irq.h"
#include "sysemu/blockdev.h"
#include "chardev/char-fe.h"
#include "sysemu/sysemu.h"
#include <math.h>

#ifdef CONFIG_SDL
#include <SDL.h>
#endif

#include "emu2413.h"
#include "emu76489.h"
#include "hobicom_font.h"
/* hobicom_kanji.h (8x8 漢字 ROM) は 2026-11-02 に実機から外れたので読み込まない (ファイルは寝かせる) */

/* ---------- サイズ定数 ---------- */
#define BOOT_ROM_SIZE       (4 * KiB)     /* zero */
#define BOOT_ROM_SIZE_ARTIX (16 * KiB)    /* Artix-7 (sdboot) */
#define IRAM_SIZE       (32 * KiB)
#define IRAM_SIZE_ARTIX (64 * KiB)    /* Artix-7: CPU 専用 BRAM、CPU ごと (0x01xx_xxxx で 64KB ごとに折り返す)。
                                       * sdboot の _stack_top=0x01001000 のまま */
#define IRAM_WIN_ARTIX  (16 * MiB)    /* 0x0100_0000-0x01FF_FFFF の窓 */
#define IO_CPUINFO_BASE 0x02010000u   /* Artix-7: CPU 情報エリア (CPUID は CPU ごと) */
#define IO_MBOX_BASE    0x02020000u   /* Artix-7: CPU 起動メールボックス (全 CPU で 1 つ) */
#define SHRAM_BASE      0x02030000u   /* Artix-7: 共有 RAM 64KB (全 CPU で 1 つ、先頭 32 語は CAS.L 用) */
#define SHRAM_SIZE      (64 * KiB)
#define HOBICOM_MAX_CPUS 32           /* 番地の割り当て (メールボックス 32 スロット、CPU_PRESENT 32bit) の上限。
                                       * hobicom_top の NCPU は 1〜16 */
#define SDRAM_SIZE      (32 * MiB)
#define DDR3_BASE       0x20000000u       /* Artix-7 メインメモリ (ADR[31:29]==001) */
#define DDR3_WIN        (512 * MiB)       /* DDR3 の窓。実容量 (-m) はこれ以下の 2 のべきで、上は折り返す */
#define DDR3_SIZE_MIN   (16 * MiB)

/* Artix-7 で追加された I/O レジスタ (docs/address-map.md) */
#define IO_UART2_BASE   0x020000B0u   /* +0 DATA / +4 STATUS / +8 BAUD (BASIC のシリアルプリンタ用) */
#define IO_TEMP_BASE    0x020000F0u   /* +0 RAW / +4 TEMP_C / +8 CAL (2026-09-08 に +0xB0 から退避) */
#define IO_IRQ_BASE     0x020000E0u   /* +0 ENABLE / +4 vblank ラッチ / +8 DBG */
#define AUDIO_PEAK_BASE 0x03000018u   /* PEAK/PKVM/PKPSG/PKDAC/PSTT (読むとクリア) */
/* Artix-7 グラフィック (docs/graphics.md)。Phase B = テキスト面のみ。 */
#define ARTIX_TVRAM_BASE   0x0A000000u
#define ARTIX_TVRAM_SPAN   0x00040000u   /* 4 面 × 0x10000、面 = ADR[17:16] */
#define ARTIX_SCRREG_BASE  0x0B000000u   /* 画面レジスタページ (ADR[9:8]) */
#define ARTIX_SCRREG_SPAN  0x00010000u
#define ARTIX_PAL8_BASE    0x0B010000u   /* 8bpp パレット (pal8_mem.v) */
#define ARTIX_PAL8_SPAN    0x00010000u
#define ARTIX_GONE_BASE    0x0B020000u   /* 前の BG パレット / BG パターン (2026-11-01 に外した) と
                                          * 漢字 ROM 窓 (2026-11-02 に外した)。ACK を返して読むと 0 */
#define ARTIX_GONE_SPAN    0x00030000u
#define ARTIX_W           320
#define ARTIX_H           240
/* 実機は 640×480 へラインダブラ (docs/graphics.md)。QEMU も 2 倍で出す
 * (原寸 320×240 は小さすぎる)。合成は 320×240、表示だけ 2×2 に展開。 */
#define ARTIX_SCALE       2

/* 画面レジスタページ内オフセット (docs/graphics.md) */
#define SCR_TXT_CTRL      0x000            /* [0]overlay [1]ascii_en [3:2]ascii_plane
                                             [6:4] 予約 (前は漢字モード、2026-11-02 に外した) */
#define SCR_TXT_PAL       0x100            /* +i*4、下位 16bit = RGB565、16 本 */
#define SCR_LAYER_BASE    0x200            /* レイヤ n = +n*0x20、ADR[7]=0, n=ADR[6:5] */
#define SCR_COMMON_BASE   0x280            /* +0 CTRL +4 BACKDROP +8 STATUS +0xC LINE +0x10 LINECMP
                                             * (v2、2026-10-18)。ADR[7]=1, ADR[6:5]==00 のみ応答 */
#define SCR_DIAG_BASE     0x2A0            /* 診断ページ (v2)。ADR[7]=1, ADR[6:5]=01-11
                                             * +0 DIAG CTRL +4 DIAG CLR +8-0x30 覗き窓 13 語 */
#define SCR_DMA_BASE      0x300            /* DMA。CPU ごと (HobicomCpu.dma、2026-10-31) */
#define SCR_DMA_SPAN      0x100
#define SCR_REGS_BYTES    0x400            /* raw 保持する範囲 (読み戻し用) */
/* ラスタでラインごとに当てるレジスタ: レイヤ 0-3 の 32 語 (語 0-31) と共通 CTRL (語 32) */
#define RS_WORDS          33
#define RS_CTRL           32
#define RS_MAXEV          4096             /* 1 フレームの表示中の書き換えの数の上限 (超えたらそのフレームは使わない) */

#define LCD_W           128
#define LCD_H           160
#define LCD_SCALE       4           /* 表示倍率 */
#define VRAM_BYTES      (LCD_W * LCD_H)

#define NUM_VRAM_PLANES 4
#define PAL_ENTRIES     256
#define TRAM_COLS       16   /* wide_char_mode=0 時の文字幅 (16×20, 320セル) */
#define TRAM_ROWS       20
#define TRAM_WIDE_COLS  32   /* wide_char_mode時の論理グリッド幅 */
#define TRAM_WIDE_ROWS  32   /* wide_char_mode時の論理グリッド高さ */
#define TRAM_WIDE_SIZE  (TRAM_WIDE_COLS * TRAM_WIDE_ROWS)  /* 1024セル */
#define FONT_W          8
#define FONT_H          8

/* ---------- VCR オフセット ---------- */
#define VCR_IMG_CFG     0x00
#define VCR_LAYER_ORDER 0x04
#define VCR_LAYER_VIS   0x08
#define VCR_BG_COLOR    0x0C
#define VCR_IMG0_TRANS  0x10
#define VCR_IMG01_TRANS 0x20
#define VCR_IMG23_TRANS 0x24
#define VCR_TXT_PAL_BASE 0x40  /* 0x40-0x7C: txt_pal[0..15] (16×4B) */
#define VCR_SCROLL_BASE  0x80  /* 0x80-0x8C: scroll_xy_img0-3 (4×4B) */
#define VCR_TXT_MODE    0x98
#define VCR_CHAR_PLANE  0x9C   /* [1:0]=char_plane, [2]=wide_char_mode */
#define VCR_CHAR_SCROLL 0xA0   /* [4:0]=char_scroll_x, [12:8]=char_scroll_y */
#define VCR_DMA_SRC     0xB0   /* SDRAM相対バイトアドレス (32bit) */
#define VCR_DMA_DST     0xB4   /* [31:24]=h, [23:16]=w, [15:8]=dy, [7:0]=dx */
#define VCR_DMA_CTRL    0xB8   /* [31:24]=trans_idx, [23:8]=stride, [4]=mode16,
                                  [3:2]=plane, [1]=trans_en, [0]=clip */
#define VCR_DMA_START   0xBC   /* W: 任意書き込みで開始 / R: bit0=busy */
#define VCR_REG_SIZE    0xC0

/* ---------- 割込みベクタ / レベル ---------- */
#define VBLANK_VECTOR   0x40
#define TIMER_VECTOR    0x41
#define VBLANK_LEVEL    15
#define TIMER_LEVEL     8

/* zero: LCD 25fps。1 周期 40ms のうち SPI 転送 (= 表示) 14ms、残り 26ms が vblank */
#define VBLANK_PERIOD_NS  40000000LL   /* 25fps = 40ms */
#define SPI_TRANSFER_NS   14000000LL   /* SPI転送期間（決め打ち） */
/* Artix-7: VGA 640×480 @ 31.25kHz (rtl2/vid_timing.v)。1 ライン 32µs、
 * V_TOTAL 525 ライン = 16.8ms (59.52Hz)。表示 480 ライン = 15.36ms、帰線 45 ライン = 1.44ms */
#define ARTIX_VBLANK_PERIOD_NS  16800000LL
#define ARTIX_DISPLAY_NS        15360000LL
/* 機械ごとの値 (s->artix で選ぶ) */
#define VBL_PERIOD_NS(s)  ((s)->artix ? ARTIX_VBLANK_PERIOD_NS : VBLANK_PERIOD_NS)
#define DISPLAY_NS(s)     ((s)->artix ? ARTIX_DISPLAY_NS : SPI_TRANSFER_NS)
#define VBL_ACTIVE_NS(s)  (VBL_PERIOD_NS(s) - DISPLAY_NS(s))   /* vblank期間 */
#define TIMER_PERIOD_NS    1000000LL   /* 1ms */
#define JOY_POLL_NS       16000000LL   /* ゲームパッドポーリング 16ms */

/* ---------- PS/2 キーボード割込み (zero のみ) ---------- */
#define PS2_VECTOR      0x43
#define PS2_LEVEL       5

/* ---------- Artix-7 ラスタ (ライン一致) 割込み (zero の PS/2 とはボードが違うので
 * ベクタ 0x43 の重複は無害。docs/graphics-regmap-v2.md §6、interrupt-design.md) ---------- */
#define RASTER_VECTOR   0x43
#define RASTER_LEVEL    14

/* ---------- W5500 割込み (SPI1 接続) ---------- */
#define W5500_VECTOR    0x44
#define W5500_LEVEL     7

/* ---------- EM2413 ---------- */
#define EMU2413_CLOCK   3579545
#define AUDIO_FREQ      22050       /* 出力サンプルレート (YM2413本来は49716Hz) */

/* ======================================================
 * VCR / Video state
 * ====================================================== */
typedef struct {
    uint8_t  vram[NUM_VRAM_PLANES][VRAM_BYTES]; /* 8bpp VRAM */
    uint16_t palette[NUM_VRAM_PLANES][PAL_ENTRIES]; /* RGB565 */
    uint32_t tram[NUM_VRAM_PLANES][TRAM_WIDE_SIZE]; /* 通常320セル/wide時1024セル共用 */

    /* VCR レジスタ */
    uint16_t img_cfg;       /* [1:0]: bit0=Img01 16bit, bit1=Img23 16bit */
    uint8_t  plane_mode;    /* [3:2] of VCR 0x00: 0=独立, 1=2枚横結合, 2=4枚縦横結合 */
    uint32_t layer_order;   /* 3bit×5 = 15bit Z順序 */
    uint8_t  layer_visible; /* bit0=Img0 ... bit4=Txt */
    uint16_t bg_color;      /* RGB565 */
    uint8_t  img_trans[NUM_VRAM_PLANES]; /* 8bppモード透明インデックス */
    uint16_t img16_trans[2];/* 16bitモード透明色 [0]=Img01, [1]=Img23 */
    uint16_t txt_pal[16];   /* テキストパレット */
    uint8_t  txt_mode;        /* bit0=char_mode, bit1=overlay_mode */
    uint8_t  char_plane;      /* TRAMとして使うプレーン */
    bool     wide_char_mode;  /* VCR 0x9C bit2: 1=32×32グリッド, 0=16×20通常 */
    uint8_t  char_scroll_x;   /* VCR 0xA0 [4:0]: 文字単位Xオフセット (0-31) */
    uint8_t  char_scroll_y;   /* VCR 0xA0 [12:8]: 文字単位Yオフセット (0-31) */
    uint16_t scroll_xy[NUM_VRAM_PLANES]; /* VCR 0x80-0x8C: [7:0]=X, [15:8]=Y */

    /* VRAM DMA エンジン (SDRAM→VRAM ブロック転送) */
    uint32_t dma_src;
    uint32_t dma_dst;
    uint32_t dma_ctrl;

    /* フレームバッファ */
    uint32_t fb[LCD_W * LCD_SCALE * LCD_H * LCD_SCALE]; /* ARGB8888 */
    bool     fb_dirty;

    QemuConsole *con;
} HobicomVideo;

/* ======================================================
 * オーディオ state
 * ====================================================== */
typedef struct {
    OPLL          *opll;           /* emu2413 FM音源 */
    SN76489       *psg;            /* emu76489 PSG */
    QEMUSoundCard  card;
    SWVoiceOut    *voice;

    /* PCMプレイヤー制御レジスタ */
    uint32_t pcm_ctrl;
    uint32_t pcm_start;
    uint32_t pcm_end;

    /* PCM再生位置トラッキング */
    uint32_t pcm_word_pos;  /* 現在のSDRAMワードアドレス (pcm_start..pcm_end-1) */
    int      pcm_sub;       /* ワード内サブサンプルインデックス */
    uint32_t pcm_frac;      /* レートコンバーター用累積カウンタ */

    /* CPU DACレジスタ (0x03000000, 符号付きint16として保持) */
    int16_t  dac_val;

    /* AUDIO_CTRL (0x03000040): biquad ルーティング
     *   bit[1:0] = route_mode (0-3)
     *   bit[2]   = clear pulse (書き込みで biquad 履歴ゼロ) */
    uint8_t  route_mode;

    /* 2段カスケード biquad フィルタ (Direct Form I)
     * 係数 Q2.14 signed (0x4000 = 1.0)
     * 差分方程式: y[n] = b0*x + b1*x1 + b2*x2 - a1*y1 - a2*y2 */
    struct {
        int16_t b0, b1, b2, a1, a2;
        int32_t x1, x2, y1, y2;
    } biq_a, biq_b;

    /* Artix-7 ピークメータ (0x03000018-0x28、読むとクリア)。
     * コールバックごとに |振幅| の最大を貯める。 */
    uint16_t pk_final;   /* +0x18 最終出力 */
    uint16_t pk_vm;      /* +0x1C OPLL 単体 */
    uint16_t pk_psg;     /* +0x20 PSG 単体 */
    uint16_t pk_dac;     /* +0x24 sample 群 (DAC + PCM) */
} HobicomAudio;

/* ======================================================
 * CPU ごとの state (Artix-7 SMP、hobicom-artix docs/multi-cpu-plan.md §5d/§5g/§5h)
 *
 * 実機は同じ番地に CPU ごとの実体を置く (CPU 専用 RAM / FPU / CORDIC / DMA / CPUID /
 * vblank ラッチ)。QEMU では CPU ごとに番地空間 (as_root) を作り、その CPU の実体を
 * そこへ重ねる。CPU0 は「システムの番地空間 + 自分の実体」、CPU1 以降は RTL の g_cpu と
 * 同じく見えるものだけ (rtl/hobicom_top.v の「CPU1 以降」のコメント)。
 * zero は CPU 1 個で、FPU / CORDIC の state だけここ (cpus[0]) を使う。
 * ====================================================== */
typedef struct HobicomState HobicomState;

typedef struct {
    HobicomState *s;
    int           id;          /* CPUID */
    CPUState     *cs;
    bool          held;        /* メールボックスの RESET[0] (CPU1 以降、リセットに保つ) */
    bool          kill;        /* メールボックスの KILL[0] (CPU1 以降、MRES を受け付けるまで 1) */
    /* CPU1 以降の 1ms 割り込み (rtl/cpu_evt.v、I/O +0xE0 ENABLE / +0xEC PEND、[1] だけ)。
     * CPU0 は HobicomState の irq_enable / irq_pend。CPU のリセットと MRES で 0 */
    uint32_t      evt_en, evt_pend;
    uint32_t      cache_mode;  /* CPU 情報エリア +0x20 CACHE_MODE [0] (読み戻すだけ。CPU のリセットで 0) */
    /* Artix-7: いまこの CPU に出ている割り込みの要求 {level[11:8], vector[7:0]} (0 = なし)。
     * hobicom_irq_update / hobicom_irq_update_cpu が保留と ENABLE から作り、SR が下がったときに
     * target/sh4 の helper_sh2_irq_recheck が sh2_irq_req_hook で読む (qatomic) */
    uint32_t      irq_req;

    MemoryRegion  as_root;     /* この CPU から見た番地空間 (4GB の箱) */
    MemoryRegion  sys_alias;   /* CPU0: システムの番地空間を丸ごと */
    MemoryRegion  bg_zero;     /* CPU1 以降: 割り当ての無い番地 (読むと 0、書きは捨てる) */
    MemoryRegion  rom_alias, ddr3_alias, mbox_alias, shram_alias; /* CPU1 以降 */
    MemoryRegion  iram;        /* CPU 専用 RAM 64KB */
    MemoryRegion  iram_win;    /* 0x01xx_xxxx の窓 (16MB) に 64KB を並べる箱 */
    MemoryRegion *iram_mirror; /* 2 個目以降の 64KB (折り返し) */
    MemoryRegion  io_fpu, io_cordic, io_cpuinfo, io_dma, io_evt;

    /* I/O ブロックのページ (0x0200_0000-0x0200_0FFF) の振り分け役 (hobicom_iopage_*)。
     * 小さな MMIO が同じ 4KB に並ぶと QEMU はサブページとして 2 段で振り分け直し、FPU の
     * 1 アクセスごとに重くなる。この CPU から見えるものを 4 バイト単位の表にしておき、
     * 1 枚の領域で受けて担当の read/write を直接呼ぶ。
     * io_page 自体は BQL を取らない (lockless_io)。共有の周辺 (bql=true) は呼ぶ前に
     * ここで BQL を取り、CPU ごとの実体 (FPU / CORDIC / vblank) は取らずに呼ぶ。 */
    MemoryRegion  io_page;
    struct { MemoryRegion *mr; uint32_t base; bool bql; } io_slot[0x100 / 4];

    /* FPU wrapper v2 (IEEE 754 単精度): 0x02000060-0x0200007F
     *   OPA/OPB/OPC/RESULT は float の 32bit 生ビットパターンで保持。
     *   CTL[3:0]=op, CTL[6:4]=rmode/sub-op, CTL[8]=unsigned flag (fcvt 用)。
     *   STATUS[4:0] は IEEE 例外フラグ (QEMU ではホスト fenv を使わず 0)。 */
    uint32_t fpu_opa, fpu_opb, fpu_opc, fpu_result;
    uint16_t fpu_ctl;
    uint8_t  fpu_status;
    bool     fpu_ready;       /* fpu_sp_wb.sv の wb_ready。リセットで 0、一度演算すれば 1 */
    bool     fpu_warned;      /* 演算前の RESULT 読みを知らせた (リセットごとに 1 回) */

    /* CORDIC (vhdl-extras 互換): 0x02000080-0x0200008C
     *   X/Y は Q2.30 signed fixed、Z は brads (2^32=2π)。
     *   mode 0=rotate (sin/cos), 1=vector (atan2/magnitude)。 */
    uint32_t cordic_x, cordic_y, cordic_z;            /* 結果 (読むとこれ) */
    uint32_t cordic_in_x, cordic_in_y, cordic_in_z;   /* 入力 (書くとこれ。実機も x_reg と x_result は別) */
    uint8_t  cordic_mode;
    uint8_t  cordic_result_valid;

    /* DMA (0x0B000300、docs/dma.md)。書いた値を raw 保持 (読み戻し用)。
     * QEMU は 1 op を CTRL[0] 書き込み時に同期即時実行するので、コマンド FIFO
     * (深さ 16)・busy・stall-on-full は常に空/0。ソフトの while(STATUS&1) は
     * 「即 0」で実機と一致する。 */
    uint32_t dma[SCR_DMA_SPAN / 4];
    uint32_t dma_elapsed;    /* +0x1C: 最後に完了した op の clk_ddr 近似 (累積しない) */
    uint32_t dma_last_y;     /* STATUS [31:16]: 最後に処理した y */

    bool     vbl_latch;      /* 0x020000E4 読むとクリア (CPU ごと。レベル読み +0x1C とは別物) */
} HobicomCpu;

/* ======================================================
 * メインステート (MachineState を継承)
 * ====================================================== */
struct HobicomState {
    MachineState parent;   /* 必ず先頭 */

    char        *audiodev_id; /* -machine hobicom,audiodev=<id> */

    bool        artix;        /* true = -M hobicom (Artix-7), false = -M hobicom-zero */

    CPUState    *cpu;         /* CPU0 (割り込みを受けるのは CPU0 だけ) */
    int          ncpu;        /* -smp。zero は 1 */
    HobicomCpu   cpus[HOBICOM_MAX_CPUS];

    MemoryRegion rom;
    MemoryRegion iram;        /* zero のみ (Artix-7 は cpus[n].iram) */
    MemoryRegion sdram;       /* zero のみ */
    MemoryRegion *ddr3;       /* Artix-7 のみ (machine->ram、実容量 ddr3_size) */
    uint32_t     ddr3_size;   /* 2 のべき。CPU 情報 MEM_SIZE */
    uint32_t     ddr3_mask;   /* ddr3_size - 1 (DDR3 窓の折り返し) */
    MemoryRegion ddr3_win;    /* 0x20000000-0x3FFFFFFF の窓 (実容量を並べる) */
    MemoryRegion *ddr3_mirror;
    MemoryRegion shram;       /* Artix-7: 共有 RAM 64KB @ 0x02030000 */
    MemoryRegion io_mbox;     /* Artix-7: 起動メールボックス 0x02020000 */
    MemoryRegion io_uart2;    /* Artix-7: UART2 0x020000B0 (シリアルプリンタ) */
    MemoryRegion io_temp;     /* Artix-7: 温度 0x020000F0 */
    MemoryRegion io_irq;      /* Artix-7: 割り込み 0x020000E0 */
    MemoryRegion io_peak;     /* Artix-7: オーディオピークメータ 0x03000018 */
    MemoryRegion artix_tvram; /* Artix-7: テキスト VRAM 4 面 (RAM) */
    MemoryRegion io_artix_scr;/* Artix-7: 画面レジスタページ 0x0B000000 */
    MemoryRegion artix_pal8;  /* Artix-7: 8bpp パレット 0x0B010000 (RAM) */
    MemoryRegion io_artix_gone;/* Artix-7: 0x0B020000-0x0B04FFFF (BG / 漢字 ROM の跡、読むと 0) */

    /* Artix-7 起動メールボックス (rtl/cpu_mbox.v)。スロット n = CPUID n */
    uint32_t mbox_start_pc[HOBICOM_MAX_CPUS];
    uint32_t mbox_start_go[HOBICOM_MAX_CPUS];

    /* Artix-7 割り込みレジスタ (CPU0 だけ。vblank ラッチは cpus[n].vbl_latch) */
    uint32_t irq_enable;     /* 0x020000E0 [0]vbl [1]1ms [2]W5500 [3]EXT [4]ラスタ (2026-10-18)。リセットで 0。
                               * 立っていない要因は CPU0 に上げない (2026-11-28 から。前は vblank / 1ms / W5500 は
                               * ENABLE に関係なく上げていた) */
    bool     w5500_irq_lvl;  /* W5500 の INTn (レベル)。ENABLE[2] を立てた時点で出ていれば上げる */
    uint16_t vbl_count;      /* 0x020000E8 [15:0] */
    uint32_t irq_pend;       /* 0x020000EC (2026-10-18) [0]vbl [1]1ms [4]ラスタ の保留。
                               * ハンドラが 1 を書くまで保留が残り、要求も出続ける (hobicom_irq_update)。 */
    QEMUTimer *raster_timer; /* ラスタ (ライン一致) 割り込み、フレームごとに再アーム */
    /* ラスタ: 表示中のレイヤレジスタ・CTRL の書き換えをラインごとに当てる (hobicom_raster_* の説明)。
     * rs_start = 表示開始のときの値、rs_ev_* = 表示中の書き換え (効くライン・何番目の語・値)、
     * rs_line = 直前のフレームのラインごとの値 (rs_valid のときだけ合成が使う) */
    uint32_t rs_start[RS_WORDS];
    uint16_t rs_ev_line[RS_MAXEV];
    uint16_t rs_ev_idx[RS_MAXEV];
    uint32_t rs_ev_val[RS_MAXEV];
    int      rs_nev;
    bool     rs_overflow;
    int      rs_last_raster;  /* いま CPU が受けている割り込みのライン (-1 = まだ) */
    bool     rs_in_irq;       /* ハンドラが受けた (IRQ PEND [4] を消した) あと、次の割り込みを受けるまで */
    int      rs_pending;      /* 出したがまだハンドラが受けていない割り込みのライン (-1 = なし) */
    bool     rs_vbl_head;     /* このフレームで CPU0 が帰線の割り込みを受けた (IRQ PEND [0] を消した)。
                               * hobicom_raster_vbl_head の説明 */
    bool     rs_valid;
    uint64_t rs_mask;         /* 直前のフレームで表示中に書き換えがあった語 (ビット = 語の番号) */
    uint32_t rs_line[ARTIX_H][RS_WORDS];

    /* Artix-7 画面レジスタ (0x0B000000 ページ、書いた値を raw 保持)。
     * page 3 (0x300、DMA) は CPU ごとの cpus[n].dma が上に重なる */
    uint32_t scrreg[SCR_REGS_BYTES / 4];

    /* MMIO regions */
    MemoryRegion io_ps2;
    MemoryRegion io_fc;
    MemoryRegion io_fcpad;   /* Artix-7: +0x00 PAD0 / +0x04 PAD1 (rtl/fc_pad.v) */
    MemoryRegion io_timer;
    MemoryRegion io_us_timer;
    MemoryRegion io_vblank;
    MemoryRegion io_gpio;
    MemoryRegion io_spi;
    MemoryRegion io_dac;
    MemoryRegion io_fm;
    MemoryRegion io_psg;
    MemoryRegion io_pcm;
    MemoryRegion io_audio_ctrl; /* AUDIO_CTRL + biquad coefs */
    MemoryRegion io_uart;
    MemoryRegion io_kbd;     /* Artix-7: KBD 0x020000C0 (CH9350 パーサ) */
    MemoryRegion io_rng;
    MemoryRegion io_vram[NUM_VRAM_PLANES];
    MemoryRegion io_vram16_01;
    MemoryRegion io_vram16_23;
    MemoryRegion io_tram[NUM_VRAM_PLANES];
    MemoryRegion io_vcr;
    MemoryRegion io_pal[NUM_VRAM_PLANES];

    /* タイマー */
    QEMUTimer *vblank_timer;
    QEMUTimer *vblank_end_timer;
    QEMUTimer *ms_timer;
    QEMUTimer *joy_timer;
    uint64_t   vblank_next_ns;
    uint64_t   active_start_ns;  /* Artix-7: 直近の表示開始時刻 (LINE/ラスタ用時間近似) */
    uint64_t   ms_next_ns;
    uint32_t   ms_counter;
    uint64_t   us_t0_ns;     /* μs タイマー基準時刻 (起動時の virtual clock) */
    bool       in_vblank;

    /* FCコントローラー (1=押し、USBゲームパッドポーリングで更新)。
     * [0] = PAD0 (1 台目のゲームパッド)、[1] = PAD1 (2 台目、Artix-7 の +0x04 だけ) */
    uint8_t fc_state[2];

    /* PS/2キーボードレジスタ (0x02000000, 読み出しでクリア)
     * [9]=extended(0xE0プレフィックス有), [8]=up(break=1/make=0), [7:0]=Set2スキャンコード */
    uint16_t ps2_reg;

#ifdef CONFIG_SDL
    /* ゲームパッド 2 台 (pad[0] → PAD0、pad[1] → PAD1)。つないだ順に空いているほうへ入り、
     * 抜いても残ったほうは番号を変えない (実機のポートと同じく、差した口のまま) */
    struct {
        SDL_GameController *gamepad;
        SDL_Joystick       *joystick;
        uint32_t            prev_btns; /* 前回のボタン状態 (変化検出用) */
        uint8_t             prev_hat;  /* 前回のハット状態 */
    } pad[2];
    bool                gamepad_inited;
#endif

    /* I2C (GPIO bit-bang, オープンドレイン) × 2バス
     * GPIO_DIR 0x02000010: bit=1→出力(drive low), bit=0→入力(Hi-Z/pullup)
     * GPIO_OUT 0x14000004: 出力値 (DIRが1のビットのみ有効)
     * GPIO_IN  0x14000008: 読み取り値 (入力時は1, 出力時はOUT値)
     * bit0=SCL(ext), bit1=SDA(ext), bit2=SPD(ext)
     * bit3=SCL(int), bit4=SDA(int), bit5=SPD(int) */
    bitbang_i2c_interface i2c_ext;  /* 外部カートリッジI2C */
    bitbang_i2c_interface i2c_int;  /* 内蔵I2C (漢字ROM等) */
    uint32_t gpio_dir;    /* 方向レジスタ */
    uint32_t gpio_out;    /* 出力レジスタ */
    int      gpio_sda_in_ext; /* 外部デバイスが駆動するSDA */
    int      gpio_sda_in_int; /* 内蔵デバイスが駆動するSDA */

    /* SPI マスター 4ch (0x02000020-0x0200005F, 各 16B 同形)
     *   ch0=SD カード, ch1=W5500 予定, ch2/3=予備
     *   各 ch: +0x0 DATA / +0x4 CS / +0x8 STATUS / +0xC CTRL([15:8]=CLKDIV, [1:0]=MODE)
     * QEMU では CLKDIV/MODE は値保存のみ (転送は即時完了) */
    SSIBus   *spi_bus[4];
    qemu_irq  spi_cs_line[4];
    uint8_t   spi_cs[4];      /* レジスタ値保持用 (0=deassert, 1=assert) */
    uint8_t   spi_clkdiv[4];  /* CTRL[15:8] */
    uint8_t   spi_mode[4];    /* CTRL[1:0]  */
    /* spi_wb FIFO 版 (atrix 2026-09-11 申し送り)。TX/RX 各 16 深 + リピート
     * カウンタ。QEMU は ssi_transfer が即時なのでエンジンは同期ポンプ。
     * DATA write の [15:0]>1 は「[31:24] を回数ぶんスレーブと交換し RX へ」。 */
    uint8_t   spi_tx_fifo[4][16];
    uint8_t   spi_tx_head[4], spi_tx_count[4];
    uint8_t   spi_rx_fifo[4][16];
    uint8_t   spi_rx_head[4], spi_rx_count[4];
    uint32_t  spi_rpt_rem[4];   /* リピート残 (>0 で busy/rpt_active) */
    uint8_t   spi_rpt_byte[4];
    bool      spi_rx_ovf[4];    /* RX 満杯でエンジンが待たされた (sticky, 損失なし) */
    bool      spi_q_short[4];   /* +0x4 quad read が 4 バイト揃わず打ち切った (sticky) */

    /* Video / Audio */
    HobicomVideo video;
    HobicomAudio audio;

    /* FPU / CORDIC の state は CPU ごと (HobicomCpu) */

    /* RNG (0x02000090-0x02000097)  — math 塊の末尾 (FPU/CORDIC の後ろ)
     *   rng_lfsr_state: Galois LFSR (実機の RNG_LFSR と 1:1 一致が契約)
     *   rng_raw_state : ホストエントロピー由来の別 LFSR (RAW を fake)
     * 実機の RAW shifter と LFSR は独立レジスタなので QEMU でも別状態にする。 */
    uint32_t rng_lfsr_state;
    uint32_t rng_raw_state;

    /* UART (0x020000A0-0x020000A8) — 16-deep RX FIFO
     *   -serial stdio 等で指定された CharBackend に接続 */
    CharBackend uart_chr;
    uint8_t  uart_rx_fifo[256];
    uint8_t  uart_rx_head;
    uint8_t  uart_rx_tail;
    uint16_t uart_rx_count;
    uint32_t uart_baud_div;

    /* Artix-7: UART2 (0x020000B0)。ほびこん BASIC のシリアルプリンタ用。
     * TX は -serial の 2 本目 (serial_hd(1)) へ、RX はそこからの入力。
     * 既定ボー = 44.44MHz/2315 ≒ 19200。QEMU では値保存のみ。 */
    CharBackend uart2_chr;
    uint8_t  uart2_rx_fifo[64];
    uint8_t  uart2_rx_head, uart2_rx_tail, uart2_rx_count;
    uint32_t uart2_baud_div;

    /* Artix-7: ホストキーボード → CH9350 (docs/input-ch9350.md) を UART RX へ。
     * USB HID boot キーボードレポートを保持し、変化ごとに State-0 の
     * キーフレーム "57 AB 88 0B 10 <mod> 00 <k0..k5> <serial> <check>" を積む。 */
    uint8_t  hid_mod;
    uint8_t  hid_keys[6];
    uint8_t  ch9350_serial;

    /* Artix-7: KBD ペリフェラル (0x020000C0)。CH9350 State-0 フレームを
     * FPGA 内でパース終端する kbd_wb.v の QEMU モデル。実機は RX 線を UART1 と
     * 物理共有するので、上の CH9350 フレーム合成 (UART1 RAW バイパス) は残したまま、
     * ここで絶対値の押下状態 + make/break イベント FIFO を CPU に見せる。
     * docs/kbd-ch9350.md 確定版。 */
    uint16_t kbd_fifo[32];      /* 各要素 [15:8]=push 時の生 modifier [7]=make/break [6:0]=keycode */
    uint8_t  kbd_head, kbd_tail, kbd_count;
    bool     kbd_ovf;           /* sticky, CONTROL[1] でクリア */
    uint32_t kbd_keymap[4];     /* page p = keycode 0x20*p..+0x1F の絶対押下ビット */
    uint8_t  kbd_index;         /* INDEX [1:0] */
    int      mouse_dx, mouse_dy, mouse_wheel;  /* signed 8bit 飽和累積、MOUSE 読みでクリア */
    uint8_t  mouse_btn;         /* [0]=L [1]=R [2]=M 絶対値 */
    uint32_t mm_fifo[4];        /* 各要素 [16]=make/break [15:0]=Consumer usage */
    uint8_t  mm_head, mm_tail, mm_count;
    bool     mm_ovf;
    uint16_t mm_cur;            /* いま押されている MM usage (0=無し) */

    /* SH-2 リセットベクタ: machine_init で firmware 先頭から読み出して退避し、
     * リセットフック (rom ロードの timing 非依存) で適用する */
    uint32_t reset_pc;
    uint32_t reset_sp;
};

/* シングルインスタンス前提のグローバルポインタ (キーボードコールバック用) */
static HobicomState *g_hobicom;

/* 抽象親 + 2 つの具体マシン:
 *   hobicom       … Artix-7 版 (本流)
 *   hobicom-zero  … 旧 Cyclone V 版 (据え置き)
 * 共通の cast は抽象親に対して行う (どちらの派生でも通る)。 */
#define TYPE_HOBICOM_MACHINE_COMMON "hobicom-machine-common"
#define TYPE_HOBICOM_MACHINE       MACHINE_TYPE_NAME("hobicom")       /* Artix-7 */
#define TYPE_HOBICOM_ZERO_MACHINE  MACHINE_TYPE_NAME("hobicom-zero")  /* Cyclone V */
#define TYPE_HOBICOM_I2C_HOST "hobicom-i2c-host"
#define HOBICOM_MACHINE(obj) \
    OBJECT_CHECK(HobicomState, (obj), TYPE_HOBICOM_MACHINE_COMMON)

/* ======================================================
 * SH-2 リセットベクタ読み出し
 *
 * SH-2 では ROM[0x00]=初期PC, ROM[0x04]=初期SP (big-endian 32bit)
 * QEMU の SH-4 は PC=0xA0000000 で起動するため、リセット後に上書きする
 * ====================================================== */
static void hobicom_cpu_reset_one(HobicomCpu *c)
{
    HobicomState *s = c->s;
    CPUSH4State *env = cpu_env(c->cs);

    /* R2D パターン: まず CPU 自身のリセット処理を走らせ、その後に上書きする */
    cpu_reset(c->cs);
    /* cpu_evt.v / cache_ctl.v もこの CPU のリセットで 0 (MRES でも消える) */
    qatomic_set(&c->evt_en, 0);
    qatomic_set(&c->evt_pend, 0);
    qatomic_set(&c->cache_mode, 0);
    qatomic_set(&c->irq_req, 0);

    /* Aquarius/SH-2 リセット: 実機どおりリセットベクタから初期 PC/SP を適用する。
     *   ROM[0x00] = 初期PC, ROM[0x04] = 初期SP (big-endian 32bit)
     * 値は machine_init で firmware 先頭 8 バイトから読み出して退避済み
     * (QEMU の rom ロードはリセット時まで遅延し、本フック時点では ROM を読めないため)。 */
    env->pc        = s->reset_pc;
    env->gregs[15] = s->reset_sp;
    /* SR = 0x000000F0: Aquarius リセット値 (IMASK=15, BL/MD ビットは存在しない) */
    env->sr = (1u << SR_I3) | (1u << SR_I2) | (1u << SR_I1) | (1u << SR_I0);
    /* sh2_mode は end_reset_fields の後ろにあるため cpu_reset() で消えない */

    /* CPU1 以降も同じ起動 ROM から走り出し、crt0 が CPUID≠0 を見てメールボックスの
     * START_GO を待つ (sdk/firmware/crt0.S)。RESET[0] の間だけ止めておく。 */
    c->cs->halted = qatomic_read(&c->held);
}

/* FPU のリセット (fpu_sp_wb.sv の rst)。システムのリセットと RESET[0] だけで、KILL (MRES) では
 * 消えない (hobicom_top.v の RST / RSTn) */
static void hobicom_fpu_reset(HobicomCpu *c)
{
    c->fpu_opa = c->fpu_opb = c->fpu_opc = c->fpu_result = 0;
    c->fpu_ctl = 0;
    c->fpu_status = 0;
    c->fpu_ready = c->fpu_warned = false;
}

/* メールボックスの RESET[0] が変わったとき、対象の CPU 自身の文脈でリセットし直す
 * (別の vCPU の MMIO から直接触らない)。held=1 ならリセットのまま止め、0 なら起動 ROM
 * から走り出す。実機の「RESET の間はリセットに保つ、解除で 0 番地から」と同じ。 */
static void hobicom_cpu_hold_work(CPUState *cs, run_on_cpu_data data)
{
    hobicom_fpu_reset(data.host_ptr);
    hobicom_cpu_reset_one(data.host_ptr);
}

/* メールボックスの KILL[0] (rtl/cpu_mbox.v + cpu_evt.v、§5p)。実機は MRES (ベクタ番号 0) で
 * 0x00 / 0x04 から PC / SP を読み直し、SR の I=15・VBR=0・1ms の ENABLE / PEND=0 で crt0 の
 * 起動待ちに戻る。QEMU は対象の CPU 自身の文脈 (= 命令の切れ目) で起動 ROM からのリセットにする
 * (汎用レジスタも消えるが、crt0 は使わないので見え方は同じ)。受け付けたら KILL を 0 に戻す。
 * RESET[0] で止めている間は MRES は入らず、KILL はリセットで消える (cpu_mbox.v)。 */
static void hobicom_cpu_kill_work(CPUState *cs, run_on_cpu_data data)
{
    HobicomCpu *c = data.host_ptr;
    if (!qatomic_read(&c->held)) {
        hobicom_cpu_reset_one(c);
    }
    qatomic_set(&c->kill, false);
}

/* ゲストが MOUSE レジスタを読んだ印。ui/sdl2.c はこれが立つまでクリックでマウスを取り込まない
 * (マウスを使わないプログラムでカーソルを拘束しないため)。システムのリセットで下ろす */
bool hobicom_guest_reads_mouse;

static void hobicom_cpu_reset(void *opaque)
{
    HobicomState *s = opaque;

    qatomic_set(&hobicom_guest_reads_mouse, false);
    /* システムのリセットでメールボックスも 0 (rtl/cpu_mbox.v の RST) */
    memset(s->mbox_start_pc, 0, sizeof(s->mbox_start_pc));
    memset(s->mbox_start_go, 0, sizeof(s->mbox_start_go));
    /* 割り込みの ENABLE / PEND もリセットで 0 (rtl/irq_ctrl.v) */
    s->irq_enable = 0;
    s->irq_pend   = 0;
    for (int i = 0; i < s->ncpu; i++) {
        s->cpus[i].held = false;
        hobicom_fpu_reset(&s->cpus[i]);
        hobicom_cpu_reset_one(&s->cpus[i]);
    }
}

/* ======================================================
 * W5500 INTn → SH-2 IRQ ブリッジ (active high で受ける)
 *
 * W5500 デバイス側の qemu_irq が level=1 のときアサート扱い。SH-2 にベクタ
 * 0x44 / level 7 で投げる。level=0 (デアサート) は SH-2 側で消化済みなので
 * 何もしない。
 * ====================================================== */
static void hobicom_w5500_irq_handler(void *opaque, int n, int level);

/* ======================================================
 * 割込み発行
 * ====================================================== */
static void hobicom_raise_irq(HobicomState *s, int vector, int level)
{
    CPUSH4State *env = cpu_env(s->cpu);
    /* 優先度エンコーダ: 現在ペンディング中の割込みより低い level は無視
     * (level >= current で「同優先度は上書き可」とし、0リセット後に
     *  どの割込みも再発行できるようにする) */
    if ((int)level >= (int)env->sh2_ilevel) {
        env->intevt     = (uint32_t)(vector * 4);
        env->sh2_ilevel = (uint32_t)level;
        cpu_interrupt(s->cpu, CPU_INTERRUPT_HARD);
    }
}

/* ======================================================
 * Artix-7 の割り込みは「レベル」(rtl/irq_ctrl.v / cpu_evt.v、2026-11-28)
 *
 * 実機の要求は保留 (IRQ PEND) と ENABLE から毎クロック作られ、ハンドラが自分のビットを消すまで出続ける。
 * 同時に保留があればレベルの高いほうが出て、低いほうは保留のまま残る。前の QEMU は割り込みを「出した瞬間」
 * だけ上げていた (hobicom_raise_irq) ので、
 *   - 低い要求が受け付けられる前に高い要求が来ると、低いほうが消えた (vblank と 1ms を両方許すと 1ms が
 *     200 回中 2 回ほど落ちた)
 *   - ハンドラが保留を消さずに戻っても、もう一度は入らなかった
 * ここでは保留・ENABLE が変わるたびに「いま出ている要求」(irq_req) を作り直して CPU に当てる。受け付けると
 * superh_cpu_do_interrupt が sh2_ilevel を 0 にするが、要求はハンドラが保留を消すまで irq_req に残り、
 * SR が下がったとき (rte / ldc SR) に helper_sh2_irq_recheck が sh2_irq_req_hook で読み直して立て直す。
 * BQL の下で呼ぶ (CPU の受け付けも BQL の下なので、env の intevt / sh2_ilevel と取り合わない)。
 * ====================================================== */
static void hobicom_irq_apply(HobicomCpu *c, uint32_t req)
{
    CPUSH4State *env = cpu_env(c->cs);
    qatomic_set(&c->irq_req, req);
    if (req) {
        env->intevt     = (req & 0xFF) * 4;
        env->sh2_ilevel = req >> 8;
        cpu_interrupt(c->cs, CPU_INTERRUPT_HARD);
    } else {
        env->sh2_ilevel = 0;
        cpu_reset_interrupt(c->cs, CPU_INTERRUPT_HARD);
    }
}

/* CPU0 (rtl/irq_ctrl.v の event_info の優先順): vblank 15 > ラスタ 14 > 1ms 8 > W5500 7 */
static void hobicom_irq_update(HobicomState *s)
{
    uint32_t p = s->irq_pend & s->irq_enable;
    uint32_t req = 0;
    if (p & 1) {
        req = (VBLANK_LEVEL << 8) | VBLANK_VECTOR;
    } else if (p & (1u << 4)) {
        req = (RASTER_LEVEL << 8) | RASTER_VECTOR;
    } else if (p & 2) {
        req = (TIMER_LEVEL << 8) | TIMER_VECTOR;
    } else if (s->w5500_irq_lvl && (s->irq_enable & 4)) {
        req = (W5500_LEVEL << 8) | W5500_VECTOR;
    }
    hobicom_irq_apply(&s->cpus[0], req);
}

/* CPU1 以降 (rtl/cpu_evt.v): 1ms だけ。KILL の間は出さない */
static void hobicom_irq_update_cpu(HobicomCpu *c)
{
    uint32_t req = 0;
    if ((qatomic_read(&c->evt_en) & qatomic_read(&c->evt_pend) & 2)
        && !qatomic_read(&c->kill) && !qatomic_read(&c->held)) {
        req = (TIMER_LEVEL << 8) | TIMER_VECTOR;
    }
    hobicom_irq_apply(c, req);
}

/* target/sh4 (helper_sh2_irq_recheck) から: その CPU にいま出ている要求。Artix-7 だけ */
static uint32_t hobicom_sh2_irq_req(CPUSH4State *env)
{
    HobicomState *s = g_hobicom;
    if (!s || !s->artix) {
        return 0;
    }
    CPUState *cs = env_cpu(env);
    for (int i = 0; i < s->ncpu; i++) {
        if (s->cpus[i].cs == cs) {
            return qatomic_read(&s->cpus[i].irq_req);
        }
    }
    return 0;
}

static void hobicom_w5500_irq_handler(void *opaque, int n, int level)
{
    HobicomState *s = opaque;
    s->w5500_irq_lvl = level;
    if (s->artix) {
        /* レベル要求: ENABLE[2] が立っている間、INTn が出ていれば出し続ける (rtl/irq_ctrl.v) */
        hobicom_irq_update(s);
    } else if (level) {
        hobicom_raise_irq(s, W5500_VECTOR, W5500_LEVEL);
    }
}

/* ======================================================
 * タイマーコールバック
 * ====================================================== */
static void hobicom_vblank_cb(void *opaque);
static void hobicom_ms_cb(void *opaque);
static void hobicom_raster_arm(HobicomState *s, uint64_t active_start_ns);

static void hobicom_vblank_end_cb(void *opaque)
{
    HobicomState *s = opaque;
    s->in_vblank = false;
    s->active_start_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    if (s->artix) {
        memcpy(s->rs_start, &s->scrreg[SCR_LAYER_BASE / 4], 32 * sizeof(uint32_t));
        s->rs_start[RS_CTRL] = s->scrreg[SCR_COMMON_BASE / 4];
        s->rs_nev = 0;
        s->rs_overflow = false;
        s->rs_last_raster = -1;
        s->rs_in_irq = false;
        s->rs_pending = -1;
    }
    hobicom_raster_arm(s, s->active_start_ns);
}

/* 今表示しているライン (LINE レジスタ・ラスタ割り込み用の時間近似。
 * hobicom_raster_cb のコメント参照)。帰線中は *blanking=true。 */
static uint32_t hobicom_artix_current_line(HobicomState *s, bool *blanking)
{
    if (s->in_vblank) {
        *blanking = true;
        return ARTIX_H;
    }
    *blanking = false;
    uint64_t elapsed = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - s->active_start_ns;
    uint32_t ln = (uint32_t)((elapsed * ARTIX_H) / ARTIX_DISPLAY_NS);
    return ln < ARTIX_H ? ln : ARTIX_H - 1;
}

/* ラスタ: 表示中のレイヤレジスタ・CTRL の書き換えを、効くラインと一緒に記録する (artix_scr_write から)。
 * 実機では「ライン N の割り込みの中で書いた値はライン N から効く」。QEMU のラインは時間の近似で、割り込みの
 * タイマーはホストの都合で遅れる (Windows はタイマーが 1ms 単位でしか起きないことがあり、17 ライン分ほど。
 * 遅れがフレームごとに違うと、効くラインも毎回変わって絵が跳ねた)。なので時刻ではなく、割り込みの受け渡しで決める:
 *   - ハンドラが割り込みを受けた (IRQ PEND [4] を消した) ら、次の割り込みを受けるまでの書き換え (rs_in_irq) は、
 *     そのライン N から効く (割り込みの中で書いた物とみなす)
 *   - ハンドラが LINECMP を書き直したら、時刻を待たずにすぐ次の割り込みを出す (hobicom_raster_relink)。
 *     CPU はハンドラから戻った直後に受ける。連鎖は最初の割り込みのあと一気に進み、効くラインは毎回同じになる
 * 時刻では区切らない (ホストが忙しいと、すぐ出した連鎖でも時刻の上では何ラインも進む)。なので LINECMP を
 * 書き直さないハンドラの場合、割り込みのあとフレームの終わりまでの書き換えは全部そのライン N から効く扱いになる */
/* 帰線のハンドラが表示の開始に遅れたとき (2026-11-28)。実機は帰線の割り込みに数 µs で入るので、ハンドラの書き換え
 * (DOOM の SCRY を戻す、LINECMP = 2) は帰線のうちに済む。QEMU はホストが CPU0 のスレッドを止めると (Windows で
 * vCPU がホストのコアより多いと、何 ms も止まる) ハンドラに入るのが表示の開始より後になり、LINECMP = 2 を書いた
 * ときにはライン 2 を過ぎていて、そのフレームのラスタが 1 本も出ない (DOOM の縦 1.2 倍がときどき等倍になり、下に
 * 40 行の黒い帯が出た)。なので、帰線の割り込みを受けた CPU0 が帰線のレベルのまま (SR.IMASK = 15、ハンドラの中) で、
 * このフレームのラスタをまだ受けていない間の書き換えは、ライン 0 から効く (帰線のうちに書いた) 扱いにし、LINECMP は
 * 過ぎていてもすぐ出す。時刻ではなく割り込みの受け渡しで決める (hobicom_raster_record) のと同じ考え。
 * 実機で本当に帰線の割り込みを 1.4 ms 以上止めたプログラムは、QEMU では実機よりうまく見える */
static bool hobicom_raster_vbl_head(HobicomState *s)
{
    if (!s->rs_vbl_head || s->rs_in_irq || s->rs_last_raster >= 0 || current_cpu != s->cpu) {
        return false;
    }
    return ((cpu_env(s->cpu)->sr >> 4) & 0xF) >= VBLANK_LEVEL;
}

static void hobicom_raster_record(HobicomState *s, hwaddr addr, uint32_t val)
{
    int idx, ln;
    bool blanking;
    if (addr >= SCR_LAYER_BASE && addr < SCR_LAYER_BASE + 0x80) {
        idx = (int)((addr - SCR_LAYER_BASE) / 4);
    } else if (addr == SCR_COMMON_BASE) {
        idx = RS_CTRL;
    } else {
        return;
    }
    ln = (int)hobicom_artix_current_line(s, &blanking);
    if (blanking) {
        return;                   /* 帰線中に書いた値は次のフレームの頭から (rs_start に入る) */
    }
    if (s->rs_in_irq) {
        ln = s->rs_last_raster;
    } else if (hobicom_raster_vbl_head(s)) {
        ln = 0;
    }
    if (s->rs_nev >= RS_MAXEV) {
        s->rs_overflow = true;
        return;
    }
    s->rs_ev_line[s->rs_nev] = (uint16_t)ln;
    s->rs_ev_idx[s->rs_nev] = (uint16_t)idx;
    s->rs_ev_val[s->rs_nev] = val;
    s->rs_nev++;
}

/* 帰線の頭 (1 フレームの表示が終わったとき): 表示開始の値に書き換えを順に当てて、ラインごとの値の表を作る。
 * 表示中に書き換えが無かったフレームは表を使わない (合成は今のレジスタの値をそのまま使う、前と同じ)。
 * 合成が表から引くのは表示中に書き換えがあった語 (rs_mask) だけで、ほかは今の値 (帰線で BASE を切り替える
 * プログラムは、合成のときにはもう次の画面を指している。表の BASE だと描いている途中の画面を出してしまう) */
static void hobicom_raster_build(HobicomState *s)
{
    uint32_t cur[RS_WORDS];
    int e = 0;
    s->rs_valid = s->rs_nev > 0 && !s->rs_overflow;
    if (!s->rs_valid) {
        return;
    }
    memcpy(cur, s->rs_start, sizeof(cur));
    s->rs_mask = 0;
    for (int y = 0; y < ARTIX_H; y++) {
        while (e < s->rs_nev && s->rs_ev_line[e] <= y) {
            cur[s->rs_ev_idx[e]] = s->rs_ev_val[e];
            s->rs_mask |= 1ull << s->rs_ev_idx[e];
            e++;
        }
        memcpy(s->rs_line[y], cur, sizeof(cur));
    }
}

static void hobicom_vblank_cb(void *opaque)
{
    HobicomState *s = opaque;
    s->in_vblank = true;
    s->video.fb_dirty = true;
    if (s->artix) {
        s->rs_vbl_head = false;
        timer_del(s->raster_timer);   /* 表示期間に間に合わなかった分は出さない (hobicom_raster_cb) */
        hobicom_raster_build(s);
    }
    for (int i = 0; i < s->ncpu; i++) {
        qatomic_set(&s->cpus[i].vbl_latch, true);  /* Artix-7: 0x020000E4 の取りこぼし検出ラッチ (CPU ごと) */
    }
    s->vbl_count++;
    /* Artix-7: ENABLE[0] が立っているときだけ (rtl/irq_ctrl.v、リセットで 0)。zero は ENABLE が無く、いつも上げる */
    if (!s->artix) {
        hobicom_raise_irq(s, VBLANK_VECTOR, VBLANK_LEVEL);
    } else if (s->irq_enable & 1) {
        s->irq_pend |= 1;         /* +0xEC[0]: ハンドラが消すまで保留 */
        hobicom_irq_update(s);
    }
    s->vblank_next_ns += VBL_PERIOD_NS(s);
    timer_mod_ns(s->vblank_timer, s->vblank_next_ns);
    /* vblank終了タイマー: zero 26ms / Artix-7 1.44ms 後に in_vblank=false (= 表示開始) */
    timer_mod_ns(s->vblank_end_timer,
                 s->vblank_next_ns - VBL_PERIOD_NS(s) + VBL_ACTIVE_NS(s));
}

static void hobicom_ms_cb(void *opaque)
{
    HobicomState *s = opaque;
    s->ms_counter++;
    /* Artix-7: ENABLE[1] が立っているときだけ (vblank と同じ) */
    if (!s->artix) {
        hobicom_raise_irq(s, TIMER_VECTOR, TIMER_LEVEL);
    } else if (s->irq_enable & 2) {
        s->irq_pend |= 2;         /* +0xEC[1] */
        hobicom_irq_update(s);
    }
    /* CPU1 以降: ENABLE[1] を立てた CPU だけ (初期は無効、KILL の間は出さない。rtl/cpu_evt.v) */
    for (int i = 1; i < s->ncpu; i++) {
        HobicomCpu *c = &s->cpus[i];
        if ((qatomic_read(&c->evt_en) & 2) && !qatomic_read(&c->kill) && !qatomic_read(&c->held)) {
            qatomic_or(&c->evt_pend, 2);
            hobicom_irq_update_cpu(c);
        }
    }
    s->ms_next_ns += TIMER_PERIOD_NS;
    timer_mod_ns(s->ms_timer, s->ms_next_ns);
}

/* ラスタ (ライン一致) 割り込み (2026-10-18、docs/graphics-regmap-v2.md §6)。
 *
 * **このモデルの限界:** QEMU はフレームを vblank ごとに一括合成するだけで、
 * 実機のように 1 ライン単位でフェッチ/合成を進めてはいない。ここでは
 * 「表示期間 (ARTIX_DISPLAY_NS、hobicom_vblank_end_cb〜次の vblank) を 240 等分した
 * 時刻にラインが切り替わる」という時間近似だけでラインを作り、その時刻に
 * 割り込みを上げる。表示中に LINECMP を今のラインより後ろへ書き直すと、同じフレームの中でもう一度
 * アームする (実機の rastest.c WAVE = 毎ライン連鎖、DOOM の縦 1.2 倍)。表示中のレイヤレジスタ・CTRL の
 * 書き換えはラインと一緒に記録し (hobicom_raster_record)、帰線でラインごとの値の表にして合成が使う
 * (hobicom_raster_build)。割り込みのハンドラの中の書き換えは、割り込みのラインから効く。ハンドラが LINECMP を
 * 書き直したら時刻を待たずに次を出す (タイマーの遅れで絵が跳ねないように、hobicom_raster_record)。
 * 保留を消さずに戻ると、実機と同じくすぐまた入る (hobicom_irq_update)。 */
static uint64_t hobicom_raster_line_ns(HobicomState *s)
{
    uint32_t lc = s->scrreg[(SCR_COMMON_BASE + 0x10) / 4] & 0xFF;
    if (lc >= ARTIX_H) {
        return 0;   /* 一致しない */
    }
    return (ARTIX_DISPLAY_NS * lc) / ARTIX_H;
}

static void hobicom_raster_fire(HobicomState *s)
{
    s->rs_pending = (int)(s->scrreg[(SCR_COMMON_BASE + 0x10) / 4] & 0xFF);
    if (s->irq_enable & (1u << 4)) {
        s->irq_pend |= (1u << 4);     /* +0xEC[4] */
        hobicom_irq_update(s);
    }
}

static void hobicom_raster_cb(void *opaque)
{
    HobicomState *s = opaque;
    if (s->in_vblank) {
        return;                   /* 表示期間に間に合わなかった (タイマーの遅れ)。帰線の後に出すと次のフレームを壊す */
    }
    hobicom_raster_fire(s);
}

/* 表示開始 (hobicom_vblank_end_cb、in_vblank→false) のたびに 1 回だけアーム。
 * LINECMP が ARTIX_H 以上なら何もしない (一致しない)。 */
static void hobicom_raster_arm(HobicomState *s, uint64_t active_start_ns)
{
    uint32_t lc = s->scrreg[(SCR_COMMON_BASE + 0x10) / 4] & 0xFF;
    if (!s->artix || lc >= ARTIX_H) {
        return;
    }
    timer_mod_ns(s->raster_timer, active_start_ns + hobicom_raster_line_ns(s));
}

/* ======================================================
 * PS/2キーボード MMIO (0x02000000, 読み出し専用)
 * [9]=extended, [8]=up(break), [7:0]=Set2スキャンコード
 * 読み出しでレジスタをクリア (エッジトリガー方式)
 * ====================================================== */
static uint64_t ps2_read(void *opaque, hwaddr addr, unsigned size)
{
    HobicomState *s = opaque;
    uint16_t val = s->ps2_reg;
    s->ps2_reg = 0;
    return val;
}
static void ps2_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{ /* read-only */ }

static const MemoryRegionOps ps2_ops = {
    .read  = ps2_read,
    .write = ps2_write,
    .endianness = DEVICE_BIG_ENDIAN,
};

/* ======================================================
 * FCコントローラー MMIO
 * ====================================================== */
static uint64_t fc_read(void *opaque, hwaddr addr, unsigned size)
{
    HobicomState *s = opaque;
    return s->fc_state[0];
}
static void fc_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{ /* read-only */ }

static const MemoryRegionOps fc_ops = {
    .read  = fc_read,
    .write = fc_write,
    .endianness = DEVICE_BIG_ENDIAN,
};

/* Artix-7 の FC パッド 2 ポート (rtl/fc_pad.v、I/O ブロック +0x00-0x07)。
 *   +0x00 PAD0 = 1 台目のゲームパッド / +0x04 PAD1 = 2 台目 (無ければ 0)。
 * zero の +0x00 PS/2 / +0x04 FC とは番地が違う (Artix-7 に PS/2 は無い) */
static uint64_t fcpad_read(void *opaque, hwaddr addr, unsigned size)
{
    HobicomState *s = opaque;
    return s->fc_state[addr < 4 ? 0 : 1];
}

static const MemoryRegionOps fcpad_ops = {
    .read  = fcpad_read,
    .write = fc_write,
    .endianness = DEVICE_BIG_ENDIAN,
};

/* ======================================================
 * 1ms タイマー読み出し MMIO (0x02000008)
 *   起動からの経過 ms (32-bit up-counter)。同時に TIMER_VECTOR IRQ を発火。
 * ====================================================== */
static uint64_t timer_read(void *opaque, hwaddr addr, unsigned size)
{
    HobicomState *s = opaque;
    return s->ms_counter;
}
static void timer_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{ /* read-only */ }

static const MemoryRegionOps timer_ops = {
    .read  = timer_read,
    .write = timer_write,
    .endianness = DEVICE_BIG_ENDIAN,
};

/* ======================================================
 * 1μs タイマー読み出し MMIO (0x0200000C)
 *   起動からの経過 μs を返すだけの 32-bit up-counter (~71 分で wrap)。
 *   IRQ は発火しない (ms タイマーと違い純粋なカウンタ)。
 *   QEMU では read 時に virtual clock から経過 ns を取って 1000 で割る。
 *   (1μs 周期 callback はオーバーヘッドが大きすぎるので使わない) */
static uint64_t us_timer_read(void *opaque, hwaddr addr, unsigned size)
{
    HobicomState *s = opaque;
    uint64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    uint64_t us  = (now - s->us_t0_ns) / 1000;
    return (uint32_t)us;
}
static void us_timer_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{ /* read-only */ }

static const MemoryRegionOps us_timer_ops = {
    .read  = us_timer_read,
    .write = us_timer_write,
    .endianness = DEVICE_BIG_ENDIAN,
};

/* ======================================================
 * vblank状態 MMIO (0x0200001C)
 * ====================================================== */
static uint64_t vblank_read(void *opaque, hwaddr addr, unsigned size)
{
    HobicomState *s = opaque;
    return s->in_vblank ? 1 : 0;
}
static void vblank_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{ /* read-only */ }

static const MemoryRegionOps vblank_ops = {
    .read  = vblank_read,
    .write = vblank_write,
    .endianness = DEVICE_BIG_ENDIAN,
};

/* ======================================================
 * GPIO (3レジスタ, オープンドレイン I2C × 2バス)
 * 0x02000010 GPIO_DIR: bit=1→出力, bit=0→入力(Hi-Z=プルアップ)
 * 0x14000004 GPIO_OUT: 出力値 (DIRが1のビットのみ有効)
 * 0x14000008 GPIO_IN:  読み取り値 (入力=1, 出力=OUTの値)
 * bit0=SCL(ext), bit1=SDA(ext), bit2=SPD(ext)
 * bit3=SCL(int), bit4=SDA(int), bit5=SPD(int)
 * ====================================================== */

/* ビット位置を取得: DIR=1なら出力値、DIR=0ならプルアップ(1) */
static inline int gpio_pin(HobicomState *s, int bit)
{
    return (s->gpio_dir >> bit) & 1 ? (s->gpio_out >> bit) & 1 : 1;
}

/* DIR/OUTが変化したときにI2Cラインの実効値を更新 */
static void gpio_update_i2c(HobicomState *s)
{
    /* 外部カートリッジI2C: GPIO[0]=SCL, GPIO[1]=SDA */
    bitbang_i2c_set(&s->i2c_ext, BITBANG_I2C_SCL, gpio_pin(s, 0));
    s->gpio_sda_in_ext = bitbang_i2c_set(&s->i2c_ext, BITBANG_I2C_SDA,
                                          gpio_pin(s, 1));
    /* 内蔵I2C: GPIO[3]=SCL, GPIO[4]=SDA */
    bitbang_i2c_set(&s->i2c_int, BITBANG_I2C_SCL, gpio_pin(s, 3));
    s->gpio_sda_in_int = bitbang_i2c_set(&s->i2c_int, BITBANG_I2C_SDA,
                                          gpio_pin(s, 4));
}

static uint64_t gpio_read(void *opaque, hwaddr addr, unsigned size)
{
    HobicomState *s = opaque;
    switch (addr) {
    case 0: return s->gpio_dir;
    case 4: return s->gpio_out;
    case 8: {
        /* GPIO_IN: オープンドレイン = ホストとデバイスのAND */
        int sda_ext = gpio_pin(s, 1) & s->gpio_sda_in_ext;
        int scl_ext = gpio_pin(s, 0);
        int sda_int = gpio_pin(s, 4) & s->gpio_sda_in_int;
        int scl_int = gpio_pin(s, 3);
        /* Artix-7: bit24 = calib_complete。CPU リセットは calib 完了まで
         * 保留されるので、ファーム実行中は常に 1 (docs/address-map.md)。 */
        uint32_t calib = s->artix ? (1u << 24) : 0;
        return (uint32_t)((scl_ext & 1)
                        | ((sda_ext & 1) << 1)
                        | ((scl_int & 1) << 3)
                        | ((sda_int & 1) << 4)) | calib;
    }
    }
    return 0;
}

static void gpio_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    HobicomState *s = opaque;
    switch (addr) {
    case 0: s->gpio_dir = (uint32_t)val; break;
    case 4: s->gpio_out = (uint32_t)val; break;
    }
    gpio_update_i2c(s);
}

static const MemoryRegionOps gpio_ops = {
    .read = gpio_read, .write = gpio_write,
    .endianness = DEVICE_BIG_ENDIAN,
};

/* ======================================================
 * SPI マスター 4ch MMIO (0x02000020-0x0200005F, 各 16B 同形)
 *   ch0=SD カード, ch1=W5500, ch2/3=予備。spi_wb FIFO 版 (atrix 2026-09-11)。
 *   per-ch (ADR[3:2] デコード):
 *     +0x0 DATA
 *        W: [31:24]=バイト / [15:0]=回数。
 *           回数>1 → そのバイトを回数ぶんスレーブと交換し RX FIFO へ (SD リード擬似 DMA)
 *           回数≤1 → [31:24] を TX FIFO へ 1 個 push
 *        R: RX FIFO から 1 個 pop ([31:24]。空なら 0xFF)
 *     +0x4 CS (W)  : bit0 1=assert(Low) / 0=deassert(High)。書きは不変
 *     +0x4 (R)     : RX FIFO から **4 バイトパック pop** {先着,…,末着} = [31:24]..[7:0]。
 *                    4 未満なら残りを 0xFF で埋め q_short(STATUS[13]) を立てる
 *                    (atrix 2026-09-11 「4 バイトパック読み」。CS 現在値は STATUS[16] へ移設)
 *     +0x8 STATUS : [0]busy(シフト中/TX非空/リピート残>0) [1]tx_space [2]rx_avail
 *                   [3]rx_ovf(sticky,損失なし) [11:4]rx_count(0..16) [12]rpt_active
 *                   [13]q_short(sticky) [16]cs_reg(CS 現在値)
 *     +0xC CTRL   : [15:8]=CLKDIV / [1:0]=MODE / [16]=W1 で FIFO/リピート/ovf/q_short クリア
 *                   QEMU では CLKDIV/MODE は値保存のみ (転送は即時完了)
 *   単バイトの外部契約は不変: DATA 書き → while(STATUS&1) → DATA 読み
 * ====================================================== */
/* エンジン: TX FIFO 非空 or リピート残 > 0、かつ RX FIFO に空きがある間、
 * 1 バイトずつスレーブと交換して RX FIFO へ積む。RX 満杯で残があれば
 * バックプレッシャ (ドロップせず rx_ovf を sticky で立てる)。 */
static void hobicom_spi_pump(HobicomState *s, int ch)
{
    if (!s->spi_bus[ch]) {
        return;
    }
    while ((s->spi_tx_count[ch] > 0 || s->spi_rpt_rem[ch] > 0)
           && s->spi_rx_count[ch] < 16) {
        uint8_t out;
        if (s->spi_tx_count[ch] > 0) {
            out = s->spi_tx_fifo[ch][s->spi_tx_head[ch]];
            s->spi_tx_head[ch] = (s->spi_tx_head[ch] + 1) & 0xf;
            s->spi_tx_count[ch]--;
        } else {
            out = s->spi_rpt_byte[ch];
            s->spi_rpt_rem[ch]--;
        }
        uint8_t in = (uint8_t)ssi_transfer(s->spi_bus[ch], out);
        s->spi_rx_fifo[ch][(s->spi_rx_head[ch] + s->spi_rx_count[ch]) & 0xf] = in;
        s->spi_rx_count[ch]++;
    }
    if (s->spi_rx_count[ch] >= 16
        && (s->spi_tx_count[ch] > 0 || s->spi_rpt_rem[ch] > 0)) {
        s->spi_rx_ovf[ch] = true;
    }
}

static uint64_t spi_read(void *opaque, hwaddr addr, unsigned size)
{
    HobicomState *s = opaque;
    int ch = (addr >> 4) & 3;
    int off = addr & 0xC;
    switch (off) {
    case 0x0: { /* DATA: RX FIFO pop */
        uint8_t v = 0xff;
        if (s->spi_rx_count[ch] > 0) {
            v = s->spi_rx_fifo[ch][s->spi_rx_head[ch]];
            s->spi_rx_head[ch] = (s->spi_rx_head[ch] + 1) & 0xf;
            s->spi_rx_count[ch]--;
            hobicom_spi_pump(s, ch);   /* 空きができた → エンジン再開 */
        }
        return (uint32_t)v << 24;
    }
    case 0x4: { /* 4 バイトパック pop (先着 = [31:24]) */
        uint32_t v = 0;
        int i;
        for (i = 0; i < 4; i++) {
            uint8_t b = 0xff;
            if (s->spi_rx_count[ch] > 0) {
                b = s->spi_rx_fifo[ch][s->spi_rx_head[ch]];
                s->spi_rx_head[ch] = (s->spi_rx_head[ch] + 1) & 0xf;
                s->spi_rx_count[ch]--;
            } else {
                s->spi_q_short[ch] = true;   /* 4 個揃わなかった (sticky) */
            }
            v = (v << 8) | b;
        }
        hobicom_spi_pump(s, ch);   /* 空きができた → エンジン再開 */
        return v;
    }
    case 0x8: /* STATUS */
        return ((s->spi_tx_count[ch] > 0 || s->spi_rpt_rem[ch] > 0) ? 1u : 0u)
             | ((s->spi_tx_count[ch] < 16) ? (1u << 1) : 0u)
             | ((s->spi_rx_count[ch] > 0) ? (1u << 2) : 0u)
             | (s->spi_rx_ovf[ch] ? (1u << 3) : 0u)
             | ((uint32_t)s->spi_rx_count[ch] << 4)
             | ((s->spi_rpt_rem[ch] > 0) ? (1u << 12) : 0u)
             | (s->spi_q_short[ch] ? (1u << 13) : 0u)
             | ((s->spi_cs[ch] & 1u) ? (1u << 16) : 0u);
    case 0xC: return ((uint32_t)s->spi_clkdiv[ch] << 8) | (s->spi_mode[ch] & 3u);
    }
    return 0;
}

static void spi_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    HobicomState *s = opaque;
    int ch = (addr >> 4) & 3;
    int off = addr & 0xC;
    switch (off) {
    case 0x0: { /* DATA write */
        uint32_t cnt  = val & 0xffff;
        uint8_t  byte = (val >> 24) & 0xff;
        if (cnt > 1) {
            s->spi_rpt_byte[ch]  = byte;
            s->spi_rpt_rem[ch]  += cnt;
        } else if (s->spi_tx_count[ch] < 16) {
            s->spi_tx_fifo[ch][(s->spi_tx_head[ch] + s->spi_tx_count[ch]) & 0xf]
                = byte;
            s->spi_tx_count[ch]++;
        }
        hobicom_spi_pump(s, ch);
        break;
    }
    case 0x4:
        /* SPI_CS bit0=1 → CS assert (Low), 0 → deassert (High)
         * SSI 側は SSI_GPIO_CS が Low で active なので反転して渡す */
        s->spi_cs[ch] = val & 1u;
        if (s->spi_cs_line[ch]) {
            qemu_set_irq(s->spi_cs_line[ch], !(val & 1));
        }
        break;
    case 0x8: break; /* STATUS read-only */
    case 0xC:
        s->spi_clkdiv[ch] = (val >> 8) & 0xff;
        s->spi_mode[ch]   = val & 3u;
        if (val & (1u << 16)) {   /* FIFO/リピート/ovf/q_short 全クリア (W1 パルス) */
            s->spi_tx_head[ch] = s->spi_tx_count[ch] = 0;
            s->spi_rx_head[ch] = s->spi_rx_count[ch] = 0;
            s->spi_rpt_rem[ch] = 0;
            s->spi_rx_ovf[ch]  = false;
            s->spi_q_short[ch] = false;
        }
        break;
    }
}

static const MemoryRegionOps spi_ops = {
    .read = spi_read, .write = spi_write,
    .endianness = DEVICE_BIG_ENDIAN,
};

/* ======================================================
 * FPU wrapper v2 (単精度浮動小数点) MMIO (0x02000060-0x0200007F)
 *   +0x00 OPA    (IEEE 754 single, R/W)
 *   +0x04 OPB    (IEEE 754 single, R/W)
 *   +0x08 OPC    (IEEE 754 single, R/W)  — FMA 家族の C オペランド
 *   +0x0C CTL    W: [3:0]=op, [6:4]=rmode or sub-op, [8]=unsigned flag
 *                R: [3:0]=op, [6:4]=sub, [8]=ready (リセット後、一度演算するまで 0)
 *   +0x10 RESULT R: float 結果 / W: 書き込みで再計算トリガー (OPA-C そのまま)
 *   +0x14 STATUS R: [4:0]=IEEE flags (NV/DZ/OF/UF/NX). QEMU では 0 固定。
 *   +0x18-0x1F   reserved (読み出しは 0)
 *
 * op encoding (CTL[3:0]):
 *   0 fadd   1 fsub   2 fmul   3 fdiv   4 fsqrt
 *   5 fmadd  6 fmsub  7 fnmadd 8 fnmsub
 *   9 fsgnj  (sub 0=copy, 1=neg, 2=xor)
 *  10 fcmp   (sub 0=le, 1=lt, 2=eq → RESULT[0])
 *  11 fmax   (sub 0=min, 1=max)
 *  12 fclass (RESULT[9:0]=bitmask)
 *  13 fcvt_i2f (CTL[8]=unsigned)
 *  14 fcvt_f2i (CTL[8]=unsigned; RTZ 切り捨て)
 *
 * QEMU は即座に計算して格納するので、一度演算すれば ready はずっと 1。
 * ====================================================== */
static inline uint32_t f2u(float f) { union { float f; uint32_t u; } x; x.f = f; return x.u; }
static inline float u2f(uint32_t u) { union { float f; uint32_t u; } x; x.u = u; return x.f; }

/* RISC-V fclass ビットマスク */
static uint32_t fpu_fclass(float a)
{
    uint32_t u = f2u(a);
    uint32_t exp = (u >> 23) & 0xff;
    uint32_t man = u & 0x7fffff;
    int sign = (u >> 31) & 1;

    if (exp == 0xff) {
        if (man == 0) return sign ? (1u << 0) : (1u << 7);   /* -inf / +inf */
        /* NaN: signaling = MSB of mantissa = 0, quiet = 1 */
        return (man & (1u << 22)) ? (1u << 9) : (1u << 8);
    }
    if (exp == 0) {
        if (man == 0) return sign ? (1u << 3) : (1u << 4);   /* -0 / +0 */
        return sign ? (1u << 2) : (1u << 5);                 /* subnormal */
    }
    return sign ? (1u << 1) : (1u << 6);                     /* normal */
}

/* 実機の FPU (parts/fpu-sp-wb の fpu_sp_compact) は IEEE 754 単精度で、丸めは CTL[6:4] (RISC-V の rm:
 * 0 RNE / 1 RTZ / 2 RDN / 3 RUP / 4 RMM)。積和は丸め 1 回、割り算と平方根は桁回復法で余りから丸めるので、
 * どれも IEEE の正しい丸め。QEMU は前はホストの C の float / fmaf / sqrtf で計算していて、ホストの C
 * ライブラリで最後のビットが違い (raytrace_heavy の sum が Linux と Windows で違った、2026-11-04)、
 * 丸めモード欄も見ていなかった。QEMU 内蔵の softfloat で計算し、ホストによらず同じ結果にする。
 * STATUS は最後の演算のフラグ (fpu_sp_wb.sv の flags_latched) */
static int fpu_rmode(uint8_t rm)
{
    switch (rm) {
    case 1:  return float_round_to_zero;
    case 2:  return float_round_down;
    case 3:  return float_round_up;
    case 4:  return float_round_ties_away;
    default: return float_round_nearest_even;
    }
}

/* NaN の見分けは実機 (RISC-V / IEEE 754-2008) の規約: 仮数の最上位 (bit22) が 1 なら quiet。
 * hobicom.c は sh4 ターゲットの中でビルドされるので、softfloat は SH-4 の規約 (bit22 が 1 なら
 * signaling) にコンパイル時に固定されていて、実機と quiet/signaling が逆になる。既定 NaN も SH-4 の
 * 0x7FBFFFFF。そこで NaN の入力は softfloat に渡さず、実機の special_detect と同じ判定をここでする。
 * 実機の演算は NaN を出すときは payload を伝えず、いつも 0x7FC00000 (fpu_sp_compact.sv)。 */
#define FPU_QNAN 0x7FC00000u
static inline bool fpu_is_nan(uint32_t u)  { return (u & 0x7f800000u) == 0x7f800000u && (u & 0x7fffffu); }
static inline bool fpu_is_snan(uint32_t u) { return fpu_is_nan(u) && !(u & 0x400000u); }
static inline bool fpu_is_inf(uint32_t u)  { return (u & 0x7fffffffu) == 0x7f800000u; }
static inline bool fpu_is_zero(uint32_t u) { return (u & 0x7fffffffu) == 0; }

static void fpu_compute(HobicomCpu *s)
{
    float32 a = make_float32(s->fpu_opa);
    float32 b = make_float32(s->fpu_opb);
    float32 c = make_float32(s->fpu_opc);
    uint8_t op  = s->fpu_ctl & 0xf;
    uint8_t sub = (s->fpu_ctl >> 4) & 0x7;
    bool    unsgn = (s->fpu_ctl >> 8) & 1;
    float_status st = { };
    uint32_t r = 0;
    uint32_t ua = s->fpu_opa, ub = s->fpu_opb, uc = s->fpu_opc;

    set_float_rounding_mode(fpu_rmode(sub), &st);
    set_float_detect_tininess(float_tininess_after_rounding, &st);   /* 実機も丸め後で判定 */
    /* NaN の入力は下で先に片付けるので softfloat が NaN を選ぶことは無いが、念のため既定 NaN を出す
     * モードにしておく (規則が未設定のまま pickNaN に来ると QEMU ごと止まる) */
    set_default_nan_mode(true, &st);

    if (op <= 8) {   /* 四則・平方根・積和: NaN 入力は実機の special_detect の順で */
        int  nin  = (op == 4) ? 1 : (op <= 3) ? 2 : 3;
        bool snan = fpu_is_snan(ua) || (nin >= 2 && fpu_is_snan(ub)) || (nin >= 3 && fpu_is_snan(uc));
        bool qnan = fpu_is_nan(ua)  || (nin >= 2 && fpu_is_nan(ub))  || (nin >= 3 && fpu_is_nan(uc));
        bool infzero = (nin == 3) && ((fpu_is_inf(ua) && fpu_is_zero(ub)) ||
                                      (fpu_is_zero(ua) && fpu_is_inf(ub)));
        if (snan || (qnan && infzero)) {   /* sNaN / 0*inf+qNaN は NV */
            s->fpu_result = FPU_QNAN;
            s->fpu_status = 0x10;
            return;
        }
        if (qnan) {                         /* qNaN は黙って既定 NaN */
            s->fpu_result = FPU_QNAN;
            s->fpu_status = 0;
            return;
        }
    }

    switch (op) {
    case 0:  r = float32_val(float32_add(a, b, &st)); break;                   /* fadd */
    case 1:  r = float32_val(float32_sub(a, b, &st)); break;                   /* fsub */
    case 2:  r = float32_val(float32_mul(a, b, &st)); break;                   /* fmul */
    case 3:  r = float32_val(float32_div(a, b, &st)); break;                   /* fdiv */
    case 4:  r = float32_val(float32_sqrt(a, &st)); break;                     /* fsqrt */
    case 5:  r = float32_val(float32_muladd(a, b, c, 0, &st)); break;          /* fmadd   a*b+c */
    case 6:  r = float32_val(float32_muladd(a, b, c, float_muladd_negate_c, &st)); break;       /* fmsub   a*b-c */
    /* 7 / 8 は実機と同じく足す前に符号を反転する (fpu_sp_compact.sv の prod_sign / add_sign)。結果を
     * 反転すると、ちょうど 0 のときの符号と、上向き・下向きの丸めが実機と違ってしまう */
    case 7:  r = float32_val(float32_muladd(a, b, c, float_muladd_negate_product |
                                            float_muladd_negate_c, &st)); break;                /* fnmadd -(a*b)-c */
    case 8:  r = float32_val(float32_muladd(a, b, c, float_muladd_negate_product, &st)); break; /* fnmsub -(a*b)+c */
    case 9: { /* fsgnj */
        uint32_t sgn;
        switch (sub) {
        case 0:  sgn = ub & 0x80000000u; break;              /* copy */
        case 1:  sgn = (~ub) & 0x80000000u; break;           /* neg */
        case 2:  sgn = (ua ^ ub) & 0x80000000u; break;       /* xor */
        default: sgn = ub & 0x80000000u; break;
        }
        r = (ua & 0x7fffffffu) | sgn;
        break;
    }
    case 10: { /* fcmp → RESULT[0] (NaN が混ざれば 0)。le/lt は NaN で NV、eq は sNaN だけ NV */
        float fa = u2f(ua), fb = u2f(ub);
        int res;
        bool anan = fpu_is_nan(ua) || fpu_is_nan(ub);
        bool asnan = fpu_is_snan(ua) || fpu_is_snan(ub);
        if (anan) {
            res = 0;
        } else {
            switch (sub) {
            case 0:  res = (fa <= fb); break;                /* le */
            case 1:  res = (fa <  fb); break;                /* lt */
            case 2:  res = (fa == fb); break;                /* eq */
            default: res = 0; break;
            }
        }
        r = res ? 1u : 0u;
        s->fpu_result = r;
        s->fpu_status = ((sub == 2) ? asnan : anan) ? 0x10 : 0;
        return;
    }
    case 11: { /* fmin/fmax (rm 0=min 1=max)。実機と同じく両方 NaN なら既定 NaN、-0 < +0、sNaN で NV */
        float fa = u2f(ua), fb = u2f(ub);
        bool lt;
        if (fpu_is_nan(ua) && fpu_is_nan(ub)) r = FPU_QNAN;
        else if (fpu_is_nan(ua))              r = ub;
        else if (fpu_is_nan(ub))              r = ua;
        else {
            if (fpu_is_zero(ua) && fpu_is_zero(ub)) lt = (ua >> 31) && !(ub >> 31);
            else                                    lt = fa < fb;
            r = (sub & 1) ? (lt ? ub : ua) : (lt ? ua : ub);
        }
        s->fpu_result = r;
        s->fpu_status = (fpu_is_snan(ua) || fpu_is_snan(ub)) ? 0x10 : 0;
        return;
    }
    case 12: /* fclass */
        r = fpu_fclass(u2f(s->fpu_opa));
        break;
    case 13: /* fcvt_i2f: OPA を整数として float に (丸めは rm) */
        r = float32_val(unsgn ? uint32_to_float32(s->fpu_opa, &st)
                              : int32_to_float32((int32_t)s->fpu_opa, &st));
        break;
    case 14: /* fcvt_f2i: 丸めは rm (raytrace は rm=1 の RTZ)。範囲外と NaN は NV で、実機は
              * 向きによらず符号付き 0x80000000 / 符号無し 0xFFFFFFFF (x86 の無効変換値。RISC-V とは違う) */
        r = unsgn ? float32_to_uint32(a, &st) : (uint32_t)float32_to_int32(a, &st);
        if (get_float_exception_flags(&st) & float_flag_invalid) {
            r = unsgn ? 0xFFFFFFFFu : 0x80000000u;
            set_float_exception_flags(float_flag_invalid, &st);   /* 実機は NV だけ */
        }
        break;
    default: r = 0; break;
    }

    if (op <= 8 && fpu_is_nan(r)) {   /* 0/0・inf-inf・sqrt(負) 等で出た NaN は実機の既定 NaN に */
        r = FPU_QNAN;
    }
    s->fpu_result = r;
    {   /* STATUS [4:0] = NV / DZ / OF / UF / NX */
        int f = get_float_exception_flags(&st);
        s->fpu_status = ((f & float_flag_invalid)   ? 0x10 : 0) |
                        ((f & float_flag_divbyzero) ? 0x08 : 0) |
                        ((f & float_flag_overflow)  ? 0x04 : 0) |
                        ((f & float_flag_underflow) ? 0x02 : 0) |
                        ((f & float_flag_inexact)   ? 0x01 : 0);
    }
}

static void fpu_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    HobicomCpu *s = opaque;   /* CPU ごとの実体 */
    switch (addr) {
    case 0x00: s->fpu_opa = (uint32_t)val; break;
    case 0x04: s->fpu_opb = (uint32_t)val; break;
    case 0x08: s->fpu_opc = (uint32_t)val; break;
    case 0x0C: /* CTL: op/sub/unsigned をラッチして演算トリガー */
        s->fpu_ctl = (uint16_t)(val & 0x1ff);
        fpu_compute(s);
        s->fpu_ready = true;
        break;
    case 0x10: /* RESULT 書き込みも再トリガー (OPA-C そのまま) */
        fpu_compute(s);
        s->fpu_ready = true;
        break;
    case 0x14: /* STATUS: W1C 相当だが QEMU では 0 固定なので無視 */
    default:
        break;
    }
}

static uint64_t fpu_read(void *opaque, hwaddr addr, unsigned size)
{
    HobicomCpu *s = opaque;   /* CPU ごとの実体 */
    switch (addr) {
    case 0x00: return s->fpu_opa;
    case 0x04: return s->fpu_opb;
    case 0x08: return s->fpu_opc;
    case 0x0C: return (uint64_t)(s->fpu_ctl & 0x7f) | (s->fpu_ready ? 1u << 8 : 0);
    case 0x10:
        /* 実機は wb_ready が 1 になるまで ACK を返さないので、リセット後に一度も演算せずに読むと
         * CPU が止まる。QEMU は止めずに知らせて先へ進む */
        if (!s->fpu_ready && !s->fpu_warned) {
            s->fpu_warned = true;
            warn_report("hobicom: CPU%d read FPU RESULT (0x02000070) before any FPU operation; "
                        "real hardware hangs here", s->cs->cpu_index);
        }
        return s->fpu_result;
    case 0x14: return s->fpu_status & 0x1f;
    default:   return 0;                                 /* 0x18-0x1F reserved */
    }
}

static const MemoryRegionOps fpu_ops = {
    .read = fpu_read, .write = fpu_write,
    .endianness = DEVICE_BIG_ENDIAN,
};

/* ======================================================
 * CORDIC (vhdl-extras cordic_sequential 互換) MMIO (0x02000080)
 *   +0x00 X    R/W (W: 入力X, R: X_result)  Q2.30 signed fixed
 *   +0x04 Y    R/W (W: 入力Y, R: Y_result)  Q2.30 signed fixed
 *   +0x08 Z    R/W (W: 入力Z angle, R: Z_result)  brads: 2^32 brads = 2π
 *   +0x0C CTRL W: [0]=mode (0=rotate, 1=vector) で開始
 *              R: [0]=mode, [8]=result_valid, [9]=busy
 *
 *   rotate mode : X'=(X·cos(Z) - Y·sin(Z))·K, Y'=(X·sin(Z) + Y·cos(Z))·K, Z'≈0
 *   vector mode : X'=√(X²+Y²)·K, Y'≈0, Z'=atan2(Y,X)
 *   K = 1.6467602...  (20 iter CORDIC gain)
 *
 *   QEMU: 実機と同じ整数の 20 回の繰り返しを即座に計算し result_valid=1、busy は常時 0。
 * ====================================================== */
/* 実機と同じ整数の計算 (parts/cordic-wb/core/cordic.vhdl の cordic_sequential、SIZE=32、ITERATIONS=20)。
 * 前はホストの sinf / cosf / atan2f で近似していて、実機 (誤差 1e-6 程度) ともホストどうしでもビット単位で
 * 合わなかった (カメラを CORDIC で作る raytrace の sum が実機・Linux・Windows で全部違った、2026-11-04)。
 * 象限の畳み込みは無い (±99.7 度まで、docs/cordic.md の約束 1 はソフトの仕事)。
 * ATAN_TABLE(i) = integer(arctan(2^-i) * 2^32 / 2π) (VHDL の integer() は最も近い整数) */
static const int32_t cordic_atan_table[20] = {
    536870912, 316933406, 167458907, 85004756, 42667331,
    21354465, 10679838, 5340245, 2670163, 1335087,
    667544, 333772, 166886, 83443, 41722,
    20861, 10430, 5215, 2608, 1304,
};

static void cordic_compute(HobicomCpu *s, uint8_t mode)
{
    int32_t x = (int32_t)s->cordic_in_x, y = (int32_t)s->cordic_in_y, z = (int32_t)s->cordic_in_z;
    for (int i = 0; i < 20; i++) {
        int32_t xs = x >> i, ys = y >> i;          /* shift_right (算術) は更新前の値から */
        /* rotate: z が負なら / vector: y が負でない (0 以上) なら、の向き */
        bool neg = (mode & 1) ? (y >= 0) : (z < 0);
        if (neg) {
            x = (int32_t)((uint32_t)x + (uint32_t)ys);   /* 32bit で折り返す (numeric_std の +) */
            y = (int32_t)((uint32_t)y - (uint32_t)xs);
            z = (int32_t)((uint32_t)z + (uint32_t)cordic_atan_table[i]);
        } else {
            x = (int32_t)((uint32_t)x - (uint32_t)ys);
            y = (int32_t)((uint32_t)y + (uint32_t)xs);
            z = (int32_t)((uint32_t)z - (uint32_t)cordic_atan_table[i]);
        }
    }
    s->cordic_x = (uint32_t)x;
    s->cordic_y = (uint32_t)y;
    s->cordic_z = (uint32_t)z;
    s->cordic_result_valid = 1;
}

static void cordic_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    HobicomCpu *s = opaque;   /* CPU ごとの実体 */
    switch (addr) {
    case 0x0: s->cordic_in_x = (uint32_t)val; break;   /* 入力。読みは前の結果のまま */
    case 0x4: s->cordic_in_y = (uint32_t)val; break;
    case 0x8: s->cordic_in_z = (uint32_t)val; break;
    case 0xC:
        s->cordic_mode = val & 1;
        s->cordic_result_valid = 0;
        cordic_compute(s, s->cordic_mode);
        break;
    }
}
static uint64_t cordic_read(void *opaque, hwaddr addr, unsigned size)
{
    HobicomCpu *s = opaque;   /* CPU ごとの実体 */
    switch (addr) {
    case 0x0: return s->cordic_x;
    case 0x4: return s->cordic_y;
    case 0x8: return s->cordic_z;
    case 0xC:
        return (s->cordic_mode & 1)
             | ((s->cordic_result_valid & 1) << 8);
             /* busy は常に 0 */
    }
    return 0;
}

/* FPU / CORDIC の直通路 (target/sh4 の helper_hobicom_io_ld/st)。mov.l の番地が
 * 0x0200_0060-0x0200_008F なら MMIO を通さずここに来る。opaque は env->hobicom_io_opaque
 * (= その CPU の HobicomCpu)。MMIO の道と同じ fpu_* / cordic_* を同じ実体で呼ぶので、
 * どちらの道で触っても同じ状態が見える。CPU ごとの実体なので BQL は要らない。 */
static uint32_t hobicom_io_fast_read(void *opaque, uint32_t addr)
{
    uint32_t off = addr - 0x02000000u;
    return off < 0x80 ? fpu_read(opaque, off - 0x60, 4)
                      : cordic_read(opaque, off - 0x80, 4);
}

static void hobicom_io_fast_write(void *opaque, uint32_t addr, uint32_t val)
{
    uint32_t off = addr - 0x02000000u;
    if (off < 0x80) {
        fpu_write(opaque, off - 0x60, val, 4);
    } else {
        cordic_write(opaque, off - 0x80, val, 4);
    }
}

static const MemoryRegionOps cordic_ops = {
    .read = cordic_read, .write = cordic_write,
    .endianness = DEVICE_BIG_ENDIAN,
};

/* ======================================================
 * RNG MMIO (0x02000090-0x02000097)  — math 塊の末尾 (FPU/CORDIC の続き)
 *   +0x00 RNG_RAW  R   : ジッタ生エントロピー (QEMU では fake、起動毎に別系列)
 *   +0x04 RNG_LFSR R/W : R=32-step 進めた新状態 / W=シード (0→1 昇格)
 *
 * Galois LFSR x^32 + x^22 + x^2 + x + 1, taps 0x80200003。
 * M32 マスク = 状態遷移行列 M を 32 乗したもの (rng_wb.sv の m32 関数と同一)。
 * gen_m32.py 出力をそのまま転記。QEMU と実機が同じ列を返す契約。
 *
 * RAW は実機ではリングオシレータのジッタなので原理的に再現不能。
 * A 案: 起動時に qemu_guest_getrandom_nofail() で別 LFSR をシードして毎 read で進める。
 *       実機の「再現性なし」契約に最も近い (起動毎に異なる、bias なし)。
 * ====================================================== */
static const uint32_t RNG_M32[32] = {
    0xB6DB68A3, 0xDB6DB9E4, 0x00001B6B, 0x000036D6,
    0x00006DAD, 0x0000DB5B, 0x0001B6B6, 0x00036D6D,
    0x0006DADB, 0x000DB5B6, 0x001B6B6D, 0x0036D6DB,
    0x006DADB7, 0x00DB5B6F, 0x01B6B6DE, 0x036D6DBC,
    0x06DADB79, 0x0DB5B6F3, 0x1B6B6DE7, 0x36D6DBCF,
    0x6DADB79E, 0xDB5B6F3C, 0x006DB6DA, 0x00DB6DB4,
    0x01B6DB68, 0x036DB6D1, 0x06DB6DA2, 0x0DB6DB45,
    0x1B6DB68A, 0x36DB6D14, 0x6DB6DA28, 0xDB6DB451,
};

static inline uint32_t rng_lfsr_step32(uint32_t s)
{
    uint32_t out = 0;
    for (int j = 0; j < 32; j++) {
        out |= ((uint32_t)__builtin_parity(s & RNG_M32[j])) << j;
    }
    return out;
}

static uint64_t rng_read(void *opaque, hwaddr addr, unsigned size)
{
    HobicomState *s = opaque;
    switch (addr) {
    case 0x0: /* RNG_RAW: 別状態の LFSR を 32 step 進めて返す */
        s->rng_raw_state = rng_lfsr_step32(s->rng_raw_state);
        return s->rng_raw_state;
    case 0x4: /* RNG_LFSR: 32 step 進めて新状態を返す */
        s->rng_lfsr_state = rng_lfsr_step32(s->rng_lfsr_state);
        return s->rng_lfsr_state;
    }
    return 0;
}

static void rng_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    HobicomState *s = opaque;
    switch (addr) {
    case 0x0: /* RNG_RAW: 書き込み無視 */
        break;
    case 0x4: /* RNG_LFSR: シード書き込み、0 は 1 に昇格 (stuck-at-zero 防止) */
        s->rng_lfsr_state = (val == 0) ? 1u : (uint32_t)val;
        break;
    }
}

static const MemoryRegionOps rng_ops = {
    .read = rng_read, .write = rng_write,
    .endianness = DEVICE_BIG_ENDIAN,
};

/* ======================================================
 * UART MMIO (0x020000A0-0x020000A8)
 *   +0x00 DATA    W: TX バイト [7:0] / R: RX バイト (empty 時 0xFF)
 *   +0x04 STATUS  R: [0]=tx_ready, [1]=rx_avail
 *   +0x08 BAUD    RW: divider (QEMU では値を保存するのみで効果なし)
 *
 * 外部接続: -serial stdio / tcp / chardev 等を経由して CharBackend に繋ぐ。
 * QEMU では TX は即時送信、RX は CharBackend から受信して FIFO に積む。
 * ====================================================== */
static int uart_can_receive(void *opaque)
{
    HobicomState *s = opaque;
    return (s->uart_rx_count < sizeof(s->uart_rx_fifo))
        ? (int)(sizeof(s->uart_rx_fifo) - s->uart_rx_count) : 0;
}

static void uart_receive(void *opaque, const uint8_t *buf, int size)
{
    HobicomState *s = opaque;
    for (int i = 0; i < size && s->uart_rx_count < sizeof(s->uart_rx_fifo); i++) {
        s->uart_rx_fifo[s->uart_rx_tail] = buf[i];
        s->uart_rx_tail = (s->uart_rx_tail + 1) & 0xff;
        s->uart_rx_count++;
    }
}

/* CH9350 State-0 キーフレームを 1 個 UART RX FIFO に積む (Artix-7)。 */
static void hobicom_ch9350_push_report(HobicomState *s)
{
    uint8_t payload[8] = { s->hid_mod, 0x00,
                           s->hid_keys[0], s->hid_keys[1], s->hid_keys[2],
                           s->hid_keys[3], s->hid_keys[4], s->hid_keys[5] };
    uint8_t serial = s->ch9350_serial++;
    uint32_t sum = serial;
    for (int i = 0; i < 8; i++) {
        sum += payload[i];
    }
    uint8_t frame[15] = { 0x57, 0xAB, 0x88, 0x0B, 0x10 };
    memcpy(&frame[5], payload, 8);
    frame[13] = serial;
    frame[14] = (uint8_t)(sum & 0xff);
    for (int i = 0; i < 15 && s->uart_rx_count < sizeof(s->uart_rx_fifo); i++) {
        s->uart_rx_fifo[s->uart_rx_tail] = frame[i];
        s->uart_rx_tail = (s->uart_rx_tail + 1) & 0xff;
        s->uart_rx_count++;
    }
}

/* QKeyCode → USB HID Usage ID (キーボード boot protocol、page 0x07)。
 * よく使うキーだけ。未マップは 0。 */
static uint8_t hobicom_qcode_to_hid(int q)
{
    switch (q) {
    case Q_KEY_CODE_A: return 0x04;  case Q_KEY_CODE_B: return 0x05;
    case Q_KEY_CODE_C: return 0x06;  case Q_KEY_CODE_D: return 0x07;
    case Q_KEY_CODE_E: return 0x08;  case Q_KEY_CODE_F: return 0x09;
    case Q_KEY_CODE_G: return 0x0A;  case Q_KEY_CODE_H: return 0x0B;
    case Q_KEY_CODE_I: return 0x0C;  case Q_KEY_CODE_J: return 0x0D;
    case Q_KEY_CODE_K: return 0x0E;  case Q_KEY_CODE_L: return 0x0F;
    case Q_KEY_CODE_M: return 0x10;  case Q_KEY_CODE_N: return 0x11;
    case Q_KEY_CODE_O: return 0x12;  case Q_KEY_CODE_P: return 0x13;
    case Q_KEY_CODE_Q: return 0x14;  case Q_KEY_CODE_R: return 0x15;
    case Q_KEY_CODE_S: return 0x16;  case Q_KEY_CODE_T: return 0x17;
    case Q_KEY_CODE_U: return 0x18;  case Q_KEY_CODE_V: return 0x19;
    case Q_KEY_CODE_W: return 0x1A;  case Q_KEY_CODE_X: return 0x1B;
    case Q_KEY_CODE_Y: return 0x1C;  case Q_KEY_CODE_Z: return 0x1D;
    case Q_KEY_CODE_1: return 0x1E;  case Q_KEY_CODE_2: return 0x1F;
    case Q_KEY_CODE_3: return 0x20;  case Q_KEY_CODE_4: return 0x21;
    case Q_KEY_CODE_5: return 0x22;  case Q_KEY_CODE_6: return 0x23;
    case Q_KEY_CODE_7: return 0x24;  case Q_KEY_CODE_8: return 0x25;
    case Q_KEY_CODE_9: return 0x26;  case Q_KEY_CODE_0: return 0x27;
    case Q_KEY_CODE_RET:   return 0x28;  case Q_KEY_CODE_ESC:   return 0x29;
    case Q_KEY_CODE_BACKSPACE: return 0x2A;  case Q_KEY_CODE_TAB: return 0x2B;
    case Q_KEY_CODE_SPC:   return 0x2C;  case Q_KEY_CODE_MINUS: return 0x2D;
    case Q_KEY_CODE_EQUAL: return 0x2E;  case Q_KEY_CODE_BRACKET_LEFT: return 0x2F;
    case Q_KEY_CODE_BRACKET_RIGHT: return 0x30;  case Q_KEY_CODE_BACKSLASH: return 0x31;
    case Q_KEY_CODE_SEMICOLON: return 0x33;  case Q_KEY_CODE_APOSTROPHE: return 0x34;
    case Q_KEY_CODE_GRAVE_ACCENT: return 0x35;  case Q_KEY_CODE_COMMA: return 0x36;
    case Q_KEY_CODE_DOT: return 0x37;  case Q_KEY_CODE_SLASH: return 0x38;
    case Q_KEY_CODE_CAPS_LOCK: return 0x39;
    case Q_KEY_CODE_F1: return 0x3A;  case Q_KEY_CODE_F2: return 0x3B;
    case Q_KEY_CODE_F3: return 0x3C;  case Q_KEY_CODE_F4: return 0x3D;
    case Q_KEY_CODE_F5: return 0x3E;  case Q_KEY_CODE_F6: return 0x3F;
    case Q_KEY_CODE_F7: return 0x40;  case Q_KEY_CODE_F8: return 0x41;
    case Q_KEY_CODE_F9: return 0x42;  case Q_KEY_CODE_F10: return 0x43;
    case Q_KEY_CODE_F11: return 0x44;  case Q_KEY_CODE_F12: return 0x45;
    case Q_KEY_CODE_RIGHT: return 0x4F;  case Q_KEY_CODE_LEFT: return 0x50;
    case Q_KEY_CODE_DOWN:  return 0x51;  case Q_KEY_CODE_UP:   return 0x52;
    case Q_KEY_CODE_INSERT: return 0x49;  case Q_KEY_CODE_HOME: return 0x4A;
    case Q_KEY_CODE_PGUP:  return 0x4B;  case Q_KEY_CODE_DELETE: return 0x4C;
    case Q_KEY_CODE_END:   return 0x4D;  case Q_KEY_CODE_PGDN: return 0x4E;
    default: return 0;
    }
}

/* modifier キーのビット (HID modifier byte)。0 = modifier ではない。 */
static uint8_t hobicom_qcode_to_hidmod(int q)
{
    switch (q) {
    case Q_KEY_CODE_CTRL:      return 0x01;
    case Q_KEY_CODE_SHIFT:     return 0x02;
    case Q_KEY_CODE_ALT:       return 0x04;
    case Q_KEY_CODE_META_L:    return 0x08;
    case Q_KEY_CODE_CTRL_R:    return 0x10;
    case Q_KEY_CODE_SHIFT_R:   return 0x20;
    case Q_KEY_CODE_ALT_R:     return 0x40;
    case Q_KEY_CODE_META_R:    return 0x80;
    default: return 0;
    }
}

/* ------- KBD ペリフェラル (0x020000C0) のイベント生成 ------- */

/* kbd イベント FIFO へ 1 件 push。32 段、満杯なら overflow を立ててその 1 件を捨てる。 */
static void hobicom_kbd_push(HobicomState *s, bool make, uint8_t keycode)
{
    if (s->kbd_count >= ARRAY_SIZE(s->kbd_fifo)) {
        s->kbd_ovf = true;
        return;
    }
    /* [15:8] = そのイベントを出したフレームの modifier。QEMU はキー 1 個ごとに
     * フレームを作るので push 時点の hid_mod がそれに当たる (kbd_wb.v ffb690b)。 */
    s->kbd_fifo[s->kbd_tail] = ((uint16_t)s->hid_mod << 8)
                             | (make ? 0x80 : 0x00) | (keycode & 0x7f);
    s->kbd_tail = (s->kbd_tail + 1) % ARRAY_SIZE(s->kbd_fifo);
    s->kbd_count++;
}

/* MM (Consumer) イベント FIFO へ 1 件 push。4 段。 */
static void hobicom_mm_push(HobicomState *s, bool make, uint16_t usage)
{
    if (s->mm_count >= ARRAY_SIZE(s->mm_fifo)) {
        s->mm_ovf = true;
        return;
    }
    s->mm_fifo[s->mm_tail] = (make ? 0x10000u : 0u) | usage;
    s->mm_tail = (s->mm_tail + 1) % ARRAY_SIZE(s->mm_fifo);
    s->mm_count++;
}

/* QKeyCode → Consumer (マルチメディア) usage 16bit。0 = MM キーではない。
 * 実測 Rii mini i8 の代表値 (docs/kbd-ch9350.md)。 */
static uint16_t hobicom_qcode_to_mm(int q)
{
    switch (q) {
    case Q_KEY_CODE_AUDIONEXT:   return 0x00B5;
    case Q_KEY_CODE_AUDIOPREV:   return 0x00B6;
    case Q_KEY_CODE_AUDIOSTOP:   return 0x00B7;
    case Q_KEY_CODE_AUDIOPLAY:   return 0x00CD;
    case Q_KEY_CODE_AUDIOMUTE:   return 0x00E2;
    case Q_KEY_CODE_VOLUMEUP:    return 0x00E9;
    case Q_KEY_CODE_VOLUMEDOWN:  return 0x00EA;
    default: return 0;
    }
}

static void hobicom_ch9350_event(DeviceState *dev, QemuConsole *src,
                                 InputEvent *evt)
{
    HobicomState *s = g_hobicom;
    (void)dev; (void)src;
    if (!s || evt->type != INPUT_EVENT_KIND_KEY) {
        return;
    }
    InputKeyEvent *key = evt->u.key.data;
    if (key->key->type != KEY_VALUE_KIND_QCODE) {
        return;
    }
    int q = key->key->u.qcode.data;
    bool down = key->down;

    /* マルチメディアキー: keycode 空間に入れず MMEVT/MMCUR で 16bit usage。
     * 単一 usage レポート — 新しい usage が来たら前のを break してから make。 */
    uint16_t mmu = hobicom_qcode_to_mm(q);
    if (mmu) {
        if (down) {
            if (s->mm_cur && s->mm_cur != mmu) {
                hobicom_mm_push(s, false, s->mm_cur);
            }
            if (s->mm_cur != mmu) {
                hobicom_mm_push(s, true, mmu);
                s->mm_cur = mmu;
            }
        } else if (s->mm_cur == mmu) {
            hobicom_mm_push(s, false, mmu);
            s->mm_cur = 0;
        }
        return;
    }

    uint8_t mbit = hobicom_qcode_to_hidmod(q);
    if (mbit) {
        if (down) {
            s->hid_mod |= mbit;
        } else {
            s->hid_mod &= ~mbit;
        }
    } else {
        uint8_t usage = hobicom_qcode_to_hid(q);
        if (usage == 0) {
            return;
        }
        bool present = false;
        for (int i = 0; i < 6; i++) {
            if (s->hid_keys[i] == usage) { present = true; break; }
        }
        if (down && !present) {
            for (int i = 0; i < 6; i++) {
                if (s->hid_keys[i] == 0) { s->hid_keys[i] = usage; break; }
            }
        } else if (!down && present) {
            for (int i = 0; i < 6; i++) {
                if (s->hid_keys[i] == usage) { s->hid_keys[i] = 0; }
            }
        }
        /* KBD ペリフェラル: 有効キー (0x04..0x67) の集合変化だけ make/break。
         * modifier 変化はイベントを出さない (STATUS の絶対値のみ)。 */
        if (usage >= 0x04 && usage <= 0x67 && (down != present)) {
            uint32_t bit = 1u << (usage & 0x1f);
            if (down) {
                s->kbd_keymap[usage >> 5] |= bit;
            } else {
                s->kbd_keymap[usage >> 5] &= ~bit;
            }
            hobicom_kbd_push(s, down, usage);
        }
    }
    hobicom_ch9350_push_report(s);
}

/* 相対マウス移動 / ボタン / ホイール → MOUSE レジスタの累積。 */
static int hobicom_sat8(int v)
{
    return v > 127 ? 127 : (v < -128 ? -128 : v);
}

static void hobicom_kbd_mouse_event(DeviceState *dev, QemuConsole *src,
                                    InputEvent *evt)
{
    HobicomState *s = g_hobicom;
    (void)dev; (void)src;
    if (!s) {
        return;
    }
    switch (evt->type) {
    case INPUT_EVENT_KIND_REL: {
        InputMoveEvent *m = evt->u.rel.data;
        if (m->axis == INPUT_AXIS_X) {
            s->mouse_dx = hobicom_sat8(s->mouse_dx + (int)m->value);
        } else if (m->axis == INPUT_AXIS_Y) {
            s->mouse_dy = hobicom_sat8(s->mouse_dy + (int)m->value);
        }
        break;
    }
    case INPUT_EVENT_KIND_BTN: {
        InputBtnEvent *b = evt->u.btn.data;
        uint8_t bit = 0;
        switch (b->button) {
        case INPUT_BUTTON_LEFT:   bit = 0x01; break;
        case INPUT_BUTTON_RIGHT:  bit = 0x02; break;
        case INPUT_BUTTON_MIDDLE: bit = 0x04; break;
        case INPUT_BUTTON_WHEEL_UP:
            if (b->down) s->mouse_wheel = hobicom_sat8(s->mouse_wheel + 1);
            return;
        case INPUT_BUTTON_WHEEL_DOWN:
            if (b->down) s->mouse_wheel = hobicom_sat8(s->mouse_wheel - 1);
            return;
        default: return;
        }
        if (b->down) {
            s->mouse_btn |= bit;
        } else {
            s->mouse_btn &= ~bit;
        }
        break;
    }
    default:
        break;
    }
}

static const QemuInputHandler hobicom_ch9350_handler = {
    .name  = "hobicom CH9350 keyboard",
    .mask  = INPUT_EVENT_MASK_KEY,
    .event = hobicom_ch9350_event,
};

static const QemuInputHandler hobicom_kbd_mouse_handler = {
    .name  = "hobicom CH9350 mouse",
    .mask  = INPUT_EVENT_MASK_BTN | INPUT_EVENT_MASK_REL,
    .event = hobicom_kbd_mouse_event,
};

static uint64_t uart_read(void *opaque, hwaddr addr, unsigned size)
{
    HobicomState *s = opaque;
    switch (addr) {
    case 0x0: { /* DATA: pop RX FIFO */
        if (s->uart_rx_count == 0) return 0xff;
        uint8_t v = s->uart_rx_fifo[s->uart_rx_head];
        s->uart_rx_head = (s->uart_rx_head + 1) & 0xff;
        s->uart_rx_count--;
        qemu_chr_fe_accept_input(&s->uart_chr);
        return v;
    }
    case 0x4: /* STATUS: tx_ready=1 常時, rx_avail=count>0 */
        return 1u | ((s->uart_rx_count > 0) ? 2u : 0u);
    case 0x8: /* BAUD */
        return s->uart_baud_div;
    }
    return 0;
}

static void uart_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    HobicomState *s = opaque;
    switch (addr) {
    case 0x0: { /* DATA: TX byte (下位8bit) */
        uint8_t byte = val & 0xff;
        qemu_chr_fe_write_all(&s->uart_chr, &byte, 1);
        break;
    }
    case 0x4: break; /* STATUS: read-only */
    case 0x8: s->uart_baud_div = (uint32_t)val; break;
    }
}

static const MemoryRegionOps uart_ops = {
    .read = uart_read, .write = uart_write,
    .endianness = DEVICE_BIG_ENDIAN,
};

/* ======================================================
 * Artix-7 KBD MMIO (0x020000C0-0x020000DF) — CH9350 ハードウェアパーサ
 *   レジスタは 32bit ワード間隔 8 本 (adr[4:2] で選択)。docs/kbd-ch9350.md 確定版。
 *   +0x00 DATA R / +0x04 STATUS R / +0x08 CONTROL W / +0x0C INDEX W
 *   +0x10 KEYMAP R / +0x14 MOUSE R / +0x18 MMEVT R / +0x1C MMCUR R
 * ホスト入力は hobicom_ch9350_event / hobicom_kbd_mouse_event で直接ここへ変換。
 * DROPS (STATUS[27:24]) はフレームを介さないので常に 0。
 * ====================================================== */
static uint64_t kbd_read(void *opaque, hwaddr addr, unsigned size)
{
    HobicomState *s = opaque;
    switch (addr & 0x1c) {
    case 0x00: /* DATA: kbd イベント FIFO を 1 件 pop */
        if (s->kbd_count == 0) {
            return 0x00;
        }
        {
            uint16_t v = s->kbd_fifo[s->kbd_head];   /* [15:8]=mod [7:0]=イベント */
            s->kbd_head = (s->kbd_head + 1) % ARRAY_SIZE(s->kbd_fifo);
            s->kbd_count--;
            return v;
        }
    case 0x04: { /* STATUS */
        uint8_t m = s->hid_mod;
        uint32_t fold =
            (((m & 0x11) ? 1u : 0u) << 2) |   /* Ctrl  */
            (((m & 0x22) ? 1u : 0u) << 3) |   /* Shift */
            (((m & 0x44) ? 1u : 0u) << 4) |   /* Alt   */
            (((m & 0x88) ? 1u : 0u) << 5);    /* GUI   */
        return (s->kbd_count ? 1u : 0u)
             | (s->kbd_ovf ? 2u : 0u)
             | fold
             | ((uint32_t)m << 8)
             | ((uint32_t)s->kbd_count << 16)
             /* [27:24] DROPS = 0 */
             | (s->mm_count ? (1u << 28) : 0u)
             | (s->mm_ovf ? (1u << 29) : 0u);
    }
    case 0x0c: /* INDEX (W) — 読みは未定義、0 を返す */
        return 0;
    case 0x10: /* KEYMAP: INDEX で指したページ */
        return s->kbd_keymap[s->kbd_index & 3];
    case 0x14: { /* MOUSE: 累積デルタ + ボタン。読むとデルタをクリア */
        qatomic_set(&hobicom_guest_reads_mouse, true);
        uint32_t v = (s->mouse_btn & 0x07)
             | (((uint32_t)(uint8_t)(int8_t)s->mouse_dx) << 8)
             | (((uint32_t)(uint8_t)(int8_t)s->mouse_dy) << 16)
             | (((uint32_t)(uint8_t)(int8_t)s->mouse_wheel) << 24);
        s->mouse_dx = s->mouse_dy = s->mouse_wheel = 0;
        return v;
    }
    case 0x18: /* MMEVT: MM イベント FIFO を 1 件 pop */
        if (s->mm_count == 0) {
            return 0; /* valid=0 */
        }
        {
            uint32_t e = s->mm_fifo[s->mm_head];
            s->mm_head = (s->mm_head + 1) % ARRAY_SIZE(s->mm_fifo);
            s->mm_count--;
            return (1u << 17)                    /* valid */
                 | ((e & 0x10000u) ? (1u << 16) : 0u) /* make/break */
                 | (e & 0xffffu);                /* usage */
        }
    case 0x1c: /* MMCUR: いま押されている MM usage */
        return s->mm_cur;
    }
    return 0;
}

static void kbd_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    HobicomState *s = opaque;
    switch (addr & 0x1c) {
    case 0x08: /* CONTROL */
        if (val & 0x1) { /* ソフトリセット: 状態・両 FIFO・差分前回値・drops 全クリア */
            s->kbd_head = s->kbd_tail = s->kbd_count = 0;
            s->kbd_ovf = false;
            s->kbd_keymap[0] = s->kbd_keymap[1] = 0;
            s->kbd_keymap[2] = s->kbd_keymap[3] = 0;
            s->kbd_index = 0;
            s->hid_mod = 0;
            memset(s->hid_keys, 0, sizeof(s->hid_keys));
            s->mm_head = s->mm_tail = s->mm_count = 0;
            s->mm_ovf = false;
            s->mm_cur = 0;
            s->mouse_dx = s->mouse_dy = s->mouse_wheel = 0;
            s->mouse_btn = 0;
        }
        if (val & 0x2) { /* overflow クリア (kbd + MM、write-1-to-clear) */
            s->kbd_ovf = false;
            s->mm_ovf = false;
        }
        break;
    case 0x0c: /* INDEX */
        s->kbd_index = val & 0x3;
        break;
    default:
        break; /* 他への書き込みは無視 */
    }
}

static const MemoryRegionOps kbd_ops = {
    .read = kbd_read, .write = kbd_write,
    .endianness = DEVICE_BIG_ENDIAN,
};

/* ======================================================
 * Artix-7 UART2 MMIO (0x020000B0) — BASIC のシリアルプリンタ用
 *   +0x00 DATA   R: RX pop (空なら 0xFF) / W: TX (serial_hd(1) へ)
 *   +0x04 STATUS [0]=tx_ready(常時1) [1]=rx_avail
 *   +0x08 BAUD   分周値 (QEMU では保存のみ)
 * ====================================================== */
static int uart2_can_receive(void *opaque)
{
    HobicomState *s = opaque;
    return sizeof(s->uart2_rx_fifo) - s->uart2_rx_count;
}
static void uart2_receive(void *opaque, const uint8_t *buf, int size)
{
    HobicomState *s = opaque;
    for (int i = 0; i < size && s->uart2_rx_count < sizeof(s->uart2_rx_fifo); i++) {
        s->uart2_rx_fifo[s->uart2_rx_tail] = buf[i];
        s->uart2_rx_tail = (s->uart2_rx_tail + 1) & 0x3f;
        s->uart2_rx_count++;
    }
}
static uint64_t uart2_read(void *opaque, hwaddr addr, unsigned size)
{
    HobicomState *s = opaque;
    switch (addr) {
    case 0x00:
        if (s->uart2_rx_count == 0) {
            return 0xff;
        }
        {
            uint8_t v = s->uart2_rx_fifo[s->uart2_rx_head];
            s->uart2_rx_head = (s->uart2_rx_head + 1) & 0x3f;
            s->uart2_rx_count--;
            return v;
        }
    case 0x04: return 1u | (s->uart2_rx_count ? 2u : 0u);
    case 0x08: return s->uart2_baud_div;
    }
    return 0;
}
static void uart2_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    HobicomState *s = opaque;
    if (addr == 0x00) {
        uint8_t b = val & 0xff;
        qemu_chr_fe_write_all(&s->uart2_chr, &b, 1);
    } else if (addr == 0x08) {
        s->uart2_baud_div = (uint32_t)val;
    }
}
static const MemoryRegionOps uart2_ops = {
    .read = uart2_read, .write = uart2_write,
    .endianness = DEVICE_BIG_ENDIAN,
};

/* ======================================================
 * オーディオコールバック
 *
 * QEMUオーディオが出力バッファを必要とするとき呼ばれる。
 * 信号経路:
 *   melodic = sat16(FM + PSG)
 *   sample  = sat16(PCM + DAC)
 *   route_mode [1:0] に応じて biquad (2段) に通す/バイパス
 *     0: 両方bypass   1: melodic→biq, sample bypass
 *     2: sample→biq, melodic bypass   3: 両方→biq
 *   final = sat16((biquad_out + bypass) >>> 1)
 * サンプルフォーマット: mono, int16, AUDIO_FREQ Hz
 * ====================================================== */
static inline int16_t sat16(int32_t v)
{
    if (v >  32767) return  32767;
    if (v < -32768) return -32768;
    return (int16_t)v;
}

/* biquad_process は audio_ctrl_ops 近傍で定義 (前方宣言) */
static int16_t biquad_process(HobicomAudio *a, int bstage, int32_t x);

static void hobicom_audio_callback(void *opaque, int free_bytes)
{
    HobicomState *s = opaque;
    HobicomAudio *a = &s->audio;
    int n_samples = free_bytes / sizeof(int16_t);

    if (!a->voice || n_samples <= 0) return;

    int16_t *buf = g_malloc(n_samples * sizeof(int16_t));

    /* PCM のサンプル置き場: zero = SDRAM / Artix-7 = DDR3 (どちらも語アドレス) */
    uint8_t *sdram_ptr = memory_region_get_ram_ptr(s->artix ? s->ddr3 : &s->sdram);

    bool pcm_playing = (a->pcm_ctrl & 1) && (a->pcm_word_pos < a->pcm_end);
    bool pcm_bit16   = (a->pcm_ctrl >> 3) & 1;
    bool pcm_rate16k = (a->pcm_ctrl >> 2) & 1;
    uint32_t pcm_rate = pcm_rate16k ? 16000 : 8000;
    int pcm_subs_per_word = pcm_bit16 ? 2 : 4;

    uint16_t pk_final = 0, pk_vm = 0, pk_psg = 0, pk_dac = 0;
#define PK(dst, v) do { int _a = (v) < 0 ? -(v) : (v); \
                        if (_a > (dst)) (dst) = (_a > 32767 ? 32767 : _a); } while (0)

    for (int i = 0; i < n_samples; i++) {
        /* メロディックグループ = FM + PSG を signed 合算・飽和 */
        /* emu2413 の出力は実機 (VM2413 → parts/vm2413-audio の vm2413_accum: 72 サイクルの和を 8 倍して 16bit に
         * 飽和) の約 5.4 分の 1 だった (DOOM の音楽を同じ playdemo で測って、PEAK_VM の 100ms ごとの平均が実機 22248、
         * QEMU 4095。2026-11-06)。5.5 倍して飽和させる */
        int32_t fm  = sat16((int32_t)OPLL_calc(a->opll) * 11 / 2);
        int32_t psg = (int32_t)SN76489_calc(a->psg);
        int16_t melodic = sat16(fm + psg);
        PK(pk_vm, fm);
        PK(pk_psg, psg);

        /* サンプルグループ = PCM + DAC */
        int16_t pcm_sample = 0;
        uint64_t pcm_byte = (uint64_t)a->pcm_word_pos * 4;
        if (s->artix) {
            pcm_byte &= s->ddr3_mask;   /* DDR3 窓は実容量で折り返す (語境界は保たれる) */
        }
        if (pcm_playing && pcm_byte + 3 < (s->artix ? s->ddr3_size : SDRAM_SIZE)) {
            uint32_t word = ldl_be_p(sdram_ptr + pcm_byte);
            if (pcm_bit16) {
                pcm_sample = (a->pcm_sub == 0) ?
                    (int16_t)(word >> 16) : (int16_t)(word & 0xffff);
            } else {
                int shift = (3 - a->pcm_sub) * 8;
                uint8_t u8 = (word >> shift) & 0xff;
                pcm_sample = ((int16_t)u8 - 0x80) << 8;
            }

            a->pcm_frac += pcm_rate;
            if (a->pcm_frac >= AUDIO_FREQ) {
                a->pcm_frac -= AUDIO_FREQ;
                a->pcm_sub++;
                if (a->pcm_sub >= pcm_subs_per_word) {
                    a->pcm_sub = 0;
                    a->pcm_word_pos++;
                    if (a->pcm_word_pos >= a->pcm_end) {
                        if (a->pcm_ctrl & 2) {
                            a->pcm_word_pos = a->pcm_start;
                        } else {
                            a->pcm_ctrl &= ~(uint32_t)1;
                            pcm_playing = false;
                        }
                    }
                }
            }
        }
        int16_t sample = sat16((int32_t)pcm_sample + a->dac_val);
        PK(pk_dac, sample);

        /* biquad ルーティング。bypass は飽和させずに足し、最後に >>> 1 (実機 audio_top.v の sum18。前は先に
         * 16bit に飽和させていて、大きい音が実機より早く頭打ちになった) */
        int16_t biq_in;
        int32_t bypass;
        switch (a->route_mode) {
        case 0: biq_in = 0;                            bypass = (int32_t)melodic + sample; break;
        case 1: biq_in = melodic;                      bypass = sample;  break;
        case 2: biq_in = sample;                       bypass = melodic; break;
        default:biq_in = sat16((int32_t)melodic + sample); bypass = 0;       break;
        }

        /* 2段カスケード */
        int16_t biq_out = biquad_process(a, 0, biq_in);
        biq_out         = biquad_process(a, 1, biq_out);

        /* 最終 mix = (biquad_out + bypass) >>> 1 */
        int32_t mix = ((int32_t)biq_out + bypass) >> 1;   /* 17bit 以内なので >>> 1 で 16bit に収まる */
        buf[i] = sat16(mix);
        PK(pk_final, buf[i]);
    }
#undef PK

    /* ピーク: 前回読まれてからの最大を保持 (読み出しでクリア) */
    if (pk_final > a->pk_final) a->pk_final = pk_final;
    if (pk_vm    > a->pk_vm)    a->pk_vm    = pk_vm;
    if (pk_psg   > a->pk_psg)   a->pk_psg   = pk_psg;
    if (pk_dac   > a->pk_dac)   a->pk_dac   = pk_dac;

    AUD_write(a->voice, buf, n_samples * sizeof(int16_t));
    g_free(buf);
}

/* ======================================================
 * CPU DACレジスタ MMIO (0x03000000)
 * signed 16-bit: 0x0000=無音、上位16bitに値を乗せて32bit書き込み
 * ====================================================== */
static void dac_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    HobicomState *s = opaque;
    s->audio.dac_val = (int16_t)(val >> 16);
}
static uint64_t dac_read(void *opaque, hwaddr addr, unsigned size)
{ return 0; }

static const MemoryRegionOps dac_ops = {
    .read  = dac_read,
    .write = dac_write,
    .endianness = DEVICE_BIG_ENDIAN,
};

/* ======================================================
 * FM音源 MMIO (0x03000010)
 * フォーマット: DATO[15:0] = {reg_addr[7:0], reg_data[7:0]}
 * FIFOで即ACK → エミュでも遅延なしで渡す
 * ====================================================== */
static void fm_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    HobicomState *s = opaque;
    uint8_t reg  = (val >> 8) & 0xff;
    uint8_t data = (val)      & 0xff;
    OPLL_writeReg(s->audio.opll, reg, data);
}
static uint64_t fm_read(void *opaque, hwaddr addr, unsigned size)
{ return 0; }

static const MemoryRegionOps fm_ops = {
    .read  = fm_read,
    .write = fm_write,
    .endianness = DEVICE_BIG_ENDIAN,
};

/* ======================================================
 * PSG MMIO (0x03000014)
 * フォーマット: DATO[15:0] = {first_byte[7:0], second_byte[7:0]}
 * SN76489は1バイトずつ書き込むプロトコルなので2バイト順に処理
 * ====================================================== */
static void psg_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    HobicomState *s = opaque;
    uint8_t first  = (val >> 8) & 0xff;
    uint8_t second = (val)      & 0xff;
    SN76489_write(s->audio.psg, first);
    SN76489_write(s->audio.psg, second);
}
static uint64_t psg_read(void *opaque, hwaddr addr, unsigned size)
{ return 0; }

static const MemoryRegionOps psg_ops = {
    .read  = psg_read,
    .write = psg_write,
    .endianness = DEVICE_BIG_ENDIAN,
};

/* ======================================================
 * AUDIO_CTRL + Biquad 係数 MMIO (0x03000040-0x03000068)
 *   +0x00 AUDIO_CTRL [31:16]書き込み: [1:0]route_mode, [2]clear
 *   +0x04 段A b0  (Q2.14 signed, [31:16])
 *   +0x08 段A b1
 *   +0x0C 段A b2
 *   +0x10 段A a1
 *   +0x14 段A a2
 *   +0x18 段B b0
 *   +0x1C 段B b1
 *   +0x20 段B b2
 *   +0x24 段B a1
 *   +0x28 段B a2
 * ====================================================== */
static int16_t biquad_process(HobicomAudio *a, int bstage, int32_t x)
{
    int16_t b0, b1, b2, a1, a2;
    int32_t *x1p, *x2p, *y1p, *y2p;
    if (bstage == 0) {
        b0 = a->biq_a.b0; b1 = a->biq_a.b1; b2 = a->biq_a.b2;
        a1 = a->biq_a.a1; a2 = a->biq_a.a2;
        x1p = &a->biq_a.x1; x2p = &a->biq_a.x2;
        y1p = &a->biq_a.y1; y2p = &a->biq_a.y2;
    } else {
        b0 = a->biq_b.b0; b1 = a->biq_b.b1; b2 = a->biq_b.b2;
        a1 = a->biq_b.a1; a2 = a->biq_b.a2;
        x1p = &a->biq_b.x1; x2p = &a->biq_b.x2;
        y1p = &a->biq_b.y1; y2p = &a->biq_b.y2;
    }
    int64_t acc = (int64_t)b0 * x
                + (int64_t)b1 * (*x1p)
                + (int64_t)b2 * (*x2p)
                - (int64_t)a1 * (*y1p)
                - (int64_t)a2 * (*y2p);
    int64_t y = acc >> 14;
    if (y >  32767) y =  32767;
    if (y < -32768) y = -32768;
    *x2p = *x1p; *x1p = x;
    *y2p = *y1p; *y1p = (int32_t)y;
    return (int16_t)y;
}

static void audio_ctrl_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    HobicomState *s = opaque;
    HobicomAudio *a = &s->audio;
    uint16_t w = (uint16_t)(val & 0xffff); /* DATO[15:0] 下位16bit */

    switch (addr) {
    case 0x00: /* AUDIO_CTRL */
        a->route_mode = w & 0x3;
        if (w & 0x4) {
            /* clear pulse: biquad 履歴ゼロクリア */
            a->biq_a.x1 = a->biq_a.x2 = a->biq_a.y1 = a->biq_a.y2 = 0;
            a->biq_b.x1 = a->biq_b.x2 = a->biq_b.y1 = a->biq_b.y2 = 0;
        }
        break;
    /* Stage A */
    case 0x04: a->biq_a.b0 = (int16_t)w; break;
    case 0x08: a->biq_a.b1 = (int16_t)w; break;
    case 0x0C: a->biq_a.b2 = (int16_t)w; break;
    case 0x10: a->biq_a.a1 = (int16_t)w; break;
    case 0x14: a->biq_a.a2 = (int16_t)w; break;
    /* Stage B */
    case 0x18: a->biq_b.b0 = (int16_t)w; break;
    case 0x1C: a->biq_b.b1 = (int16_t)w; break;
    case 0x20: a->biq_b.b2 = (int16_t)w; break;
    case 0x24: a->biq_b.a1 = (int16_t)w; break;
    case 0x28: a->biq_b.a2 = (int16_t)w; break;
    }
}

static uint64_t audio_ctrl_read(void *opaque, hwaddr addr, unsigned size)
{
    HobicomState *s = opaque;
    HobicomAudio *a = &s->audio;
    /* biquad_wb.sv に合わせて符号拡張 (Q2.14 signed → 32bit) */
    switch (addr) {
    case 0x00: return a->route_mode & 0x3;
    case 0x04: return (uint32_t)(int32_t)a->biq_a.b0;
    case 0x08: return (uint32_t)(int32_t)a->biq_a.b1;
    case 0x0C: return (uint32_t)(int32_t)a->biq_a.b2;
    case 0x10: return (uint32_t)(int32_t)a->biq_a.a1;
    case 0x14: return (uint32_t)(int32_t)a->biq_a.a2;
    case 0x18: return (uint32_t)(int32_t)a->biq_b.b0;
    case 0x1C: return (uint32_t)(int32_t)a->biq_b.b1;
    case 0x20: return (uint32_t)(int32_t)a->biq_b.b2;
    case 0x24: return (uint32_t)(int32_t)a->biq_b.a1;
    case 0x28: return (uint32_t)(int32_t)a->biq_b.a2;
    }
    return 0;
}

static const MemoryRegionOps audio_ctrl_ops = {
    .read  = audio_ctrl_read,
    .write = audio_ctrl_write,
    .endianness = DEVICE_BIG_ENDIAN,
};

/* ======================================================
 * PCMプレイヤー MMIO (0x03000004)
 * ====================================================== */
static void pcm_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    HobicomState *s = opaque;
    HobicomAudio *a = &s->audio;
    switch (addr) {
    case 0x00:
        a->pcm_ctrl = val & 0x0f;  /* bit4(playing)は読み出し専用 */
        if (val & 1) {
            /* play開始: 再生位置をpcm_startにリセット */
            a->pcm_word_pos = a->pcm_start;
            a->pcm_sub  = 0;
            a->pcm_frac = 0;
        }
        break;
    /* [26:0] 32bit 語アドレス = DDR3 全域 512MB (2026-09-08、旧 [22:0] は先頭 32MB) */
    case 0x04: a->pcm_start = val & 0x7ffffff; break;
    case 0x08: a->pcm_end   = val & 0x7ffffff; break;
    }
}
static uint64_t pcm_read(void *opaque, hwaddr addr, unsigned size)
{
    HobicomState *s = opaque;
    HobicomAudio *a = &s->audio;
    switch (addr) {
    case 0x00: {
        bool playing = (a->pcm_ctrl & 1) && (a->pcm_word_pos < a->pcm_end);
        return a->pcm_ctrl | (playing ? 0x10 : 0);
    }
    case 0x04: return a->pcm_start;   /* 書いた値を読み戻せること */
    case 0x08: return a->pcm_end;
    }
    return 0;
}

static const MemoryRegionOps pcm_ops = {
    .read  = pcm_read,
    .write = pcm_write,
    .endianness = DEVICE_BIG_ENDIAN,
};

/* ======================================================
 * VRAM 16bit エイリアス MMIO (0x08000000, 0x09000000)
 * 1 halfword = 2 pixels: upper byte → plane N, lower byte → plane N+1
 * ====================================================== */
typedef struct { uint8_t *v0; uint8_t *v1; } Vram16Pair;

static void vram16_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    Vram16Pair *p = opaque;
    if (addr / 2 < VRAM_BYTES) {
        size_t idx = addr / 2;
        p->v0[idx] = (val >> 8) & 0xff;
        p->v1[idx] =  val       & 0xff;
    }
}
static uint64_t vram16_read(void *opaque, hwaddr addr, unsigned size)
{
    Vram16Pair *p = opaque;
    if (addr / 2 < VRAM_BYTES) {
        size_t idx = addr / 2;
        return ((uint16_t)p->v0[idx] << 8) | p->v1[idx];
    }
    return 0;
}
static const MemoryRegionOps vram16_ops = {
    .read  = vram16_read,
    .write = vram16_write,
    .valid = { .min_access_size = 2, .max_access_size = 4 },
    .impl  = { .min_access_size = 2, .max_access_size = 2 },
    .endianness = DEVICE_BIG_ENDIAN,
};

/* ======================================================
 * TRAM MMIO (0x0A000000 - 0x0A030000)
 * 1 word = 1文字コード (char_mode) or ビットプレーン (非char_mode)
 * ====================================================== */
typedef struct { uint32_t *tram; } TramCtx;

static void tram_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    TramCtx *t = opaque;
    size_t idx = addr / 4;
    if (idx < TRAM_WIDE_SIZE) {
        t->tram[idx] = (uint32_t)val;
    }
}
static uint64_t tram_read(void *opaque, hwaddr addr, unsigned size)
{
    TramCtx *t = opaque;
    size_t idx = addr / 4;
    if (idx < TRAM_WIDE_SIZE) {
        return t->tram[idx];
    }
    return 0;
}
static const MemoryRegionOps tram_ops = {
    .read  = tram_read,
    .write = tram_write,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .endianness = DEVICE_BIG_ENDIAN,
};

/* ======================================================
 * VRAM DMA (SDRAM→VRAM ブロック転送)
 * 実機は vblank 期間中のみ書き込むが、QEMU では同期的に即完遂させる。
 * (busy は常時 0 を返す)
 * ====================================================== */
static void hobicom_dma_execute(HobicomState *s)
{
    HobicomVideo *v = &s->video;
    uint32_t src   = s->video.dma_src;
    uint32_t dst   = s->video.dma_dst;
    uint32_t ctrl  = s->video.dma_ctrl;

    int height = (dst >> 24) & 0xff;
    int width  = (dst >> 16) & 0xff;
    int dst_y  = (dst >>  8) & 0xff;
    int dst_x  =  dst        & 0xff;

    uint8_t trans_idx = (ctrl >> 24) & 0xff;
    int     stride    = (ctrl >>  8) & 0xffff;
    bool    mode16    = (ctrl >>  4) & 0x1;
    int     plane     = (ctrl >>  2) & 0x3;
    bool    trans_en  = (ctrl >>  1) & 0x1;
    bool    clip      =  ctrl        & 0x1;

    uint8_t *sdram_ptr = memory_region_get_ram_ptr(&s->sdram);
    uint32_t sdram_sz  = SDRAM_SIZE;

    if (!mode16) {
        /* 8bit: 1 画素 = 1 バイト → vram[plane] */
        uint8_t *vram_ptr = memory_region_get_ram_ptr(&s->io_vram[plane]);
        for (int r = 0; r < height; r++) {
            int dy = dst_y + r;
            if (dy >= LCD_H) break;
            uint32_t row_src = src + (uint32_t)r * (uint32_t)stride;
            for (int c = 0; c < width; c++) {
                int dx = dst_x + c;
                if (clip && dx >= LCD_W) continue;
                if (dx >= LCD_W) continue;
                uint32_t so = row_src + (uint32_t)c;
                if (so >= sdram_sz) continue;
                uint8_t px = sdram_ptr[so];
                if (trans_en && px == trans_idx) continue;
                vram_ptr[dy * LCD_W + dx] = px;
            }
        }
    } else {
        /* 16bit: 1 画素 = 2 バイト (RGB565 big-endian)
         *   hi → vram[plane], lo → vram[plane+1]
         *   透過判定は 16bit 値 == 0x0000 */
        int plane_hi = plane & 3;
        int plane_lo = (plane + 1) & 3;
        uint8_t *vram_hi = memory_region_get_ram_ptr(&s->io_vram[plane_hi]);
        uint8_t *vram_lo = memory_region_get_ram_ptr(&s->io_vram[plane_lo]);
        for (int r = 0; r < height; r++) {
            int dy = dst_y + r;
            if (dy >= LCD_H) break;
            uint32_t row_src = src + (uint32_t)r * (uint32_t)stride;
            for (int c = 0; c < width; c++) {
                int dx = dst_x + c;
                if (clip && dx >= LCD_W) continue;
                if (dx >= LCD_W) continue;
                uint32_t so = row_src + (uint32_t)c * 2;
                if (so + 1 >= sdram_sz) continue;
                uint8_t hi = sdram_ptr[so];
                uint8_t lo = sdram_ptr[so + 1];
                if (trans_en && hi == 0 && lo == 0) continue;
                vram_hi[dy * LCD_W + dx] = hi;
                vram_lo[dy * LCD_W + dx] = lo;
            }
        }
    }
    v->fb_dirty = true;
}

/* ======================================================
 * VCR MMIO (0x0B000000)
 * 書き込みフォーマット: *(uint32_t*)addr = (uint16_t)value << 16
 *   ただし DMA 系レジスタ (0xB0-0xBC) は 32bit 値をそのまま書く
 * ====================================================== */
static void vcr_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    HobicomState *s = opaque;
    HobicomVideo *v = &s->video;
    uint16_t w = (uint16_t)(val >> 16); /* 上位16bitが有効値 */

    if (off >= VCR_TXT_PAL_BASE && off < VCR_TXT_PAL_BASE + 16 * 4) {
        int idx = (off - VCR_TXT_PAL_BASE) / 4;
        v->txt_pal[idx] = w;
        return;
    }

    if (off >= VCR_SCROLL_BASE && off < VCR_SCROLL_BASE + NUM_VRAM_PLANES * 4) {
        int idx = (off - VCR_SCROLL_BASE) / 4;
        v->scroll_xy[idx] = w;
        return;
    }

    switch (off) {
    case VCR_IMG_CFG:
        v->img_cfg    = w & 0x03;          /* [1:0]: 16bitペアモード */
        v->plane_mode = (w >> 2) & 0x03;   /* [3:2]: プレーン結合モード */
        break;
    case VCR_LAYER_ORDER: v->layer_order   = (uint32_t)w; break;
    case VCR_LAYER_VIS:   v->layer_visible = (uint8_t)w; break;
    case VCR_BG_COLOR:    v->bg_color      = w; break;
    case VCR_IMG0_TRANS + 0: v->img_trans[0] = (uint8_t)w; break;
    case VCR_IMG0_TRANS + 4: v->img_trans[1] = (uint8_t)w; break;
    case VCR_IMG0_TRANS + 8: v->img_trans[2] = (uint8_t)w; break;
    case VCR_IMG0_TRANS +12: v->img_trans[3] = (uint8_t)w; break;
    case VCR_IMG01_TRANS: v->img16_trans[0] = w; break;
    case VCR_IMG23_TRANS: v->img16_trans[1] = w; break;
    case VCR_TXT_MODE:    v->txt_mode       = (uint8_t)w; break;
    case VCR_CHAR_PLANE:
        v->char_plane      = (uint8_t)(w & 3);
        v->wide_char_mode  = (w >> 2) & 1;
        break;
    case VCR_CHAR_SCROLL:
        v->char_scroll_x   = (uint8_t)(w & 0x1f);
        v->char_scroll_y   = (uint8_t)((w >> 8) & 0x1f);
        break;
    case VCR_DMA_SRC:   v->dma_src  = (uint32_t)val; break;
    case VCR_DMA_DST:   v->dma_dst  = (uint32_t)val; break;
    case VCR_DMA_CTRL:  v->dma_ctrl = (uint32_t)val; break;
    case VCR_DMA_START: hobicom_dma_execute(s); break;
    default: break;
    }
}
static uint64_t vcr_read(void *opaque, hwaddr off, unsigned size)
{
    /* DMA_BUSY: QEMUでは同期完遂させるので常に0 (idle) */
    if (off == VCR_DMA_START) return 0;
    return 0;
}

static const MemoryRegionOps vcr_ops = {
    .read  = vcr_read,
    .write = vcr_write,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .endianness = DEVICE_BIG_ENDIAN,
};

/* ======================================================
 * パレット MMIO (0x0B010000 - 0x0B040000)
 * 書き込みフォーマット: *(uint32_t*)(base + idx*4) = (uint16_t)rgb565 << 16
 * ====================================================== */
typedef struct { uint16_t *pal; } PalCtx;

static void pal_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    PalCtx *p = opaque;
    size_t idx = addr / 4;
    if (idx < PAL_ENTRIES) {
        p->pal[idx] = (uint16_t)(val >> 16);
    }
}
static uint64_t pal_read(void *opaque, hwaddr addr, unsigned size)
{
    PalCtx *p = opaque;
    size_t idx = addr / 4;
    if (idx < PAL_ENTRIES) {
        return (uint32_t)p->pal[idx] << 16;
    }
    return 0;
}
static const MemoryRegionOps pal_ops = {
    .read  = pal_read,
    .write = pal_write,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .endianness = DEVICE_BIG_ENDIAN,
};

/* ======================================================
 * ビデオコンポジター
 * ======================================================
 *
 * レイヤー合成順序: layer_order [14:12]=最前面 ... [2:0]=最背面
 *   ID: 0=Img0, 1=Img1, 2=Img2, 3=Img3, 4=Txt
 *
 * 8bppモード: パレット[index] → RGB565, index==img_trans[n] → 透過
 * 16bitモード: VRAM[hi]<<8|VRAM[lo] → RGB565直接, 透過色比較
 * Txt(char)モード: TRAM[char_plane][row*16+col] = char_code
 *                  フォントROM → txt_pal[char_plane+1]で着色
 * ====================================================== */

/* RGB565 → ARGB8888 変換 */
static inline uint32_t rgb565_to_argb(uint16_t c)
{
    uint32_t r = ((c >> 11) & 0x1f) * 255 / 31;
    uint32_t g = ((c >>  5) & 0x3f) * 255 / 63;
    uint32_t b = ((c)       & 0x1f) * 255 / 31;
    return 0xff000000u | (r << 16) | (g << 8) | b;
}

/* ピクセルを合成: 下レイヤーのARGBに上レイヤーの色を乗算（透過なし=上書き）*/
static inline uint32_t blend_pixel(uint32_t base, uint32_t overlay,
                                   bool transparent)
{
    return transparent ? base : overlay;
}

static void hobicom_composite_frame_artix(HobicomState *s); /* 前方宣言 (定義は下) */

static void hobicom_composite_frame(HobicomState *s)
{
    HobicomVideo *v = &s->video;
    bool mode16_01 = (v->img_cfg & 1) != 0;
    bool mode16_23 = (v->img_cfg & 2) != 0;

    /* VRAM は QEMU管理RAM: memory_region_get_ram_ptr で実ポインタ取得 */
    uint8_t *vram_ptr[NUM_VRAM_PLANES];
    for (int i = 0; i < NUM_VRAM_PLANES; i++) {
        vram_ptr[i] = memory_region_get_ram_ptr(&s->io_vram[i]);
    }

    /* デフォルトのZ順序: Txt>Img3>Img2>Img1>Img0 */
    uint32_t order = v->layer_order;
    if (order == 0) {
        order = (4u<<12)|(3u<<9)|(2u<<6)|(1u<<3)|0u; /* default */
    }

    /* 5レイヤーを順序配列に展開 (インデックス0=最前面) */
    int layers[5];
    for (int i = 0; i < 5; i++) {
        layers[i] = (int)((order >> ((4 - i) * 3)) & 7);
    }

    uint32_t *fb = v->fb;

    for (int py = 0; py < LCD_H; py++) {
        for (int px = 0; px < LCD_W; px++) {
            uint32_t pixel = rgb565_to_argb(v->bg_color);

            /* 背面(layers[4])から前面(layers[0])の順に描画 */
            for (int li = 4; li >= 0; li--) {
                int id = layers[li];
                if (id < 0 || id > 4) continue;

                /* 可視チェック */
                if (!(v->layer_visible & (1u << id))) continue;

                if (id < 4) {
                    /* 画像レイヤー: plane_mode によってソース座標計算が変わる */
                    uint16_t color;
                    bool transp;

                    if (v->plane_mode == 0) {
                        /* 独立モード: 各プレーン128×160、scroll_xy[id] でスクロール */
                        int pn = id;
                        bool is_16bit = (pn <= 1) ? mode16_01 : mode16_23;
                        if (is_16bit) {
                            int pi = pn & 2;
                            if (pn & 1) continue; /* 奇数プレーンはスキップ */
                            int lx = (px + (v->scroll_xy[pi] & 0x7f)) % LCD_W;
                            int ly = (py + (v->scroll_xy[pi] >> 8)) % LCD_H;
                            uint8_t hi = vram_ptr[pi  ][ly * LCD_W + lx];
                            uint8_t lo = vram_ptr[pi+1][ly * LCD_W + lx];
                            color = ((uint16_t)hi << 8) | lo;
                            uint16_t tc = (pi == 0) ? v->img16_trans[0] : v->img16_trans[1];
                            transp = (color == tc);
                        } else {
                            int lx = (px + (v->scroll_xy[pn] & 0x7f)) % LCD_W;
                            int ly = (py + (v->scroll_xy[pn] >> 8)) % LCD_H;
                            uint8_t vidx = vram_ptr[pn][ly * LCD_W + lx];
                            transp = (vidx == v->img_trans[pn]);
                            color  = v->palette[pn][vidx];
                        }
                    } else if (v->plane_mode == 1) {
                        /* 2枚横結合: Img0+1→256×160, Img2+3→256×160
                         * 奇数IDスロット (Img1/Img3) はスキップ */
                        if (id & 1) continue;
                        int pair = id; /* 0 or 2 */
                        int lx = (px + (v->scroll_xy[pair] & 0xff)) & 0xff; /* 8bit X */
                        int ly = (py + (v->scroll_xy[pair] >> 8)) % LCD_H;
                        int pn = pair + (lx >= LCD_W ? 1 : 0);
                        uint8_t vidx = vram_ptr[pn][ly * LCD_W + (lx & (LCD_W - 1))];
                        transp = (vidx == v->img_trans[pn]);
                        color  = v->palette[pn][vidx];
                    } else if (v->plane_mode == 2) {
                        /* 4枚縦横結合: 256×256論理画面 (Yラップ256、320フルは未対応)
                         * Img0スロットのみ使用 */
                        if (id != 0) continue;
                        int lx = (px + (v->scroll_xy[0] & 0xff)) & 0xff;
                        int ly = (py + (v->scroll_xy[0] >> 8)) & 0xff;
                        bool bottom = (ly >= LCD_H);
                        int vram_y  = bottom ? ly - LCD_H : ly;
                        if (vram_y >= LCD_H) continue; /* 範囲外 */
                        int pn = (bottom ? 2 : 0) + (lx >= LCD_W ? 1 : 0);
                        uint8_t vidx = vram_ptr[pn][vram_y * LCD_W + (lx & (LCD_W - 1))];
                        transp = (vidx == v->img_trans[pn]);
                        color  = v->palette[pn][vidx];
                    } else {
                        continue;
                    }
                    pixel = blend_pixel(pixel, rgb565_to_argb(color), transp);
                } else {
                    /* テキストレイヤー: 4面合成 (plane0=最前, plane3=最背)
                     * txt_mode bit0 (char_mode): 1ならchar_plane指定面だけfont ROM経由、
                     *                            0なら全面1bpp bitmap
                     * txt_mode bit1 (overlay_mode):
                     *   1 = プレーン個別重ね合わせ (前面lit優先, 色=txt_pal[plane+1])
                     *   0 = 4bit合成 (plane0=bit0..plane3=bit3 → txt_pal[idx], idx=0透過) */
                    int fx  = px % FONT_W;
                    int fy  = py % FONT_H;
                    int col, row;
                    int stride;
                    if (v->wide_char_mode) {
                        /* wide: 32×32 論理グリッド、スクロール可 */
                        col = ((px / FONT_W) + v->char_scroll_x) & 0x1f;
                        row = ((py / FONT_H) + v->char_scroll_y) & 0x1f;
                        stride = TRAM_WIDE_COLS;
                    } else {
                        /* non-wide: 16×20、スクロール無効、TRAM stride=16 */
                        col = px / FONT_W;
                        row = py / FONT_H;
                        stride = TRAM_COLS;
                    }
                    int word_idx = py * 4 + (px >> 5);
                    int bit_shift = 31 - (px & 31);

                    bool lit_bits[4];
                    for (int tp = 0; tp < 4; tp++) {
                        bool is_char = (v->txt_mode & 1) && (tp == v->char_plane);
                        if (is_char) {
                            uint8_t ch = (uint8_t)v->tram[tp][row * stride + col];
                            uint8_t bits = hobicom_font_rom[ch][fy];
                            lit_bits[tp] = (bits >> (7 - fx)) & 1;
                        } else {
                            uint32_t w = v->tram[tp][word_idx];
                            lit_bits[tp] = (w >> bit_shift) & 1;
                        }
                    }

                    if (v->txt_mode & 2) {
                        /* overlay モード: 前面優先 (plane0 > plane1 > plane2 > plane3)
                         * 色 = txt_pal[1<<plane]  (非overlay時のidxビット配置と一致)
                         *   plane0→[1], plane1→[2], plane2→[4], plane3→[8] */
                        static const int pal_idx[4] = { 1, 2, 4, 8 };
                        int tp;
                        for (tp = 0; tp < 4; tp++) {
                            if (lit_bits[tp]) break;
                        }
                        if (tp >= 4) continue;
                        uint16_t tc = v->txt_pal[pal_idx[tp]];
                        pixel = rgb565_to_argb(tc);
                    } else if (v->txt_mode & 1) {
                        /* char_mode 単独: いずれかのプレーンが lit なら
                         * 単色 txt_pal[1] で表示 (実機 HW と同じ) */
                        bool any_lit = lit_bits[0] || lit_bits[1]
                                    || lit_bits[2] || lit_bits[3];
                        if (!any_lit) continue;
                        pixel = rgb565_to_argb(v->txt_pal[1]);
                    } else {
                        /* ピュア bitmap: 4bit 合成 → txt_pal[0..15] */
                        int idx = (lit_bits[0] ? 1 : 0)
                                | (lit_bits[1] ? 2 : 0)
                                | (lit_bits[2] ? 4 : 0)
                                | (lit_bits[3] ? 8 : 0);
                        if (idx == 0) continue;
                        uint16_t tc = v->txt_pal[idx];
                        pixel = rgb565_to_argb(tc);
                    }
                }
            }

            /* ×4スケール書き込み */
            for (int sy = 0; sy < LCD_SCALE; sy++) {
                for (int sx = 0; sx < LCD_SCALE; sx++) {
                    int fbx = px * LCD_SCALE + sx;
                    int fby = py * LCD_SCALE + sy;
                    fb[fby * LCD_W * LCD_SCALE + fbx] = pixel;
                }
            }
        }
    }
}

/* ======================================================
 * QemuConsole コールバック
 * ====================================================== */
static void hobicom_gfx_update(void *opaque)
{
    HobicomState *s = opaque;
    HobicomVideo *v = &s->video;
    DisplaySurface *surface = qemu_console_surface(v->con);

    if (!v->fb_dirty) return;
    v->fb_dirty = false;

    uint32_t *dst = (uint32_t *)surface_data(surface);
    int dst_stride = surface_stride(surface) / 4;

    if (s->artix) {
        hobicom_composite_frame_artix(s);          /* v->fb は 320×240 */
        /* 表示は 640×480 (2×2 展開) */
        for (int y = 0; y < ARTIX_H; y++) {
            const uint32_t *src = v->fb + y * ARTIX_W;
            uint32_t *r0 = dst + (y * ARTIX_SCALE)     * dst_stride;
            uint32_t *r1 = dst + (y * ARTIX_SCALE + 1) * dst_stride;
            for (int x = 0; x < ARTIX_W; x++) {
                uint32_t p = src[x];
                r0[x * 2] = r0[x * 2 + 1] = p;
                r1[x * 2] = r1[x * 2 + 1] = p;
            }
        }
        dpy_gfx_update(v->con, 0, 0, ARTIX_W * ARTIX_SCALE, ARTIX_H * ARTIX_SCALE);
        return;
    }

    hobicom_composite_frame(s);
    int w = LCD_W * LCD_SCALE, h = LCD_H * LCD_SCALE;
    for (int y = 0; y < h; y++) {
        memcpy(dst + y * dst_stride, v->fb + y * w, w * sizeof(uint32_t));
    }
    dpy_gfx_update(v->con, 0, 0, w, h);
}

static const GraphicHwOps hobicom_gfx_ops = {
    .gfx_update = hobicom_gfx_update,
};

/* ======================================================
 * キーボード入力 → PS/2 Set2スキャンコード (0x02000000)
 *
 * キーイベントをPS/2 Set2スキャンコードに変換して ps2_reg にセットし、
 * 割込みベクタ 0x43 (level=5) を発行する。
 *
 * FCコントローラーはUSBゲームパッドで操作 (hobicom_joy_cb参照)。
 * ====================================================== */
static void hobicom_input_event(DeviceState *dev, QemuConsole *src,
                                InputEvent *evt)
{
    HobicomState *s = g_hobicom;
    (void)dev; (void)src;
    if (!s) return;
    if (evt->type != INPUT_EVENT_KIND_KEY) return;

    InputKeyEvent *key = evt->u.key.data;
    bool up = !key->down; /* break=1, make=0 */
    if (key->key->type != KEY_VALUE_KIND_QCODE) return;

    QKeyCode qcode = key->key->u.qcode.data;
    if (qcode >= Q_KEY_CODE__MAX) return;

    uint16_t atset2 = qemu_input_map_qcode_to_atset2[qcode];
    if (atset2 == 0) return; /* マップなし */

    bool extended = (atset2 >> 8) == 0xe0;
    uint8_t scan  = atset2 & 0xff;

    s->ps2_reg = (uint16_t)((extended ? (1u << 9) : 0u) |
                             (up       ? (1u << 8) : 0u) |
                             scan);
    hobicom_raise_irq(s, PS2_VECTOR, PS2_LEVEL);
}

static const QemuInputHandler hobicom_input_handler = {
    .name  = "hobicom keyboard",
    .mask  = INPUT_EVENT_MASK_KEY,
    .event = hobicom_input_event,
};

/* ======================================================
 * USBゲームパッドポーリング → FCコントローラー
 * ビット: 7=A 6=B 5=SEL 4=STA 3=UP 2=DOWN 1=LEFT 0=RIGHT
 * (1=押し、Active-High)。2 台まで: 1 台目 → PAD0 (fc_state[0])、2 台目 → PAD1 (fc_state[1])
 * ====================================================== */
#ifdef CONFIG_SDL
/* SDL のデバイス番号 i がもうどこかのスロットで開いてあるか */
static bool hobicom_joy_in_use(HobicomState *s, int i)
{
    SDL_JoystickID id = SDL_JoystickGetDeviceInstanceID(i);
    for (int k = 0; k < 2; k++) {
        SDL_Joystick *js = s->pad[k].gamepad
                         ? SDL_GameControllerGetJoystick(s->pad[k].gamepad)
                         : s->pad[k].joystick;
        if (js && SDL_JoystickInstanceID(js) == id) {
            return true;
        }
    }
    return false;
}

/* 1 台ぶんを FC のビットにする */
static uint8_t hobicom_joy_read(HobicomState *s, int k)
{
    uint8_t fc = 0x00; /* 全ボタン離し (active-HIGH: 1=押し) */

    if (s->pad[k].gamepad) {
        SDL_GameController *gc = s->pad[k].gamepad;
        /* SDL GameController API: 標準マッピングで読み出し */
#define BTN(sdlbtn, bit) \
        if (SDL_GameControllerGetButton(gc, sdlbtn)) fc |= (1u << (bit))
        BTN(SDL_CONTROLLER_BUTTON_DPAD_UP,    3);
        BTN(SDL_CONTROLLER_BUTTON_DPAD_DOWN,  2);
        BTN(SDL_CONTROLLER_BUTTON_DPAD_LEFT,  1);
        BTN(SDL_CONTROLLER_BUTTON_DPAD_RIGHT, 0);
        BTN(SDL_CONTROLLER_BUTTON_A,          7);
        BTN(SDL_CONTROLLER_BUTTON_B,          6);
        BTN(SDL_CONTROLLER_BUTTON_BACK,       5); /* BACK → SELECT */
        BTN(SDL_CONTROLLER_BUTTON_START,      4);
#undef BTN
    } else if (s->pad[k].joystick) {
        SDL_Joystick *js = s->pad[k].joystick;
        /* Joystick API フォールバック (セガサターン USB パッド向け)
         * 十字キー: ハットスイッチ0
         * A/B: ボタン0/1
         * START: 最後のボタン (ボタン8など)
         * SELECT: 最後から2番目 (Rボタンなど) */
        int nhats = SDL_JoystickNumHats(js);
        Uint8 hat = nhats > 0 ? SDL_JoystickGetHat(js, 0) : 0;
        if (hat & SDL_HAT_UP)    fc |= (1u << 3);
        if (hat & SDL_HAT_DOWN)  fc |= (1u << 2);
        if (hat & SDL_HAT_LEFT)  fc |= (1u << 1);
        if (hat & SDL_HAT_RIGHT) fc |= (1u << 0);

        int nbtns = SDL_JoystickNumButtons(js);
#define JBTN(idx, bit) \
        if ((idx) >= 0 && (idx) < nbtns && \
            SDL_JoystickGetButton(js, idx)) fc |= (1u << (bit))
        JBTN(0,          7); /* ボタン0 → FC A */
        JBTN(1,          6); /* ボタン1 → FC B */
        JBTN(nbtns - 1,  4); /* 最後 (START) → FC START */
        JBTN(nbtns - 2,  5); /* その前 (R) → FC SELECT */
#undef JBTN

        /* 変化があったボタン/ハットをデバッグ出力 */
        uint32_t cur_btns = 0;
        for (int i = 0; i < nbtns && i < 32; i++) {
            if (SDL_JoystickGetButton(js, i)) cur_btns |= (1u << i);
        }
        uint32_t changed = cur_btns ^ s->pad[k].prev_btns;
        for (int i = 0; i < nbtns && i < 32; i++) {
            if (changed & (1u << i)) {
                fprintf(stderr, "[hobicom] pad%d button %d %s\n",
                        k, i, (cur_btns >> i) & 1 ? "pressed" : "released");
            }
        }
        if (hat != s->pad[k].prev_hat) {
            fprintf(stderr, "[hobicom] pad%d hat 0x%02x", k, hat);
            if (hat & SDL_HAT_UP)        fprintf(stderr, " UP");
            if (hat & SDL_HAT_DOWN)      fprintf(stderr, " DOWN");
            if (hat & SDL_HAT_LEFT)      fprintf(stderr, " LEFT");
            if (hat & SDL_HAT_RIGHT)     fprintf(stderr, " RIGHT");
            if (hat == SDL_HAT_CENTERED) fprintf(stderr, " CENTER");
            fprintf(stderr, "\n");
        }
        s->pad[k].prev_btns = cur_btns;
        s->pad[k].prev_hat  = hat;
    }
    return fc;
}

static void hobicom_joy_cb(void *opaque)
{
    HobicomState *s = opaque;

    if (!s->gamepad_inited) {
        SDL_InitSubSystem(SDL_INIT_JOYSTICK | SDL_INIT_GAMECONTROLLER);
        s->gamepad_inited = true;
    }

    /* ジョイスティック状態を更新 */
    SDL_JoystickUpdate();

    /* 抜けたものを閉じる (残ったほうのスロットはそのまま) */
    for (int k = 0; k < 2; k++) {
        if (s->pad[k].gamepad && !SDL_GameControllerGetAttached(s->pad[k].gamepad)) {
            SDL_GameControllerClose(s->pad[k].gamepad);
            s->pad[k].gamepad = NULL;
            fprintf(stderr, "[hobicom] pad%d: disconnected\n", k);
        } else if (s->pad[k].joystick && !SDL_JoystickGetAttached(s->pad[k].joystick)) {
            SDL_JoystickClose(s->pad[k].joystick);
            s->pad[k].joystick = NULL;
            fprintf(stderr, "[hobicom] pad%d: disconnected\n", k);
        }
    }

    /* 空いているスロットに、まだ開いていないデバイスを若い番号から入れる。
     * GameController として認識されるものはそちらで、されないもの (セガサターン USB パッド
     * など、SDL のデータベースに無いもの) は Joystick API で開く */
    int n = SDL_NumJoysticks();
    for (int k = 0; k < 2; k++) {
        if (s->pad[k].gamepad || s->pad[k].joystick) {
            continue;
        }
        for (int i = 0; i < n; i++) {
            if (hobicom_joy_in_use(s, i)) {
                continue;
            }
            if (SDL_IsGameController(i)) {
                s->pad[k].gamepad = SDL_GameControllerOpen(i);
                if (s->pad[k].gamepad) {
                    fprintf(stderr, "[hobicom] pad%d: \"%s\"\n",
                            k, SDL_GameControllerName(s->pad[k].gamepad));
                    break;
                }
            } else {
                s->pad[k].joystick = SDL_JoystickOpen(i);
                if (s->pad[k].joystick) {
                    SDL_Joystick *js = s->pad[k].joystick;
                    fprintf(stderr,
                        "[hobicom] pad%d: joystick \"%s\"  buttons=%d  hats=%d  axes=%d\n",
                        k, SDL_JoystickName(js), SDL_JoystickNumButtons(js),
                        SDL_JoystickNumHats(js), SDL_JoystickNumAxes(js));
                    s->pad[k].prev_btns = 0;
                    s->pad[k].prev_hat  = 0;
                    break;
                }
            }
        }
    }

    s->fc_state[0] = hobicom_joy_read(s, 0);
    s->fc_state[1] = hobicom_joy_read(s, 1);
    timer_mod_ns(s->joy_timer,
                 qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + JOY_POLL_NS);
}
#endif /* CONFIG_SDL */

/* ======================================================
 * Artix-7 で追加された MMIO (Phase A: 最小実装 / スタブ)
 * ====================================================== */

/* 温度 / MIG 健康状態 0x020000F0 (devtemp_wb.v)。診断専用。旧 +0xB0 (UART2 に譲った)。
 *   +0x00 RAW  生 12bit (1 LSB = 0.1230℃)
 *   +0x04 TEMP_C 摂氏 (符号付き)
 *   +0x08 CAL  [31:20]=最後の所要 10ms / [7:0]=やり直し回数 */
static uint64_t artix_temp_read(void *opaque, hwaddr addr, unsigned size)
{
    /* 約 40℃ で固定。RAW = round(40 / 0.1230) = 325 */
    switch (addr) {
    case 0x00: return 325;
    case 0x04: return 40;
    case 0x08: return (1u << 20);   /* 1 回で完了、やり直し 0 */
    }
    return 0;
}
static void artix_temp_write(void *opaque, hwaddr addr, uint64_t val, unsigned size) {}
static const MemoryRegionOps artix_temp_ops = {
    .read = artix_temp_read, .write = artix_temp_write,
    .endianness = DEVICE_BIG_ENDIAN,
};

/* CPU 情報エリア 0x02010000 (hobicom_top.v sel_cpuinfo、CPU ごと)。窓は 64KB、ADR[5:2] で選ぶ
 * (2026-11-23 に ADR[4:2] から広げた。+0x40 以降は折り返し)。
 *   +0x00 CPUID R (自分の番号) / +0x04 CPU_PRESENT R ((1<<NCPU)-1、bit0=CPU0)
 *   +0x08 (旧 CACHE_CLEAR_ALL、+0x2C と同じ) / +0x0C (旧 CACHE_CLEAR_SELF、+0x28 と同じ)
 *   +0x10 MEM_SIZE R (DDR3 の実容量 バイト、2026-10-24。-m で決まる) / +0x14-0x1C 予約 0
 *   +0x20 CACHE_MODE R/W [0] 0=ライトスルー 1=ライトバック (rtl/cache_ctl.v)
 *   +0x24 CACHE_FLUSH / +0x28 CACHE_CLEAR_SELF / +0x2C CACHE_CLEAR_ALL / +0x30-0x3C 予約 0
 * QEMU にはキャッシュが無い (DDR3 はいつも全 CPU で一致) ので、FLUSH / CLEAR は書いてもすぐ終わる。
 * 読みは「汚れた行 0 個」「終わっていない CPU 無し」= 0。CACHE_MODE は読み戻せるだけ */
static uint64_t artix_cpuinfo_read(void *opaque, hwaddr addr, unsigned size)
{
    HobicomCpu *c = opaque;
    switch (addr & 0x3C) {
    case 0x00: return c->id;
    case 0x04: return (uint32_t)((1ull << c->s->ncpu) - 1);   /* 32 個でも溢れない */
    case 0x10: return c->s->ddr3_size;
    case 0x20: return qatomic_read(&c->cache_mode);
    }
    return 0;
}
static void artix_cpuinfo_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    HobicomCpu *c = opaque;
    if ((addr & 0x3C) == 0x20) {
        qatomic_set(&c->cache_mode, (uint32_t)val & 1);
    }
}
static const MemoryRegionOps artix_cpuinfo_ops = {
    .read = artix_cpuinfo_read, .write = artix_cpuinfo_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

/* 割り当ての無い番地 (CPU1 以降の背景、BG / 漢字 ROM の跡)。ACK を返し、読むと 0、
 * 書きは捨てる (rtl/hobicom_top.v の g_cpu、docs/bg-removal.md / kanji-removal.md)。 */
static uint64_t hobicom_zero_read(void *opaque, hwaddr addr, unsigned size)
{
    return 0;
}
static void hobicom_zero_write(void *opaque, hwaddr addr, uint64_t val, unsigned size) {}
static const MemoryRegionOps hobicom_zero_ops = {
    .read = hobicom_zero_read, .write = hobicom_zero_write,
    .endianness = DEVICE_BIG_ENDIAN,
};

/* CPU 起動メールボックス 0x02020000 (rtl/cpu_mbox.v、全 CPU で 1 つ)。窓は 64KB、
 * スロット n = ADR[8:4] (CPUID)、語 = ADR[3:2]。n が CPU の数以上なら読むと 0、書きは無視。
 *   +0x00 START_PC R/W / +0x04 START_GO R/W (0 以外で起動、リセットで 0)
 *   +0x08 RESET R/W [0]=1 の間 CPU n をリセットに保つ (スロット 0 には無い)
 *   +0x0C KILL  R/W [0] に 1 を書くと CPU n に MRES。受け付けると 0 に戻る (スロット 0 には無い。2026-11-16)
 * バイト単位で書ける (ビッグエンディアン)。
 * BQL を取らない (lockless_io)。CPU1 以降は起動 ROM の待ちループで START_GO を読み続けるので、
 * BQL を取ると CPU の数だけのスレッドがロックを奪い合い、メインのスレッド (画面・モニタ) が
 * 止まった (-smp 32、2026-11-03)。値は qatomic で読み書きする。 */
static uint64_t artix_mbox_read(void *opaque, hwaddr addr, unsigned size)
{
    HobicomState *s = opaque;
    int n = (addr >> 4) & 0x1F;
    uint32_t w;
    if (n >= s->ncpu) {
        return 0;
    }
    switch ((addr >> 2) & 3) {
    case 0:  w = qatomic_read(&s->mbox_start_pc[n]); break;
    case 1:  w = qatomic_read(&s->mbox_start_go[n]); break;
    case 2:  w = (n != 0 && qatomic_read(&s->cpus[n].held)) ? 1 : 0; break;
    default: w = (n != 0 && qatomic_read(&s->cpus[n].kill)) ? 1 : 0; break;
    }
    unsigned sh = (4 - (addr & 3) - size) * 8;
    return (w >> sh) & (size == 4 ? 0xFFFFFFFFu : ((1u << (size * 8)) - 1));
}
static void artix_mbox_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    HobicomState *s = opaque;
    int n = (addr >> 4) & 0x1F;
    if (n >= s->ncpu) {
        return;
    }
    unsigned sh = (4 - (addr & 3) - size) * 8;
    uint32_t mask = (size == 4 ? 0xFFFFFFFFu : ((1u << (size * 8)) - 1)) << sh;
    uint32_t v = ((uint32_t)val << sh) & mask;
    switch ((addr >> 2) & 3) {
    case 0: qatomic_set(&s->mbox_start_pc[n], (qatomic_read(&s->mbox_start_pc[n]) & ~mask) | v); break;
    case 1: qatomic_set(&s->mbox_start_go[n], (qatomic_read(&s->mbox_start_go[n]) & ~mask) | v); break;
    case 2:
        /* RESET は [0] だけ (SEL[0] = 最下位バイトを書いたときだけ効く) */
        if (n != 0 && (mask & 1)) {
            bool hold = v & 1;
            if (qatomic_xchg(&s->cpus[n].held, hold) != hold) {
                async_run_on_cpu(s->cpus[n].cs, hobicom_cpu_hold_work,
                                 RUN_ON_CPU_HOST_PTR(&s->cpus[n]));
            }
            if (hold) {
                qatomic_set(&s->cpus[n].kill, false);   /* RESET が優先して KILL を消す */
            }
        }
        break;
    case 3:
        /* KILL は [0] に 1 を書いたときだけ立つ (0 を書いても消えない)。RESET 中は立たない */
        if (n != 0 && (mask & 1) && (v & 1) && !qatomic_read(&s->cpus[n].held)) {
            if (!qatomic_xchg(&s->cpus[n].kill, true)) {
                async_run_on_cpu(s->cpus[n].cs, hobicom_cpu_kill_work,
                                 RUN_ON_CPU_HOST_PTR(&s->cpus[n]));
            }
        }
        break;
    }
}
static const MemoryRegionOps artix_mbox_ops = {
    .read = artix_mbox_read, .write = artix_mbox_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4, .unaligned = false },
};

/* CPU1 以降の割り込みの口 0x020000E0-EF (CPU ごと。rtl/cpu_evt.v と vblank ラッチ)。
 *   +0x00 ENABLE R/W [1] 1ms だけ (ほかのビットは無い。書いても無視、読むと 0)
 *   +0x04 vblank ラッチ (読むとクリア。§5h) / +0x08 0
 *   +0x0C PEND   R/W [1] 1ms の保留。1 を書くと消す。ENABLE を落とすと消える
 * CPU0 のものは割り込みレジスタ (artix_irq_ops)。
 * BQL 無しで呼ばれる (io_page)。1ms / vblank のコールバックと取り合わないよう qatomic */
static uint64_t artix_cpu_evt_read(void *opaque, hwaddr addr, unsigned size)
{
    HobicomCpu *c = opaque;
    switch (addr) {
    case 0x00: return qatomic_read(&c->evt_en) & 2;
    case 0x04: return qatomic_xchg(&c->vbl_latch, false) ? 1 : 0;
    case 0x0C: return qatomic_read(&c->evt_pend) & 2;
    }
    return 0;
}
static void artix_cpu_evt_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    HobicomCpu *c = opaque;
    switch (addr) {
    case 0x00:
        qatomic_set(&c->evt_en, (uint32_t)val & 2);
        if (!(val & 2)) {
            qatomic_set(&c->evt_pend, 0);
        }
        break;
    case 0x04:
        qatomic_set(&c->vbl_latch, false);   /* 書きでもクリア (CPU0 と同じ) */
        return;
    case 0x0C:
        qatomic_and(&c->evt_pend, ~((uint32_t)val & 2));
        break;
    default:
        return;
    }
    /* 要求を作り直す (io_page は BQL 無しで来る。1ms のコールバックと env を取り合わないよう BQL の下で) */
    {
        bool locked = bql_locked();
        if (!locked) {
            bql_lock();
        }
        hobicom_irq_update_cpu(c);
        if (!locked) {
            bql_unlock();
        }
    }
}
static const MemoryRegionOps artix_cpu_evt_ops = {
    .read = artix_cpu_evt_read, .write = artix_cpu_evt_write,
    .endianness = DEVICE_BIG_ENDIAN,
};

/* 割り込みレジスタ 0x020000E0
 *   +0x00 ENABLE [0]vblank [1]1ms [2]W5500 [3]EXT [4]ラスタ (2026-10-18)
 *   +0x04 vblank ラッチ (読むとクリア、取りこぼし検出。レベル読み(+0x1C)とは別物)
 *   +0x08 DBG    [15:0]=vblank 回数 [19:16]=要求レベル
 *   +0xC         IRQ PEND (2026-10-18)。読み: [0]vblank [1]1ms [4]ラスタ の保留。
 *                書き: 1 を書いたビットの保留を消す (docs/interrupt-design.md) */
static uint64_t artix_irq_read(void *opaque, hwaddr addr, unsigned size)
{
    HobicomState *s = opaque;
    switch (addr) {
    case 0x00: return s->irq_enable;
    case 0x04:
        return qatomic_xchg(&s->cpus[0].vbl_latch, false) ? 1 : 0;
    case 0x08: return s->vbl_count | ((qatomic_read(&s->cpus[0].irq_req) >> 8) << 16);   /* [19:16] いまの要求レベル */
    case 0x0C: return s->irq_pend;
    }
    return 0;
}
static void artix_irq_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    HobicomState *s = opaque;
    if (addr == 0x00) {
        uint32_t old = s->irq_enable;
        s->irq_enable = (uint32_t)val & 0x1F;   /* [4:0] だけ (irq_ctrl.v の enable は 5 ビット) */
        /* ENABLE を落とすとそのビットの保留も消える (docs/interrupt-design.md) */
        s->irq_pend &= s->irq_enable;
        (void)old;
        /* 要求を作り直す (W5500 はレベル要求なので、出ているところへ ENABLE[2] を立てたらすぐ入る) */
        hobicom_irq_update(s);
    } else if (addr == 0x04) {
        qatomic_set(&s->cpus[0].vbl_latch, false);   /* 書きでもクリア */
    } else if (addr == 0x0C) {
        s->irq_pend &= ~(uint32_t)val;   /* 1 を書いたビットだけ消す */
        hobicom_irq_update(s);           /* 消した要求を下ろし、残っている低い保留を出す */
        if (val & 1u) {
            s->rs_vbl_head = true;       /* 帰線のハンドラ (hobicom_raster_vbl_head) */
        }
        if ((val & (1u << 4)) && s->rs_pending >= 0) {
            /* ハンドラがラスタの割り込みを受けた: ここからの書き換えはそのラインから (hobicom_raster_record) */
            s->rs_last_raster = s->rs_pending;
            s->rs_in_irq = true;
            s->rs_pending = -1;
        }
    }
}
static const MemoryRegionOps artix_irq_ops = {
    .read = artix_irq_read, .write = artix_irq_write,
    .endianness = DEVICE_BIG_ENDIAN,
};

/* オーディオ ピークメータ 0x03000018-0x0300002C (読むとクリア、docs/audio.md)。
 *   +0x00 PEAK / +0x04 PEAK_VM / +0x08 PEAK_PSG / +0x0C PEAK_DAC / +0x10 PCM_STAT
 *   +0x14 PCM_POS (0x0300002C, R, クリアしない): 再生位置。PCM_START からの相対
 *         32bit 語オフセット、再生開始で 0。停止中は最後の位置で固定、
 *         ループ時は 0 に戻る (設計: きのぽちゃん、2026-09-10) */
static uint64_t artix_peak_read(void *opaque, hwaddr addr, unsigned size)
{
    HobicomState *s = opaque;
    HobicomAudio *a = &s->audio;
    uint16_t *p;
    switch (addr) {
    case 0x00: p = &a->pk_final; break;
    case 0x04: p = &a->pk_vm;    break;
    case 0x08: p = &a->pk_psg;   break;
    case 0x0C: p = &a->pk_dac;   break;
    case 0x10: return 0;         /* PCM_STAT: QEMU はアンダーラン・遅延を持たない */
    case 0x14:                   /* PCM_POS: PCM_START 相対の語オフセット。クリアしない */
        return (a->pcm_word_pos > a->pcm_start
                ? a->pcm_word_pos - a->pcm_start : 0) & 0x7ffffff;
    default:   return 0;
    }
    uint16_t v = *p;
    *p = 0;                      /* 読むとクリア */
    return v;
}
static void artix_peak_write(void *opaque, hwaddr addr, uint64_t val, unsigned size) {}
static const MemoryRegionOps artix_peak_ops = {
    .read = artix_peak_read, .write = artix_peak_write,
    .endianness = DEVICE_BIG_ENDIAN,
};

/* ======================================================
 * Artix-7 画面レジスタページ 0x0B000000 (docs/graphics.md)
 *   +0x000       テキスト CTRL
 *   +0x100-0x13F テキストパレット 16 × RGB565 (下位 16bit)
 *   +0x200-0x27F レイヤ 0-3 レジスタ (Phase C)
 *   +0x280-0x28F 共通レジスタ CTRL/BACKDROP/STATUS (Phase C)
 *   +0x300-0x32F DMA (Phase D)
 * 書いた値はすべて読み戻せること (docs)。
 * ====================================================== */
/* Artix-7 DMA / ブリッタ (docs/dma.md、rtl/dma_cpu.v)。CPU ごとに 1 組 (2026-10-31)。
 * 2 次元転送。SIZE.w は 16bit 画素単位 (= 行バイト長 w*2)。
 * DST / SRC を書いた値の上位 8bit が 0x01 なら、その CPU の CPU 専用 RAM (下位 16bit、
 * 64KB で折り返す)、それ以外は DDR3 ([28:0]、実容量で折り返す)。転送元・転送先それぞれに
 * 選べる (CPU 専用 RAM どうしも可)。QEMU では同期実行、キャッシュ非整合は無い。 */
static inline uint8_t *hobicom_dma_byte(HobicomCpu *c, bool iram, uint32_t a)
{
    if (iram) {
        return (uint8_t *)memory_region_get_ram_ptr(&c->iram) + (a & (IRAM_SIZE_ARTIX - 1));
    }
    return (uint8_t *)memory_region_get_ram_ptr(c->s->ddr3) + (a & c->s->ddr3_mask);
}

/* 1 行ぶん [a, a+len) が折り返しをまたがなければ、その先頭のホストのポインタ。またぐなら NULL
 * (そのときだけ 1 バイトずつの道)。DMA を 1 バイトずつ写すと、64,000 バイトの転送で関数呼び出しが
 * 12 万回を超え、Windows の QEMU で DOOM の 1 フレームの 4 割を占めた (2026-11-05) */
static inline uint8_t *hobicom_dma_row(HobicomCpu *c, bool iram, uint32_t a, uint32_t len)
{
    uint32_t mask = iram ? (IRAM_SIZE_ARTIX - 1) : c->s->ddr3_mask;
    if ((a & mask) + len > mask + 1) {
        return NULL;
    }
    return hobicom_dma_byte(c, iram, a);
}

static void hobicom_artix_dma_exec(HobicomCpu *c)
{
    HobicomState *s = c->s;
    const uint32_t *d = c->dma;
    uint32_t dst    = d[0x00 / 4];
    uint32_t sz     = d[0x04 / 4];
    uint32_t dstr   = d[0x08 / 4] & 0xFFFF;
    uint16_t fill   = d[0x0C / 4] & 0xFFFF;
    uint32_t ctrl   = d[0x14 / 4];
    uint32_t src    = d[0x20 / 4];
    uint32_t sstr   = d[0x24 / 4] & 0xFFFF;
    uint32_t keycol = d[0x28 / 4];
    uint32_t w = sz & 0xFFFF;          /* 16bit 画素単位 */
    uint32_t h = (sz >> 16) & 0xFFFF;  /* 行数 */
    int mode = (ctrl >> 1) & 3;
    uint32_t rowbytes = w * 2;
    bool d_iram = (dst >> 24) == 0x01;
    bool s_iram = (src >> 24) == 0x01;

    if (w == 0 || h == 0) {         /* 0 サイズ op: 何もせず完了 (reject はしない) */
        c->dma_elapsed = 0;
        return;
    }
    /* CTRL[3]=1 は「その op の番で次の vblank まで待つ」。QEMU は即時実行なので
     * 転送結果は同じ。タイミングだけ無視する。 */

    bool key_en = (keycol >> 16) & 1;
    uint16_t key = keycol & 0xFFFF;

    for (uint32_t y = 0; y < h; y++) {
        uint32_t drow = dst + y * dstr;
        uint32_t srow = src + y * sstr;
        uint8_t *dp = hobicom_dma_row(c, d_iram, drow, rowbytes);
        uint8_t *sp = mode ? hobicom_dma_row(c, s_iram, srow, rowbytes) : NULL;
        if (dp && (mode == 0 || sp)) {           /* 行が折り返しをまたがない: まとめて */
            if (mode == 0) {
                for (uint32_t i = 0; i < w; i++) {
                    stw_be_p(dp + i * 2, fill);
                }
            } else if (mode == 1) {
                for (uint32_t b = 0; b < rowbytes; b++) {
                    if (sp[b]) {
                        dp[b] = sp[b];
                    }
                }
            } else if (!key_en) {
                memmove(dp, sp, rowbytes);       /* 実機も行を読み終えてから書く (dma_fill の行バッファ) */
            } else {
                for (uint32_t i = 0; i < w; i++) {
                    uint16_t px = lduw_be_p(sp + i * 2);
                    if (px != key) {
                        stw_be_p(dp + i * 2, px);
                    }
                }
            }
        } else if (mode == 0) {                  /* 塗りつぶし */
            for (uint32_t i = 0; i < w; i++) {
                uint32_t o = drow + i * 2;
                *hobicom_dma_byte(c, d_iram, o)     = fill >> 8;
                *hobicom_dma_byte(c, d_iram, o + 1) = fill & 0xFF;
            }
        } else if (mode == 1) {                  /* バイトコピー (src==0 は書かない) */
            for (uint32_t b = 0; b < rowbytes; b++) {
                uint8_t v = *hobicom_dma_byte(c, s_iram, srow + b);
                if (v != 0) {
                    *hobicom_dma_byte(c, d_iram, drow + b) = v;
                }
            }
        } else {                                 /* mode 2/3: ワードコピー (色キー) */
            for (uint32_t i = 0; i < w; i++) {
                uint32_t so = srow + i * 2, dofs = drow + i * 2;
                uint16_t px = (*hobicom_dma_byte(c, s_iram, so) << 8)
                            | *hobicom_dma_byte(c, s_iram, so + 1);
                if (key_en && px == key) {
                    continue;
                }
                *hobicom_dma_byte(c, d_iram, dofs)     = px >> 8;
                *hobicom_dma_byte(c, d_iram, dofs + 1) = px & 0xFF;
            }
        }
        c->dma_last_y = y;
    }
    /* ELAPSED: 妥当な近似 (1 語 = 8px を 1 clk とみなす)。QEMU では時間非依存。 */
    c->dma_elapsed = h * ((rowbytes / 16) + 2);
    s->video.fb_dirty = true;
}

/* DMA のレジスタページ 0x0B000300-03FF (CPU ごと、ADR[7:2])。
 * 設定は全部読み戻せる。CTRL は [2:1] モード + [3] wait-vblank だけ ([0] commit は 0)。
 * +0x2C (前の CINV) は欠番: 書いても何も起きない (値は覚えるだけ)。 */
static uint64_t artix_dma_read(void *opaque, hwaddr addr, unsigned size)
{
    HobicomCpu *c = opaque;
    if (addr == 0x18) {              /* STATUS (docs/dma.md) */
        /* [0] busy / [1] vblank 待ち停止 / [8:4] FIFO 待ち数 / [9] 満杯 は
         * 同期即時実行なので常に 0。[2]=いま vblank、[31:16]=最後に処理した y。 */
        return ((uint32_t)c->dma_last_y << 16)
               | (c->s->in_vblank ? (1u << 2) : 0);
    }
    if (addr == 0x1C) {              /* ELAPSED */
        return c->dma_elapsed;
    }
    return c->dma[addr / 4];
}
static void artix_dma_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    HobicomCpu *c = opaque;
    uint32_t w = (uint32_t)val;
    if (addr == 0x14) {
        w &= 0x0e;      /* CTRL: [2:1]モード + [3]wait-vblank のみ読み戻せる。[0]commit は常に 0 */
    }
    c->dma[addr / 4] = w;
    if (addr == 0x14 && (val & 1)) {   /* CTRL[0] = commit: 1 op をキューへ (QEMU は即実行) */
        hobicom_artix_dma_exec(c);
    }
}
static const MemoryRegionOps artix_dma_ops = {
    .read = artix_dma_read, .write = artix_dma_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .impl  = { .min_access_size = 4, .max_access_size = 4 },
};

/* そのレイヤのモード (v2、CTRL[15:8] の 2 ビット欄 [9+2n:8+2n]):
 *   00=16bpp 01=8bpp 10/11=予約 (docs/graphics-regmap-v2.md §4)。
 *   10 は前の BG。2026-11-01 に BG を外し、10 / 11 は 16bpp として表示する
 *   (読み戻しは書いた値のまま、docs/bg-removal.md) */
static inline uint32_t artix_layer_mode(uint32_t ctrl, int n)
{
    return (ctrl >> (8 + 2 * n)) & 3u;
}

/* 覗き窓 13 語 (診断ページ `0x2A8-0x2D8`)。実機はフェッチ段が最後に出した要求を
 * 見せる診断レジスタ。QEMU にフェッチ段は無いので、現在のレイヤレジスタから
 * 「その要求ならこうなる」値を組み立てて返す (常に正常な値)。QEMU 独自の近似なので
 * 実機の 13 語のうち再現したのは FADR/FDAT/WORDS に相当する最初の 2 語分だけで、
 * 残り (cfg_en 等の映像側スナップショットや照合器の結果) は予約同様に 0 を返す。
 * レイヤ0 の 1 ラインぶん。FADR = BASE + ((ln+SCRY)%VH)*STRIDE、
 * WORDS[24:16] = ln (今表示しているライン、帰線中は 239 固定)。
 * DIAG CTRL[5] (BG マップロードを覗く) は 2026-11-01 に BG と一緒に欠番。 */
static uint32_t artix_scr_peek(HobicomState *s, hwaddr off)
{
    const uint8_t *ddr = memory_region_get_ram_ptr(s->ddr3);
    const uint32_t *r = &s->scrreg[SCR_LAYER_BASE / 4];
    uint32_t base = r[0] & 0x1FFFFFF;
    uint32_t stride = r[1] & 0xFFF; if (!stride) stride = 1;
    uint32_t vh = r[2] & 0xFFF;     if (!vh) vh = 1;
    uint32_t scry = r[4] & 0xFFF;
    bool blanking;
    uint32_t ln = hobicom_artix_current_line(s, &blanking);
    if (blanking) {
        ln = ARTIX_H - 1;   /* 帰線中はフェッチ段が最後に出した 239 ライン目のまま */
    }
    uint32_t fadr = base + ((ln + scry) % vh) * stride;
    switch (off - 0x08) {
    case 0x00: return fadr;
    case 0x04: return ldl_be_p(ddr + (((uint64_t)fadr * 16) & s->ddr3_mask));
    case 0x08: return ln << 16;
    default:   return 0;
    }
}

static uint64_t artix_scr_read(void *opaque, hwaddr addr, unsigned size)
{
    HobicomState *s = opaque;
    /* page 3 (DMA) は CPU ごとの artix_dma_ops が上に重なるのでここには来ない
     * (来るのはモニタ・gdb がシステムの番地空間を読んだときだけ) */
    /* v2 (2026-10-18): 共通は ADR[6:5]==00 (0x280-0x29F) だけ。0x2A0 はもう
     * 共通の別名ではなく診断ページの先頭 (docs/graphics-regmap-v2.md §2/§4)。 */
    if (addr == SCR_COMMON_BASE + 0x0C) {        /* LINE (R) */
        bool blanking;
        uint32_t ln = hobicom_artix_current_line(s, &blanking);
        if (s->rs_in_irq && !blanking && s->rs_last_raster >= 0) {
            ln = (uint32_t)s->rs_last_raster;    /* ラスタの割り込みの中は、受けたライン (時刻は遅れていることがある) */
        }
        return blanking ? ((1u << 15) | ARTIX_H) : ln;
    }
    if (addr == SCR_COMMON_BASE + 0x10) {        /* LINECMP (R/W、値は scrreg に保持) */
        return s->scrreg[addr / 4];
    }
    if (addr >= SCR_DIAG_BASE + 0x08 && addr <= SCR_DIAG_BASE + 0x30) {
        return artix_scr_peek(s, addr - SCR_DIAG_BASE);
    }
    if (addr == SCR_DIAG_BASE + 0x04) {          /* DIAG CLR: 読むと 0 */
        return 0;
    }
    if (addr + size <= SCR_REGS_BYTES) {
        return s->scrreg[addr / 4];
    }
    return 0;
}
static void artix_scr_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    HobicomState *s = opaque;
    if (addr == SCR_DIAG_BASE + 0x04) {          /* DIAG CLR: 照合器/覗き窓の検出器クリア。
                                                   * QEMU はそれらを持たないので無視でよい */
        return;
    }
    if (addr + size <= SCR_REGS_BYTES) {
        if (s->artix && !s->in_vblank) {
            hobicom_raster_record(s, addr, (uint32_t)val);
        }
        s->scrreg[addr / 4] = (uint32_t)val;
        s->video.fb_dirty = true;
        if (s->artix && addr == SCR_COMMON_BASE + 0x10 && !s->in_vblank) {
            /* 表示中に LINECMP を書き直した: 今のラインより後ろなら同じフレームでもう一度。割り込みのハンドラの
             * 中なら、比べるのは割り込みを出したライン (タイマーが遅れて今のラインが進んでいても、続きを起こす。
             * その時刻を過ぎていれば timer_mod_ns はすぐ起こす) */
            bool blanking;
            uint32_t ln = hobicom_artix_current_line(s, &blanking);
            uint32_t lc = (uint32_t)val & 0xFF;
            if (s->rs_in_irq && s->rs_pending < 0) {
                /* ハンドラの中: すぐ次を出す (時刻を待たない。hobicom_raster_record の説明) */
                if (!blanking && lc < ARTIX_H && (int)lc > s->rs_last_raster) {
                    timer_del(s->raster_timer);
                    hobicom_raster_fire(s);
                }
            } else if (!blanking && lc < ARTIX_H && (lc > ln || hobicom_raster_vbl_head(s))) {
                /* 帰線のハンドラが遅れたときは、過ぎたラインでもすぐ出す (hobicom_raster_vbl_head) */
                int64_t t = s->active_start_ns + hobicom_raster_line_ns(s);
                if (t <= qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)) {
                    hobicom_raster_fire(s);
                } else {
                    timer_mod_ns(s->raster_timer, t);
                }
            }
        }
    }
}
static const MemoryRegionOps artix_scr_ops = {
    .read = artix_scr_read, .write = artix_scr_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .impl  = { .min_access_size = 4, .max_access_size = 4 },
};

/* ======================================================
 * Artix-7 フレーム合成
 *
 * docs/graphics.md / rtl2/vid_text.v。320×240 RGB565。
 *   セル: col = x>>3 (0..39)、row = y>>3 (0..29)、word = row*40 + col
 *   ビットマップ: word = y*10 + (x>>5)、bit = 31 - (x&31) (MSB=左)
 *   面 n 実効モード: ascii_en & ascii_plane==n → ASCII、ほかはビットマップ
 *   (漢字モードは 2026-11-02 に外した。CTRL [6:4] は予約、docs/kanji-removal.md)
 * overlay=0: {p3,p2,p1,p0} → pal[idx]、不透明 = idx!=0
 * overlay=1: p0→pal[1] p1→pal[2] p2→pal[4] p3→pal[8]、不透明 = いずれか
 * ====================================================== */
static void hobicom_composite_frame_artix(HobicomState *s)
{
    HobicomVideo *v = &s->video;
    const uint8_t *tv = memory_region_get_ram_ptr(&s->artix_tvram);
    uint32_t ctrl = s->scrreg[SCR_TXT_CTRL / 4];
    bool overlay      =  ctrl        & 1;
    bool ascii_en     = (ctrl >> 1)  & 1;
    int  ascii_plane  = (ctrl >> 2)  & 3;

    bool is_ascii[4];
    for (int n = 0; n < 4; n++) {
        is_ascii[n] = ascii_en && ascii_plane == n;
    }

    /* テキストより後ろ: グラフィックレイヤ 3→0 (番号が大きいほど前面) → BACKDROP */
    uint16_t backdrop = s->scrreg[(SCR_COMMON_BASE + 0x04) / 4] & 0xFFFF;
    /* v2 (2026-10-18): common CTRL。[3:0]表示 [7:4]透過 [15:8]モード欄
     * (レイヤ n は [9+2n:8+2n]。00=16bpp 01=8bpp 10/11=予約で 16bpp 表示、artix_layer_mode()) */
    uint32_t common   = s->scrreg[SCR_COMMON_BASE / 4];

    /* レイヤ設定を展開 (ラスタの表があればラインごと。docs/graphics.md、rtl2/vid_regs.v / vid_fetch.v)。
     *   BASE   : DDR3 128bit 語アドレス (バイト = BASE*16、DDR3 先頭 = 0)
     *   STRIDE : 語単位。16bpp 行 = STRIDE*8 px、8bpp 行 = STRIDE*16 px
     *   VHEIGHT: 仮想 VRAM の高さ (ライン)、SCRX px / SCRY line で折り返し
     * cache の 32bit レーン内バイト入替は RTL 側 (vid_comp) で相殺済みなので、
     * ここは CPU が書いた線形フレームバッファをそのまま読めばよい。 */
    struct { bool en, is8, keyen; uint32_t base_b, row_b, sy_mod;
             uint32_t rowpix; uint16_t keycol; } L[4];
    const uint8_t *ddr  = memory_region_get_ram_ptr(s->ddr3);
    const uint32_t dmask = s->ddr3_mask;      /* DDR3 窓は実容量で折り返す */
    const uint8_t *pal8 = memory_region_get_ram_ptr(&s->artix_pal8); /* 0x0B010000 */
    /* レイヤレジスタ (32 語) と CTRL。直前のフレームで表示中に書き換えがあった語は、ラインごとの表から引く
     * (ラスタ、hobicom_raster_build)。ほかは今の値 */
    uint32_t lw[RS_WORDS];
    const uint32_t *lay = lw;
    const bool per_line = s->rs_valid;
    memcpy(lw, &s->scrreg[SCR_LAYER_BASE / 4], 32 * sizeof(uint32_t));
    lw[RS_CTRL] = common;

    for (int y = 0; y < ARTIX_H; y++) {
        if (per_line || y == 0) {     /* 表が無ければ最初のラインで 1 回だけ */
            if (per_line) {
                for (int i = 0; i < RS_WORDS; i++) {
                    if (s->rs_mask >> i & 1) {
                        lw[i] = s->rs_line[y][i];
                    }
                }
                common = lw[RS_CTRL];
            }
            for (int n = 0; n < 4; n++) {
                const uint32_t *r = &lay[n * 8];
                uint32_t stride  = r[1] & 0xFFF; if (!stride)  stride  = 1;
                uint32_t vheight = r[2] & 0xFFF; if (!vheight) vheight = 1;
                uint32_t mode = artix_layer_mode(common, n);
                L[n].en    = (common >> n) & 1;
                L[n].keyen = (common >> (4 + n)) & 1;
                L[n].is8   = mode == 1;
                L[n].base_b = (r[0] & 0x1FFFFFF) * 16u;
                L[n].row_b  = stride * 16u;
                L[n].sy_mod = vheight;
                L[n].rowpix = L[n].is8 ? stride * 16u : stride * 8u;
                L[n].keycol = r[5] & 0xFFFF;
            }
        }
        int trow = y >> 3, fy = y & 7;
        int bmp_word_base = y * 10;

        /* 各レイヤのこのラインの行頭バイトオフセットを先に出す */
        uint32_t line_off[4];
        for (int n = 0; n < 4; n++) {
            uint32_t scry = lay[n * 8 + 4] & 0xFFF;
            uint32_t sy = (y + scry) % L[n].sy_mod;
            line_off[n] = L[n].base_b + sy * L[n].row_b;
        }

        for (int x = 0; x < ARTIX_W; x++) {
            int col = x >> 3, fx = x & 7;
            int chr_word = trow * 40 + col;
            int bmp_word = bmp_word_base + (x >> 5);
            int bmp_bit  = 31 - (x & 31);
            int pbit[4];
            for (int n = 0; n < 4; n++) {
                const uint8_t *plane = tv + n * 0x10000;
                if (is_ascii[n]) {
                    uint32_t w = ldl_be_p(plane + chr_word * 4);
                    uint8_t g = hobicom_font_rom[w & 0xFF][fy];
                    pbit[n] = (g >> (7 - fx)) & 1;
                } else {
                    uint32_t w = ldl_be_p(plane + bmp_word * 4);
                    pbit[n] = (w >> bmp_bit) & 1;
                }
            }

            /* --- テキスト画素 --- */
            uint16_t txt_color;
            bool txt_opaque;
            if (overlay) {
                int idx = pbit[0] ? 1 : pbit[1] ? 2 : pbit[2] ? 4 : pbit[3] ? 8 : 0;
                txt_color  = s->scrreg[(SCR_TXT_PAL + idx * 4) / 4] & 0xFFFF;
                txt_opaque = pbit[0] | pbit[1] | pbit[2] | pbit[3];
            } else {
                int idx = (pbit[3] << 3) | (pbit[2] << 2) | (pbit[1] << 1) | pbit[0];
                txt_color  = s->scrreg[(SCR_TXT_PAL + idx * 4) / 4] & 0xFFFF;
                txt_opaque = idx != 0;
            }

            uint16_t out = backdrop;
            if (txt_opaque) {
                out = txt_color;
            } else {
                /* レイヤ 0→3 の順に見て、最後に不透明だったものが勝つ (番号大=前面) */
                for (int n = 0; n < 4; n++) {
                    if (!L[n].en) {
                        continue;
                    }
                    uint32_t scrx = lay[n * 8 + 3] & 0xFFFF;
                    uint32_t hp = (scrx + (uint32_t)x) % L[n].rowpix;
                    if (L[n].is8) {
                        uint8_t idx = ddr[(line_off[n] + hp) & dmask];
                        /* 8bpp の透過は CTRL[7:4] のそのレイヤのビットが 1 のときだけインデックス 0。
                         * 0 なら常に不透明 (インデックス 0 でもパレットの色。hobicom-artix docs/graphics.md、
                         * 2026-09-23 に BG と揃えた)。前はビットを見ずにいつも透過にしていた */
                        if (idx == 0 && L[n].keyen) {
                            continue;
                        }
                        out = ldl_be_p(pal8 + (n * 256 + idx) * 4) & 0xFFFF;
                    } else {
                        uint32_t off = line_off[n] + hp * 2;
                        uint16_t c = (ddr[off & dmask] << 8) | ddr[(off + 1) & dmask];
                        if (L[n].keyen && c == L[n].keycol) {
                            continue;
                        }
                        out = c;
                    }
                }
            }
            v->fb[y * ARTIX_W + x] = rgb565_to_argb(out);
        }
    }
}

/* ======================================================
 * I/O ブロックのページの振り分け役 (HobicomCpu.io_page)
 *
 * 載せる領域はどれも DEVICE_BIG_ENDIAN・サイズ制約なし・read/write だけの ops なので、
 * メモリ API を通したときと同じ引数で直接呼べる。+0x100 以降と割り当ての無い番地は
 * 読むと 0、書きは捨てる (今までの「何も無い番地」と同じ)。
 * ====================================================== */
static void hobicom_iopage_add(HobicomCpu *c, MemoryRegion *mr, uint32_t base, bool bql)
{
    uint32_t size = int128_get64(mr->size);
    for (uint32_t o = base; o < base + size && o < 0x100; o += 4) {
        c->io_slot[o / 4].mr   = mr;
        c->io_slot[o / 4].base = base;
        c->io_slot[o / 4].bql  = bql;
    }
}

/* 共有の周辺は BQL の下で呼ぶ (メモリ API を通したときと同じ)。io_page は lockless_io なので
 * vCPU のスレッドからは BQL 無しで来る。モニタ等から BQL を持ったまま来ることもある */
static uint64_t hobicom_iopage_read(void *opaque, hwaddr addr, unsigned size)
{
    HobicomCpu *c = opaque;
    if (addr >= 0x100 || !c->io_slot[addr / 4].mr) {
        return 0;
    }
    MemoryRegion *mr = c->io_slot[addr / 4].mr;
    hwaddr off = addr - c->io_slot[addr / 4].base;
    if (!c->io_slot[addr / 4].bql || bql_locked()) {
        return mr->ops->read(mr->opaque, off, size);
    }
    bql_lock();
    uint64_t v = mr->ops->read(mr->opaque, off, size);
    bql_unlock();
    return v;
}

static void hobicom_iopage_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    HobicomCpu *c = opaque;
    if (addr >= 0x100 || !c->io_slot[addr / 4].mr) {
        return;
    }
    MemoryRegion *mr = c->io_slot[addr / 4].mr;
    hwaddr off = addr - c->io_slot[addr / 4].base;
    if (!c->io_slot[addr / 4].bql || bql_locked()) {
        mr->ops->write(mr->opaque, off, val, size);
        return;
    }
    bql_lock();
    mr->ops->write(mr->opaque, off, val, size);
    bql_unlock();
}

static const MemoryRegionOps hobicom_iopage_ops = {
    .read = hobicom_iopage_read, .write = hobicom_iopage_write,
    .endianness = DEVICE_BIG_ENDIAN,
};

/* ======================================================
 * Artix-7: CPU ごとの番地空間 (hobicom-artix rtl/hobicom_top.v、docs/address-map.md)
 *
 *   全 CPU (自分の実体):
 *     0x01xx_xxxx  CPU 専用 RAM 64KB (窓の中で 64KB ごとに折り返す)
 *     0x0200_0060  FPU / 0x0200_0080 CORDIC
 *     0x0201_xxxx  CPU 情報エリア (CPUID = 自分の番号)
 *     0x0B00_0300  DMA (page 3)
 *   CPU0: 上のほかはシステムの番地空間をそのまま (全部の I/O・画面・音・割り込み)
 *   CPU1 以降: ブート ROM / DDR3 / メールボックス / 共有 RAM / vblank のレベル (+0x1C) /
 *     自分の vblank ラッチ (+0xE4)・1ms 割り込みの ENABLE / PEND (+0xE0 / +0xEC) だけ。
 *     それ以外は読むと 0、書きは捨てる。割り込みは 1ms だけ (rtl/cpu_evt.v、ENABLE[1] で許可)
 * I/O ブロックのページ 0x0200_0000 は CPU ごとの振り分け役 (io_page) 1 枚で受ける。
 * ====================================================== */
static void hobicom_artix_map_cpus(HobicomState *s)
{
    MemoryRegion *sysmem = get_system_memory();

    for (int i = 0; i < s->ncpu; i++) {
        HobicomCpu *c = &s->cpus[i];
        MemoryRegion *root = &c->as_root;
        char *n;

        /* CPU 専用 RAM 64KB と、窓 (16MB) を埋める 255 個の鏡像 */
        n = g_strdup_printf("hobicom.cpu%d.iram", i);
        memory_region_init_ram(&c->iram, NULL, n, IRAM_SIZE_ARTIX, &error_fatal);
        g_free(n);
        n = g_strdup_printf("hobicom.cpu%d.iram.win", i);
        memory_region_init(&c->iram_win, NULL, n, IRAM_WIN_ARTIX);
        g_free(n);
        memory_region_add_subregion(&c->iram_win, 0, &c->iram);
        int nmirror = IRAM_WIN_ARTIX / IRAM_SIZE_ARTIX - 1;
        c->iram_mirror = g_new0(MemoryRegion, nmirror);
        for (int k = 0; k < nmirror; k++) {
            n = g_strdup_printf("hobicom.cpu%d.iram.mirror%d", i, k + 1);
            memory_region_init_alias(&c->iram_mirror[k], NULL, n, &c->iram, 0, IRAM_SIZE_ARTIX);
            g_free(n);
            memory_region_add_subregion(&c->iram_win, (k + 1) * IRAM_SIZE_ARTIX,
                                        &c->iram_mirror[k]);
        }

        n = g_strdup_printf("hobicom.cpu%d.cpuinfo", i);
        memory_region_init_io(&c->io_cpuinfo, NULL, &artix_cpuinfo_ops, c, n, 0x10000);
        g_free(n);
        n = g_strdup_printf("hobicom.cpu%d.dma", i);
        memory_region_init_io(&c->io_dma, NULL, &artix_dma_ops, c, n, SCR_DMA_SPAN);
        g_free(n);

        if (i == 0) {
            n = g_strdup_printf("hobicom.cpu%d.sys", i);
            memory_region_init_alias(&c->sys_alias, NULL, n, sysmem, 0, UINT64_MAX);
            g_free(n);
            memory_region_add_subregion_overlap(root, 0, &c->sys_alias, 0);
        } else {
            n = g_strdup_printf("hobicom.cpu%d.unassigned", i);
            memory_region_init_io(&c->bg_zero, NULL, &hobicom_zero_ops, c, n, UINT64_MAX);
            g_free(n);
            memory_region_add_subregion_overlap(root, 0, &c->bg_zero, 0);

            n = g_strdup_printf("hobicom.cpu%d.rom", i);
            memory_region_init_alias(&c->rom_alias, NULL, n, &s->rom, 0,
                                     memory_region_size(&s->rom));
            g_free(n);
            memory_region_add_subregion_overlap(root, 0, &c->rom_alias, 1);

            n = g_strdup_printf("hobicom.cpu%d.ddr3", i);
            memory_region_init_alias(&c->ddr3_alias, NULL, n, &s->ddr3_win, 0, DDR3_WIN);
            g_free(n);
            memory_region_add_subregion_overlap(root, DDR3_BASE, &c->ddr3_alias, 1);

            n = g_strdup_printf("hobicom.cpu%d.mbox", i);
            memory_region_init_alias(&c->mbox_alias, NULL, n, &s->io_mbox, 0, 0x10000);
            g_free(n);
            memory_region_add_subregion_overlap(root, IO_MBOX_BASE, &c->mbox_alias, 1);

            n = g_strdup_printf("hobicom.cpu%d.shram", i);
            memory_region_init_alias(&c->shram_alias, NULL, n, &s->shram, 0, SHRAM_SIZE);
            g_free(n);
            memory_region_add_subregion_overlap(root, SHRAM_BASE, &c->shram_alias, 1);

            n = g_strdup_printf("hobicom.cpu%d.evt", i);
            memory_region_init_io(&c->io_evt, NULL, &artix_cpu_evt_ops, c, n, 0x10);
            g_free(n);
        }

        /* I/O ブロックのページ。CPU0 は全部、CPU1 以降は vblank / 1ms 割り込み / FPU / CORDIC だけ */
        if (i == 0) {
            hobicom_iopage_add(c, &s->io_fcpad,    0x00, true);
            hobicom_iopage_add(c, &s->io_timer,    0x08, true);
            hobicom_iopage_add(c, &s->io_us_timer, 0x0C, true);
            hobicom_iopage_add(c, &s->io_gpio,     0x10, true);
            hobicom_iopage_add(c, &s->io_spi,      0x20, true);
            hobicom_iopage_add(c, &s->io_rng,      0x90, true);
            hobicom_iopage_add(c, &s->io_uart,     0xA0, true);
            hobicom_iopage_add(c, &s->io_uart2,    IO_UART2_BASE & 0xFF, true);
            hobicom_iopage_add(c, &s->io_kbd,      0xC0, true);
            hobicom_iopage_add(c, &s->io_irq,      IO_IRQ_BASE & 0xFF, true);
            hobicom_iopage_add(c, &s->io_temp,     IO_TEMP_BASE & 0xFF, true);
        } else {
            hobicom_iopage_add(c, &c->io_evt, IO_IRQ_BASE & 0xFF, false);
        }
        /* BQL 無しで呼べるもの: vblank のレベル (bool を読むだけ) と CPU ごとの実体 */
        hobicom_iopage_add(c, &s->io_vblank, 0x1C, false);
        hobicom_iopage_add(c, &c->io_fpu,    0x60, false);
        hobicom_iopage_add(c, &c->io_cordic, 0x80, false);
        n = g_strdup_printf("hobicom.cpu%d.iopage", i);
        memory_region_init_io(&c->io_page, NULL, &hobicom_iopage_ops, c, n, 0x1000);
        g_free(n);
        c->io_page.lockless_io = true;
        memory_region_add_subregion_overlap(root, 0x02000000, &c->io_page, 2);
        /* CPU ごとの DMA と CPU 情報も BQL を取らない (中身は CPU ごと。DMA が触る共有のものは
         * DDR3 / CPU 専用 RAM の中身と fb_dirty だけで、実機と同じくロック無しで書く) */
        c->io_dma.lockless_io = true;
        c->io_cpuinfo.lockless_io = true;

        memory_region_add_subregion_overlap(root, 0x01000000, &c->iram_win, 1);
        memory_region_add_subregion_overlap(root, IO_CPUINFO_BASE, &c->io_cpuinfo, 1);
        memory_region_add_subregion_overlap(root, ARTIX_SCRREG_BASE + SCR_DMA_BASE,
                                            &c->io_dma, 1);
    }
}

/* ======================================================
 * マシン初期化
 * ====================================================== */
static void hobicom_machine_init(MachineState *machine)
{
    HobicomState *s = HOBICOM_MACHINE(machine);
    MemoryRegion *sysmem = get_system_memory();

    /* -M hobicom = Artix-7 版 / -M hobicom-zero = Cyclone V 版 */
    s->artix = object_dynamic_cast(OBJECT(machine), TYPE_HOBICOM_MACHINE) != NULL;
    bool artix = s->artix;

    /* ROM: zero=firmware.bin / Artix-7=sdboot.bin (SD から .SYS をロードする) */
    const char *bios_filename = machine->firmware
                                ?: (artix ? "sdboot.bin" : "firmware.bin");

    /* --- CPU作成 (sh7750r; SH-2モードを有効化) ---
     * Artix-7 は -smp で CPU の数 (1〜32。hobicom_top の NCPU は 1〜16)。CPU ごとの番地空間
     * (cpus[n].as_root) は箱だけ先に作ってつなぎ、中身は周辺を作り終えてから
     * hobicom_artix_map_cpus() で入れる。zero は CPU 1 個でシステムの番地空間のまま。 */
    s->ncpu = artix ? machine->smp.cpus : 1;
    for (int i = 0; i < s->ncpu; i++) {
        HobicomCpu *c = &s->cpus[i];
        c->s  = s;
        c->id = i;
        Object *cpuobj = object_new(machine->cpu_type);
        if (artix) {
            char *name = g_strdup_printf("hobicom.cpu%d", i);
            memory_region_init(&c->as_root, NULL, name, UINT64_MAX);
            g_free(name);
            object_property_set_link(cpuobj, "memory", OBJECT(&c->as_root), &error_fatal);
        }
        qdev_realize(DEVICE(cpuobj), NULL, &error_fatal);
        c->cs = CPU(cpuobj);
        cpu_env(c->cs)->sh2_mode = 1;
        /* FPU / CORDIC の直通路 (zero も同じ番地なので両方)。リセットで消えない欄 */
        cpu_env(c->cs)->hobicom_io_opaque = c;
    }
    sh4_hobicom_io_read  = hobicom_io_fast_read;
    sh4_hobicom_io_write = hobicom_io_fast_write;
    s->cpu = s->cpus[0].cs;
    /* ここから下の領域の追加は 1 回の組み直しにまとめる (machine_init の最後で commit)。
     * CPU ごとの番地空間があるので、まとめないと領域を 1 つ足すたびに全 CPU の番地空間を
     * 作り直し、-smp 32 では起動が終わらなかった (2026-11-03) */
    memory_region_transaction_begin();
    /* MMU無効: MMUCR.AT=0 (リセット値のまま)
     * リセットフック登録は load_image_mr の後 (rom ロード後) に行う。 */

    /* --- メモリ領域 --- */
    /* Boot ROM @ 0x00000000  (zero: 4KB / Artix-7: 16KB, 純ROM) */
    memory_region_init_rom(&s->rom, NULL, "hobicom.rom",
                           artix ? BOOT_ROM_SIZE_ARTIX : BOOT_ROM_SIZE,
                           &error_fatal);
    memory_region_add_subregion(sysmem, 0x00000000, &s->rom);

    if (artix) {
        /* Artix-7: DDR3 @ 0x20000000 (ADR[31:29]==001)。窓は 512MB、実容量は -m
         * (artix 512MB / kintex 256MB)。実容量より上は下と同じ実体が見える (折り返し)。
         * .data/.bss はここ。スタックは CPU 専用 RAM (CPU ごと、hobicom_artix_map_cpus)。 */
        uint64_t sz = machine->ram_size;
        if (sz < DDR3_SIZE_MIN || sz > DDR3_WIN || (sz & (sz - 1))) {
            error_report("hobicom: -m must be a power of 2 between 16M and 512M "
                         "(artix 512M, kintex 256M)");
            exit(1);
        }
        s->ddr3      = machine->ram;
        s->ddr3_size = (uint32_t)sz;
        s->ddr3_mask = (uint32_t)sz - 1;
        memory_region_init(&s->ddr3_win, NULL, "hobicom.ddr3.win", DDR3_WIN);
        memory_region_add_subregion(&s->ddr3_win, 0, s->ddr3);
        int nmirror = DDR3_WIN / sz - 1;
        s->ddr3_mirror = g_new0(MemoryRegion, nmirror + 1);
        for (int k = 0; k < nmirror; k++) {
            char *name = g_strdup_printf("hobicom.ddr3.mirror%d", k + 1);
            memory_region_init_alias(&s->ddr3_mirror[k], NULL, name, s->ddr3, 0, sz);
            g_free(name);
            memory_region_add_subregion(&s->ddr3_win, (k + 1) * sz, &s->ddr3_mirror[k]);
        }
        memory_region_add_subregion(sysmem, DDR3_BASE, &s->ddr3_win);

        /* 共有 RAM 64KB (rtl/shared_ram.v)。CPU が 1 個でもある (2026-11-02、§5n)。
         * 全 CPU で 1 つの実体。QEMU の TCG は vCPU を 1 本のスレッドで順に回すので、
         * CAS.L / TAS.B は CPU 間でもそのままアトミック。 */
        memory_region_init_ram(&s->shram, NULL, "hobicom.shram", SHRAM_SIZE, &error_fatal);
        memory_region_add_subregion(sysmem, SHRAM_BASE, &s->shram);
        /* 起動メールボックス (rtl/cpu_mbox.v)。NCPU=1 でも置く (CPU0 のスロットだけ) */
        memory_region_init_io(&s->io_mbox, NULL, &artix_mbox_ops, s,
                              "hobicom.mbox", 0x10000);
        s->io_mbox.lockless_io = true;
        memory_region_add_subregion(sysmem, IO_MBOX_BASE, &s->io_mbox);
    } else {
        /* zero: 内部RAM 32KB @ 0x01000000 + SDRAM 32MB @ 0x0C000000 */
        memory_region_init_ram(&s->iram, NULL, "hobicom.iram",
                               IRAM_SIZE, &error_fatal);
        memory_region_add_subregion(sysmem, 0x01000000, &s->iram);

        memory_region_init_ram(&s->sdram, NULL, "hobicom.sdram",
                               SDRAM_SIZE, &error_fatal);
        memory_region_add_subregion(sysmem, 0x0C000000, &s->sdram);
    }

    /* --- Boot ROM にファームウェアをロード --- */
    if (load_image_mr(bios_filename, &s->rom) < 0) {
        error_report("Could not load firmware '%s'", bios_filename);
        exit(1);
    }

    /* SH-2 リセットベクタ (ROM[0]=初期PC, ROM[4]=初期SP, big-endian) を
     * firmware 先頭 8 バイトから直接読み出して退避する。
     * QEMU の rom ロードはリセット時まで遅延するため、リセットフック内では
     * ROM 内容を読めない。timing 非依存にするため init 時に確定させる。 */
    {
        uint8_t hdr[8] = {0};
        FILE *vf = fopen(bios_filename, "rb");
        if (vf) {
            if (fread(hdr, 1, sizeof(hdr), vf) != sizeof(hdr)) {
                error_report("hobicom: firmware too small to hold reset vector");
            }
            fclose(vf);
        }
        s->reset_pc = (hdr[0] << 24) | (hdr[1] << 16) | (hdr[2] << 8) | hdr[3];
        s->reset_sp = (hdr[4] << 24) | (hdr[5] << 16) | (hdr[6] << 8) | hdr[7];
    }

    /* リセット時に上記ベクタを CPU に適用するフックを登録 */
    qemu_register_reset(hobicom_cpu_reset, s);

    /* --- 内部RAM フォールバック初期化 (zero のみ)
     *     -drive if=none,index=0,file=fallback.bin,format=raw で指定したバイナリを
     *     内部RAM (0x01000000) の初期値としてロードする。
     *     ファイルがない場合はゼロ初期化のまま。
     *     Artix-7 は内部RAM が無く、プログラムは SD から DDR3 へロードされる。 --- */
    if (!artix) {
        DriveInfo *dinfo = drive_get(IF_NONE, 0, 0);
        if (dinfo) {
            BlockBackend *blk = blk_by_legacy_dinfo(dinfo);
            int64_t fsize = blk_getlength(blk);
            if (fsize < 0) fsize = 0;
            if (fsize > IRAM_SIZE) fsize = IRAM_SIZE;
            uint8_t *p = memory_region_get_ram_ptr(&s->iram);
            if (blk_pread(blk, 0, fsize, p, 0) < 0) {
                error_report("hobicom: could not read iram fallback image");
            }
        }
    }

    /* --- 外部カートリッジI2C (GPIO[0:2]) + EEPROM --- */
    {
        DeviceState *i2c_host = qdev_new(TYPE_HOBICOM_I2C_HOST);
        qdev_realize(i2c_host, NULL, &error_fatal);
        I2CBus *i2c_bus = i2c_init_bus(i2c_host, "hobicom-i2c-ext");
        bitbang_i2c_init(&s->i2c_ext, i2c_bus);
        s->i2c_ext.current_addr = -1;
        s->gpio_sda_in_ext = 1;

        /* Artix-7 は外部カート EEPROM を持たない (I2C[0:5] は予約・未配線)。
         * バスと bitbang I/F だけ張って EEPROM は付けない。 */
        DriveInfo *edinfo = artix ? NULL : drive_get(IF_NONE, 0, 1);
        if (artix) {
            /* EEPROM なし */
        } else if (edinfo) {
            BlockBackend *eblk = blk_by_legacy_dinfo(edinfo);
            int64_t esize = blk_getlength(eblk);
            if (esize < 0) esize = 0;
            if (esize > 65536) esize = 65536;
            uint8_t *ebuf = g_malloc0(65536);
            memset(ebuf, 0xff, 65536);
            if (esize > 0 && blk_pread(eblk, 0, esize, ebuf, 0) < 0) {
                error_report("hobicom: could not read external EEPROM image");
            }
            at24c_eeprom_init_rom(i2c_bus, 0x50, 65536, ebuf, esize);
            g_free(ebuf);
        } else {
            at24c_eeprom_init(i2c_bus, 0x50, 65536);
        }
    }

    /* --- 内蔵I2C (GPIO[3:5]) + EEPROM (漢字ROM等) --- */
    {
        DeviceState *i2c_host2 = qdev_new(TYPE_HOBICOM_I2C_HOST);
        qdev_realize(i2c_host2, NULL, &error_fatal);
        I2CBus *i2c_bus2 = i2c_init_bus(i2c_host2, "hobicom-i2c-int");
        bitbang_i2c_init(&s->i2c_int, i2c_bus2);
        s->i2c_int.current_addr = -1;
        s->gpio_sda_in_int = 1;

        /* Artix-7 は漢字 ROM を実行ファイルに埋め込むので内蔵 EEPROM 不要。 */
        DriveInfo *idinfo = artix ? NULL : drive_get(IF_NONE, 0, 2);
        if (artix) {
            /* EEPROM なし */
        } else if (idinfo) {
            BlockBackend *iblk = blk_by_legacy_dinfo(idinfo);
            int64_t isize = blk_getlength(iblk);
            if (isize < 0) isize = 0;
            if (isize > 65536) isize = 65536;
            uint8_t *ibuf = g_malloc0(65536);
            memset(ibuf, 0xff, 65536);
            if (isize > 0 && blk_pread(iblk, 0, isize, ibuf, 0) < 0) {
                error_report("hobicom: could not read internal EEPROM image");
            }
            at24c_eeprom_init_rom(i2c_bus2, 0x50, 65536, ibuf, isize);
            g_free(ibuf);
        } else {
            at24c_eeprom_init(i2c_bus2, 0x50, 65536);
        }
    }

    /* --- 周辺 MMIO --- */
    /* I/O 系 (0x02000000-): PS/2, FC, 1ms/1μs タイマー, GPIO, vblank */
    s->ps2_reg = 0;
    /* zero: +0x00 PS/2 / +0x04 FC。Artix-7 は PS/2 が無く、+0x00/+0x04 が
     * FC パッド 2 ポート (io_fcpad。io_page から引くので sysmem には載せない)。 */
    memory_region_init_io(&s->io_ps2, NULL, &ps2_ops, s,
                          "hobicom.ps2", 4);
    memory_region_add_subregion(sysmem, 0x02000000, &s->io_ps2);

    s->fc_state[0] = s->fc_state[1] = 0x00; /* 全ボタン離し (active-HIGH: 1=押し) */
    memory_region_init_io(&s->io_fc, NULL, &fc_ops, s,
                          "hobicom.fc", 4);
    memory_region_add_subregion(sysmem, 0x02000004, &s->io_fc);
    /* Artix-7 は I/O ブロックのページ (io_page) にだけ載せる */
    memory_region_init_io(&s->io_fcpad, NULL, &fcpad_ops, s,
                          "hobicom.fcpad", 8);

    /* タイマー 2 本を隣接配置 (0x08: 1ms, 0x0C: 1μs) */
    memory_region_init_io(&s->io_timer, NULL, &timer_ops, s,
                          "hobicom.timer", 4);
    memory_region_add_subregion(sysmem, 0x02000008, &s->io_timer);

    s->us_t0_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    memory_region_init_io(&s->io_us_timer, NULL, &us_timer_ops, s,
                          "hobicom.us_timer", 4);
    memory_region_add_subregion(sysmem, 0x0200000C, &s->io_us_timer);

    /* GPIO (DIR/OUT/IN の3レジスタ, 内部オフセット 0/4/8) */
    memory_region_init_io(&s->io_gpio, NULL, &gpio_ops, s,
                          "hobicom.gpio", 12);
    memory_region_add_subregion(sysmem, 0x02000010, &s->io_gpio);

    /* vblank 状態 (GPIO の後ろに移動) */
    memory_region_init_io(&s->io_vblank, NULL, &vblank_ops, s,
                          "hobicom.vblank", 4);
    memory_region_add_subregion(sysmem, 0x0200001C, &s->io_vblank);

    /* SPI マスター 4ch (0x02000020-0x0200005F, 各 16B 同形)
     *   ch0=SD カード, ch1=W5500 予定, ch2/3=予備 */
    memory_region_init_io(&s->io_spi, NULL, &spi_ops, s,
                          "hobicom.spi", 64);
    memory_region_add_subregion(sysmem, 0x02000020, &s->io_spi);

    /* --- math 塊 (0x60-0x97): FPU / CORDIC / RNG ---
     * FPU wrapper v2 (単精度, 0x02000060-0x0200007F, 32B) / CORDIC (0x02000080-0x0200008C)。
     * CPU ごとの実体 (2026-10-31、§5g)。Artix-7 は hobicom_artix_map_cpus() で CPU ごとの
     * 番地空間へ。zero は CPU0 の実体をシステムの番地空間へ。 */
    for (int i = 0; i < s->ncpu; i++) {
        HobicomCpu *c = &s->cpus[i];
        char *fname = g_strdup_printf("hobicom.cpu%d.fpu", i);
        char *cname = g_strdup_printf("hobicom.cpu%d.cordic", i);
        memory_region_init_io(&c->io_fpu, NULL, &fpu_ops, c, fname, 32);
        memory_region_init_io(&c->io_cordic, NULL, &cordic_ops, c, cname, 16);
        g_free(fname);
        g_free(cname);
    }
    if (!artix) {
        memory_region_add_subregion(sysmem, 0x02000060, &s->cpus[0].io_fpu);
        memory_region_add_subregion(sysmem, 0x02000080, &s->cpus[0].io_cordic);
    }

    /* RNG (0x02000090-0x02000097, math 塊の末尾)
     *   LFSR: 実機と同じ reset 値 0xACE1ACE1 (同シードから同列の契約)
     *   RAW : qemu_guest_getrandom_nofail() で別系列にシード、0 ならば 1 に昇格 */
    s->rng_lfsr_state = 0xACE1ACE1u;
    qemu_guest_getrandom_nofail(&s->rng_raw_state, sizeof(s->rng_raw_state));
    if (s->rng_raw_state == 0) {
        s->rng_raw_state = 1;
    }
    memory_region_init_io(&s->io_rng, NULL, &rng_ops, s,
                          "hobicom.rng", 8);
    memory_region_add_subregion(sysmem, 0x02000090, &s->io_rng);

    /* UART (0x020000A0-0x020000A8, math 塊の後ろ)
     * -serial stdio / tcp / chardev で指定された最初の CharBackend に接続。
     * 未指定時は /dev/null 相当 (送信は無視、受信なし)。 */
    s->uart_baud_div = 389;
    qemu_chr_fe_init(&s->uart_chr, serial_hd(0), &error_abort);
    qemu_chr_fe_set_handlers(&s->uart_chr, uart_can_receive, uart_receive,
                             NULL, NULL, s, NULL, true);
    memory_region_init_io(&s->io_uart, NULL, &uart_ops, s,
                          "hobicom.uart", 12);
    memory_region_add_subregion(sysmem, 0x020000A0, &s->io_uart);

    /* SPI バス × 4ch
     *   ch0 = ssi-sd (SD カード, ssi_create_bus + ssi-sd デバイス)
     *   ch1-3 = 空 (W5500 等を後でぶら下げる) */
    {
        DeviceState *spi_host = qdev_new(TYPE_HOBICOM_I2C_HOST);
        qdev_realize(spi_host, NULL, &error_fatal);

        /* ch0: SD カード */
        s->spi_bus[0] = ssi_create_bus(spi_host, "hobicom-spi0");
        {
            DeviceState *ssi_sd = qdev_new("ssi-sd");
            ssi_realize_and_unref(ssi_sd, s->spi_bus[0], &error_fatal);

            DriveInfo *sd_dinfo = drive_get(IF_SD, 0, 0);
            BlockBackend *sd_blk = sd_dinfo ? blk_by_legacy_dinfo(sd_dinfo) : NULL;
            DeviceState *sd_card = qdev_new(TYPE_SD_CARD_SPI);
            if (sd_blk) {
                qdev_prop_set_drive_err(sd_card, "drive", sd_blk, &error_fatal);
            }
            qdev_realize_and_unref(sd_card,
                                   qdev_get_child_bus(ssi_sd, "sd-bus"),
                                   &error_fatal);

            s->spi_cs_line[0] = qdev_get_gpio_in_named(ssi_sd, SSI_GPIO_CS, 0);
            qemu_set_irq(s->spi_cs_line[0], 1);  /* 初期 deassert */
        }

        /* ch1: W5500 (WIZnet hardware TCP/IP, netdev backend)
         *   起動時に `-netdev user,id=net0` 等で指定された NIC backend に接続。
         *   `-nic user,model=hobicom-w5500,mac=...` も使える (短縮形)。 */
        s->spi_bus[1] = ssi_create_bus(spi_host, "hobicom-spi1");
        {
            DeviceState *w5500 = qdev_new("hobicom-w5500");
            /* 指定があれば -nic 設定を紐付け (MAC アドレス・netdev リンク) */
            NICInfo *nd = qemu_find_nic_info("hobicom-w5500", true, NULL);
            if (nd) {
                qdev_set_nic_properties(w5500, nd);
            }
            ssi_realize_and_unref(w5500, s->spi_bus[1], &error_fatal);
            s->spi_cs_line[1] = qdev_get_gpio_in_named(w5500, SSI_GPIO_CS, 0);
            qemu_set_irq(s->spi_cs_line[1], 1);  /* 初期 deassert */
            /* W5500 INTn → SH-2 IRQ (vector 0x44, level 7) */
            qdev_connect_gpio_out_named(w5500, "irq", 0,
                qemu_allocate_irq(hobicom_w5500_irq_handler, s, 0));
        }

        /* ch2-3: バスのみ (将来用) */
        s->spi_bus[2] = ssi_create_bus(spi_host, "hobicom-spi2");
        s->spi_bus[3] = ssi_create_bus(spi_host, "hobicom-spi3");
    }

    /* Audio系 (0x03000000-): DAC, PCM, FM */
    s->audio.dac_val = 0;
    memory_region_init_io(&s->io_dac, NULL, &dac_ops, s,
                          "hobicom.dac", 4);
    memory_region_add_subregion(sysmem, 0x03000000, &s->io_dac);

    /* PCMプレイヤー (CTRL/START/END の3レジスタ, 内部オフセット 0/4/8) */
    memory_region_init_io(&s->io_pcm, NULL, &pcm_ops, s,
                          "hobicom.pcm", 12);
    memory_region_add_subregion(sysmem, 0x03000004, &s->io_pcm);

    /* FM音源 (emu2413) */
    s->audio.opll = OPLL_new(EMU2413_CLOCK, AUDIO_FREQ);
    OPLL_reset(s->audio.opll);
    memory_region_init_io(&s->io_fm, NULL, &fm_ops, s,
                          "hobicom.fm", 4);
    memory_region_add_subregion(sysmem, 0x03000010, &s->io_fm);

    /* PSG (emu76489) */
    s->audio.psg = SN76489_new(3579545, AUDIO_FREQ);
    SN76489_reset(s->audio.psg);
    memory_region_init_io(&s->io_psg, NULL, &psg_ops, s,
                          "hobicom.psg", 4);
    memory_region_add_subregion(sysmem, 0x03000014, &s->io_psg);

    /* AUDIO_CTRL + biquad 係数 (0x03000040-0x0300006F)
     * 初期状態 (実機と同じ): route_mode=0, 全係数=0, 履歴=0
     *   → biquad出力は常に0、mode 0なら bypass だけ通って既存カートは正常動作。
     *   mode 1-3 で使う場合は firmware/cart が恒等係数 (b0=0x4000) 等を書き込む。 */
    memory_region_init_io(&s->io_audio_ctrl, NULL, &audio_ctrl_ops, s,
                          "hobicom.audio_ctrl", 0x30);
    memory_region_add_subregion(sysmem, 0x03000040, &s->io_audio_ctrl);

    if (artix) {
        /* UART2 0x020000B0 (シリアルプリンタ) / 温度 0x020000F0 /
         * 割り込み 0x020000E0 / ピークメータ 0x03000018 */
        s->uart2_baud_div = 2314;   /* 44.44MHz / 2315 ≒ 19200bps */
        qemu_chr_fe_init(&s->uart2_chr, serial_hd(1), &error_abort);
        qemu_chr_fe_set_handlers(&s->uart2_chr, uart2_can_receive, uart2_receive,
                                 NULL, NULL, s, NULL, true);
        memory_region_init_io(&s->io_uart2, NULL, &uart2_ops, s,
                              "hobicom.uart2", 12);
        memory_region_add_subregion(sysmem, IO_UART2_BASE, &s->io_uart2);

        memory_region_init_io(&s->io_temp, NULL, &artix_temp_ops, s,
                              "hobicom.temp", 16);
        memory_region_add_subregion(sysmem, IO_TEMP_BASE, &s->io_temp);

        memory_region_init_io(&s->io_irq, NULL, &artix_irq_ops, s,
                              "hobicom.irq", 16);
        memory_region_add_subregion(sysmem, IO_IRQ_BASE, &s->io_irq);

        /* KBD 0x020000C0 (CH9350 ハードウェアパーサ、slot C+D = 32B) */
        memory_region_init_io(&s->io_kbd, NULL, &kbd_ops, s,
                              "hobicom.kbd", 0x20);
        memory_region_add_subregion(sysmem, 0x020000C0, &s->io_kbd);

        memory_region_init_io(&s->io_peak, NULL, &artix_peak_ops, s,
                              "hobicom.peak", 0x2C - 0x18 + 4);
        memory_region_add_subregion(sysmem, AUDIO_PEAK_BASE, &s->io_peak);
    }

    /* QEMUオーディオ出力 (mono, int16, AUDIO_FREQ Hz)
     * -machine hobicom,audiodev=<id> で指定されたバックエンドを使用。
     * 未指定または失敗時は音なしで起動を続行。 */
    if (s->audiodev_id) {
        struct audsettings as = {
            .freq       = AUDIO_FREQ,
            .nchannels  = 1,
            .fmt        = AUDIO_FORMAT_S16,
            .endianness = 0,
        };
        Error *local_err = NULL;
        s->audio.card.state = audio_state_by_name(s->audiodev_id, &local_err);
        if (s->audio.card.state &&
            AUD_register_card("hobicom", &s->audio.card, &local_err)) {
            s->audio.voice = AUD_open_out(
                &s->audio.card, NULL, "hobicom.out",
                s, hobicom_audio_callback, &as);
            if (s->audio.voice) {
                AUD_set_active_out(s->audio.voice, 1);
            }
        } else {
            warn_report("audio unavailable: %s", error_get_pretty(local_err));
            error_free(local_err);
        }
    }

  if (artix) {
    /* ===== Artix-7 グラフィック =====
     * テキスト VRAM 4 面 = RAM (面 = ADR[17:16])。
     * 画面レジスタページ = 構造化 MMIO (page 3 の DMA は CPU ごとに上に重ねる)。
     * 8bpp パレット (0x0B01) = RAM。0x0B02-0x0B04 (前の BG パレット / パターン、漢字 ROM)
     * は読むと 0。 */
    memory_region_init_ram(&s->artix_tvram, NULL, "hobicom.artix.tvram",
                           ARTIX_TVRAM_SPAN, &error_fatal);
    memory_region_add_subregion(sysmem, ARTIX_TVRAM_BASE, &s->artix_tvram);

    memory_region_init_io(&s->io_artix_scr, NULL, &artix_scr_ops, s,
                          "hobicom.artix.scrreg", ARTIX_SCRREG_SPAN);
    memory_region_add_subregion(sysmem, ARTIX_SCRREG_BASE, &s->io_artix_scr);

    memory_region_init_ram(&s->artix_pal8, NULL, "hobicom.artix.pal8",
                           ARTIX_PAL8_SPAN, &error_fatal);
    memory_region_add_subregion(sysmem, ARTIX_PAL8_BASE, &s->artix_pal8);

    memory_region_init_io(&s->io_artix_gone, NULL, &hobicom_zero_ops, s,
                          "hobicom.artix.gone", ARTIX_GONE_SPAN);
    memory_region_add_subregion(sysmem, ARTIX_GONE_BASE, &s->io_artix_gone);

    hobicom_artix_map_cpus(s);
  } else {
    /* VRAM Img0-3 (8bpp, 128×160)
     * 標準 RAM 方式: QEMU が管理する page-aligned RAM。
     * ゲスト書き込みは TCG TLB 高速パスで直接メモリアクセスになる。
     * composite_frame は memory_region_get_ram_ptr() で取得したポインタを使う。 */
    for (int i = 0; i < NUM_VRAM_PLANES; i++) {
        memory_region_init_ram(&s->io_vram[i], NULL,
                              i == 0 ? "hobicom.vram0" :
                              i == 1 ? "hobicom.vram1" :
                              i == 2 ? "hobicom.vram2" : "hobicom.vram3",
                              VRAM_BYTES, &error_fatal);
        memory_region_add_subregion(sysmem, 0x04000000 + i * 0x01000000,
                                    &s->io_vram[i]);
    }

    /* VRAM 16bit エイリアス 0x08000000 (Img01): MMIO のまま(使用頻度低)
     * v0/v1 は QEMU管理RAM の実ポインタを使う */
    static Vram16Pair vram16_pairs[2]; /* static: opaque pointer寿命 */
    vram16_pairs[0].v0 = memory_region_get_ram_ptr(&s->io_vram[0]);
    vram16_pairs[0].v1 = memory_region_get_ram_ptr(&s->io_vram[1]);
    memory_region_init_io(&s->io_vram16_01, NULL, &vram16_ops,
                          &vram16_pairs[0], "hobicom.vram01_16",
                          VRAM_BYTES * 2);
    memory_region_add_subregion(sysmem, 0x08000000, &s->io_vram16_01);

    /* VRAM 16bit エイリアス 0x09000000 (Img23) */
    vram16_pairs[1].v0 = memory_region_get_ram_ptr(&s->io_vram[2]);
    vram16_pairs[1].v1 = memory_region_get_ram_ptr(&s->io_vram[3]);
    memory_region_init_io(&s->io_vram16_23, NULL, &vram16_ops,
                          &vram16_pairs[1], "hobicom.vram23_16",
                          VRAM_BYTES * 2);
    memory_region_add_subregion(sysmem, 0x09000000, &s->io_vram16_23);

    /* TRAM Plane0-3: MMIO (32bit書き込みのエンディアン変換が必要) */
    static TramCtx tram_ctxs[NUM_VRAM_PLANES]; /* static: opaque寿命 */
    for (int i = 0; i < NUM_VRAM_PLANES; i++) {
        tram_ctxs[i].tram = s->video.tram[i];
        memory_region_init_io(&s->io_tram[i], NULL, &tram_ops,
                              &tram_ctxs[i],
                              i == 0 ? "hobicom.tram0" :
                              i == 1 ? "hobicom.tram1" :
                              i == 2 ? "hobicom.tram2" : "hobicom.tram3",
                              TRAM_WIDE_SIZE * 4);
        memory_region_add_subregion(sysmem, 0x0A000000 + i * 0x00010000,
                                    &s->io_tram[i]);
    }

    /* VCR */
    memory_region_init_io(&s->io_vcr, NULL, &vcr_ops, s,
                          "hobicom.vcr", VCR_REG_SIZE);
    memory_region_add_subregion(sysmem, 0x0B000000, &s->io_vcr);

    /* パレット Img0-3 */
    static PalCtx pal_ctxs[NUM_VRAM_PLANES]; /* static: opaque寿命 */
    for (int i = 0; i < NUM_VRAM_PLANES; i++) {
        pal_ctxs[i].pal = s->video.palette[i];
        memory_region_init_io(&s->io_pal[i], NULL, &pal_ops,
                              &pal_ctxs[i],
                              i == 0 ? "hobicom.pal0" :
                              i == 1 ? "hobicom.pal1" :
                              i == 2 ? "hobicom.pal2" : "hobicom.pal3",
                              PAL_ENTRIES * 4);
        memory_region_add_subregion(sysmem, 0x0B010000 + i * 0x00010000,
                                    &s->io_pal[i]);
    }
  }

    /* --- ディスプレイ初期化 --- */
    s->video.con = graphic_console_init(NULL, 0, &hobicom_gfx_ops, s);
    if (artix) {
        /* 実機の VGA 出力 (640×480) と同じ。合成は 320×240、表示で 2× 展開。 */
        qemu_console_resize(s->video.con, ARTIX_W * ARTIX_SCALE, ARTIX_H * ARTIX_SCALE);
    } else {
        qemu_console_resize(s->video.con,
                            LCD_W * LCD_SCALE, LCD_H * LCD_SCALE);
    }
    s->video.fb_dirty = true;

    /* --- キーボード --- */
    g_hobicom = s;
    /* Artix-7 は PS/2 が無く、キーボードは CH9350 (USB→UART) 経由。
     * ホストのキー入力を CH9350 フレームにして UART RX へ流す。
     * zero は従来どおり PS/2 (0x02000000) スキャンコード。 */
    if (artix) {
        sh2_irq_req_hook = hobicom_sh2_irq_req;   /* SR が下がったときに保留中の要求を立て直す (target/sh4) */
    }
    qemu_input_handler_register(NULL, artix ? &hobicom_ch9350_handler
                                            : &hobicom_input_handler);
    /* Artix-7: KBD ペリフェラル (0x020000C0) のマウス。相対移動 + ボタン + ホイール。 */
    if (artix) {
        qemu_input_handler_register(NULL, &hobicom_kbd_mouse_handler);
    }

    /* --- vblank / 1ms タイマー --- */
    s->vblank_timer     = timer_new_ns(QEMU_CLOCK_VIRTUAL,
                                       hobicom_vblank_cb, s);
    s->vblank_end_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL,
                                       hobicom_vblank_end_cb, s);
    s->ms_timer         = timer_new_ns(QEMU_CLOCK_VIRTUAL,
                                       hobicom_ms_cb, s);
    if (artix) {
        s->raster_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, hobicom_raster_cb, s);
        s->rs_last_raster = -1;
        s->rs_pending = -1;
        /* LINECMP リセット時の既定 = 240 (一致しない、U4) */
        s->scrreg[(SCR_COMMON_BASE + 0x10) / 4] = ARTIX_H;
        /* DIAG CTRL リセット時の既定 = maxout 15 (2026-10-18 実機測定) */
        s->scrreg[SCR_DIAG_BASE / 4] = 15;
    }
    s->vblank_next_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)
                        + VBL_PERIOD_NS(s);
    s->ms_next_ns     = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)
                        + TIMER_PERIOD_NS;
    timer_mod_ns(s->vblank_timer, s->vblank_next_ns);
    timer_mod_ns(s->ms_timer,     s->ms_next_ns);

    /* --- USBゲームパッドポーリング (CONFIG_SDL時のみ) --- */
#ifdef CONFIG_SDL
    memset(s->pad, 0, sizeof(s->pad));
    s->gamepad_inited = false;
    s->joy_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, hobicom_joy_cb, s);
    timer_mod_ns(s->joy_timer,
                 qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + JOY_POLL_NS);
#endif

    memory_region_transaction_commit();
}

/* ======================================================
 * マシン定義
 * ====================================================== */
static char *hobicom_get_audiodev(Object *obj, Error **errp)
{
    HobicomState *s = HOBICOM_MACHINE(obj);
    return g_strdup(s->audiodev_id);
}
static void hobicom_set_audiodev(Object *obj, const char *value, Error **errp)
{
    HobicomState *s = HOBICOM_MACHINE(obj);
    g_free(s->audiodev_id);
    s->audiodev_id = g_strdup(value);
}

static void hobicom_common_class_init(ObjectClass *oc, void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    mc->init         = hobicom_machine_init;
    mc->default_cpu_type = TYPE_SH7750R_CPU;
    mc->default_ram_size = 0;
    mc->no_floppy    = 1;
    mc->no_cdrom     = 1;
    mc->no_sdcard    = 1;

    object_class_property_add_str(oc, "audiodev",
                                  hobicom_get_audiodev,
                                  hobicom_set_audiodev);
    object_class_property_set_description(oc, "audiodev",
                                          "audio backend to use");
}

static void hobicom_artix_class_init(ObjectClass *oc, void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    mc->desc = "hobicom (Artix-7, SH-2 original computer)";
    mc->is_default = true;
    /* -smp N = hobicom_top の NCPU (artix 実機 1 / kintex 実機 8)。
     * -m = DDR3 の実容量 (artix 512M / kintex 256M)。CPU 情報 MEM_SIZE に出る */
    mc->max_cpus = HOBICOM_MAX_CPUS;
    mc->default_ram_size = DDR3_WIN;
    mc->default_ram_id   = "hobicom.ddr3";
}

static void hobicom_zero_class_init(ObjectClass *oc, void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    mc->desc = "hobicom zero (Cyclone V, SH-2 original computer)";
}

static const TypeInfo hobicom_machine_types[] = {
    {
        .name          = TYPE_HOBICOM_MACHINE_COMMON,
        .parent        = TYPE_MACHINE,
        .abstract      = true,
        .instance_size = sizeof(HobicomState),
        .class_init    = hobicom_common_class_init,
    },
    {
        .name          = TYPE_HOBICOM_MACHINE,
        .parent        = TYPE_HOBICOM_MACHINE_COMMON,
        .class_init    = hobicom_artix_class_init,
    },
    {
        .name          = TYPE_HOBICOM_ZERO_MACHINE,
        .parent        = TYPE_HOBICOM_MACHINE_COMMON,
        .class_init    = hobicom_zero_class_init,
    },
};

/* I2Cバスの親デバイス (bus=NULLのqbus_new禁止を回避する最小デバイス) */
static void hobicom_i2c_host_class_init(ObjectClass *klass, void *data) {}
static const TypeInfo hobicom_i2c_host_type = {
    .name          = TYPE_HOBICOM_I2C_HOST,
    .parent        = TYPE_DEVICE,
    .instance_size = sizeof(DeviceState),
    .class_init    = hobicom_i2c_host_class_init,
};

static void hobicom_machine_register_types(void)
{
    for (size_t i = 0; i < ARRAY_SIZE(hobicom_machine_types); i++) {
        type_register_static(&hobicom_machine_types[i]);
    }
    type_register_static(&hobicom_i2c_host_type);
}

type_init(hobicom_machine_register_types)
