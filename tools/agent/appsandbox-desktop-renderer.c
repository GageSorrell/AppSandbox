#define ASB_DESKTOP_RENDERER_EXPORTS
#include "appsandbox-desktop-renderer.h"
#include <stdint.h>

BOOL WINAPI AsbDrawDesktopInfo(
    HDC dc, const RECT *bounds, UINT dpi, const wchar_t *const *details, UINT detail_count)
{
    if (!dc || !bounds || bounds->left >= bounds->right || bounds->top >= bounds->bottom ||
        !dpi || dpi > INT32_MAX || (detail_count && !details))
        return FALSE;

    const int margin = MulDiv(24, (int)dpi, 96);
    const int heading_height = MulDiv(26, (int)dpi, 96);
    const int line_height = MulDiv(21, (int)dpi, 96);
    const int shadow = MulDiv(1, (int)dpi, 96);
    const UINT flags = DT_SINGLELINE | DT_VCENTER | DT_RIGHT | DT_NOPREFIX | DT_END_ELLIPSIS;
    if (margin < 0 || heading_height < 1 || line_height < 1 || shadow < 0)
        return FALSE;

    RECT line = *bounds;
    if (!InflateRect(&line, -margin, -margin) || line.left >= line.right ||
        (int64_t)line.bottom - line.top < heading_height ||
        detail_count > ((int64_t)line.bottom - line.top - heading_height) / line_height)
        return FALSE;
    const LONG bottom = line.bottom;
    const LONG first = (LONG)((int64_t)bottom - heading_height - (int64_t)detail_count * line_height);

    HFONT heading = CreateFontW(-MulDiv(19, (int)dpi, 96), 0, 0, 0, FW_SEMIBOLD,
        FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    HFONT detail = CreateFontW(-MulDiv(15, (int)dpi, 96), 0, 0, 0, FW_NORMAL,
        FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    const int saved = SaveDC(dc);
    BOOL drawn = FALSE;

    if (heading && detail && saved && SetBkMode(dc, TRANSPARENT) &&
        SetTextAlign(dc, TA_LEFT | TA_TOP | TA_NOUPDATECP) != GDI_ERROR) {
        line.top = first;
        line.bottom = first + heading_height;
        for (UINT i = 0; i <= detail_count; ++i) {
            const wchar_t *text = i == 0 ? L"AppSandbox Virtual Machine" : details[i - 1];
            if (text && *text) {
                if (!SelectObject(dc, i == 0 ? heading : detail))
                    goto done;
                RECT offset = line;
                OffsetRect(&offset, shadow, shadow);
                SetTextColor(dc, RGB(48, 48, 48));
                DrawTextW(dc, text, -1, &offset, flags);
                SetTextColor(dc, RGB(255, 255, 255));
                if (!DrawTextW(dc, text, -1, &line, flags))
                    goto done;
            }
            if (i < detail_count) {
                line.top = line.bottom;
                line.bottom += line_height;
            }
        }
        drawn = TRUE;
    }

done:
    if (saved) RestoreDC(dc, saved);
    if (detail) DeleteObject(detail);
    if (heading) DeleteObject(heading);
    return drawn;
}
