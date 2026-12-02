/*
 * emu76489.c -- SN76489 PSG emulator
 *
 * Written from the SN76489 datasheet and publicly documented chip behaviour
 * (register format, 2 dB attenuation steps, 15-bit noise LFSR). No code from
 * other emulators was used.
 * Clock: typically 3,579,545 Hz (NTSC colorburst)
 * Internal divider: /16 per clock tick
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
 */

#include <stdlib.h>
#include <string.h>
#include "emu76489.h"

/* Volume table: 2dB attenuation steps, 15=silent.
 * Entry[n] = 8000 * pow(10, -0.1 * n) rounded. */
static const int16_t vol_table[16] = {
    8000, 6355, 5048, 4009, 3184, 2529, 2009, 1596,
    1268, 1007,  800,  635,  504,  401,  318,    0
};

#define LFSR_INIT  0x4000  /* 15-bit LFSR initial value */
#define LFSR_TAP   0x0009  /* taps at bit 0 and bit 3 (white noise) */

SN76489 *SN76489_new(uint32_t clock, uint32_t rate)
{
    SN76489 *psg = (SN76489 *)calloc(1, sizeof(SN76489));
    if (psg) {
        psg->clock = clock;
        psg->rate  = rate;
        SN76489_reset(psg);
    }
    return psg;
}

void SN76489_reset(SN76489 *psg)
{
    int i;
    for (i = 0; i < 4; i++) {
        psg->tone_reg[i] = 0;
        psg->vol[i]      = 0x0F;  /* silent */
        psg->counter[i]  = 0;
        psg->output[i]   = 1;
    }
    psg->latch_ch   = 0;
    psg->latch_type = 0;
    psg->lfsr       = LFSR_INIT;
    psg->noise_tap  = 0;
    psg->clock_frac = 0;
}

void SN76489_delete(SN76489 *psg)
{
    free(psg);
}

void SN76489_write(SN76489 *psg, uint8_t val)
{
    if (val & 0x80) {
        /* Latch byte: 1 cc t dddd */
        psg->latch_ch   = (val >> 5) & 0x03;
        psg->latch_type = (val >> 4) & 0x01;

        if (psg->latch_type) {
            /* Volume: 4-bit attenuation */
            psg->vol[psg->latch_ch] = val & 0x0F;
        } else {
            if (psg->latch_ch == 3) {
                /* Noise register: bit1-0=shift rate, bit2=FB mode */
                psg->tone_reg[3] = val & 0x07;
                psg->noise_tap = (val >> 2) & 0x01;
                psg->lfsr = LFSR_INIT;
            } else {
                /* Tone: update lower 4 bits, keep upper 6 */
                psg->tone_reg[psg->latch_ch] =
                    (psg->tone_reg[psg->latch_ch] & 0x3F0) | (val & 0x0F);
            }
        }
    } else {
        /* Data byte: 0 x dddddd */
        if (psg->latch_type) {
            psg->vol[psg->latch_ch] = val & 0x0F;
        } else {
            if (psg->latch_ch == 3) {
                psg->tone_reg[3] = val & 0x07;
                psg->noise_tap = (val >> 2) & 0x01;
                psg->lfsr = LFSR_INIT;
            } else {
                /* Tone: update upper 6 bits, keep lower 4 */
                psg->tone_reg[psg->latch_ch] =
                    (psg->tone_reg[psg->latch_ch] & 0x00F) |
                    ((uint16_t)(val & 0x3F) << 4);
            }
        }
    }
}

/* Advance the PSG by one internal clock tick (/16 divider).
 * Called at clock/16 rate. */
static void sn76489_tick(SN76489 *psg)
{
    int i;

    /* Tone channels 0-2 */
    for (i = 0; i < 3; i++) {
        if (psg->counter[i] <= 0) {
            uint16_t period = psg->tone_reg[i];
            if (period == 0) period = 1;
            psg->counter[i] = (int32_t)period;
            psg->output[i]  = -psg->output[i];
        }
        psg->counter[i]--;
    }

    /* Noise channel */
    if (psg->counter[3] <= 0) {
        uint16_t nr = psg->tone_reg[3] & 0x03;
        int32_t period;
        if (nr == 3) {
            /* Use tone channel 2's period */
            period = psg->tone_reg[2];
            if (period == 0) period = 1;
        } else {
            period = 0x10 << nr;  /* 0x10, 0x20, 0x40 */
        }
        psg->counter[3] = period;

        /* Shift LFSR on every other toggle (same as output flip) */
        psg->output[3] = -psg->output[3];
        if (psg->output[3] == 1) {
            if (psg->noise_tap) {
                /* White noise: XOR feedback from tapped bits */
                int feedback = 0;
                uint16_t tmp = psg->lfsr & LFSR_TAP;
                while (tmp) { feedback ^= 1; tmp &= tmp - 1; }
                psg->lfsr = (psg->lfsr >> 1) | (feedback << 14);
            } else {
                /* Periodic noise: single-bit feedback from bit 0 */
                uint16_t feedback = psg->lfsr & 1;
                psg->lfsr = (psg->lfsr >> 1) | (feedback << 14);
            }
        }
    }
    psg->counter[3]--;
}

int16_t SN76489_calc(SN76489 *psg)
{
    int32_t out = 0;
    int i;

    /* Advance internal clock: clock/16 ticks per output sample */
    psg->clock_frac += psg->clock / 16;
    int ticks = (int)(psg->clock_frac / psg->rate);
    psg->clock_frac %= psg->rate;

    /* Advance by accumulated ticks */
    for (int t = 0; t < ticks; t++) {
        sn76489_tick(psg);
    }

    /* Mix tone channels */
    for (i = 0; i < 3; i++) {
        out += (int32_t)psg->output[i] * vol_table[psg->vol[i]];
    }

    /* Noise channel: use LFSR bit 0 for output polarity */
    int8_t noise_out = (psg->lfsr & 1) ? 1 : -1;
    out += (int32_t)noise_out * vol_table[psg->vol[3]];

    /* Scale down: 4 channels, max amplitude ~8000 each → /4 */
    out /= 4;
    if (out >  32767) out =  32767;
    if (out < -32768) out = -32768;

    return (int16_t)out;
}
