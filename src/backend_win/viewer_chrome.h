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
/* Command palette only. */
#define VIEWER_PALETTE_FLOW   0x20u /* choosing the row opens another palette step */
#define VIEWER_PALETTE_INPUT  0x40u /* ViewerChromePaletteStep.flags: the step asks for text */
#define VIEWER_CHROME_MENU_CAPACITY 32

typedef struct ViewerChromeMenuItem {
    UINT id;
    UINT flags;
    const wchar_t *text;  /* copied while the menu is built */
    /* Palette flow title, such as L"Display Sizing". The menu's radio items with the same group
       become one palette flow; a disabled command with a group is that flow's explanatory note
       (for example why its choices are unavailable) instead of a palette command. */
    const wchar_t *group;
} ViewerChromeMenuItem;

/* Fills at most capacity items for IDC_CHROME_POWER or IDC_CHROME_VIEW; returns the count. */
typedef UINT (*ViewerChromeMenuItems)(void *context, UINT which, ViewerChromeMenuItem *items, UINT capacity);

/* ---- Command palette ----
   The root list is built from the Power and View menus, so every menu command is a palette
   command: COMMAND items become "Power: X" / "View: X", TOGGLE items "View: Toggle X" with an
   On/Off hint, and each radio group one flow ("View: Display Sizing…") whose step lists the
   choices. Menu commands and radio choices reach the parent as WM_COMMAND(id), like the menus.
   The optional palette_items callback adds root commands and describes their flows. */
#define VIEWER_PALETTE_DEPTH 4
#define VIEWER_PALETTE_TEXT 128
#define VIEWER_PALETTE_CAPACITY 48

typedef struct ViewerChromePaletteItem {
    UINT id;              /* root: the command id; a step: free for the callback */
    UINT flags;           /* VIEWER_MENU_ENABLED, VIEWER_MENU_CHECKED (marks the current choice), VIEWER_PALETTE_FLOW */
    const wchar_t *text;  /* copied, like every string here */
    const wchar_t *detail;/* secondary text, optional */
    const wchar_t *hint;  /* right-side text, optional ("Current" is shown for checked rows without one) */
    UINT64 value;         /* a step's choice; appended to the path when the row is chosen */
    UINT box_w, box_h;    /* both nonzero: the row draws a rounded box of this size in dip,
                             scaled down to fit a 28 dip square (an aspect icon) */
} ViewerChromePaletteItem;

typedef struct ViewerChromePalettePath {
    UINT command;         /* 0: the root; otherwise the flow's root command id */
    UINT depth;           /* values chosen so far in the flow */
    UINT64 values[VIEWER_PALETTE_DEPTH];
    const wchar_t *text;  /* the text box, for VIEWER_PALETTE_INPUT steps (never NULL) */
} ViewerChromePalettePath;

typedef struct ViewerChromePaletteStep {
    const wchar_t *title;       /* breadcrumb segment; defaults to the chosen row's text */
    const wchar_t *placeholder; /* text box placeholder */
    const wchar_t *detail;      /* note shown above the rows */
    UINT flags;                 /* VIEWER_PALETTE_INPUT: rows follow path->text, unfiltered */
} ViewerChromePaletteStep;

/* Viewer thread, each time the palette opens or moves to a step (and on every edit of an INPUT
   step). With path->command == 0 it returns extra root commands; a root item whose id matches a
   menu command replaces that menu row. Otherwise it describes the step at path->depth of the
   flow path->command and returns its rows. Choosing a FLOW row moves to the next step; choosing
   any other enabled row of a flow, or a non-FLOW extra root command, finishes: the chrome posts
   palette_message with wParam = command and lParam = a heap ViewerChromePaletteChoice that the
   receiver frees with viewer_chrome_free_palette_choice. Commands therefore never run inside a
   XAML handler (Force Stop's TaskDialog depends on this). */
typedef UINT (*ViewerChromePaletteItems)(void *context, const ViewerChromePalettePath *path,
                                         ViewerChromePaletteStep *step, ViewerChromePaletteItem *items,
                                         UINT capacity);

typedef struct ViewerChromePaletteChoice {
    UINT command;
    UINT depth;           /* values[0..depth) are the chosen rows' values; 0 for a root command */
    UINT64 values[VIEWER_PALETTE_DEPTH];
    wchar_t text[VIEWER_PALETTE_TEXT]; /* the text box when the choice was made */
} ViewerChromePaletteChoice;

void viewer_chrome_free_palette_choice(ViewerChromePaletteChoice *choice);

typedef struct ViewerChromeConfig {
    BOOL power;
    BOOL fullscreen;
    UINT agent_message;
    ViewerChromeMenuItems menu_items;
    void *menu_context;             /* also passed to palette_items */
    const wchar_t *guest_name;      /* shown in the idle palette box; copied */
    ViewerChromePaletteItems palette_items; /* optional */
    UINT palette_message;           /* required when palette_items returns finishing rows */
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
/* The idle palette box shows the guest name; the window text (taskbar) is independent. */
void viewer_chrome_set_guest_name(ViewerChrome *chrome, const wchar_t *name);
/* The effective palette keybind text, such as L"Ctrl+;+P", for the palette box help text. */
void viewer_chrome_set_palette_keybind(ViewerChrome *chrome, const wchar_t *keybind);
/* Opens the command palette: command 0 opens the root; a radio item id opens its group's flow;
   any other id opens that palette_items flow. Anchored over the palette box, or at the top center
   of the window's monitor while the title bar is hidden. Closing restores the previous focus. */
BOOL viewer_chrome_open_palette(ViewerChrome *chrome, UINT command);

/* Palette root rows derived from the Power and View menus (pure; viewer_menu_test checks it).
   flow rows: group is the flow title, item the checked radio (or the group's first), note the
   group's disabled note row; flags has VIEWER_PALETTE_FLOW and is enabled when any choice is.
   Other rows: item is the menu item, flags its flags. Separators and notes are dropped. */
typedef struct ViewerPaletteRootRow {
    const ViewerChromeMenuItem *item;
    const wchar_t *prefix;  /* L"Power" or L"View" */
    const wchar_t *group;
    const wchar_t *note;
    UINT flags;
} ViewerPaletteRootRow;
UINT viewer_palette_root(const ViewerChromeMenuItem *power, UINT power_count,
                         const ViewerChromeMenuItem *view, UINT view_count,
                         ViewerPaletteRootRow *rows, UINT capacity);
/* The radio choices of a group's flow, in menu order; *note receives its note row text or NULL. */
UINT viewer_palette_group(const ViewerChromeMenuItem *items, UINT count, const wchar_t *group,
                          const ViewerChromeMenuItem **choices, UINT capacity, const wchar_t **note);

/* AdjustWindowRectExForDpi for the parent: with the custom title bar only the side and bottom
   resize borders are nonclient, so the client rect starts at the window's top edge. */
BOOL viewer_chrome_adjust_window_rect(const ViewerChrome *chrome, RECT *rect, DWORD style,
                                      DWORD exstyle, UINT dpi);

/* Match the visible work and its latest acknowledged state before dispatching a command. */
BOOL viewer_agent_command_allowed(const ViewerChromeAgent *agent, UINT command, UINT32 work);

#ifdef __cplusplus
}
#endif
