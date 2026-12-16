/**
 *
 *
 * @module AppSandbox/tools/agent/appsandbox-desktop-renderer
 *
 * @file      appsandbox-desktop-renderer.h
 * @author    Gage Sorrell <gage@sorrell.sh>
 * @copyright (c) 2026 Gage Sorrell
 * @license   MIT
 */

#ifndef ASB_DESKTOP_RENDERER_H
#define ASB_DESKTOP_RENDERER_H

#include <windows.h>

#ifdef ASB_DESKTOP_RENDERER_EXPORTS
#define ASB_DESKTOP_RENDERER_API __declspec(dllexport)
#else
#define ASB_DESKTOP_RENDERER_API __declspec(dllimport)
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Draw the heading and detail lines in the lower right of a monitor rectangle
 * expressed in DC pixels. The caller owns the DC and chooses the desktop surface. */
ASB_DESKTOP_RENDERER_API BOOL WINAPI AsbDrawDesktopInfo(
    HDC dc, const RECT *bounds, UINT dpi, const wchar_t *const *details, UINT detail_count);

#ifdef __cplusplus
}
#endif

#undef ASB_DESKTOP_RENDERER_API
#endif
