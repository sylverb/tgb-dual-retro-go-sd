/*
 * gb_scale.c -- 160x144 to 266x240 (FIT) and 320x240 (FULL) using a 1D CPU
 * horizontal lane + AHB row ring + DMA2D vertical blend, modeled on
 * gba_scale.c (see https://github.com/sylverb/gba-retro-go-sd/blob/a0cf8dc/src/porting/gba_scale.c).
 */
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include "gw_malloc.h"
#ifndef HOST_BUILD
#include "stm32h7xx.h"
#endif
#include "gb_scale.h"

#define SRC_W      160
#define SRC_H      144
#define LCD_W      320
#define FIT_W      266
#define FIT_HPAD   ((LCD_W - FIT_W) / 2)
#define SLOTS      5
#define XMASK      0x07E0F81Fu

/* imlib's 5-bit blend-weight curve (same table as what was in src/bilinear.c). */
static const uint8_t wlut[32] = {
    0, 0, 0, 0, 1, 1, 1, 2, 3, 4, 5, 6, 8, 10, 12, 15,
    17, 20, 22, 24, 26, 27, 28, 29, 30, 31, 31, 31, 32, 32, 32, 32
};

/* 32-bit load of a 16-bit-aligned pixel pair: s[0] | s[1] << 16.
 * may_alias lets the compiler emit one unaligned LDR (allowed on Cortex-M7
 * Normal memory) instead of byte loads. */
typedef uint32_t __attribute__((may_alias)) unaligned_u32;

static inline uint32_t load_pair(const uint16_t *p)
{
    return *(const unaligned_u32 *)p;
}

#ifdef HOST_BUILD
#ifndef __SMLAD
static inline int32_t __SMLAD(uint32_t x, uint32_t y, int32_t sum)
{
    int16_t a = (int16_t)(x & 0xffff);
    int16_t b = (int16_t)(y & 0xffff);
    int16_t c = (int16_t)(x >> 16);
    int16_t d = (int16_t)(y >> 16);
    return sum + (int32_t)a * (int32_t)b + (int32_t)c * (int32_t)d;
}
#endif
#endif

static uint16_t *ring[SLOTS];
static int ready;
static uint8_t xtab_idx[2][LCD_W];
static uint32_t xtab_smuad[2][LCD_W];

static void build_xtab(int slot, int out_w)
{
    int32_t accum = -0x8000;
    int32_t xfrac = (int32_t)(((uint64_t)0x10000 * SRC_W) / out_w);
    for (int x = 0; x < out_w; x++, accum += xfrac) {
        int i0 = accum >> 16;
        uint32_t w = wlut[(accum >> 11) & 0x1F];
        if (i0 < 0) {
            i0 = 0;
            w = 0;
        } else if (i0 >= SRC_W - 1) {
            i0 = SRC_W - 2;
            w = 32;
        }
        xtab_idx[slot][x] = (uint8_t)i0;
        xtab_smuad[slot][x] = (w << 16) | (32 - w);
    }
}

int gb_scale_init(void)
{
    if (ready)
        return ready > 0;
    uint8_t *m = (uint8_t *)ahb_calloc(SLOTS * LCD_W * 2 + 32, 1);
    if (!m) {
        printf("gb: no AHB for the scaler's row ring\n");
        ready = -1;
        return 0;
    }
    m = (uint8_t *)(((uintptr_t)m + 31u) & ~(uintptr_t)31u);
    for (int i = 0; i < SLOTS; i++)
        ring[i] = (uint16_t *)(m + (size_t)i * LCD_W * 2);
    build_xtab(0, FIT_W);
    build_xtab(1, LCD_W);
    ready = 1;
    return 1;
}

static inline uint32_t expand(uint32_t c) { return (c | (c << 16)) & XMASK; }
static inline uint32_t fold(uint32_t e) { return (e | (e >> 16)) & 0xFFFFu; }

/* One output row lane: 2-tap horizontal blend, bit-identical to imlib's. */
static void lane_bilinear(uint16_t *restrict d, const uint16_t *restrict s, int out_w, int slot)
{
    const uint8_t *idx = xtab_idx[slot];
    const uint32_t *smuad_t = xtab_smuad[slot];
    for (int x = 0; x < out_w; x++) {
        uint32_t rgb = load_pair(s + idx[x]);
        uint32_t smuad = smuad_t[x];
        uint32_t rb = ((rgb >> 1) & 0x7C007C00u) | (rgb & 0x001F001Fu);
        uint32_t g = rgb & 0x07E007E0u;
        int rb_out = (__SMLAD(smuad, rb, 0x4010) >> 5) & 0x7C1F;
        int g_out = (__SMLAD(smuad, g, 0x200) >> 5) & 0x07E0;
        d[x] = (uint16_t)(((rb_out << 1) & 0xF800) | g_out | (rb_out & 0x001F));
    }
}

#ifndef HOST_BUILD
static inline void d2_wait(void)
{
    while (DMA2D->CR & DMA2D_CR_START) { }
}

static void d2_frame_begin(int out_w)
{
    d2_wait();
    DMA2D->CR = 0;
    DMA2D->BGPFCCR = (0xFFu << DMA2D_BGPFCCR_ALPHA_Pos) | DMA2D_BGPFCCR_AM_0 |
                     (2u << DMA2D_BGPFCCR_CM_Pos);            /* RGB565 */
    DMA2D->OPFCCR  = 2u << DMA2D_OPFCCR_CM_Pos;               /* RGB565 */
    DMA2D->FGOR = 0;
    DMA2D->BGOR = 0;
    DMA2D->OOR  = 0;
    DMA2D->NLR  = ((uint32_t)out_w << DMA2D_NLR_PL_Pos) | (1u << DMA2D_NLR_NL_Pos);
    DMA2D->IFCR = 0x3Fu;
}

/* out row = a*(32-wy) + b*wy /32, written by DMA2D */
static void d2_kick(const uint16_t *a, const uint16_t *b, uint32_t wy, uint16_t *dst, int out_w)
{
    (void)out_w;
    uint32_t alpha = (wy * 255u + 16u) >> 5;
    d2_wait();
    DMA2D->FGPFCCR = (alpha << DMA2D_FGPFCCR_ALPHA_Pos) | DMA2D_FGPFCCR_AM_0 |
                     (2u << DMA2D_FGPFCCR_CM_Pos);
    DMA2D->FGMAR = (uint32_t)(uintptr_t)b;
    DMA2D->BGMAR = (uint32_t)(uintptr_t)a;
    DMA2D->OMAR  = (uint32_t)(uintptr_t)dst;
    DMA2D->CR    = DMA2D_CR_MODE_1 | DMA2D_CR_START;          /* M2M blend */
}
#else
static void d2_frame_begin(int out_w) { (void)out_w; }
static void d2_wait(void) {}
static void d2_kick(const uint16_t *a, const uint16_t *b, uint32_t wy, uint16_t *dst, int out_w)
{
    for (int x = 0; x < out_w; x++) {
        uint32_t e = (expand(a[x]) * (32u - wy) + expand(b[x]) * wy) >> 5;
        dst[x] = (uint16_t)fold(e & XMASK);
    }
}
#endif

static void scale_rows(const uint16_t *src, uint16_t *dst, int out_w, int out_h, int is_fit)
{
    /* imlib's mapping: center-aligned (-0.5 px), 16.16 accumulator. */
    const uint32_t ystep = ((uint32_t)0x10000 * (uint32_t)SRC_H) / (uint32_t)out_h;
    uint16_t *A = NULL, *B = NULL;
    int A_src = -1, B_src = -1;
    const uint16_t *ia = NULL, *ib = NULL;
    int32_t sy = -0x8000;

    d2_frame_begin(out_w);
    for (int dy = 0; dy < out_h; dy++, sy += (int32_t)ystep, dst += LCD_W) {
        int r0 = sy >> 16;
        int r1 = r0 + 1;
        uint32_t wy = wlut[(sy >> 11) & 0x1F];
        if (r0 < 0) {
            r0 = 0;
            r1 = 0;
        } else if (r0 >= SRC_H - 1) {
            r0 = SRC_H - 1;
            r1 = SRC_H - 1;
        }
        if (r1 == r0)
            wy = 0;

        if (A_src != r0) {
            if (B_src == r0) {
                uint16_t *t = A; A = B; B = t;
                int ts = A_src; A_src = B_src; B_src = ts;
            } else {
                uint16_t *f = NULL;
                for (int k = 0; k < SLOTS && !f; k++) {
                    uint16_t *s = ring[k];
                    if (s != A && s != B && s != ia && s != ib) f = s;
                }
                A = f;
                lane_bilinear(A, src + (size_t)r0 * SRC_W, out_w, is_fit ? 0 : 1);
#ifndef HOST_BUILD
                SCB_CleanDCache_by_Addr((uint32_t *)A, LCD_W * 2);
#endif
                A_src = r0;
            }
        }
        if (wy && B_src != r1) {
            uint16_t *f = NULL;
            for (int k = 0; k < SLOTS && !f; k++) {
                uint16_t *s = ring[k];
                if (s != A && s != B && s != ia && s != ib) f = s;
            }
            B = f;
            lane_bilinear(B, src + (size_t)r1 * SRC_W, out_w, is_fit ? 0 : 1);
#ifndef HOST_BUILD
            SCB_CleanDCache_by_Addr((uint32_t *)B, LCD_W * 2);
#endif
            B_src = r1;
        }

        const uint16_t *lo = wy ? B : A;
        d2_kick(A, lo, wy, dst, out_w);
        ia = A;
        ib = lo;
    }
    d2_wait();
}

void gb_scale_fit(const uint16_t *src, uint16_t *dst_320_row0, int out_h)
{
    scale_rows(src, dst_320_row0 + FIT_HPAD, FIT_W, out_h, 1);
}

void gb_scale_full(const uint16_t *src, uint16_t *dst_320_row0, int out_h)
{
    scale_rows(src, dst_320_row0, LCD_W, out_h, 0);
}
