/**
 *
 *
 * @module AppSandbox/tools/tests/remote_windows_badge_test
 *
 * @file      remote_windows_badge_test.c
 * @author    Gage Sorrell <gage@sorrell.sh>
 * @copyright (c) 2026 Gage Sorrell
 * @license   MIT
 */

/* Remote Windows taskbar badge: color rules, the host accent lookup and the rendered icon.
   --evidence <dir> also writes badges.bmp: each badge over a light and a dark taskbar color. */
#include <windows.h>
#include <objbase.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../src/backend_win/remote_windows_badge.h"

static int g_failures;

#define CHECK(cond, ...) do { if (!(cond)) { ++g_failures; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* Straight-alpha BGRA of an icon, top-down. */
static unsigned char *icon_pixels(HICON icon, int *size)
{
    ICONINFO ii;
    BITMAP bm;
    BITMAPINFO bi;
    unsigned char *pixels = NULL;
    HDC dc;
    if (!GetIconInfo(icon, &ii)) return NULL;
    if (GetObjectW(ii.hbmColor, sizeof(bm), &bm) && bm.bmWidth == bm.bmHeight) {
        ZeroMemory(&bi, sizeof(bi));
        bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
        bi.bmiHeader.biWidth = bm.bmWidth;
        bi.bmiHeader.biHeight = -bm.bmHeight;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        pixels = (unsigned char *)malloc((size_t)bm.bmWidth * bm.bmHeight * 4);
        dc = GetDC(NULL);
        if (pixels && !GetDIBits(dc, ii.hbmColor, 0, (UINT)bm.bmHeight, pixels, &bi, DIB_RGB_COLORS)) {
            free(pixels);
            pixels = NULL;
        }
        ReleaseDC(NULL, dc);
        *size = bm.bmWidth;
    }
    DeleteObject(ii.hbmColor);
    DeleteObject(ii.hbmMask);
    return pixels;
}

static unsigned pixel_rgb(const unsigned char *p) { return ((unsigned)p[2] << 16) | ((unsigned)p[1] << 8) | p[0]; }

/* Opaque and within `tolerance` of rgb on every channel. */
static int near_rgb(const unsigned char *p, unsigned rgb, int tolerance)
{
    return p[3] == 255 && abs((int)p[2] - (int)((rgb >> 16) & 0xFF)) <= tolerance &&
           abs((int)p[1] - (int)((rgb >> 8) & 0xFF)) <= tolerance && abs((int)p[0] - (int)(rgb & 0xFF)) <= tolerance;
}

static void test_colors(void)
{
    AsbRwBadgeColors c;
    CHECK(asb_rw_badge_is_light(0xFFFFFF), "white is light");
    CHECK(!asb_rw_badge_is_light(0x000000), "black is dark");
    CHECK(!asb_rw_badge_is_light(0x0078D4), "default blue is dark");
    CHECK(asb_rw_badge_is_light(0xFFB900), "gold is light");
    CHECK(asb_rw_badge_is_light(0x99EBFF), "light blue (Windows dark-theme accent) is light");
    /* Boundary: (5G + 2R + B) must exceed 1024. */
    CHECK(!asb_rw_badge_is_light(0x808080), "0x808080 sums to 1024: dark");
    CHECK(asb_rw_badge_is_light(0x808081), "0x808081 sums to 1025: light");

    asb_rw_badge_colors(0x0078D4, 0, &c);
    CHECK(c.background == 0x0078D4 && c.foreground == ASB_RW_BADGE_LIGHT_TEXT, "blue accent: %06X/%06X", c.background, c.foreground);
    asb_rw_badge_colors(0xFFB900, 0, &c);
    CHECK(c.background == 0xFFB900 && c.foreground == ASB_RW_BADGE_DARK_TEXT, "gold accent: %06X/%06X", c.background, c.foreground);
    asb_rw_badge_colors(0xFF0078D4, 0, &c);
    CHECK(c.background == 0x0078D4, "alpha byte ignored: %06X", c.background);

    {
        static const unsigned accents[] = { 0x0078D4, 0xFFB900, 0xE81123, 0x107C10, 0x99EBFF, 0x000000, 0xFFFFFF, 0x808081 };
        size_t i;
        for (i = 0; i < sizeof(accents) / sizeof(accents[0]); ++i) {
            AsbRwBadgeColors color, gray;
            unsigned r, g, b;
            asb_rw_badge_colors(accents[i], 0, &color);
            asb_rw_badge_colors(accents[i], 1, &gray);
            r = (gray.background >> 16) & 0xFF; g = (gray.background >> 8) & 0xFF; b = gray.background & 0xFF;
            CHECK(r == g && g == b, "grayscale background of %06X is gray: %06X", accents[i], gray.background);
            CHECK(gray.foreground == color.foreground, "grayscale keeps the foreground of %06X", accents[i]);
            CHECK(gray.foreground == 0x000000 || gray.foreground == 0xFFFFFF, "foreground is black or white");
        }
    }
    asb_rw_badge_colors(0x0078D4, 1, &c);
    CHECK(c.background == 0x666666, "blue gray: %06X", c.background);   /* (2*0 + 5*120 + 212 + 4) / 8 = 102 */
}

static void test_accent_and_size(void)
{
    unsigned accent = asb_rw_badge_accent();
    unsigned size = asb_rw_badge_size();
    CHECK(accent <= 0xFFFFFF, "accent is RGB: %08X", accent);
    CHECK(size >= 16 && size <= 256, "overlay size %u", size);
    printf("host accent #%06X, overlay %u px\n", accent, size);
}

static void test_icon(unsigned size, unsigned background, unsigned foreground)
{
    AsbRwBadgeColors c;
    HICON icon;
    unsigned char *px;
    int got = 0, x, y, fg = 0, bg = 0, clear = 0;
    c.background = background;
    c.foreground = foreground;
    icon = asb_rw_badge_icon(size, &c);
    CHECK(icon != NULL, "icon %u px", size);
    if (!icon) return;
    px = icon_pixels(icon, &got);
    CHECK(px && got == (int)size, "icon pixels %u px (got %d)", size, got);
    if (px && got == (int)size) {
        const unsigned char *corner = px;
        const unsigned char *top = px + ((size_t)(size / 8) * size + size / 2) * 4;   /* inside the circle, above the glyph */
        CHECK(corner[3] == 0, "corner transparent (alpha %u)", corner[3]);
        CHECK(top[3] == 255 && pixel_rgb(top) == background, "badge fill %06X (got %06X alpha %u)", background, pixel_rgb(top), top[3]);
        for (y = 0; y < (int)size; ++y)
            for (x = 0; x < (int)size; ++x) {
                const unsigned char *p = px + ((size_t)y * size + x) * 4;
                if (!p[3]) { ++clear; continue; }
                if (near_rgb(p, foreground, 40)) ++fg;
                else if (near_rgb(p, background, 0)) ++bg;
            }
        CHECK(fg > 0, "glyph drawn in %06X at %u px", foreground, size);
        CHECK(bg > fg, "glyph inside the fill at %u px (fill %d, glyph %d)", size, bg, fg);
        CHECK(clear > 0 && clear < (int)(size * size) / 2, "round badge at %u px (%d clear)", size, clear);
        /* The glyph stays in the middle of the circle. */
        {
            int minx = (int)size, maxx = -1, miny = (int)size, maxy = -1;
            for (y = 0; y < (int)size; ++y)
                for (x = 0; x < (int)size; ++x) {
                    const unsigned char *p = px + ((size_t)y * size + x) * 4;
                    if (p[3] != 255 || pixel_rgb(p) == background) continue;
                    if (x < minx) minx = x;
                    if (x > maxx) maxx = x;
                    if (y < miny) miny = y;
                    if (y > maxy) maxy = y;
                }
            CHECK(maxx >= 0 && abs((minx + maxx) - (int)size + 1) <= 2 && abs((miny + maxy) - (int)size + 1) <= 2,
                  "glyph centered at %u px (%d..%d, %d..%d)", size, minx, maxx, miny, maxy);
        }
    }
    free(px);
    DestroyIcon(icon);
    CHECK(asb_rw_badge_icon(0, &c) == NULL, "size 0 refused");
    CHECK(asb_rw_badge_icon(size, NULL) == NULL, "no colors refused");
}

static void write_evidence(const char *dir)
{
    static const unsigned accents[] = { 0x0078D4, 0xFFB900, 0xE81123, 0x107C10, 0x99EBFF, 0x744DA9 };
    static const unsigned sizes[] = { 16, 20, 24, 32, 48, 64 };
    static const unsigned bars[] = { 0xEEEEEE, 0x202020 };
    const int cell = 72, cols = 6, rows = 2 * 2 * 6;
    int w = cols * cell, h = rows * cell, row = 0;
    char path[MAX_PATH];
    unsigned char *img = (unsigned char *)malloc((size_t)w * h * 4);
    size_t a, s, k, g;
    FILE *f;
    if (!img) return;
    for (k = 0; k < 2; ++k)
        for (g = 0; g < 2; ++g)
            for (a = 0; a < sizeof(accents) / sizeof(accents[0]); ++a, ++row) {
                AsbRwBadgeColors c;
                int x, y;
                asb_rw_badge_colors(accents[a], (int)g, &c);
                for (y = row * cell; y < (row + 1) * cell; ++y)
                    for (x = 0; x < w; ++x) {
                        unsigned char *p = img + ((size_t)y * w + x) * 4;
                        p[0] = (unsigned char)bars[k]; p[1] = (unsigned char)(bars[k] >> 8); p[2] = (unsigned char)(bars[k] >> 16); p[3] = 255;
                    }
                for (s = 0; s < sizeof(sizes) / sizeof(sizes[0]); ++s) {
                    HICON icon = asb_rw_badge_icon(sizes[s], &c);
                    int got = 0;
                    unsigned char *px = icon ? icon_pixels(icon, &got) : NULL;
                    int ox = (int)s * cell + (cell - got) / 2, oy = row * cell + (cell - got) / 2;
                    for (y = 0; px && y < got; ++y)
                        for (x = 0; x < got; ++x) {
                            const unsigned char *src = px + ((size_t)y * got + x) * 4;
                            unsigned char *dst = img + ((size_t)(oy + y) * w + ox + x) * 4;
                            int ch;
                            for (ch = 0; ch < 3; ++ch) dst[ch] = (unsigned char)((src[ch] * src[3] + dst[ch] * (255 - src[3]) + 127) / 255);
                        }
                    free(px);
                    if (icon) DestroyIcon(icon);
                }
            }
    snprintf(path, sizeof(path), "%s\\badges.bmp", dir);
    if (fopen_s(&f, path, "wb") == 0 && f) {
        BITMAPFILEHEADER fh;
        BITMAPINFOHEADER ih;
        ZeroMemory(&fh, sizeof(fh));
        ZeroMemory(&ih, sizeof(ih));
        fh.bfType = 0x4D42;
        fh.bfOffBits = sizeof(fh) + sizeof(ih);
        fh.bfSize = fh.bfOffBits + (DWORD)w * h * 4;
        ih.biSize = sizeof(ih);
        ih.biWidth = w;
        ih.biHeight = -h;
        ih.biPlanes = 1;
        ih.biBitCount = 32;
        fwrite(&fh, sizeof(fh), 1, f);
        fwrite(&ih, sizeof(ih), 1, f);
        fwrite(img, 4, (size_t)w * h, f);
        fclose(f);
        printf("evidence: %s\n", path);
    }
    free(img);
}

int main(int argc, char **argv)
{
    const char *evidence = NULL;
    int i;
    for (i = 1; i < argc; ++i)
        if (!strcmp(argv[i], "--evidence") && i + 1 < argc) evidence = argv[++i];
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    if (FAILED(CoInitializeEx(NULL, COINIT_APARTMENTTHREADED))) { printf("FAIL: COM\n"); return 1; }
    test_colors();
    test_accent_and_size();
    test_icon(16, 0x0078D4, 0xFFFFFF);
    test_icon(24, 0xFFB900, 0x000000);
    test_icon(32, 0x5D5D5D, 0xFFFFFF);
    test_icon(64, 0xE81123, 0xFFFFFF);
    if (evidence) write_evidence(evidence);
    CoUninitialize();
    if (g_failures) { printf("%d failure(s)\n", g_failures); return 1; }
    printf("remote windows badge tests passed\n");
    return 0;
}
