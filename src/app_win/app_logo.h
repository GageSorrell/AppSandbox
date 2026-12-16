/**
 *
 *
 * @module AppSandbox/app_win/app_logo
 *
 * @file      app_logo.h
 * @author    Gage Sorrell <gage@sorrell.sh>
 * @copyright (c) 2026 Gage Sorrell
 * @license   MIT
 */

#ifndef ASB_APP_LOGO_H
#define ASB_APP_LOGO_H

#include <windows.h>

typedef enum {
    APP_LOGO_DEFAULT,
    APP_LOGO_FLUENT,
    APP_LOGO_MONOCHROME,
    APP_LOGO_COUNT
} AppLogo;

void app_logo_load_preference(void);
AppLogo app_logo_preference(void);
LSTATUS app_logo_set_preference(AppLogo logo);
UINT app_logo_tray_resource(void);
HICON app_logo_load_icon(HINSTANCE instance, UINT resource, int width, int height);

/* Points pinned taskbar shortcuts to this exe at the tray logo and makes Explorer redraw them.
   Runs on a worker thread (Explorer needs a pause between notifications); safe to call often. */
void app_logo_sync_taskbar(void);

/* Call on the window's owning thread. The window then follows the logo preference. */
void app_logo_attach(HWND hwnd);

#endif
