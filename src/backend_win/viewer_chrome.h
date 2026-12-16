#pragma once
#include <windows.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Matches the title bar of Windows Terminal and other modern Windows apps. */
#define VIEWER_CHROME_HEIGHT_DIP 40
#define VIEWER_CHROME_MIN_WIDTH_DIP 360
#define IDC_CHROME_POWER      0x7A01
#define IDC_CHROME_VIEW       0x7A02
#define IDC_CHROME_FULLSCREEN 0x7A03

typedef struct ViewerChrome ViewerChrome;

/* Title-bar Power and View dropdowns (WinUI MenuFlyout). Each open asks the parent for fresh
   items on the viewer thread; a chosen item reaches the parent as WM_COMMAND(id) with
   lParam = the ViewerChrome. */
#define VIEWER_MENU_COMMAND   0x00u
#define VIEWER_MENU_ENABLED   0x01u
#define VIEWER_MENU_CHECKED   0x02u
#define VIEWER_MENU_TOGGLE    0x04u /* on/off option with a check mark */
#define VIEWER_MENU_RADIO     0x08u /* one choice among the menu's radio items */
#define VIEWER_MENU_SEPARATOR 0x10u
#define VIEWER_CHROME_MENU_CAPACITY 32

typedef struct ViewerChromeMenuItem {
    UINT id;
    UINT flags;
    const wchar_t *text; /* copied while the menu is built */
} ViewerChromeMenuItem;

/* Fills at most capacity items for IDC_CHROME_POWER or IDC_CHROME_VIEW; returns the count. */
typedef UINT (*ViewerChromeMenuItems)(void *context, UINT which, ViewerChromeMenuItem *items, UINT capacity);

typedef struct ViewerChromeConfig {
    BOOL power;
    BOOL fullscreen;
    UINT agent_message;
    ViewerChromeMenuItems menu_items;
    void *menu_context;
} ViewerChromeConfig;

typedef struct ViewerChromeAgent {
    UINT32 work;
    BOOL granted, waiting, finished, acknowledged;
    const wchar_t *identity, *vendor, *model, *purpose;
} ViewerChromeAgent;

/* Viewer-thread API. The chrome is the parent's title bar: it subclasses the parent to remove
   the native caption (while the parent has WS_CAPTION), draws the icon, title and caption
   buttons, and keeps native moving, sizing, Snap and the window menu. The parent owns the
   render child below it. */
ViewerChrome *viewer_chrome_create(HWND parent, const ViewerChromeConfig *config);
void viewer_chrome_destroy(ViewerChrome *chrome);
BOOL viewer_chrome_focus(ViewerChrome *chrome);
BOOL viewer_chrome_has_focus(const ViewerChrome *chrome);
void viewer_chrome_dismiss_flyouts(ViewerChrome *chrome);
UINT viewer_chrome_height_px(const ViewerChrome *chrome);
UINT viewer_chrome_min_width_px(const ViewerChrome *chrome);
void viewer_chrome_layout(ViewerChrome *chrome, UINT width);
/* Fullscreen Viewer options: opens Power and View (from config.menu_items) as WinUI submenus
   centered below anchor, a screen rectangle; works while the title bar is hidden. Items reach
   the parent as WM_COMMAND, like the title-bar dropdowns. viewer_chrome_dismiss_flyouts and
   viewer_chrome_set_visible close it. */
BOOL viewer_chrome_show_options_menu(ViewerChrome *chrome, const RECT *anchor);
void viewer_chrome_set_visible(ViewerChrome *chrome, BOOL visible);
void viewer_chrome_set_fullscreen_available(ViewerChrome *chrome, BOOL available);
void viewer_chrome_set_agent(ViewerChrome *chrome, const ViewerChromeAgent *agent);

/* AdjustWindowRectExForDpi for the parent: with the custom title bar only the side and bottom
   resize borders are nonclient, so the client rect starts at the window's top edge. */
BOOL viewer_chrome_adjust_window_rect(const ViewerChrome *chrome, RECT *rect, DWORD style,
                                      DWORD exstyle, UINT dpi);

/* Match the visible work and its latest acknowledged state before dispatching a command. */
BOOL viewer_agent_command_allowed(const ViewerChromeAgent *agent, UINT command, UINT32 work);

#ifdef __cplusplus
}
#endif
