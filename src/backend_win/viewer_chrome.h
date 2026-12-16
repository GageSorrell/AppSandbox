#pragma once
#include <windows.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VIEWER_CHROME_HEIGHT_DIP 44
#define VIEWER_CHROME_MIN_WIDTH_DIP 360
#define IDC_CHROME_POWER      0x7A01
#define IDC_CHROME_VIEW       0x7A02
#define IDC_CHROME_FULLSCREEN 0x7A03

typedef struct ViewerChrome ViewerChrome;

typedef struct ViewerChromeConfig {
    BOOL power;
    BOOL fullscreen;
    UINT agent_message;
} ViewerChromeConfig;

typedef struct ViewerChromeAgent {
    UINT32 work;
    BOOL granted, waiting, finished, acknowledged;
    const wchar_t *identity, *vendor, *model, *purpose;
} ViewerChromeAgent;

/* Viewer-thread API. The parent owns the native caption and render child. */
ViewerChrome *viewer_chrome_create(HWND parent, const ViewerChromeConfig *config);
void viewer_chrome_destroy(ViewerChrome *chrome);
BOOL viewer_chrome_focus(ViewerChrome *chrome);
BOOL viewer_chrome_has_focus(const ViewerChrome *chrome);
void viewer_chrome_dismiss_flyouts(ViewerChrome *chrome);
UINT viewer_chrome_height_px(const ViewerChrome *chrome);
UINT viewer_chrome_min_width_px(const ViewerChrome *chrome);
void viewer_chrome_layout(ViewerChrome *chrome, UINT width);
BOOL viewer_chrome_menu_anchor(const ViewerChrome *chrome, UINT which, RECT *screen);
void viewer_chrome_set_visible(ViewerChrome *chrome, BOOL visible);
void viewer_chrome_set_fullscreen_available(ViewerChrome *chrome, BOOL available);
void viewer_chrome_set_agent(ViewerChrome *chrome, const ViewerChromeAgent *agent);

/* Match the visible work and its latest acknowledged state before dispatching a command. */
BOOL viewer_agent_command_allowed(const ViewerChromeAgent *agent, UINT command, UINT32 work);

#ifdef __cplusplus
}
#endif
