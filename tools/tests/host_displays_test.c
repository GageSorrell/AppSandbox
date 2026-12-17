#include "../../src/backend_win/host_displays.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <wchar.h>

static void test_pnp_decode(void)
{
    WCHAR code[4];
    /* Windows returns these WORDs from EDID byte pairs 10 AC, 4C 2D and 63 3A. */
    assert(host_display_decode_pnp(0xac10, code) && wcscmp(code, L"DEL") == 0);
    assert(host_display_decode_pnp(0x2d4c, code) && wcscmp(code, L"SAM") == 0);
    assert(host_display_decode_pnp(0x3a63, code) && wcscmp(code, L"XYZ") == 0);
    assert(!host_display_decode_pnp(0, code) && !code[0]);
    assert(!host_display_decode_pnp(0xbf10, code) && !code[0]);
    assert(!host_display_decode_pnp(0xac90, code) && !code[0]);
}

static void test_oriented_size(void)
{
    HostDisplaySize size = host_display_oriented_size(2560, 1440, DISPLAYCONFIG_ROTATION_IDENTITY);
    assert(size.width == 2560 && size.height == 1440);
    size = host_display_oriented_size(2560, 1440, DISPLAYCONFIG_ROTATION_ROTATE90);
    assert(size.width == 1440 && size.height == 2560);
    size = host_display_oriented_size(2560, 1440, DISPLAYCONFIG_ROTATION_ROTATE180);
    assert(size.width == 2560 && size.height == 1440);
    size = host_display_oriented_size(2560, 1440, DISPLAYCONFIG_ROTATION_ROTATE270);
    assert(size.width == 1440 && size.height == 2560);
}

static void test_aspect_box(void)
{
    HostDisplayBox box = host_display_aspect_box(2560, 1440, 28);
    assert(box.width == 28 && box.height == 15.75);
    box = host_display_aspect_box(1440, 2560, 28);
    assert(box.width == 15.75 && box.height == 28);
    box = host_display_aspect_box(1200, 1200, 28);
    assert(box.width == 28 && box.height == 28);
    box = host_display_aspect_box(1, 3, 28);
    assert(fabs(box.width - 28.0 / 3.0) < 1e-12 && box.height == 28);
    box = host_display_aspect_box(0, 1440, 28);
    assert(box.width == 0 && box.height == 0);
    box = host_display_aspect_box(2560, 1440, 0);
    assert(box.width == 0 && box.height == 0);
}

int main(void)
{
    test_pnp_decode();
    test_oriented_size();
    test_aspect_box();
    puts("Host display tests passed.");
    return 0;
}
