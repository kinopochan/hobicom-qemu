/*
 * emu76489.h -- SN76489 PSG emulator (lightweight, header)
 *
 * SPDX-License-Identifier: 0BSD
 * Copyright (C) 2026 Kinopo Kusabira (草片きのぽ)
 *
 * Permission to use, copy, modify, and/or distribute this software for any
 * purpose with or without fee is hereby granted.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 *
 * 3 tone channels (square wave, 10-bit period) + 1 noise channel (LFSR).
 * Each channel has 4-bit attenuation (0=max, 15=silent).
 *
 * Usage:
 *   SN76489 *psg = SN76489_new(3579545, 44100);
 *   SN76489_write(psg, data);       // single byte write
 *   int16_t sample = SN76489_calc(psg); // one sample per call
 *   SN76489_delete(psg);
 */

#ifndef EMU76489_H
#define EMU76489_H

#include <stdint.h>

typedef struct {
    /* tone channels 0-2, noise channel 3 */
    uint16_t tone_reg[4];   /* 10-bit period (ch0-2), noise control (ch3) */
    uint8_t  vol[4];        /* 4-bit attenuation per channel */
    uint8_t  latch_ch;      /* latched channel (0-3) */
    uint8_t  latch_type;    /* 0=tone/noise, 1=volume */

    /* internal counters */
    int32_t  counter[4];    /* down-counter for each channel */
    int8_t   output[4];     /* +1 or -1 for square wave */

    /* noise LFSR */
    uint16_t lfsr;
    uint8_t  noise_tap;     /* 0=periodic, 1=white */

    /* clock */
    uint32_t clock;
    uint32_t rate;
    uint32_t clock_frac;    /* fractional accumulator */
} SN76489;

SN76489 *SN76489_new(uint32_t clock, uint32_t rate);
void     SN76489_reset(SN76489 *psg);
void     SN76489_delete(SN76489 *psg);
void     SN76489_write(SN76489 *psg, uint8_t val);
int16_t  SN76489_calc(SN76489 *psg);

#endif /* EMU76489_H */
