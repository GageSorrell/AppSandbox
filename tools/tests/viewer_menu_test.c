/* Viewer Power / View menus (AppSandbox-kco.2): the actual menu item list and display-mode helpers
   from vm_display_idd.c (extracted by test-viewer-chrome.ps1), with VM access substituted. The list
   feeds the WinUI title-bar dropdowns and the fullscreen Viewer options submenus; it is inspected
   item by item. */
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

/* The chrome passes VIEWER_CHROME_MENU_CAPACITY; the list must fit it. */
static int items(VmDisplayIdd *d, UINT which, ViewerChromeMenuItem *out)
{
    UINT n = idd_menu_items(d, which, out, VIEWER_CHROME_MENU_CAPACITY);
    CHECK(n > 0 && n <= IDD_MENU_CAPACITY && IDD_MENU_CAPACITY <= VIEWER_CHROME_MENU_CAPACITY);
    return (int)n;
}

static const ViewerChromeMenuItem *find(const ViewerChromeMenuItem *list, int n, UINT id)
{
    int i;
    for (i = 0; i < n; ++i) if (list[i].id == id && !(list[i].flags & VIEWER_MENU_SEPARATOR)) return &list[i];
    return NULL;
}

static BOOL enabled(const ViewerChromeMenuItem *item) { return item && (item->flags & VIEWER_MENU_ENABLED); }
static BOOL checked(const ViewerChromeMenuItem *item) { return item && (item->flags & VIEWER_MENU_CHECKED); }
static BOOL radio(const ViewerChromeMenuItem *item) { return item && (item->flags & VIEWER_MENU_RADIO); }
static UINT kind(const ViewerChromeMenuItem *item)
{ return item->flags & (VIEWER_MENU_SEPARATOR | VIEWER_MENU_RADIO | VIEWER_MENU_TOGGLE); }

static void layout(const ViewerChromeMenuItem *list, int n, const wchar_t *const *expected, int count)
{
    int i;
    CHECK(n == count);
    for (i = 0; i < n; ++i) {
        if (!*expected[i]) CHECK(kind(&list[i]) == VIEWER_MENU_SEPARATOR && !list[i].text);
        else CHECK(list[i].text && !wcscmp(list[i].text, expected[i]));
    }
}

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
    ViewerChromeMenuItem list[VIEWER_CHROME_MENU_CAPACITY];
    int n, i;

    /* Power, Windows guest: Ctrl+Alt+Del follows asb_vm_sas_supported; every item is a plain command. */
    reset(&d, L"windows");
    n = items(&d, IDC_CHROME_POWER, list);
    layout(list, n, power_windows, (int)ARRAYSIZE(power_windows));
    for (i = 0; i < n; ++i) CHECK((list[i].flags & (VIEWER_MENU_RADIO | VIEWER_MENU_TOGGLE)) == 0);
    CHECK(!enabled(find(list, n, IDM_SEND_SAS)));
    CHECK(enabled(find(list, n, IDM_POWER_SHUTDOWN)) && enabled(find(list, n, IDM_POWER_STOP)) && enabled(find(list, n, IDM_CLOSE_WINDOW)));
    sas_supported = TRUE;
    n = items(&d, IDC_CHROME_POWER, list);
    CHECK(enabled(find(list, n, IDM_SEND_SAS)));

    /* Too small a buffer gets nothing rather than a truncated menu. */
    CHECK(idd_menu_items(&d, IDC_CHROME_VIEW, list, IDD_MENU_CAPACITY - 1) == 0);

    /* Power, Linux guest: no Ctrl+Alt+Del. */
    reset(&d, L"linux");
    n = items(&d, IDC_CHROME_POWER, list);
    CHECK(n == 4 && !find(list, n, IDM_SEND_SAS) && !wcscmp(list[0].text, L"Shut Down"));

    /* View, Windows guest without the resize driver: Fixed (radio), Match unavailable, hint shown. */
    reset(&d, L"windows");
    monitor_state = -1;
    n = items(&d, IDC_CHROME_VIEW, list);
    CHECK(radio(find(list, n, IDM_MODE_FIXED)) && checked(find(list, n, IDM_MODE_FIXED)));
    CHECK(!checked(find(list, n, IDM_MODE_RESIZE_GUEST)) && !checked(find(list, n, IDM_MODE_RESIZE_WINDOW)));
    CHECK(!enabled(find(list, n, IDM_MODE_RESIZE_GUEST)) && !enabled(find(list, n, IDM_MODE_FIXED)));
    CHECK(find(list, n, IDM_RESIZE_HINT) && !enabled(find(list, n, IDM_RESIZE_HINT)));
    CHECK(kind(find(list, n, IDM_RESIZE_HINT)) == VIEWER_MENU_COMMAND);
    CHECK(!wcscmp(find(list, n, IDM_RESIZE_HINT)->text, L"Resizing modes need the AppSandbox display driver in the guest"));
    CHECK(checked(find(list, n, IDM_SCALE_TO_FIT)) && !enabled(find(list, n, IDM_SCALE_TO_FIT)));
    CHECK(!enabled(find(list, n, IDM_FULLSCREEN)));          /* overlay not ready */
    CHECK(!enabled(find(list, n, IDM_AUTO_DISPLAYS)));       /* watcher state unknown */

    /* View, Windows guest with resize: exact layout, item kinds and live checks. */
    resizable(&d);
    overlay_ready = TRUE; monitor_state = 1;
    d.share_clipboard = TRUE; d.audio_muted = TRUE; d.fullscreen_pinned = TRUE;
    n = items(&d, IDC_CHROME_VIEW, list);
    layout(list, n, view_windows, (int)ARRAYSIZE(view_windows));
    for (i = 0; i < n; ++i) {
        if (kind(&list[i]) == VIEWER_MENU_SEPARATOR) continue;
        if (list[i].id >= IDM_MODE_RESIZE_GUEST && list[i].id <= IDM_MODE_FIXED) CHECK(kind(&list[i]) == VIEWER_MENU_RADIO);
        else if (list[i].id == IDM_SHOW_LOG) CHECK(kind(&list[i]) == VIEWER_MENU_COMMAND);
        else CHECK(kind(&list[i]) == VIEWER_MENU_TOGGLE);
    }
    CHECK(!find(list, n, IDM_RESIZE_HINT));
    CHECK(enabled(find(list, n, IDM_MODE_RESIZE_GUEST)) && enabled(find(list, n, IDM_MODE_FIXED)));
    CHECK(!enabled(find(list, n, IDM_MODE_RESIZE_WINDOW)));  /* Windows mode 2 arrives with eh6.14 */
    CHECK(enabled(find(list, n, IDM_FULLSCREEN)) && !checked(find(list, n, IDM_FULLSCREEN)));
    CHECK(checked(find(list, n, IDM_PIN_CONTROLS)) && checked(find(list, n, IDM_SHARE_CLIPBOARD)));
    CHECK(!checked(find(list, n, IDM_XMIT_HOTKEYS)) && checked(find(list, n, IDM_AUDIO_MUTE)));
    CHECK(enabled(find(list, n, IDM_AUTO_DISPLAYS)) && checked(find(list, n, IDM_AUTO_DISPLAYS)));

    /* Mode switching: only an available, different mode toggles; exactly one radio item is checked. */
    CHECK(idd_current_mode_command(&d) == IDM_MODE_FIXED);
    CHECK(idd_mode_command_available(&d, IDM_MODE_RESIZE_GUEST));
    idd_toggle_match(&d);
    CHECK(windowed_toggles == 1 && idd_current_mode_command(&d) == IDM_MODE_RESIZE_GUEST);
    n = items(&d, IDC_CHROME_VIEW, list);
    CHECK(checked(find(list, n, IDM_MODE_RESIZE_GUEST)) && !checked(find(list, n, IDM_MODE_FIXED)));
    CHECK(!checked(find(list, n, IDM_MODE_RESIZE_WINDOW)));
    d.fullscreen = TRUE; /* modes are windowed-only; Fullscreen stays checked and enabled */
    n = items(&d, IDC_CHROME_VIEW, list);
    CHECK(!enabled(find(list, n, IDM_MODE_FIXED)) && !enabled(find(list, n, IDM_MODE_RESIZE_GUEST)));
    CHECK(checked(find(list, n, IDM_FULLSCREEN)) && enabled(find(list, n, IDM_FULLSCREEN)));

    /* View, Linux guest: Resize Display to Window / Resize Window to Display; no Fixed, no watcher. */
    reset(&d, L"linux");
    n = items(&d, IDC_CHROME_VIEW, list);
    CHECK(!find(list, n, IDM_AUTO_DISPLAYS));
    CHECK(checked(find(list, n, IDM_MODE_RESIZE_WINDOW)) && find(list, n, IDM_RESIZE_HINT));
    CHECK(!enabled(find(list, n, IDM_MODE_RESIZE_GUEST)));
    resizable(&d);
    n = items(&d, IDC_CHROME_VIEW, list);
    CHECK(enabled(find(list, n, IDM_MODE_RESIZE_GUEST)) && enabled(find(list, n, IDM_MODE_RESIZE_WINDOW)));
    CHECK(!enabled(find(list, n, IDM_MODE_FIXED)) && !find(list, n, IDM_RESIZE_HINT));
    idd_toggle_match(&d);
    CHECK(size_updates == 1 && d.size_mode == DISPLAY_SIZE_WINDOW && idd_current_mode_command(&d) == IDM_MODE_RESIZE_GUEST);
    CHECK(!idd_mode_command_available(&d, IDM_MODE_FIXED));

    puts("PASS viewer menus: Power/View items, order, separators, item kinds, enablement, checks, radio modes, guest-type gating, mode switching");
    return 0;
}
