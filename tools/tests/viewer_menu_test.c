/* Viewer Power / View menus (AppSandbox-kco.2): the actual menu builder and display-mode helpers
   from vm_display_idd.c (extracted by test-viewer-chrome.ps1), with VM access substituted. Menus are
   real Win32 popup menus, inspected item by item. */
#include <winsock2.h>
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../src/backend_win/viewer_chrome.h"
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"FAIL %d: %s\n",__LINE__,#x); exit(1); } } while (0)

#define DISPLAY_SIZE_GUEST  0
#define DISPLAY_SIZE_WINDOW 1
enum {
    IDM_SEND_SAS = 0x1000, IDM_POWER_SHUTDOWN, IDM_POWER_STOP, IDM_CLOSE_WINDOW,
    IDM_MODE_RESIZE_GUEST, IDM_MODE_RESIZE_WINDOW, IDM_MODE_FIXED, IDM_SCALE_TO_FIT, IDM_RESIZE_HINT,
    IDM_FULLSCREEN, IDM_PIN_CONTROLS,
    IDM_SHARE_CLIPBOARD, IDM_XMIT_HOTKEYS, IDM_AUDIO_MUTE, IDM_AUTO_DISPLAYS,
    IDM_SHOW_LOG
};
typedef void *AsbVm;
typedef struct VmDisplayIdd {
    UINT64 vm_id;
    wchar_t os_type[32];
    UINT size_mode;
    volatile LONG fullscreen;
    void *agent_overlay;
    BOOL fullscreen_pinned, share_clipboard, transmit_hotkeys;
    volatile BOOL audio_muted;
    BOOL windows_cpu_resize, windows_control_disabled, shared_ready, shared_resize, shared_disabled;
    UINT64 shared_session;
    SOCKET frame_socket;
    int shared_front, shared_pending;
} VmDisplayIdd;

static BOOL sas_supported, overlay_ready;
static int monitor_state, windowed_toggles, size_updates;
static void *asb_find_vm_by_id(UINT64 id) { (void)id; return &monitor_state; }
static BOOL asb_vm_sas_supported(AsbVm vm) { (void)vm; return sas_supported; }
static int asb_vm_display_monitor_state(AsbVm vm) { (void)vm; return monitor_state; }
static BOOL agent_overlay_is_ready(void *overlay) { (void)overlay; return overlay_ready; }
static void idd_toggle_windowed_match(VmDisplayIdd *d)
{ ++windowed_toggles; d->size_mode = d->size_mode == DISPLAY_SIZE_WINDOW ? DISPLAY_SIZE_GUEST : DISPLAY_SIZE_WINDOW; }
static void idd_update_display_size(VmDisplayIdd *d, BOOL follow) { (void)d; CHECK(follow); ++size_updates; }
#include "viewer_menu_functions.inc"

typedef struct Item { UINT id; wchar_t text[96]; UINT state; UINT type; HMENU sub; } Item;

static int items(HMENU menu, Item *out, int max)
{
    int n = GetMenuItemCount(menu), i;
    CHECK(n > 0 && n <= max);
    for (i = 0; i < n; ++i) {
        MENUITEMINFOW info = { sizeof(info) };
        info.fMask = MIIM_ID | MIIM_STATE | MIIM_FTYPE | MIIM_STRING | MIIM_SUBMENU;
        info.dwTypeData = out[i].text;
        info.cch = ARRAYSIZE(out[i].text);
        out[i].text[0] = 0;
        CHECK(GetMenuItemInfoW(menu, (UINT)i, TRUE, &info));
        out[i].id = info.wID; out[i].state = info.fState; out[i].type = info.fType; out[i].sub = info.hSubMenu;
    }
    return n;
}

static const Item *find(const Item *list, int n, UINT id)
{
    int i;
    for (i = 0; i < n; ++i) if (list[i].id == id && !(list[i].type & MFT_SEPARATOR)) return &list[i];
    return NULL;
}

static BOOL enabled(const Item *item) { return item && !(item->state & (MFS_DISABLED | MFS_GRAYED)); }
static BOOL checked(const Item *item) { return item && (item->state & MFS_CHECKED); }
static BOOL radio(const Item *item) { return item && (item->type & MFT_RADIOCHECK); }

static void reset(VmDisplayIdd *d, const wchar_t *os)
{
    ZeroMemory(d, sizeof(*d));
    wcscpy_s(d->os_type, 32, os);
    d->frame_socket = INVALID_SOCKET;
    d->shared_front = d->shared_pending = -1;
}

static void resizable(VmDisplayIdd *d)
{
    d->windows_cpu_resize = TRUE; d->shared_session = 7; d->frame_socket = 1;   /* Windows CPU resize */
    d->shared_ready = d->shared_resize = TRUE; d->shared_front = 0;               /* GPU resize */
}

int main(void)
{
    static const wchar_t *power_windows[] = { L"Send Ctrl+Alt+Del", L"", L"Shut Down", L"Force Stop", L"", L"Close Window" };
    static const wchar_t *view_windows[] = {
        L"Resize Display to Window", L"Resize Window to Display", L"Fixed Resolution", L"Scale to Fit",
        L"", L"Fullscreen", L"Pin Fullscreen Controls", L"",
        L"Share Clipboard", L"Transmit Keyboard Hotkeys", L"Mute Audio", L"Automatically Disable Non-AppSandbox Displays",
        L"", L"Show Log" };
    VmDisplayIdd d;
    Item list[32];
    HMENU menu;
    int n, i;

    /* Power, Windows guest: Ctrl+Alt+Del follows asb_vm_sas_supported. */
    reset(&d, L"windows");
    menu = idd_build_menu(&d, IDC_CHROME_POWER);
    n = items(menu, list, 32);
    CHECK(n == (int)ARRAYSIZE(power_windows));
    for (i = 0; i < n; ++i) {
        if (!*power_windows[i]) CHECK(list[i].type & MFT_SEPARATOR);
        else CHECK(!wcscmp(list[i].text, power_windows[i]));
    }
    CHECK(!enabled(find(list, n, IDM_SEND_SAS)));
    CHECK(enabled(find(list, n, IDM_POWER_SHUTDOWN)) && enabled(find(list, n, IDM_POWER_STOP)) && enabled(find(list, n, IDM_CLOSE_WINDOW)));
    DestroyMenu(menu);
    sas_supported = TRUE;
    menu = idd_build_menu(&d, IDC_CHROME_POWER); n = items(menu, list, 32);
    CHECK(enabled(find(list, n, IDM_SEND_SAS)));
    DestroyMenu(menu);

    /* Power, Linux guest: no Ctrl+Alt+Del. */
    reset(&d, L"linux");
    menu = idd_build_menu(&d, IDC_CHROME_POWER); n = items(menu, list, 32);
    CHECK(n == 4 && !find(list, n, IDM_SEND_SAS) && !wcscmp(list[0].text, L"Shut Down"));
    DestroyMenu(menu);

    /* View, Windows guest without the resize driver: Fixed (radio), Match unavailable, hint shown. */
    reset(&d, L"windows");
    monitor_state = -1;
    menu = idd_build_menu(&d, IDC_CHROME_VIEW); n = items(menu, list, 32);
    CHECK(radio(find(list, n, IDM_MODE_FIXED)) && checked(find(list, n, IDM_MODE_FIXED)));
    CHECK(!checked(find(list, n, IDM_MODE_RESIZE_GUEST)) && !checked(find(list, n, IDM_MODE_RESIZE_WINDOW)));
    CHECK(!enabled(find(list, n, IDM_MODE_RESIZE_GUEST)) && !enabled(find(list, n, IDM_MODE_FIXED)));
    CHECK(find(list, n, IDM_RESIZE_HINT) && !enabled(find(list, n, IDM_RESIZE_HINT)));
    CHECK(!wcscmp(find(list, n, IDM_RESIZE_HINT)->text, L"Resizing modes need the AppSandbox display driver in the guest"));
    CHECK(checked(find(list, n, IDM_SCALE_TO_FIT)) && !enabled(find(list, n, IDM_SCALE_TO_FIT)));
    CHECK(!enabled(find(list, n, IDM_FULLSCREEN)));          /* overlay not ready */
    CHECK(!enabled(find(list, n, IDM_AUTO_DISPLAYS)));       /* watcher state unknown */
    DestroyMenu(menu);

    /* View, Windows guest with resize: exact layout and live checks. */
    resizable(&d);
    overlay_ready = TRUE; monitor_state = 1;
    d.share_clipboard = TRUE; d.audio_muted = TRUE; d.fullscreen_pinned = TRUE;
    menu = idd_build_menu(&d, IDC_CHROME_VIEW); n = items(menu, list, 32);
    CHECK(n == (int)ARRAYSIZE(view_windows));
    for (i = 0; i < n; ++i) {
        if (!*view_windows[i]) CHECK(list[i].type & MFT_SEPARATOR);
        else CHECK(!wcscmp(list[i].text, view_windows[i]));
    }
    CHECK(!find(list, n, IDM_RESIZE_HINT));
    CHECK(enabled(find(list, n, IDM_MODE_RESIZE_GUEST)) && enabled(find(list, n, IDM_MODE_FIXED)));
    CHECK(!enabled(find(list, n, IDM_MODE_RESIZE_WINDOW)));  /* Windows mode 2 arrives with eh6.14 */
    CHECK(enabled(find(list, n, IDM_FULLSCREEN)) && !checked(find(list, n, IDM_FULLSCREEN)));
    CHECK(checked(find(list, n, IDM_PIN_CONTROLS)) && checked(find(list, n, IDM_SHARE_CLIPBOARD)));
    CHECK(!checked(find(list, n, IDM_XMIT_HOTKEYS)) && checked(find(list, n, IDM_AUDIO_MUTE)));
    CHECK(enabled(find(list, n, IDM_AUTO_DISPLAYS)) && checked(find(list, n, IDM_AUTO_DISPLAYS)));
    DestroyMenu(menu);

    /* Mode switching: only an available, different mode toggles. */
    CHECK(idd_current_mode_command(&d) == IDM_MODE_FIXED);
    CHECK(idd_mode_command_available(&d, IDM_MODE_RESIZE_GUEST));
    idd_toggle_match(&d);
    CHECK(windowed_toggles == 1 && idd_current_mode_command(&d) == IDM_MODE_RESIZE_GUEST);
    menu = idd_build_menu(&d, IDC_CHROME_VIEW); n = items(menu, list, 32);
    CHECK(checked(find(list, n, IDM_MODE_RESIZE_GUEST)) && !checked(find(list, n, IDM_MODE_FIXED)));
    DestroyMenu(menu);
    d.fullscreen = TRUE; /* modes are windowed-only; Fullscreen stays checked and enabled */
    menu = idd_build_menu(&d, IDC_CHROME_VIEW); n = items(menu, list, 32);
    CHECK(!enabled(find(list, n, IDM_MODE_FIXED)) && !enabled(find(list, n, IDM_MODE_RESIZE_GUEST)));
    CHECK(checked(find(list, n, IDM_FULLSCREEN)) && enabled(find(list, n, IDM_FULLSCREEN)));
    DestroyMenu(menu);

    /* View, Linux guest: Resize Display to Window / Resize Window to Display; no Fixed, no watcher. */
    reset(&d, L"linux");
    menu = idd_build_menu(&d, IDC_CHROME_VIEW); n = items(menu, list, 32);
    CHECK(!find(list, n, IDM_AUTO_DISPLAYS));
    CHECK(checked(find(list, n, IDM_MODE_RESIZE_WINDOW)) && find(list, n, IDM_RESIZE_HINT));
    CHECK(!enabled(find(list, n, IDM_MODE_RESIZE_GUEST)));
    DestroyMenu(menu);
    resizable(&d);
    menu = idd_build_menu(&d, IDC_CHROME_VIEW); n = items(menu, list, 32);
    CHECK(enabled(find(list, n, IDM_MODE_RESIZE_GUEST)) && enabled(find(list, n, IDM_MODE_RESIZE_WINDOW)));
    CHECK(!enabled(find(list, n, IDM_MODE_FIXED)) && !find(list, n, IDM_RESIZE_HINT));
    DestroyMenu(menu);
    idd_toggle_match(&d);
    CHECK(size_updates == 1 && d.size_mode == DISPLAY_SIZE_WINDOW && idd_current_mode_command(&d) == IDM_MODE_RESIZE_GUEST);
    CHECK(!idd_mode_command_available(&d, IDM_MODE_FIXED));

    puts("PASS viewer menus: Power/View items, order, separators, enablement, checks, radio modes, guest-type gating, mode switching");
    return 0;
}
