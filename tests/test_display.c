#include "sdbg_display.h"

#include <assert.h>

int main(void)
{
    uint32_t rgba[24] = {0};
    uint16_t rgb[24] = {0};
    const unsigned stride = 8;

    const unsigned red32 = sdbg_pack_rgb(SDBG_PIXEL_8888, 0x0000FFu);
    assert(red32 == 0xFF0000FFu);
    sdbg_write_run(rgba, SDBG_PIXEL_8888, stride + 2, 3, red32);
    for (unsigned i = 0; i < 24; ++i)
        assert(rgba[i] == (i >= 10 && i <= 12 ? red32 : 0));

    const unsigned green16 = sdbg_pack_rgb(SDBG_PIXEL_565, 0x00FF00u);
    assert(green16 == 0x07E0u);
    sdbg_write_run(rgb, SDBG_PIXEL_565, 2 * stride + 2, 3, green16);
    for (unsigned i = 0; i < 24; ++i)
        assert(rgb[i] == (i >= 18 && i <= 20 ? green16 : 0));

    assert(sdbg_pack_rgb(SDBG_PIXEL_5551, 0xFF0000u) == 0xFC00u);
    assert(sdbg_pack_rgb(SDBG_PIXEL_4444, 0x00FF00u) == 0xF0F0u);

    SdbgFrame frame = {0x04000000u, 512, 480, 272, SDBG_PIXEL_8888};
    assert(sdbg_frame_valid(&frame));
    frame.base = 0x041FFFC0u;
    assert(!sdbg_frame_valid(&frame));
    frame.base = 0x04044000u;
    frame.format = SDBG_PIXEL_5551;
    assert(sdbg_frame_valid(&frame));
    frame.stride = 479;
    assert(!sdbg_frame_valid(&frame));
    frame.stride = 512;
    frame.format = 4;
    assert(!sdbg_frame_valid(&frame));
    return 0;
}
