#ifndef SDBG_DISPLAY_H
#define SDBG_DISPLAY_H

#include <stdint.h>

enum {
    SDBG_PIXEL_565 = 0,
    SDBG_PIXEL_5551,
    SDBG_PIXEL_4444,
    SDBG_PIXEL_8888
};

typedef struct {
    unsigned base;
    unsigned stride;
    unsigned width;
    unsigned height;
    unsigned format;
} SdbgFrame;

typedef struct {
    SdbgFrame frames[2];
} SdbgDisplay;

typedef struct {
    unsigned active;
    SdbgDisplay display[2];
} SdbgDisplayState;

static inline unsigned sdbg_pixel_bytes(unsigned format)
{
    return format == SDBG_PIXEL_8888 ? 4u : 2u;
}

static inline unsigned sdbg_pack_rgb(unsigned format, unsigned rgb)
{
    const unsigned r = rgb & 255u;
    const unsigned g = (rgb >> 8) & 255u;
    const unsigned b = (rgb >> 16) & 255u;

    switch (format) {
    case SDBG_PIXEL_565: return (r >> 3) | ((g >> 2) << 5) | ((b >> 3) << 11);
    case SDBG_PIXEL_5551: return (r >> 3) | ((g >> 3) << 5) | ((b >> 3) << 10) | 0x8000u;
    case SDBG_PIXEL_4444: return (r >> 4) | ((g >> 4) << 4) | ((b >> 4) << 8) | 0xF000u;
    default: return rgb | 0xFF000000u;
    }
}

static inline int sdbg_frame_valid(const SdbgFrame *frame)
{
    if (frame->format > SDBG_PIXEL_8888 || frame->width == 0 || frame->width > 480u ||
        frame->height == 0 || frame->height > 272u ||
        frame->stride < frame->width || frame->stride > 2048u) return 0;

    const unsigned end = 0x04200000u;
    if (frame->base < 0x04000000u || frame->base >= end) return 0;
    const unsigned bytes = sdbg_pixel_bytes(frame->format);
    return (frame->base & (bytes - 1u)) == 0 &&
           ((frame->height - 1u) * frame->stride + frame->width) * bytes <= end - frame->base;
}

static inline volatile void *sdbg_uncached_frame(const SdbgFrame *frame)
{
    return (volatile void *)(uintptr_t)(frame->base | 0x40000000u);
}

static inline void sdbg_write_run(volatile void *pixels, unsigned format,
                                 unsigned first, unsigned count, unsigned color)
{
    if (format == SDBG_PIXEL_8888) {
        volatile uint32_t *row = (volatile uint32_t *)pixels + first;
        for (unsigned x = 0; x < count; ++x) row[x] = color;
    } else {
        volatile uint16_t *row = (volatile uint16_t *)pixels + first;
        for (unsigned x = 0; x < count; ++x) row[x] = (uint16_t)color;
    }
}

#endif
