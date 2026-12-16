/**
 *
 *
 * @module AppSandbox/src/backend_win/remote_windows_badge
 *
 * @file      remote_windows_badge.cpp
 * @author    Gage Sorrell <gage@sorrell.sh>
 * @copyright (c) 2026 Gage Sorrell
 * @license   MIT
 */

/* Remote Windows taskbar badge (see remote_windows_badge.h). */
#include "remote_windows_badge.h"
#include <d2d1.h>
#include <dwrite.h>
#include <wincodec.h>
#include <dwmapi.h>
#include <shellscalingapi.h>
#include <roapi.h>
#include <wrl/client.h>
#include <wrl/wrappers/corewrappers.h>
#include <windows.ui.viewmanagement.h>
#include <vector>

#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "shcore.lib")
#pragma comment(lib, "runtimeobject.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "user32.lib")

using Microsoft::WRL::ComPtr;

namespace {

uint32_t rgb_of(unsigned r, unsigned g, unsigned b)
{
    return ((r & 0xFFu) << 16) | ((g & 0xFFu) << 8) | (b & 0xFFu);
}

bool accent_from_uisettings(uint32_t *out)
{
    using namespace ABI::Windows::UI::ViewManagement;
    ComPtr<IInspectable> inspectable;
    HRESULT hr = RoActivateInstance(
        Microsoft::WRL::Wrappers::HStringReference(RuntimeClass_Windows_UI_ViewManagement_UISettings).Get(), &inspectable);
    if (FAILED(hr)) return false;
    ComPtr<IUISettings3> settings;
    if (FAILED(inspectable.As(&settings))) return false;
    ABI::Windows::UI::Color c = {};
    if (FAILED(settings->GetColorValue(UIColorType_Accent, &c))) return false;
    *out = rgb_of(c.R, c.G, c.B);
    return true;
}

bool accent_from_registry(uint32_t *out)
{
    DWORD value = 0, size = sizeof(value);   /* 0xAABBGGRR */
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Accent",
                     L"AccentColorMenu", RRF_RT_REG_DWORD, nullptr, &value, &size) != ERROR_SUCCESS)
        return false;
    *out = rgb_of(value & 0xFFu, (value >> 8) & 0xFFu, (value >> 16) & 0xFFu);
    return true;
}

bool accent_from_dwm(uint32_t *out)
{
    DWORD argb = 0;
    BOOL opaque = FALSE;
    if (FAILED(DwmGetColorizationColor(&argb, &opaque))) return false;
    *out = argb & 0xFFFFFFu;
    return true;
}

D2D1_COLOR_F d2d_color(uint32_t rgb)
{
    return D2D1::ColorF(((rgb >> 16) & 0xFFu) / 255.0f, ((rgb >> 8) & 0xFFu) / 255.0f, (rgb & 0xFFu) / 255.0f, 1.0f);
}

/* The first installed Fluent icon font that has the glyph. */
ComPtr<IDWriteFontFace> icon_font_face()
{
    static const wchar_t *const families[] = { L"Segoe Fluent Icons", L"Segoe MDL2 Assets" };
    ComPtr<IDWriteFactory> factory;
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                   reinterpret_cast<IUnknown **>(factory.GetAddressOf()))))
        return nullptr;
    ComPtr<IDWriteFontCollection> fonts;
    if (FAILED(factory->GetSystemFontCollection(&fonts, FALSE))) return nullptr;
    for (const wchar_t *name : families) {
        UINT32 index = 0;
        BOOL exists = FALSE, has = FALSE;
        ComPtr<IDWriteFontFamily> family;
        ComPtr<IDWriteFont> font;
        ComPtr<IDWriteFontFace> face;
        if (FAILED(fonts->FindFamilyName(name, &index, &exists)) || !exists) continue;
        if (FAILED(fonts->GetFontFamily(index, &family))) continue;
        if (FAILED(family->GetFirstMatchingFont(DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                                DWRITE_FONT_STYLE_NORMAL, &font)))
            continue;
        if (FAILED(font->HasCharacter(ASB_RW_BADGE_GLYPH, &has)) || !has) continue;
        if (SUCCEEDED(font->CreateFontFace(&face))) return face;
    }
    return nullptr;
}

/* Draws the glyph so its ink box is centered and its larger side is `extent` pixels. Fluent icon
   strokes are drawn for a 16 px grid, so at taskbar sizes the outline is also stroked until the
   strokes are about 1.4 px (or a tenth of the glyph) wide. */
void draw_glyph(ID2D1Factory *d2d, ID2D1RenderTarget *rt, ID2D1Brush *brush, float size, float extent)
{
    ComPtr<IDWriteFontFace> face = icon_font_face();
    if (!face) return;
    UINT32 cp = ASB_RW_BADGE_GLYPH;
    UINT16 glyph = 0;
    DWRITE_FONT_METRICS fm = {};
    DWRITE_GLYPH_METRICS gm = {};
    if (FAILED(face->GetGlyphIndices(&cp, 1, &glyph)) || !glyph) return;
    face->GetMetrics(&fm);
    if (!fm.designUnitsPerEm || FAILED(face->GetDesignGlyphMetrics(&glyph, 1, &gm, FALSE))) return;
    /* Ink box in design units, x right and y down from the baseline origin. */
    float left = (float)gm.leftSideBearing;
    float right = (float)gm.advanceWidth - (float)gm.rightSideBearing;
    float top = (float)gm.topSideBearing - (float)gm.verticalOriginY;
    float bottom = (float)gm.advanceHeight - (float)gm.bottomSideBearing - (float)gm.verticalOriginY;
    float ink = right - left > bottom - top ? right - left : bottom - top;
    if (right <= left || bottom <= top) return;
    float em = extent * (float)fm.designUnitsPerEm / ink;
    float scale = em / (float)fm.designUnitsPerEm;
    float ox = size / 2.0f - scale * (left + right) / 2.0f, oy = size / 2.0f - scale * (top + bottom) / 2.0f;

    ComPtr<ID2D1PathGeometry> outline;
    ComPtr<ID2D1GeometrySink> sink;
    FLOAT advance = 0.0f;
    if (FAILED(d2d->CreatePathGeometry(&outline)) || FAILED(outline->Open(&sink))) return;
    HRESULT hr = face->GetGlyphRunOutline(em, &glyph, &advance, nullptr, 1, FALSE, FALSE, sink.Get());
    if (FAILED(sink->Close()) || FAILED(hr)) return;
    float native = extent / 16.0f, wanted = extent / 10.0f > 1.4f ? extent / 10.0f : 1.4f;
    D2D1_STROKE_STYLE_PROPERTIES sp = D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
                                                                  D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND);
    ComPtr<ID2D1StrokeStyle> round;
    d2d->CreateStrokeStyle(sp, nullptr, 0, &round);
    rt->SetTransform(D2D1::Matrix3x2F::Translation(ox, oy));
    rt->FillGeometry(outline.Get(), brush);
    if (wanted > native) rt->DrawGeometry(outline.Get(), brush, wanted - native, round.Get());
    rt->SetTransform(D2D1::Matrix3x2F::Identity());
}

/* Premultiplied BGRA (top-down, stride size * 4) -> 32-bit alpha icon. */
HICON icon_from_pixels(const uint8_t *pixels, uint32_t size)
{
    BITMAPV5HEADER bi = {};
    bi.bV5Size = sizeof(bi);
    bi.bV5Width = (LONG)size;
    bi.bV5Height = -(LONG)size;
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask = 0x00FF0000;
    bi.bV5GreenMask = 0x0000FF00;
    bi.bV5BlueMask = 0x000000FF;
    bi.bV5AlphaMask = 0xFF000000;
    void *bits = nullptr;
    HDC screen = GetDC(nullptr);
    HBITMAP color = CreateDIBSection(screen, (BITMAPINFO *)&bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, screen);
    if (!color) return nullptr;
    uint8_t *dst = (uint8_t *)bits;
    for (uint32_t i = 0; i < size * size; ++i) {
        uint8_t a = pixels[i * 4 + 3];
        for (int c = 0; c < 3; ++c) {   /* icons take straight alpha */
            unsigned v = a ? ((unsigned)pixels[i * 4 + c] * 255u + a / 2u) / a : 0u;
            dst[i * 4 + c] = (uint8_t)(v > 255 ? 255 : v);
        }
        dst[i * 4 + 3] = a;
    }
    std::vector<uint8_t> zeros((size_t)((size + 15) / 16 * 2) * size, 0);
    HBITMAP mask = CreateBitmap((int)size, (int)size, 1, 1, zeros.data());
    ICONINFO ii = {};
    ii.fIcon = TRUE;
    ii.hbmMask = mask;
    ii.hbmColor = color;
    HICON icon = mask ? CreateIconIndirect(&ii) : nullptr;
    DeleteObject(color);
    if (mask) DeleteObject(mask);
    return icon;
}

} // namespace

extern "C" uint32_t asb_rw_badge_accent(void)
{
    uint32_t rgb = 0;
    if (accent_from_uisettings(&rgb) || accent_from_registry(&rgb) || accent_from_dwm(&rgb)) return rgb;
    return ASB_RW_BADGE_DEFAULT_ACCENT;
}

extern "C" int asb_rw_badge_is_light(uint32_t rgb)
{
    unsigned r = (rgb >> 16) & 0xFFu, g = (rgb >> 8) & 0xFFu, b = rgb & 0xFFu;
    return 5u * g + 2u * r + b > 8u * 128u;
}

extern "C" void asb_rw_badge_colors(uint32_t accent, int grayscale, AsbRwBadgeColors *out)
{
    if (!out) return;
    accent &= 0xFFFFFFu;
    /* The foreground follows the accent in both modes; the gray has the same weighted lightness. */
    out->foreground = asb_rw_badge_is_light(accent) ? ASB_RW_BADGE_DARK_TEXT : ASB_RW_BADGE_LIGHT_TEXT;
    if (grayscale) {
        unsigned r = (accent >> 16) & 0xFFu, g = (accent >> 8) & 0xFFu, b = accent & 0xFFu;
        unsigned gray = (2u * r + 5u * g + b + 4u) / 8u;
        out->background = rgb_of(gray, gray, gray);
    } else {
        out->background = accent;
    }
}

extern "C" uint32_t asb_rw_badge_size(void)
{
    UINT dpi = 0, dpi_y = 0;
    HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
    HMONITOR monitor = tray ? MonitorFromWindow(tray, MONITOR_DEFAULTTOPRIMARY)
                            : MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    if (!monitor || FAILED(GetDpiForMonitor(monitor, MDT_EFFECTIVE_DPI, &dpi, &dpi_y)) || !dpi) dpi = GetDpiForSystem();
    int size = GetSystemMetricsForDpi(SM_CXSMICON, dpi ? dpi : 96);
    if (size < 16) size = 16;
    if (size > 256) size = 256;
    return (uint32_t)size;
}

extern "C" HICON asb_rw_badge_icon(uint32_t size, const AsbRwBadgeColors *colors)
{
    if (!colors || size < 8 || size > 256) return nullptr;
    ComPtr<IWICImagingFactory> wic;
    ComPtr<IWICBitmap> bitmap;
    ComPtr<ID2D1Factory> d2d;
    ComPtr<ID2D1RenderTarget> rt;
    ComPtr<ID2D1SolidColorBrush> background, foreground;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) ||
        FAILED(wic->CreateBitmap(size, size, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bitmap)) ||
        FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d.GetAddressOf())))
        return nullptr;
    D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_SOFTWARE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f, 96.0f);
    if (FAILED(d2d->CreateWicBitmapRenderTarget(bitmap.Get(), props, &rt)) ||
        FAILED(rt->CreateSolidColorBrush(d2d_color(colors->background), &background)) ||
        FAILED(rt->CreateSolidColorBrush(d2d_color(colors->foreground), &foreground)))
        return nullptr;
    float s = (float)size;
    rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    rt->BeginDraw();
    rt->Clear(D2D1::ColorF(0, 0.0f));
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(s / 2.0f, s / 2.0f), s / 2.0f, s / 2.0f), background.Get());
    draw_glyph(d2d.Get(), rt.Get(), foreground.Get(), s, s * 0.6f);
    if (FAILED(rt->EndDraw())) return nullptr;
    rt.Reset();
    std::vector<uint8_t> pixels((size_t)size * size * 4);
    if (FAILED(bitmap->CopyPixels(nullptr, size * 4, (UINT)pixels.size(), pixels.data()))) return nullptr;
    return icon_from_pixels(pixels.data(), size);
}
