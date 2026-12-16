/*
 * ui.c - Main window and WinUI manager adapter.
 *
 * Hosts the manager, dispatches VM commands, and owns the display windows and
 * tray icon. All VM orchestration is in asb_core.c (the core library).
 */

#include "ui.h"
#include "manager_shell.h"
#include "ui_json.h"
#include "asb_core.h"
#include "asb_events.h"
#include "api_contract.h"
#include "headless.h"
#include "resource.h"
#include "app_logo.h"
#include "hcs_vm.h"
#include "hcn_network.h"
#include "snapshot.h"
#include "vm_display.h"
#include "vm_display_idd.h"
#include "vm_agent.h"
#include "remote_windows_host.h"
#include "remote_windows_proxy.h"
#include "../../tools/agent/remote_windows_flyout.h"
#include "display_capabilities_json.h"
#include "display_resolution_command.h"
#include "prereq.h"
#include <dwmapi.h>
#include <dbt.h>
#include <commdlg.h>
#include <commctrl.h>
#include <stdio.h>
#include <stdlib.h>
#include <limits.h>
#include <shlobj.h>

#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif

/* ---- UI-specific globals ---- */

static HWND g_hwnd_main = NULL;
static HINSTANCE g_hInstance = NULL;

static AsbManagerShell *g_manager;

/* Display windows (indexed parallel to the library's VM array) */
static VmDisplay *g_displays[ASB_MAX_VMS];
static VmDisplayIdd *g_idd_displays[ASB_MAX_VMS];
static UINT64 g_display_vm_ids[ASB_MAX_VMS];
static unsigned g_core_subscription;
static LONG g_refresh_pending;
static int g_command_depth;
#define WM_CORE_CHANGED (WM_APP + 32)
#define WM_MANAGER_READY (WM_APP + 41)

/* Custom window messages */
#define WM_VM_STATE_CHANGED    (WM_APP + 1)
#define WM_VM_AGENT_STATUS     (WM_APP + 2)
#define WM_VM_AGENT_SHUTDOWN   (WM_APP + 3)
#define WM_VM_AGENT_GPUCOPY    (WM_APP + 4)
#define WM_VM_DISPLAY_CLOSED   (WM_APP + 5)
#define WM_VM_MONITOR_DETECTED (WM_APP + 6)
#define WM_VM_IDD_READY        (WM_APP + 7)
#define WM_VM_HYPERV_VIDEO_OFF (WM_APP + 12)
#define WM_VM_REMOVED          (WM_APP + 16)
#define WM_MANAGER_LOG        (WM_APP + 10)
#define WM_TRAYICON            (WM_APP + 11)
#define WM_RW_SELECTOR         (WM_APP + 40)   /* Remote Windows selector state changed (eh6.8) */
#define TIMER_TRAY_CLICK       0x7E01           /* deferred single left click on the tray icon */
#define TIMER_TRAY_THEME       0x7E02
#define WM_SHOW_ALERT          (WM_APP + 15)
#define WM_VM_SHUTDOWN_TIMEOUT (WM_APP + 9)
#define WM_PREREQ_DONE        (WM_APP + 17)
#define WM_DISK_SPACE         (WM_APP + 19)

/* Tray */
#define TRAY_CMD_SHOW          1
#define TRAY_CMD_EXIT          2
#define TRAY_CMD_SETTINGS      3
#define TRAY_CMD_CONNECT_BASE  100
#define TRAY_CMD_SHUTDOWN_BASE 200
#define TRAY_CMD_STOP_BASE     300

static NOTIFYICONDATAW g_nid;
static UINT g_tray_logo_resource, g_tray_dpi;
static BOOL g_tray_version4;

/* UI thread ID for thread-safe log dispatch */
static DWORD g_ui_thread_id;

/* TRUE on Windows Home / Home N editions (Hyper-V not supported) */
static BOOL g_is_home_edition = FALSE;
static BOOL g_prereq_ok = FALSE;
static BOOL g_prereq_reboot_pending = FALSE;

static BOOL detect_home_edition(void)
{
    DWORD product_type = 0;
    if (GetProductInfo(10, 0, 0, 0, &product_type)) {
        switch (product_type) {
        case 0x00000065: /* PRODUCT_CORE */
        case 0x00000062: /* PRODUCT_CORE_N */
        case 0x00000064: /* PRODUCT_CORE_SINGLELANGUAGE */
        case 0x00000063: /* PRODUCT_CORE_COUNTRYSPECIFIC */
            return TRUE;
        }
    }
    return FALSE;
}

/* ---- Forward declarations ---- */

static LRESULT CALLBACK main_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
static void send_vm_list(void);
static void send_full_state(void);
static void send_adapters(void);
static void send_templates(void);

static void manager_event(const wchar_t *json)
{
    asb_manager_event(g_manager, json);
}

/* ---- Safe display teardown ---- */

static void safe_destroy_rdp(int idx)
{
    if (idx >= 0 && idx < ASB_MAX_VMS && g_displays[idx]) {
        VmDisplay *d = g_displays[idx];
        g_displays[idx] = NULL;
        vm_display_disconnect(d);
        vm_display_destroy(d);
    }
}

static void safe_destroy_idd(int idx)
{
    if (idx >= 0 && idx < ASB_MAX_VMS && g_idd_displays[idx]) {
        VmDisplayIdd *d = g_idd_displays[idx];
        g_idd_displays[idx] = NULL;
        vm_display_idd_destroy(d);
    }
}

static void reconcile_displays(void)
{
    VmDisplay *rdp[ASB_MAX_VMS] = {0};
    VmDisplayIdd *idd[ASB_MAX_VMS] = {0};
    UINT64 ids[ASB_MAX_VMS] = {0};
    int i;
    for (i = 0; i < ASB_MAX_VMS; ++i) {
        VmInstance *vm = asb_find_vm_by_id(g_display_vm_ids[i]);
        int idx = vm ? asb_vm_index((AsbVm)vm) : -1;
        if (idx < 0 || !vm->running) {
            safe_destroy_rdp(i);
            safe_destroy_idd(i);
        } else {
            rdp[idx] = g_displays[i];
            idd[idx] = g_idd_displays[i];
            ids[idx] = vm->unique_id;
        }
    }
    memcpy(g_displays, rdp, sizeof(rdp));
    memcpy(g_idd_displays, idd, sizeof(idd));
    memcpy(g_display_vm_ids, ids, sizeof(ids));
}

/* ---- Remote Windows (AppSandbox-eh6.6, eh6.7) ----
   One sharing host per running Windows guest (manager + the VM's input arbitration, clipboard
   coordinator and audio). Owned here, independent of the desktop viewer windows: closing a viewer
   leaves sharing, clipboard and audio active; VM stop or app exit stops the host, which closes the
   control channel so the guest restores every shared window. */
static AsbRwHost *g_rw_managers[ASB_MAX_VMS];
static UINT64 g_rw_vm_ids[ASB_MAX_VMS];

static void rw_log(void *ctx, const char *message)
{
    (void)ctx;
    ui_log(L"Remote Windows: %hs", message);
}

/* Any thread: the selector refreshes on the UI thread (coalesced). */
static volatile LONG g_rw_selector_posted;
static void rw_changed(void *ctx)
{
    (void)ctx;
    if (g_hwnd_main && !InterlockedExchange(&g_rw_selector_posted, 1))
        PostMessageW(g_hwnd_main, WM_RW_SELECTOR, 0, 0);
}

static DWORD WINAPI rw_stop_thread(LPVOID host)
{
    asb_rw_host_stop((AsbRwHost *)host);   /* joins the manager's connection thread (bounded connect timeout) */
    return 0;
}

static BOOL rw_wanted(const VmInstance *vm)
{
    static const GUID zero = { 0, 0, 0, { 0 } };
    return vm && vm->running && !vm->is_template && hcs_guest_has_remote_windows(vm->os_type) &&
           memcmp(&vm->runtime_id, &zero, sizeof(zero)) != 0;
}

/* The app logo setting as the guest tray's logo (ASB_RW_LOGO_*). */
static uint32_t rw_logo_style(void)
{
    switch (app_logo_preference()) {
    case APP_LOGO_FLUENT: return ASB_RW_LOGO_FLUENT;
    case APP_LOGO_MONOCHROME: return ASB_RW_LOGO_MONOCHROME;
    default: return ASB_RW_LOGO_DEFAULT;
    }
}

/* Gives every running guest's tray icon the current app logo. */
static void rw_sync_logo(void)
{
    int i;
    for (i = 0; i < ASB_MAX_VMS; ++i)
        if (g_rw_managers[i]) asb_rw_manager_set_logo(asb_rw_host_manager(g_rw_managers[i]), rw_logo_style());
}

static void reconcile_remote_windows(void)
{
    int i, k;
    for (i = 0; i < ASB_MAX_VMS; ++i) {
        HANDLE t;
        if (!g_rw_managers[i] || rw_wanted(asb_find_vm_by_id(g_rw_vm_ids[i]))) continue;
        t = CreateThread(NULL, 0, rw_stop_thread, g_rw_managers[i], 0, NULL);
        if (t) CloseHandle(t);
        else asb_rw_host_stop(g_rw_managers[i]);
        g_rw_managers[i] = NULL;
        g_rw_vm_ids[i] = 0;
    }
    for (i = 0; i < asb_vm_count(); ++i) {
        VmInstance *vm = asb_vm_instance(asb_vm_get(i));
        int free_slot = -1, found = 0;
        AsbRwHostConfig config;
        if (!rw_wanted(vm)) continue;
        for (k = 0; k < ASB_MAX_VMS; ++k) {
            if (g_rw_managers[k] && g_rw_vm_ids[k] == vm->unique_id) found = 1;
            if (!g_rw_managers[k] && free_slot < 0) free_slot = k;
        }
        if (found || free_slot < 0) continue;
        ZeroMemory(&config, sizeof(config));
        config.vm_id = vm->unique_id;
        config.runtime = vm->runtime_id;
        config.name = vm->name;
        config.os_type = vm->os_type;
        config.log = rw_log;
        config.changed = rw_changed;
        config.taskbar_badge = !vm->taskbar_badge_off;
        config.badge_grayscale = vm->taskbar_badge_gray;
        config.round_corners = vm->rw_round_corners;
        config.logo_style = rw_logo_style();
        g_rw_managers[free_slot] = asb_rw_host_start(&config);
        if (g_rw_managers[free_slot]) g_rw_vm_ids[free_slot] = vm->unique_id;
        else ui_log(L"Remote Windows: sharing manager for \"%s\" could not start.", vm->name);
    }
}

static void stop_remote_windows(void)
{
    int i;
    for (i = 0; i < ASB_MAX_VMS; ++i) {
        if (!g_rw_managers[i]) continue;
        asb_rw_host_stop(g_rw_managers[i]);
        g_rw_managers[i] = NULL;
        g_rw_vm_ids[i] = 0;
    }
}

/* ---- Remote Windows selector (AppSandbox-eh6.8) ----
   Tray left click opens the shared flyout (remote_windows_flyout.c) for the sole running Windows
   guest. Rows come from the manager's acknowledged inventory/selection state; toggles go through
   asb_rw_manager_select, exactly like the guest's own flyout does through the host. */
static AsbRwFlyout *g_selector;
static AsbRwTrayClicks g_tray_clicks;
static UINT g_taskbar_created;
static uint64_t g_selector_hash;
typedef struct { uint64_t id; uint32_t error; } RwSelectorError;
static RwSelectorError g_selector_errors[16];   /* host-side refusals, shown until the row changes */

static int rw_sole_host(void)
{
    int found = -1, i;
    for (i = 0; i < ASB_MAX_VMS; ++i) {
        if (!g_rw_managers[i]) continue;
        if (found >= 0) return -2;
        found = i;
    }
    return found;
}

static uint64_t rw_selector_hash(const AsbRwFlyoutModel *m)
{
    uint64_t h = 1469598103934665603ull;
    const uint8_t *b;
    size_t k;
    uint32_t i;
#define RW_MIX(p, n) for (b = (const uint8_t *)(p), k = 0; k < (n); ++k) { h ^= b[k]; h *= 1099511628211ull; }
    RW_MIX(&m->status, sizeof(m->status));
    RW_MIX(m->heading, wcslen(m->heading) * sizeof(wchar_t));
    RW_MIX(m->message, wcslen(m->message) * sizeof(wchar_t));
    RW_MIX(&m->count, sizeof(m->count));
    for (i = 0; i < m->count; ++i) {
        const AsbRwFlyoutItem *it = &m->items[i];
        uint8_t has_icon = it->icon != NULL;
        RW_MIX(&it->id, sizeof(it->id));
        RW_MIX(&it->state, sizeof(it->state));
        RW_MIX(&it->error, sizeof(it->error));
        RW_MIX(&has_icon, 1);
        RW_MIX(it->label, wcslen(it->label) * sizeof(wchar_t));
    }
#undef RW_MIX
    return h;
}

/* Builds the model; icons are copies the caller destroys (rw_selector_free_icons). */
static void rw_selector_model(AsbRwFlyoutModel *m)
{
    static AsbRwManagerEntry entries[ASB_RW_MAX_INVENTORY];
    static AsbRwInventoryEntry inv[ASB_RW_MAX_INVENTORY];
    static uint32_t states[ASB_RW_MAX_INVENTORY], errors[ASB_RW_MAX_INVENTORY];
    int slot = rw_sole_host();
    uint32_t i, k, n;
    memset(m, 0, offsetof(AsbRwFlyoutModel, items));
    wcscpy_s(m->heading, ARRAYSIZE(m->heading), L"Show guest windows on this PC");
    if (slot == -1) { m->status = ASB_RW_FLYOUT_NO_GUEST; return; }
    if (slot == -2) { m->status = ASB_RW_FLYOUT_MULTIPLE; return; }
    {
        VmInstance *vm = asb_find_vm_by_id(g_rw_vm_ids[slot]);
        if (vm) swprintf_s(m->heading, ARRAYSIZE(m->heading), L"Windows on %s", vm->name);
    }
    AsbRwManager *mgr = asb_rw_host_manager(g_rw_managers[slot]);
    AsbRwManagerStatus st;
    if (!mgr) { m->status = ASB_RW_FLYOUT_ERROR; return; }
    asb_rw_manager_status(mgr, &st);
    if (st.state == ASB_RW_MGR_DISCONNECTED || st.state == ASB_RW_MGR_CONNECTING) {
        m->status = ASB_RW_FLYOUT_CONNECTING;
        wcscpy_s(m->message, ARRAYSIZE(m->message), L"Waiting for the guest's App Sandbox helper…");
        return;
    }
    n = asb_rw_manager_inventory(mgr, entries, ASB_RW_MAX_INVENTORY);
    for (i = 0; i < n; ++i) {
        inv[i] = entries[i].entry;
        states[i] = entries[i].state;
        errors[i] = entries[i].error;
        for (k = 0; k < ARRAYSIZE(g_selector_errors); ++k)
            if (g_selector_errors[k].id == inv[i].id && states[i] == ASB_RW_STATE_NONE && !errors[i]) errors[i] = g_selector_errors[k].error;
    }
    asb_rw_flyout_fill(m, inv, states, errors, n);
    for (i = 0; i < m->count; ++i) m->items[i].icon = asb_rw_manager_icon(mgr, m->items[i].id);
    if (st.state == ASB_RW_MGR_LIMITED) {
        m->status = ASB_RW_FLYOUT_UPGRADE;
        swprintf_s(m->message, ARRAYSIZE(m->message),
                   L"Update the App Sandbox guest components to share windows (%hs).", asb_rw_error_text(st.negotiation_error));
    } else {
        m->status = ASB_RW_FLYOUT_READY;
        wcscpy_s(m->message, ARRAYSIZE(m->message), L"Turn a window on to show it on this PC.");
    }
}

static void rw_selector_free_icons(AsbRwFlyoutModel *m)
{
    uint32_t i;
    for (i = 0; i < m->count; ++i) if (m->items[i].icon) { DestroyIcon(m->items[i].icon); m->items[i].icon = NULL; }
}

static void rw_selector_refresh(BOOL force)
{
    static AsbRwFlyoutModel model;
    uint64_t h;
    InterlockedExchange(&g_rw_selector_posted, 0);
    if (!g_selector || (!force && !asb_rw_flyout_visible(g_selector))) return;
    rw_selector_model(&model);
    h = rw_selector_hash(&model);
    if (force || h != g_selector_hash) {
        g_selector_hash = h;
        asb_rw_flyout_update(g_selector, &model);
    }
    rw_selector_free_icons(&model);
}

static void rw_selector_toggle(void *ctx, uint64_t id, int select)
{
    int slot = rw_sole_host();
    uint32_t r = ASB_RW_ERR_STALE_ID, k;
    AsbRwManager *mgr = slot >= 0 ? asb_rw_host_manager(g_rw_managers[slot]) : NULL;
    (void)ctx;
    if (mgr) r = asb_rw_manager_select(mgr, id, select);
    for (k = 0; k < ARRAYSIZE(g_selector_errors); ++k) if (g_selector_errors[k].id == id) g_selector_errors[k].id = 0;
    if (r) {
        ui_log(L"Remote Windows: %s refused (%hs).", select ? L"select" : L"unselect", asb_rw_error_name(r));
        for (k = 0; k < ARRAYSIZE(g_selector_errors); ++k)
            if (!g_selector_errors[k].id) { g_selector_errors[k].id = id; g_selector_errors[k].error = r; break; }
    }
    rw_selector_refresh(TRUE);
}

static void rw_selector_closed(void *ctx, int deactivated)
{
    (void)ctx;
    if (deactivated) asb_rw_tray_closed(&g_tray_clicks, GetTickCount64());
}

static void rw_selector_open(void)
{
    NOTIFYICONIDENTIFIER nii;
    RECT anchor;
    if (!g_selector) {
        AsbRwFlyoutConfig fc;
        ZeroMemory(&fc, sizeof(fc));
        fc.toggle = rw_selector_toggle;
        fc.closed = rw_selector_closed;
        g_selector = asb_rw_flyout_create(&fc);
        if (!g_selector) { ui_log(L"Remote Windows: selector could not be created."); return; }
    }
    if (asb_rw_flyout_visible(g_selector)) { asb_rw_flyout_hide(g_selector); return; }
    rw_selector_refresh(TRUE);
    ZeroMemory(&nii, sizeof(nii));
    nii.cbSize = sizeof(nii);
    nii.hWnd = g_nid.hWnd;
    nii.uID = g_nid.uID;
    asb_rw_flyout_show(g_selector, SUCCEEDED(Shell_NotifyIconGetRect(&nii, &anchor)) ? &anchor : NULL);
}

BOOL ui_command_active(void) { return g_command_depth != 0; }
void ui_refresh_from_core(void)
{
    if (g_hwnd_main && InterlockedCompareExchange(&g_refresh_pending, 1, 0) == 0)
        if (!PostMessageW(g_hwnd_main, WM_CORE_CHANGED, 0, 0))
            InterlockedExchange(&g_refresh_pending, 0);
}

/* ---- JSON state builders ---- */

static int query_disk_free_gb(const wchar_t *selected)
{
    wchar_t supplied[MAX_PATH], path[MAX_PATH + 1];
    ULARGE_INTEGER available;
    ULONGLONG gb;
    DWORD length, attrs;
    size_t i, len;

    if (!selected || !selected[0]) {
        asb_default_disk_directory(supplied, MAX_PATH);
    } else {
        if (wcslen(selected) >= MAX_PATH) return -1;
        wcscpy_s(supplied, MAX_PATH, selected);
    }
    len = wcslen(supplied);
    for (i = 0; i < len; i++) {
        if (supplied[i] == L'/') supplied[i] = L'\\';
        if (supplied[i] < 32 || wcschr(L"*?\"<>|", supplied[i]) ||
            (supplied[i] == L':' && i != 1))
            return -1;
    }
    if (!((len >= 3 && ((supplied[0] >= L'A' && supplied[0] <= L'Z') ||
                        (supplied[0] >= L'a' && supplied[0] <= L'z')) &&
                        supplied[1] == L':' && supplied[2] == L'\\') ||
          (len >= 5 && supplied[0] == L'\\' && supplied[1] == L'\\')))
        return -1;
    length = GetFullPathNameW(supplied, MAX_PATH, path, NULL);
    if (!length || length >= MAX_PATH) return -1;
    attrs = GetFileAttributesW(path);
    if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY))
        return -1;
    /* UNC volume queries require a trailing separator. */
    if (path[length - 1] != L'\\') {
        path[length++] = L'\\';
        path[length] = 0;
    }
    if (!GetDiskFreeSpaceExW(path, &available, NULL, NULL)) return -1;
    gb = available.QuadPart / (1024ULL * 1024 * 1024);
    return gb > INT_MAX ? INT_MAX : (int)gb;
}

static void send_disk_space(const wchar_t *json, BOOL query)
{
    size_t input_len = wcslen(json);
    wchar_t *path, *response;
    JsonBuilder jb;
    int request_id = 0, free_gb = -1;

    /* Preserve the requested path in the reply even when it exceeds MAX_PATH
       and is therefore rejected by the filesystem query. */
    if (input_len > (((size_t)-1) / sizeof(wchar_t) - 128) / 2) return;
    path = (wchar_t *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                               (input_len + 1) * sizeof(wchar_t));
    response = (wchar_t *)HeapAlloc(GetProcessHeap(), 0,
                                   (input_len * 2 + 128) * sizeof(wchar_t));
    if (!path || !response) {
        if (path) HeapFree(GetProcessHeap(), 0, path);
        if (response) HeapFree(GetProcessHeap(), 0, response);
        return;
    }
    if (json_get_string(json, L"path", path, input_len + 1) && query)
        free_gb = query_disk_free_gb(path);
    json_get_int(json, L"requestId", &request_id);
    jb_init(&jb, response, input_len * 2 + 128);
    jb_object_begin(&jb);
    jb_string(&jb, L"type", L"diskSpace");
    jb_string(&jb, L"path", path);
    jb_int(&jb, L"requestId", request_id);
    jb_int(&jb, L"freeGb", free_gb);
    jb_object_end(&jb);
    /* XAML is apartment-bound; deliver the response on the UI thread. */
    if (!PostMessageW(g_hwnd_main, WM_DISK_SPACE, 0, (LPARAM)response))
        HeapFree(GetProcessHeap(), 0, response);
    HeapFree(GetProcessHeap(), 0, path);
}

static DWORD WINAPI disk_space_thread(LPVOID param)
{
    wchar_t *json = (wchar_t *)param;
    send_disk_space(json, TRUE);
    free(json);
    return 0;
}

static void build_host_info_json(JsonBuilder *jb)
{
    MEMORYSTATUSEX ms;
    GpuList *gpu_list = asb_gpu_list();
    DWORD host_cores, host_ram_mb;
    DWORD vm_cores = 0, vm_ram_mb = 0, vm_hdd_gb = 0;
    wchar_t base_dir[MAX_PATH];
    int free_gb;
    int i, count = asb_vm_count();

    host_cores = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    ms.dwLength = sizeof(ms);
    GlobalMemoryStatusEx(&ms);
    host_ram_mb = (DWORD)(ms.ullTotalPhys / (1024 * 1024));

    for (i = 0; i < count; i++) {
        VmInstance *v = asb_vm_instance(asb_vm_get(i));
        if (v && v->running) { vm_cores += v->cpu_cores; vm_ram_mb += v->ram_mb; }
        if (v) vm_hdd_gb += v->hdd_gb;
    }

    asb_default_disk_directory(base_dir, MAX_PATH);
    free_gb = query_disk_free_gb(base_dir);

    jb_int(jb, L"hostCores", (int)host_cores);
    jb_int(jb, L"hostRamMb", (int)host_ram_mb);
    jb_int(jb, L"vmCores", (int)vm_cores);
    jb_int(jb, L"vmRamMb", (int)vm_ram_mb);
    jb_int(jb, L"freeGb", free_gb);
    jb_int(jb, L"vmHddGb", (int)vm_hdd_gb);
    jb_string(jb, L"defaultDiskDirectory", base_dir);
    jb_array_begin(jb, L"gpus");
    for (i = 0; gpu_list && i < gpu_list->count; i++) {
        if (i > 0) jb_append(jb, L",");
        jb_object_begin(jb);
        jb_string(jb, L"id", gpu_list->gpus[i].interface_path);
        jb_string(jb, L"name", gpu_list->gpus[i].name);
        jb_string(jb, L"location", gpu_list->gpus[i].location);
        jb_object_end(jb);
    }
    jb_array_end(jb);
}

static ULONGLONG get_file_size_bytes(const wchar_t *path)
{
    WIN32_FILE_ATTRIBUTE_DATA fad;
    ULARGE_INTEGER sz;
    if (!path || !path[0]) return 0;
    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &fad)) return 0;
    sz.LowPart = fad.nFileSizeLow;
    sz.HighPart = fad.nFileSizeHigh;
    return sz.QuadPart;
}

static void jb_size_gb(JsonBuilder *jb, const wchar_t *key, ULONGLONG bytes)
{
    wchar_t buf[32];
    double gb = (double)bytes / (1024.0 * 1024.0 * 1024.0);
    if (gb >= 10.0)
        swprintf_s(buf, 32, L"%.0f", gb);
    else
        swprintf_s(buf, 32, L"%.1f", gb);
    jb_string(jb, key, buf);
}

static void build_vm_json(JsonBuilder *jb, int i)
{
    wchar_t disk_directory[MAX_PATH];
    VmInstance *v = asb_vm_instance(asb_vm_get(i));
    if (!v) return;

    jb_object_begin(jb);
    wchar_t id[ASB_TEMPLATE_ID_TEXT_SIZE];
    asb_resource_id_format_w(v->unique_id,v->is_template,id);
    jb_string(jb, L"id", id);
    jb_string(jb, L"name", v->name);
    jb_string(jb, L"osType", asb_api_guest_os_type(v->os_type));
    jb_string(jb, L"osName", asb_api_guest_os_name(v->os_type));
    asb_vm_disk_directory(asb_vm_get(i), disk_directory, MAX_PATH);
    jb_string(jb, L"diskDirectory", disk_directory);
    if (!_wcsicmp(v->os_type, L"Windows")) {
        AsbDisplaySettings settings;
        HRESULT hr = asb_vm_get_display_settings(asb_vm_get(i), &settings);
        jb_int(jb, L"displaySettingsError", hr);
        if (SUCCEEDED(hr)) {
            jb_append(jb, L",\"displayResolution\":");
            jb_object_begin(jb);
            jb_int(jb, L"windowedWidth", settings.resolution.windowed_width);
            jb_int(jb, L"windowedHeight", settings.resolution.windowed_height);
            jb_bool(jb, L"fullscreenOverride", settings.resolution.fullscreen_override);
            jb_int(jb, L"fullscreenWidth", settings.resolution.fullscreen_width);
            jb_int(jb, L"fullscreenHeight", settings.resolution.fullscreen_height);
            jb_object_end(jb);
            jb->count = 1;
        }
    }
    jb_bool(jb, L"running", v->running);
    jb_bool(jb, L"starting", v->starting);
    jb_bool(jb, L"shuttingDown", v->shutdown_requested);
    jb_bool(jb, L"agentOnline", v->agent_online);
    jb_int(jb, L"ramMb", (int)v->ram_mb);
    jb_int(jb, L"hddGb", (int)v->hdd_gb);
    jb_int(jb, L"cpuCores", (int)v->cpu_cores);
    jb_int(jb, L"gpuMode", v->gpu_mode);
    jb_string(jb, L"gpuId", v->gpu_id);
    jb_string(jb, L"gpuName", v->gpu_name);
    jb_int(jb, L"networkMode", v->network_mode);
    jb_string(jb, L"netAdapter", v->net_adapter);
    jb_bool(jb, L"isTemplate", v->is_template);
    if (v->is_template) {
        wchar_t template_id[ASB_TEMPLATE_ID_TEXT_SIZE];
        asb_template_id_format_w(v->unique_id,template_id);
        jb_string(jb,L"templateId",template_id);
    }
    jb_bool(jb, L"hypervVideoOff", v->hyperv_video_off);
    jb_bool(jb, L"buildingVhdx", v->building_vhdx);
    jb_bool(jb, L"vhdxStaging", v->vhdx_staging);
    jb_int(jb, L"vhdxProgress", v->vhdx_progress);
    jb_bool(jb, L"installComplete", v->install_complete);
    jb_bool(jb, L"sshEnabled", v->ssh_enabled);
    jb_int(jb, L"sshPort", (int)v->ssh_port);
    jb_int(jb, L"sshState", (v->ssh_key_deployed && v->ssh_state == 2) ? 4 : v->ssh_state);
    jb_bool(jb, L"sshDeployKey", v->ssh_deploy_key);
    jb_bool(jb, L"sshKeyDeployed", v->ssh_key_deployed);
    jb_bool(jb, L"remoteWindows", hcs_guest_has_remote_windows(v->os_type));
    jb_bool(jb, L"taskbarBadge", !v->taskbar_badge_off);
    jb_bool(jb, L"taskbarBadgeGrayscale", v->taskbar_badge_gray);
    jb_bool(jb, L"roundRemoteWindowCorners", v->rw_round_corners);
    BOOL show_desktop_info;
    if (asb_vm_get_show_desktop_info((AsbVm)v, &show_desktop_info))
        jb_bool(jb, L"showDesktopInfo", show_desktop_info);

    jb_object_end(jb);
}

static void write_snapshot_tree(JsonBuilder *jb, VmInstance *v, SnapshotTree *st_)
{
    {
        int s, b;
        int cur_snap, cur_branch;
        snapshot_find_current(st_, v->vhdx_path, &cur_snap, &cur_branch);

        jb_int(jb, L"snapCurrent", cur_snap);
        jb_int(jb, L"snapCurrentBranch", cur_branch);
        jb_bool(jb, L"hasSnapshots", st_->base_vhdx[0] != L'\0');

        {
            ULONGLONG base_size = get_file_size_bytes(st_->base_vhdx);

            /* Base branches */
            jb_array_begin(jb, L"baseBranches");
            BOOL first_branch = TRUE;
            for (b = 0; b < st_->base_branch_count; b++) {
                FILETIME bft;
                if (!st_->base_branches[b].valid) continue;
                if (first_branch) first_branch = FALSE;
                else jb_append(jb, L",");
                jb_object_begin(jb);
                jb_int(jb, L"index", b);
                jb_string(jb, L"name", st_->base_branches[b].friendly_name);
                if (snapshot_get_branch_time(st_, -2, b, &bft)) {
                    FILETIME lft; SYSTEMTIME st;
                    wchar_t db[64];
                    FileTimeToLocalFileTime(&bft, &lft);
                    FileTimeToSystemTime(&lft, &st);
                    swprintf_s(db, 64, L"%04d-%02d-%02d %02d:%02d",
                        st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute);
                    jb_string(jb, L"date", db);
                }
                jb_size_gb(jb, L"sizeGb", base_size + get_file_size_bytes(st_->base_branches[b].vhdx_path));
                jb_object_end(jb);
            }
            jb_array_end(jb);

            /* Snapshots */
            jb_array_begin(jb, L"snapshots");
            BOOL first_snap = TRUE;
            for (s = 0; s < st_->count; s++) {
                FILETIME local_ft;
                SYSTEMTIME sys_t;
                wchar_t date_buf[64];
                if (!st_->nodes[s].valid) continue;
                FileTimeToLocalFileTime(&st_->nodes[s].created, &local_ft);
                FileTimeToSystemTime(&local_ft, &sys_t);
                swprintf_s(date_buf, 64, L"%04d-%02d-%02d %02d:%02d",
                    sys_t.wYear, sys_t.wMonth, sys_t.wDay, sys_t.wHour, sys_t.wMinute);
                if (first_snap) first_snap = FALSE;
                else jb_append(jb, L",");
                jb_object_begin(jb);
                jb_int(jb, L"index", s);
                jb_string(jb, L"name", st_->nodes[s].name);
                jb_string(jb, L"date", date_buf);

                {
                    ULONGLONG snap_size = get_file_size_bytes(st_->nodes[s].snap_vhdx);
                    jb_array_begin(jb, L"branches");
                    first_branch = TRUE;
                    for (b = 0; b < st_->nodes[s].branch_count; b++) {
                        FILETIME bft;
                        if (!st_->nodes[s].branches[b].valid) continue;
                        if (first_branch) first_branch = FALSE;
                        else jb_append(jb, L",");
                        jb_object_begin(jb);
                        jb_int(jb, L"index", b);
                        jb_string(jb, L"name", st_->nodes[s].branches[b].friendly_name);
                        if (snapshot_get_branch_time(st_, s, b, &bft)) {
                            FILETIME lft; SYSTEMTIME bst;
                            wchar_t db[64];
                            FileTimeToLocalFileTime(&bft, &lft);
                            FileTimeToSystemTime(&lft, &bst);
                            swprintf_s(db, 64, L"%04d-%02d-%02d %02d:%02d",
                                bst.wYear, bst.wMonth, bst.wDay, bst.wHour, bst.wMinute);
                            jb_string(jb, L"date", db);
                        }
                        jb_size_gb(jb, L"sizeGb", base_size + snap_size + get_file_size_bytes(st_->nodes[s].branches[b].vhdx_path));
                        jb_object_end(jb);
                    }
                    jb_array_end(jb);
                }

                jb_object_end(jb);
            }
            jb_array_end(jb);
        }
    }

}

static void send_vm_list(void)
{
    wchar_t buf[131072];
    JsonBuilder jb;
    int i, count = asb_vm_count();

    jb_init(&jb, buf, ARRAYSIZE(buf));
    jb_object_begin(&jb);
    jb_string(&jb, L"type", L"vmListChanged");

    jb_array_begin(&jb, L"vms");
    for (i = 0; i < count; i++) {
        if (i > 0) jb_append(&jb, L",");
        build_vm_json(&jb, i);
    }
    jb_array_end(&jb);

    {
        wchar_t hi_buf[32768];
        JsonBuilder hi;
        jb_init(&hi, hi_buf, ARRAYSIZE(hi_buf));
        jb_object_begin(&hi);
        build_host_info_json(&hi);
        jb_object_end(&hi);
        if (jb.count > 0) jb_append(&jb, L",");
        jb_append(&jb, L"\"hostInfo\":");
        jb_append(&jb, hi_buf);
        jb.count++;
    }

    jb_object_end(&jb);
    manager_event(buf);
}

static void send_host_info(void)
{
    wchar_t buf[32768];
    JsonBuilder jb;
    jb_init(&jb, buf, ARRAYSIZE(buf));
    jb_object_begin(&jb);
    jb_string(&jb, L"type", L"hostInfo");
    build_host_info_json(&jb);
    jb_object_end(&jb);
    manager_event(buf);
}

/* IF_TYPE constants */
#ifndef IF_TYPE_ETHERNET_CSMACD
#define IF_TYPE_ETHERNET_CSMACD 6
#endif
#ifndef IF_TYPE_IEEE80211
#define IF_TYPE_IEEE80211 71
#endif

typedef struct {
    wchar_t names[32][256];
    int count;
    int first_eth;
    int first_wifi;
} AdapterList;

static void adapter_enum_cb(const wchar_t *name, int if_type, void *ctx)
{
    AdapterList *al = (AdapterList *)ctx;
    if (al->count >= 32) return;
    wcscpy_s(al->names[al->count], 256, name);
    if (if_type == IF_TYPE_ETHERNET_CSMACD && al->first_eth < 0)
        al->first_eth = al->count + 1;
    else if (if_type == IF_TYPE_IEEE80211 && al->first_wifi < 0)
        al->first_wifi = al->count + 1;
    al->count++;
}

static void send_adapters(void)
{
    wchar_t buf[8192];
    JsonBuilder jb;
    AdapterList al;
    int def_idx, i;

    al.count = 0; al.first_eth = -1; al.first_wifi = -1;
    hcn_enum_adapters(adapter_enum_cb, &al);
    def_idx = (al.first_eth >= 0) ? al.first_eth : (al.first_wifi >= 0) ? al.first_wifi : 0;

    jb_init(&jb, buf, 8192);
    jb_object_begin(&jb);
    jb_string(&jb, L"type", L"adapters");
    jb_array_begin(&jb, L"adapters");
    for (i = 0; i < al.count; i++) {
        if (i > 0) jb_append(&jb, L",");
        jb_append(&jb, L"\"");
        jb_append_escaped(&jb, al.names[i]);
        jb_append(&jb, L"\"");
    }
    jb_array_end(&jb);
    jb_int(&jb, L"defaultIndex", def_idx);
    jb_object_end(&jb);
    manager_event(buf);
}

static void send_templates(void)
{
    wchar_t buf[8192];
    JsonBuilder jb;
    int i, count = asb_template_count();

    jb_init(&jb, buf, 8192);
    jb_object_begin(&jb);
    jb_string(&jb, L"type", L"templates");
    jb_array_begin(&jb, L"templates");
    for (i = 0; i < count; i++) {
        if (i > 0) jb_append(&jb, L",");
        jb_object_begin(&jb);
        wchar_t template_id[ASB_TEMPLATE_ID_TEXT_SIZE];
        asb_template_id_format_w(asb_template_id(i),template_id);
        jb_string(&jb,L"id",template_id);
        jb_string(&jb, L"name", asb_template_name(i));
        jb_string(&jb, L"osType", asb_api_guest_os_type(asb_template_os_type(i)));
        jb_string(&jb, L"osName", asb_api_guest_os_name(asb_template_os_type(i)));
        jb_int(&jb, L"hddGb", (int)asb_template_hdd_gb(i));
        jb_object_end(&jb);
    }
    jb_array_end(&jb);
    jb_object_end(&jb);
    manager_event(buf);
}

static int CALLBACK disk_folder_browse_callback(HWND hwnd, UINT message, LPARAM lp, LPARAM data)
{
    (void)lp;
    if (message == BFFM_INITIALIZED && data)
        SendMessageW(hwnd, BFFM_SETSELECTIONW, TRUE, data);
    return 0;
}

static void send_full_state(void)
{
    wchar_t buf[131072];
    JsonBuilder jb;
    int i, count;

    jb_init(&jb, buf, ARRAYSIZE(buf));
    jb_object_begin(&jb);
    jb_string(&jb, L"type", L"fullState");
    jb_string(&jb, L"lastIsoPath", asb_get_last_iso_path());

    count = asb_vm_count();
    jb_array_begin(&jb, L"vms");
    for (i = 0; i < count; i++) {
        if (i > 0) jb_append(&jb, L",");
        build_vm_json(&jb, i);
    }
    jb_array_end(&jb);

    /* Host info */
    {
        wchar_t hi[32768];
        JsonBuilder hj;
        jb_init(&hj, hi, ARRAYSIZE(hi));
        jb_object_begin(&hj);
        build_host_info_json(&hj);
        jb_object_end(&hj);
        if (jb.count > 0) jb_append(&jb, L",");
        jb_append(&jb, L"\"hostInfo\":");
        jb_append(&jb, hi);
        jb.count++;
    }

    /* Adapters */
    {
        AdapterList al;
        int def_idx;
        al.count = 0; al.first_eth = -1; al.first_wifi = -1;
        hcn_enum_adapters(adapter_enum_cb, &al);
        def_idx = (al.first_eth >= 0) ? al.first_eth : (al.first_wifi >= 0) ? al.first_wifi : 0;

        jb_array_begin(&jb, L"adapters");
        for (i = 0; i < al.count; i++) {
            if (i > 0) jb_append(&jb, L",");
            jb_append(&jb, L"\"");
            jb_append_escaped(&jb, al.names[i]);
            jb_append(&jb, L"\"");
        }
        jb_array_end(&jb);
        jb_int(&jb, L"defaultAdapter", def_idx);
    }

    /* Templates */
    {
        int tc = asb_template_count();
        jb_array_begin(&jb, L"templates");
        for (i = 0; i < tc; i++) {
            if (i > 0) jb_append(&jb, L",");
            jb_object_begin(&jb);
            wchar_t template_id[ASB_TEMPLATE_ID_TEXT_SIZE];
            asb_template_id_format_w(asb_template_id(i),template_id);
            jb_string(&jb,L"id",template_id);
            jb_string(&jb, L"name", asb_template_name(i));
            jb_string(&jb, L"osType", asb_api_guest_os_type(asb_template_os_type(i)));
            jb_string(&jb, L"osName", asb_api_guest_os_name(asb_template_os_type(i)));
            jb_int(&jb, L"hddGb", (int)asb_template_hdd_gb(i));
            jb_object_end(&jb);
        }
        jb_array_end(&jb);
    }

    jb_object_end(&jb);
    manager_event(buf);
}

/* ---- UI logging ---- */

static void ui_log_post(const wchar_t *msg)
{
    wchar_t json[8192];
    JsonBuilder jb;
    jb_init(&jb, json, 8192);
    jb_object_begin(&jb);
    jb_string(&jb, L"type", L"log");
    jb_string(&jb, L"message", msg);
    jb_object_end(&jb);
    manager_event(json);
}

static void ui_show_alert(const wchar_t *message)
{
    if (GetCurrentThreadId() == g_ui_thread_id) {
        wchar_t buf[32768];
        JsonBuilder jb;
        jb_init(&jb, buf, ARRAYSIZE(buf));
        jb_object_begin(&jb);
        jb_string(&jb, L"type", L"alert");
        jb_string(&jb, L"message", message);
        jb_object_end(&jb);
        manager_event(buf);
    } else if (g_hwnd_main) {
        size_t len = wcslen(message) + 1;
        wchar_t *copy = (wchar_t *)malloc(len * sizeof(wchar_t));
        if (copy) {
            wcscpy_s(copy, len, message);
            if (!PostMessageW(g_hwnd_main, WM_SHOW_ALERT, 0, (LPARAM)copy)) free(copy);
        }
    }
}

/* ---- Display connections ---- */

/* Linux / legacy display path: connects to vmwp.exe's Basic Session named
   pipe (\\.\pipe\<vm-name>.BasicSession) and renders via MsRdpClient10
   ActiveX. Reads the synthetic Hyper-V Video adapter framebuffer — works
   for any guest from BIOS / GRUB onward, no guest cooperation required.
   Used as a side-debug window during install: while cloud-init is still
   bringing up the desktop and our IDD agent isn't up yet, this is the
   only way to see what the VM is actually doing. Coexists with IDD —
   they render from independent sources so both can stay open. */
static void do_connect_rdp(int idx)
{
    VmInstance *v;
    wchar_t pipe[300];
    int tries;
    if (idx < 0 || idx >= asb_vm_count()) return;
    v = asb_vm_instance(asb_vm_get(idx));
    if (!v || !v->running) { ui_log(L"VM \"%s\" is not running.", v ? v->name : L"?"); return; }
    if (g_displays[idx] && vm_display_is_open(g_displays[idx])) {
        ui_log(L"RDP display already open."); return;
    }
    safe_destroy_rdp(idx);

    /* vmwp.exe creates the pipe a couple of seconds after the VM starts;
       poll briefly so the first Connect click doesn't race the worker. */
    swprintf_s(pipe, 300, L"\\\\.\\pipe\\%s.BasicSession", v->name);
    for (tries = 0; tries < 50; tries++) {
        if (WaitNamedPipeW(pipe, 0)) break;
        {
            DWORD err = GetLastError();
            if (err != ERROR_FILE_NOT_FOUND && err != ERROR_SEM_TIMEOUT) break;
        }
        Sleep(100);
    }

    ui_log(L"Opening RDP basic-session display for \"%s\"...", v->name);
    g_display_vm_ids[idx] = v->unique_id;
    g_displays[idx] = vm_display_create(v, g_hInstance, g_hwnd_main);
    if (!g_displays[idx]) ui_log(L"Error: Failed to create RDP display window.");
}

static void do_connect_idd(int idx)
{
    VmInstance *v;
    if (idx < 0 || idx >= asb_vm_count()) return;
    v = asb_vm_instance(asb_vm_get(idx));
    if (!v || !v->running) { ui_log(L"VM \"%s\" is not running.", v ? v->name : L"?"); return; }
    if (g_idd_displays[idx] && vm_display_idd_is_active(g_idd_displays[idx])) {
        vm_display_idd_focus(g_idd_displays[idx]);
        return;
    }
    safe_destroy_idd(idx);
    ui_log(L"Opening IDD display for \"%s\"...", v->name);
    g_display_vm_ids[idx] = v->unique_id;
    g_idd_displays[idx] = vm_display_idd_create(v, g_hInstance, g_hwnd_main);
    if (!g_idd_displays[idx]) ui_log(L"Error: Failed to create IDD display window.");
    asb_events_changed();
}

/* User-initiated Connect: open BOTH the IDD display and the RDP
   basic-session display side-by-side.
     - IDD renders the in-VM agent's captured framebuffer (Windows: VDD,
       Linux: appsandbox-display via vsock :2). Empty until the agent
       comes online.
     - RDP renders the Hyper-V Video adapter framebuffer via vmwp.exe's
       BasicSession named pipe. Works from BIOS / GRUB onward, no guest
       cooperation needed. Crucial for debugging install / first boot —
       you can watch cloud-init, kernel messages, GDM coming up.
   Both windows are independent; either can be closed manually. The
   automatic RDP -> IDD switching handlers (WM_VM_AGENT_ONLINE,
   WM_VM_HYPERV_VIDEO_OFF) keep using the per-display functions so they
   can close one without re-opening the other. */
static void do_connect_vm(int idx)
{
    VmInstance *vm;
    reconcile_displays();
    if (idx < 0 || idx >= asb_vm_count()) return;
    vm = asb_vm_instance(asb_vm_get(idx));
    if (!vm || !vm->running) return;
    asb_vm_set_display_suppressed((AsbVm)vm, FALSE);
    /* Direct ISO->VHDX flow boots straight into the configured rootfs with
       IDD live from the start, so the RDP fallback window is no longer
       needed. do_connect_rdp() + vm_display.c stay on disk as reference
       for the RDP-over-named-pipe pattern but are no longer invoked.
       The g_displays[]/safe_destroy_rdp cleanup paths remain inert
       because nothing populates the slots. */
    do_connect_idd(idx);
}

BOOL ui_display_is_open(UINT64 id)
{
    int i;
    for (i = 0; i < ASB_MAX_VMS; ++i)
        if (g_display_vm_ids[i] == id && g_idd_displays[i])
            return vm_display_idd_is_open(g_idd_displays[i]);
    return FALSE;
}
BOOL ui_display_open(UINT64 id)
{
    VmInstance *vm;
    int i;
    reconcile_displays();
    vm = asb_find_vm_by_id(id);
    if (!vm) return FALSE;
    do_connect_vm(asb_vm_index((AsbVm)vm));
    for (i = 0; i < ASB_MAX_VMS; ++i)
        if (g_display_vm_ids[i] == id && g_idd_displays[i])
            return vm_display_idd_is_active(g_idd_displays[i]);
    return FALSE;
}
BOOL ui_display_is_fullscreen(UINT64 id)
{
    for (int i=0;i<ASB_MAX_VMS;++i)
        if (g_display_vm_ids[i]==id && g_idd_displays[i]) return vm_display_idd_is_fullscreen(g_idd_displays[i]);
    return FALSE;
}
BOOL ui_display_set_fullscreen(UINT64 id,BOOL enabled)
{
    return ui_display_set_fullscreen_cancellable(id,enabled,NULL);
}
BOOL ui_display_set_fullscreen_cancellable(UINT64 id,BOOL enabled,HANDLE cancel)
{
    for (int i=0;i<ASB_MAX_VMS;++i)
        if (g_display_vm_ids[i]==id && g_idd_displays[i])
            return vm_display_idd_set_fullscreen_cancellable(g_idd_displays[i],enabled,cancel);
    return FALSE;
}
void ui_display_close(UINT64 id)
{
    int i;
    asb_vm_set_display_suppressed((AsbVm)asb_find_vm_by_id(id), TRUE);
    for (i = 0; i < ASB_MAX_VMS; ++i) {
        if (g_display_vm_ids[i] != id) continue;
        safe_destroy_rdp(i);
        safe_destroy_idd(i);
        g_display_vm_ids[i] = 0;
    }
    asb_events_changed();
}

/* ---- System tray ---- */

static void tray_sync_theme_timer(void)
{
    /* Recheck while monochrome is active even if Explorer's theme broadcast misses this elevated app. */
    if (app_logo_preference() == APP_LOGO_MONOCHROME)
        SetTimer(g_nid.hWnd, TIMER_TRAY_THEME, 1000, NULL);
    else
        KillTimer(g_nid.hWnd, TIMER_TRAY_THEME);
}

static void tray_update_logo(DWORD operation)
{
    HWND taskbar = FindWindowW(L"Shell_TrayWnd", NULL);
    UINT dpi = GetDpiForWindow(taskbar ? taskbar : g_nid.hWnd);
    UINT resource = app_logo_tray_resource();
    NOTIFYICONDATAW update = g_nid;
    if (operation == NIM_MODIFY && resource == g_tray_logo_resource && dpi == g_tray_dpi)
        return;
    /* The pinned taskbar button shows the same logo (incl. the theme-matched monochrome). */
    if (resource != g_tray_logo_resource) app_logo_sync_taskbar();

    if (operation == NIM_MODIFY) update.uFlags = NIF_ICON;
    update.hIcon = app_logo_load_icon(g_hInstance, resource,
        GetSystemMetricsForDpi(SM_CXSMICON, dpi), GetSystemMetricsForDpi(SM_CYSMICON, dpi));
    if (!update.hIcon) return;

    if (Shell_NotifyIconW(operation, &update)) {
        g_tray_logo_resource = resource;
        g_tray_dpi = dpi;
        if (operation == NIM_ADD) {
            update.uVersion = NOTIFYICON_VERSION_4;
            g_tray_version4 = Shell_NotifyIconW(NIM_SETVERSION, &update);
        }
    }
    DestroyIcon(update.hIcon);
}

static void tray_add(HWND hwnd)
{
    ZeroMemory(&g_nid, sizeof(g_nid));
    g_nid.cbSize = sizeof(g_nid);
    g_nid.hWnd = hwnd;
    g_nid.uID = 1;
    g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP | NIF_SHOWTIP;
    g_nid.uCallbackMessage = WM_TRAYICON;
    wcscpy_s(g_nid.szTip, 128, L"App Sandbox");
    g_tray_logo_resource = 0;
    g_tray_version4 = FALSE;
    tray_update_logo(NIM_ADD);
    tray_sync_theme_timer();
    /* eh6.8: recreate the icon when Explorer restarts (an elevated window must allow the message). */
    if (!g_taskbar_created) g_taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");
    if (g_taskbar_created) ChangeWindowMessageFilterEx(hwnd, g_taskbar_created, MSGFLT_ALLOW, NULL);
}

static void tray_remove(void) { Shell_NotifyIconW(NIM_DELETE, &g_nid); }

#ifndef DWMWA_BORDER_COLOR
#define DWMWA_BORDER_COLOR 34
#endif

/* ---- Themed tray menu ----
 *
 * HMENU is retained for layout + input handling, but every item is MF_OWNERDRAW
 * so we can paint it in the same palette as the WebView2 front end
 * (see web/style.css). A WH_CALLWNDPROC hook paints the outer frame dark
 * via DWMWA_BORDER_COLOR (no-op on Win10 / pre-22H2). */

#define TRAY_BG_COLOR       RGB(0x1e, 0x1e, 0x1e)  /* --bg */
#define TRAY_SEL_COLOR      RGB(0x2a, 0x5a, 0x8a)  /* primary btn bg */
#define TRAY_TEXT_COLOR     RGB(0xe6, 0xe6, 0xe6)  /* --text */
#define TRAY_TEXT_DIM_COLOR RGB(0x88, 0x88, 0x88)  /* --text-dim */
#define TRAY_SEP_COLOR      RGB(0x3e, 0x3e, 0x3e)  /* --ctrl-border */

typedef struct {
    wchar_t label[256];
    BOOL    is_separator;
    BOOL    is_header;    /* dim label used as a section heading */
    BOOL    is_indented;  /* indent under a header */
} TrayDrawItem;

static TrayDrawItem g_tray_items[64];
static int          g_tray_item_count;
static HBRUSH       g_tray_bg_brush;

static HFONT tray_get_font(void)
{
    static HFONT font = NULL;
    if (!font) {
        NONCLIENTMETRICSW ncm;
        ZeroMemory(&ncm, sizeof(ncm));
        ncm.cbSize = sizeof(ncm);
        if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0))
            font = CreateFontIndirectW(&ncm.lfMenuFont);
        if (!font) font = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
    }
    return font;
}

static void tray_append(HMENU menu, UINT id, const wchar_t *label,
                        BOOL is_separator, BOOL is_header, BOOL is_indented)
{
    TrayDrawItem *it;
    UINT flags;
    if (g_tray_item_count >= 64) return;

    it = &g_tray_items[g_tray_item_count];
    ZeroMemory(it, sizeof(*it));
    if (label) wcscpy_s(it->label, 256, label);
    it->is_separator = is_separator;
    it->is_header    = is_header;
    it->is_indented  = is_indented;

    flags = MF_OWNERDRAW | (is_separator ? MF_SEPARATOR : 0);
    AppendMenuW(menu, flags, id, (LPCWSTR)(UINT_PTR)g_tray_item_count);
    g_tray_item_count++;
}

static void tray_handle_measure(MEASUREITEMSTRUCT *mis)
{
    TrayDrawItem *it;
    HDC hdc;
    HFONT old;
    SIZE sz;

    if (!mis || mis->CtlType != ODT_MENU) return;
    if ((int)mis->itemData >= g_tray_item_count) return;

    it = &g_tray_items[mis->itemData];
    if (it->is_separator) {
        mis->itemHeight = 7;
        mis->itemWidth  = 0;
        return;
    }

    hdc = GetDC(NULL);
    old = (HFONT)SelectObject(hdc, tray_get_font());
    GetTextExtentPoint32W(hdc, it->label, (int)wcslen(it->label), &sz);
    SelectObject(hdc, old);
    ReleaseDC(NULL, hdc);

    mis->itemHeight = sz.cy + (it->is_header ? 6 : 10);
    mis->itemWidth  = sz.cx + (it->is_indented ? 40 : 28);
}

static void tray_handle_draw(DRAWITEMSTRUCT *dis)
{
    TrayDrawItem *it;
    RECT rc;
    BOOL selected, grayed;
    COLORREF bg, fg;
    HBRUSH bg_brush;
    HFONT old_font;
    int indent;

    if (!dis || dis->CtlType != ODT_MENU) return;
    if ((int)dis->itemData >= g_tray_item_count) return;

    it = &g_tray_items[dis->itemData];
    rc = dis->rcItem;

    if (it->is_separator) {
        HPEN pen, old_pen;
        int y;
        bg_brush = CreateSolidBrush(TRAY_BG_COLOR);
        FillRect(dis->hDC, &rc, bg_brush);
        DeleteObject(bg_brush);
        pen = CreatePen(PS_SOLID, 1, TRAY_SEP_COLOR);
        old_pen = (HPEN)SelectObject(dis->hDC, pen);
        y = (rc.top + rc.bottom) / 2;
        MoveToEx(dis->hDC, rc.left + 14, y, NULL);
        LineTo(dis->hDC, rc.right - 14, y);
        SelectObject(dis->hDC, old_pen);
        DeleteObject(pen);
        return;
    }

    selected = (dis->itemState & ODS_SELECTED) && !(dis->itemState & ODS_GRAYED);
    grayed   = (dis->itemState & ODS_GRAYED) != 0;

    bg = selected ? TRAY_SEL_COLOR : TRAY_BG_COLOR;
    fg = (grayed || it->is_header) ? TRAY_TEXT_DIM_COLOR : TRAY_TEXT_COLOR;

    bg_brush = CreateSolidBrush(bg);
    FillRect(dis->hDC, &rc, bg_brush);
    DeleteObject(bg_brush);

    SetBkMode(dis->hDC, TRANSPARENT);
    SetTextColor(dis->hDC, fg);
    old_font = (HFONT)SelectObject(dis->hDC, tray_get_font());

    indent = it->is_indented ? 28 : 14;
    rc.left += indent;
    rc.right -= 14;
    DrawTextW(dis->hDC, it->label, -1, &rc,
              DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_NOPREFIX);

    SelectObject(dis->hDC, old_font);
}

/* WH_CALLWNDPROC hook: catches messages sent to the popup menu window
   (class "#32768") as TrackPopupMenu brings it up, and paints its border
   the same color as the menu background so it visually disappears. */
static LRESULT CALLBACK tray_menu_hook_proc(int code, WPARAM wp, LPARAM lp)
{
    if (code == HC_ACTION) {
        CWPSTRUCT *cwp = (CWPSTRUCT *)lp;
        wchar_t cls[16];
        if (GetClassNameW(cwp->hwnd, cls, 16) > 0 && wcscmp(cls, L"#32768") == 0) {
            COLORREF border = TRAY_BG_COLOR;
            DwmSetWindowAttribute(cwp->hwnd, DWMWA_BORDER_COLOR,
                                  &border, sizeof(border));
        }
    }
    return CallNextHookEx(NULL, code, wp, lp);
}

static void tray_show_menu(HWND hwnd)
{
    HMENU menu = CreatePopupMenu();
    POINT pt;
    int i, cmd, count = asb_vm_count();
    UINT64 vm_ids[ASB_MAX_VMS] = {0};
    HHOOK hook;
    MENUINFO mi;

    if (!g_tray_bg_brush) g_tray_bg_brush = CreateSolidBrush(TRAY_BG_COLOR);
    ZeroMemory(&mi, sizeof(mi));
    mi.cbSize  = sizeof(mi);
    mi.fMask   = MIM_BACKGROUND;
    mi.hbrBack = g_tray_bg_brush;
    SetMenuInfo(menu, &mi);

    g_tray_item_count = 0;

    tray_append(menu, TRAY_CMD_SHOW, L"Show App Sandbox", FALSE, FALSE, FALSE);
    tray_append(menu, TRAY_CMD_SETTINGS, L"Settings", FALSE, FALSE, FALSE);
    tray_append(menu, 0,             NULL,                TRUE,  FALSE, FALSE);

    for (i = 0; i < count; i++) {
        VmInstance *v = asb_vm_instance(asb_vm_get(i));
        if (!v || !v->running) continue;
        vm_ids[i] = v->unique_id;
        tray_append(menu, 0, v->name, FALSE, TRUE, FALSE);
        tray_append(menu, TRAY_CMD_CONNECT_BASE + i,  L"\U0001F4FA  Connect",    FALSE, FALSE, TRUE);
        tray_append(menu, TRAY_CMD_SHUTDOWN_BASE + i, L"\u23FB  Shutdown",       FALSE, FALSE, TRUE);
        tray_append(menu, TRAY_CMD_STOP_BASE + i,     L"\u2715  Force Stop",     FALSE, FALSE, TRUE);
        tray_append(menu, 0, NULL, TRUE, FALSE, FALSE);
    }

    tray_append(menu, TRAY_CMD_EXIT, L"Exit", FALSE, FALSE, FALSE);

    if (g_tray_version4) {
        NOTIFYICONIDENTIFIER id = { sizeof(id), hwnd, g_nid.uID, {0} };
        RECT anchor;
        if (SUCCEEDED(Shell_NotifyIconGetRect(&id, &anchor))) {
            pt.x = (anchor.left + anchor.right) / 2;
            pt.y = anchor.top;
        } else {
            GetCursorPos(&pt);
        }
    } else {
        GetCursorPos(&pt);
    }
    SetForegroundWindow(hwnd);

    hook = SetWindowsHookExW(WH_CALLWNDPROC, tray_menu_hook_proc,
                             NULL, GetCurrentThreadId());
    cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY, pt.x, pt.y, 0, hwnd, NULL);
    if (hook) UnhookWindowsHookEx(hook);
    DestroyMenu(menu);

    if (cmd == TRAY_CMD_SHOW) {
        ShowWindow(hwnd, SW_RESTORE);
        SetForegroundWindow(hwnd);
    } else if (cmd == TRAY_CMD_SETTINGS) {
        ShowWindow(hwnd, SW_RESTORE);
        SetForegroundWindow(hwnd);
        asb_manager_settings(g_manager);
    } else if (cmd == TRAY_CMD_EXIT) {
        DestroyWindow(hwnd);
    } else if (cmd >= TRAY_CMD_STOP_BASE) {
        int slot = cmd - TRAY_CMD_STOP_BASE;
        VmInstance *vm = slot < ASB_MAX_VMS ? asb_find_vm_by_id(vm_ids[slot]) : NULL;
        int vi = vm ? asb_vm_index((AsbVm)vm) : -1;
        if (vi < 0) return;
        reconcile_displays();
        safe_destroy_rdp(vi);
        safe_destroy_idd(vi);
        asb_vm_stop((AsbVm)vm);
        send_vm_list();
    } else if (cmd >= TRAY_CMD_SHUTDOWN_BASE) {
        int slot = cmd - TRAY_CMD_SHUTDOWN_BASE;
        VmInstance *vm = slot < ASB_MAX_VMS ? asb_find_vm_by_id(vm_ids[slot]) : NULL;
        if (!vm) return;
        asb_vm_shutdown((AsbVm)vm);
        send_vm_list();
    } else if (cmd >= TRAY_CMD_CONNECT_BASE) {
        int slot = cmd - TRAY_CMD_CONNECT_BASE;
        VmInstance *vm = slot < ASB_MAX_VMS ? asb_find_vm_by_id(vm_ids[slot]) : NULL;
        if (vm) do_connect_vm(asb_vm_index((AsbVm)vm));
    }
}

/* ---- Prerequisite feature enable (background thread) ---- */

#define WM_PREREQ_PROGRESS (WM_APP + 18)

static void prereq_progress_cb(float pct, void *user_data)
{
    (void)user_data;
    /* Send integer percentage via PostMessage (truncate to int) */
    PostMessageW(g_hwnd_main, WM_PREREQ_PROGRESS, (WPARAM)(int)(pct + 0.5f), 0);
}

static DWORD WINAPI enable_feature_thread(LPVOID param)
{
    BOOL reboot_required = FALSE;
    BOOL ok;
    (void)param;

    ok = prereq_enable_feature(L"VirtualMachinePlatform", &reboot_required,
                                prereq_progress_cb, NULL);

    /* Pack result: WPARAM = success, LPARAM = reboot_required */
    PostMessageW(g_hwnd_main, WM_PREREQ_DONE, (WPARAM)ok, (LPARAM)reboot_required);
    return 0;
}

/* ---- In-process manager commands ---- */

static BOOL json_vm_index(const wchar_t *json, int *idx)
{
    wchar_t id[ASB_TEMPLATE_ID_TEXT_SIZE];
    BOOL template_resource=json_has_key(json,L"templateId");
    if (template_resource && json_has_key(json,L"vmId")) return FALSE;
    if (!json_get_string(json,template_resource?L"templateId":L"vmId",id,ARRAYSIZE(id))) return FALSE;
    VmInstance *instance=asb_find_vm_by_id(template_resource?asb_template_id_parse_w(id):asb_vm_id_parse_w(id));
    if (!instance || !!instance->is_template!=!!template_resource) return FALSE;
    *idx = asb_vm_index((AsbVm)instance);
    return *idx >= 0;
}

static void send_display_capabilities(void)
{
    AsbDisplayCapabilities caps;
    wchar_t *json = NULL;
    asb_get_host_display_capabilities(&caps);
    HRESULT hr = display_capabilities_json(&caps, &json);
    asb_free_host_display_capabilities(&caps);
    if (SUCCEEDED(hr)) {
        manager_event(json);
        free(json);
    } else {
        wchar_t failure[192];
        swprintf_s(failure, ARRAYSIZE(failure),
            L"{\"type\":\"displayCapabilities\",\"ok\":false,\"errorCode\":%ld,\"monitors\":[],\"presets\":[]}", hr);
        manager_event(failure);
    }
}

static void handle_manager_command(const wchar_t *json)
{
    wchar_t action[64] = { 0 };

    if (!json_get_string(json, L"action", action, 64))
        return;

    if (wcscmp(action, L"uiReady") == 0) {
        if (!prereq_check_all()) {
            manager_event(L"{\"type\":\"prereqRequired\"}");
            return;
        }
        g_prereq_ok = TRUE;
        asb_init();
        if (!asb_api_start(g_hInstance, g_hwnd_main))
            ui_show_alert(L"The local API could not start. See headless.log for details.");
        send_full_state();
    } else if (wcscmp(action, L"hideToTray") == 0) {
        BOOL remember = FALSE;
        if (json_get_bool(json, L"remember", &remember) && remember) {
            asb_set_suppress_tray_warn(TRUE);
            asb_save();
        }
        ShowWindow(g_hwnd_main, SW_HIDE);
    } else if (wcscmp(action, L"setLogo") == 0) {
        int logo;
        if (json_get_int(json, L"logo", &logo) &&
            app_logo_set_preference((AppLogo)logo) == ERROR_SUCCESS) {
            tray_update_logo(NIM_MODIFY);
            tray_sync_theme_timer();
            rw_sync_logo();
        } else ui_show_alert(L"The logo preference could not be saved.");
        asb_manager_logo(g_manager, app_logo_preference());
    } else if (wcscmp(action, L"getDisplaySettings") == 0) {
        send_vm_list();
    } else if (wcscmp(action, L"getDisplayCapabilities") == 0) {
        send_display_capabilities();
    } else if (wcscmp(action, L"createVm") == 0) {
        if (!g_prereq_ok) {
            manager_event(g_prereq_reboot_pending
                ? L"{\"type\":\"prereqReboot\"}"
                : L"{\"type\":\"prereqRequired\"}");
            return;
        }
        AsbVmConfig cfg;
        wchar_t name_buf[256] = {0}, os_buf[32] = {0}, img_buf[MAX_PATH] = {0};
        wchar_t tpl_buf[256] = {0}, user_buf[128] = {0}, pass_buf[256] = {0};
        wchar_t adapter_buf[256] = {0}, disk_buf[MAX_PATH + 1] = {0};
        wchar_t gpu_id[512] = {0};
        int val;
        BOOL is_tpl = FALSE;

        json_get_string(json, L"name", name_buf, 256);
        json_get_string(json, L"osType", os_buf, 32);
        const AsbApiGuestOs *guest=asb_api_guest_os(os_buf);
        if (guest) wcscpy_s(os_buf,ARRAYSIZE(os_buf),guest->backend);
        json_get_string(json, L"imagePath", img_buf, MAX_PATH);
        json_get_string(json, L"templateName", tpl_buf, 256);
        if (!json_get_string(json, L"adminUser", user_buf, ARRAYSIZE(user_buf))) {
            const wchar_t *error = !json_has_key(json, L"adminUser")
                ? L"Username is required."
                : user_buf[0]
                    ? (_wcsicmp(os_buf, L"Linux") == 0 && !tpl_buf[0]
                        ? L"Username cannot exceed 32 characters (Linux limit)."
                        : L"Username cannot exceed 20 characters.")
                    : L"adminUser must be a valid JSON string without NUL characters.";
            ui_show_alert(error);
            return;
        }
        if (!json_get_string(json, L"adminPass", pass_buf, ARRAYSIZE(pass_buf))) {
            const wchar_t *error = !json_has_key(json, L"adminPass")
                ? L"Password is required."
                : pass_buf[0]
                    ? (_wcsicmp(os_buf, L"Linux") == 0 && !tpl_buf[0]
                        ? L"Password is too long (max 255 bytes)."
                        : L"Password is too long (max 127 characters for Windows).")
                    : L"adminPass must be a valid JSON string without NUL characters.";
            SecureZeroMemory(pass_buf, sizeof(pass_buf));
            ui_show_alert(error);
            return;
        }
        json_get_string(json, L"netAdapter", adapter_buf, 256);
        if (!json_get_string(json, L"gpuId", gpu_id, ARRAYSIZE(gpu_id)) &&
            json_has_key(json, L"gpuId")) {
            SecureZeroMemory(pass_buf, sizeof(pass_buf));
            ui_show_alert(L"GPU selection is invalid or too long.");
            return;
        }
        if (!json_get_string(json, L"diskDirectory", disk_buf, MAX_PATH + 1) &&
            json_has_key(json, L"diskDirectory")) {
            SecureZeroMemory(pass_buf, sizeof(pass_buf));
            ui_show_alert(L"Disk folder is invalid or too long.");
            return;
        }
        json_get_bool(json, L"isTemplate", &is_tpl);

        ZeroMemory(&cfg, sizeof(cfg));
        cfg.name = name_buf;
        cfg.os_type = os_buf;
        cfg.image_path = img_buf;
        cfg.template_name = tpl_buf;
        if (json_has_key(json,L"templateId")) {
            wchar_t template_id[ASB_TEMPLATE_ID_TEXT_SIZE]={0};
            if (!json_get_string(json,L"templateId",template_id,ARRAYSIZE(template_id)) ||
                !(cfg.template_id=asb_template_id_parse_w(template_id)) || tpl_buf[0]) {
                SecureZeroMemory(pass_buf,sizeof(pass_buf));ui_show_alert(L"Specify a template name or template ID.");return;
            }
            cfg.template_name=NULL;
        }
        cfg.username = user_buf;
        cfg.password = pass_buf;
        cfg.net_adapter = adapter_buf;
        cfg.is_template = is_tpl;
        cfg.disk_directory = disk_buf;
        cfg.gpu_id = gpu_id;

        if (json_get_int(json, L"hddGb", &val)) cfg.hdd_gb = (DWORD)val;
        if (json_get_int(json, L"ramMb", &val)) cfg.ram_mb = (DWORD)val;
        if (json_get_int(json, L"cpuCores", &val)) cfg.cpu_cores = (DWORD)val;
        if (json_get_int(json, L"gpuMode", &val)) cfg.gpu_mode = val;
        if (json_get_int(json, L"networkMode", &val)) cfg.network_mode = val;
        json_get_bool(json, L"testMode", &cfg.test_mode);
        json_get_bool(json, L"sshEnabled", &cfg.ssh_enabled);
        json_get_bool(json, L"sshDeployKey", &cfg.ssh_deploy_key);

        {
            const wchar_t *error = asb_validate_gpu_selection(cfg.gpu_mode, cfg.gpu_id);
            if (error) {
                SecureZeroMemory(pass_buf, sizeof(pass_buf));
                ui_show_alert(error);
                return;
            }
        }
        HRESULT create_result = asb_vm_create(&cfg);
        SecureZeroMemory(pass_buf, sizeof(pass_buf));
        send_vm_list();
        if (SUCCEEDED(create_result)) manager_event(L"{\"type\":\"createFinished\"}");
        else {
            ui_log(L"Sandbox creation failed (0x%08X).", create_result);
            ui_show_alert(L"Sandbox creation failed. See Activity for details.");
        }
    } else if (wcscmp(action, L"startVm") == 0) {
        if (!g_prereq_ok) {
            manager_event(g_prereq_reboot_pending
                ? L"{\"type\":\"prereqReboot\"}"
                : L"{\"type\":\"prereqRequired\"}");
            return;
        }
        int idx, si = -1, bi = -1;
        wchar_t bname[128] = {0};
        if (json_vm_index(json, &idx)) {
            json_get_int(json, L"snapIndex", &si);
            json_get_int(json, L"branchIndex", &bi);
            json_get_string(json, L"branchName", bname, 128);
            asb_vm_start(asb_vm_get(idx), si, bi, bname);
            send_vm_list();
        }
    } else if (wcscmp(action, L"shutdownVm") == 0) {
        int idx;
        if (json_vm_index(json, &idx)) {
            safe_destroy_rdp(idx);
            safe_destroy_idd(idx);
            asb_vm_shutdown(asb_vm_get(idx));
            send_vm_list();
        }
    } else if (wcscmp(action, L"stopVm") == 0) {
        int idx;
        if (json_vm_index(json, &idx)) {
            safe_destroy_rdp(idx);
            safe_destroy_idd(idx);
            asb_vm_stop(asb_vm_get(idx));
            send_vm_list();
        }
    } else if (wcscmp(action, L"connectIddVm") == 0) {
        int idx; if (json_vm_index(json, &idx)) do_connect_vm(idx);
    } else if (wcscmp(action, L"sshConnect") == 0) {
        int idx;
        if (json_vm_index(json, &idx) && idx >= 0 && idx < asb_vm_count()) {
            VmInstance *inst = asb_vm_instance(asb_vm_get(idx));
            if (inst && inst->ssh_enabled && inst->ssh_port) {
                wchar_t cmd[1024], keyopt[700] = L"";
                STARTUPINFOW si_;
                PROCESS_INFORMATION pi_;
                ZeroMemory(&si_, sizeof(si_));
                si_.cb = sizeof(si_);
                ZeroMemory(&pi_, sizeof(pi_));
                /* If this VM had the AppSandbox key deployed, use it (-i) so the
                   terminal logs in with key auth instead of a password prompt.
                   IdentitiesOnly avoids offering the user's other keys, and -- since
                   these are ephemeral loopback VMs -- StrictHostKeyChecking=no +
                   a throwaway known_hosts skips the host-key fingerprint prompt and
                   keeps it out of the user's real known_hosts. Password logins (no
                   key) keep the normal fingerprint prompt. */
                if (inst->ssh_deploy_key) {
                    wchar_t base[MAX_PATH], tmp[MAX_PATH];
                    if (!GetEnvironmentVariableW(L"ProgramData", base, MAX_PATH))
                        wcscpy_s(base, MAX_PATH, L"C:\\ProgramData");
                    if (!GetTempPathW(MAX_PATH, tmp))
                        wcscpy_s(tmp, MAX_PATH, L"C:\\Windows\\Temp\\");
                    _snwprintf_s(keyopt, 700, _TRUNCATE,
                        L"-i \"%s\\AppSandbox\\ssh\\id_appsandbox\" -o IdentitiesOnly=yes "
                        L"-o StrictHostKeyChecking=no -o \"UserKnownHostsFile=%sappsandbox_known_hosts\" ",
                        base, tmp);
                }
                if (inst->admin_user[0])
                    _snwprintf_s(cmd, 1024, _TRUNCATE,
                        L"cmd.exe /v:off /k ssh %s-p %lu -l \"%s\" localhost",
                        keyopt, inst->ssh_port, inst->admin_user);
                else
                    _snwprintf_s(cmd, 1024, _TRUNCATE,
                        L"cmd.exe /k ssh %s-p %lu localhost",
                        keyopt, inst->ssh_port);
                ui_log(L"SSH: %s", cmd);
                if (CreateProcessW(NULL, cmd, NULL, NULL, FALSE,
                                    CREATE_NEW_CONSOLE, NULL, NULL, &si_, &pi_)) {
                    CloseHandle(pi_.hProcess);
                    CloseHandle(pi_.hThread);
                }
            }
        }
    } else if (wcscmp(action, L"deleteVm") == 0) {
        int idx;
        if (json_vm_index(json, &idx) && idx >= 0 && idx < asb_vm_count()) {
            HRESULT hr;
            AsbVm vm = asb_vm_get(idx);
            VmInstance *instance = asb_vm_instance(vm);
            if (instance && instance->is_template) { ui_show_alert(L"Use template deletion for templates.");return; }
            ui_log(L"Deleting VM \"%s\"...", asb_vm_name(vm));
            if (instance) ui_display_close(instance->unique_id);
            hr = asb_vm_delete(vm);
            if (FAILED(hr)) {
                ui_log(L"VM deletion failed (0x%08X). Check that its disk storage is available and writable.", hr);
                ui_show_alert(L"VM deletion failed. Check that its disk storage is available and writable.");
                send_vm_list();
                return;
            }
            reconcile_displays();
            send_vm_list();
            ui_log(L"VM deleted.");
        }
    } else if (wcscmp(action, L"deleteTemplate") == 0) {
        wchar_t tpl_name[256] = { 0 };
        wchar_t template_id_text[ASB_TEMPLATE_ID_TEXT_SIZE]={0};
        if (json_has_key(json,L"templateId")) {
            AsbTemplateId template_id=0;
            if (!json_get_string(json,L"templateId",template_id_text,ARRAYSIZE(template_id_text)) ||
                !(template_id=asb_template_id_parse_w(template_id_text)) || FAILED(asb_template_delete_by_id(template_id)))
                ui_show_alert(L"Template could not be deleted.");
            reconcile_displays();send_vm_list();send_templates();return;
        }
        json_get_string(json, L"name", tpl_name, 256);
        if (tpl_name[0] != L'\0') {
            HRESULT hr = asb_template_delete(tpl_name);
            if (hr == HRESULT_FROM_WIN32(ERROR_BUSY)) {
                ui_show_alert(L"This template is still required by an existing VM or an active disk copy.");
            } else if (FAILED(hr)) {
                ui_log(L"Template deletion failed (0x%08X). Check that its disk storage is available and writable.", hr);
                ui_show_alert(L"Template deletion failed. Check that its disk storage is available and writable.");
            }
            send_templates();
        }
    } else if (wcscmp(action, L"setDisplayResolution") == 0) {
        int idx;
        AsbDisplayResolution value, expected;
        HRESULT hr = E_INVALIDARG;
        if (json_vm_index(json, &idx) &&
            SUCCEEDED(parse_display_resolution_command(json, &value, &expected)))
            hr = asb_vm_set_display_resolution_if_unchanged(asb_vm_get(idx), &value, &expected);
        if (hr == HRESULT_FROM_WIN32(ERROR_REVISION_MISMATCH))
            ui_show_alert(L"Display settings changed in another interface. Reopen the editor to review the latest values.");
        else if (FAILED(hr))
            ui_show_alert(L"Display settings could not be saved. Use whole-number dimensions from 640x480 through 7680x4320 while the VM is stopped.");
        send_vm_list();
    } else if (wcscmp(action, L"editVm") == 0) {
        int idx;
        wchar_t field[64], value[256];
        if (json_vm_index(json, &idx) && idx >= 0 && idx < asb_vm_count() &&
            json_get_string(json, L"field", field, 64) &&
            json_get_string(json, L"value", value, 256)) {
            AsbVm vm = asb_vm_get(idx);
            if (wcscmp(field, L"showDesktopInfo") == 0) {
                BOOL enabled = wcscmp(value, L"true") == 0;
                if ((!enabled && wcscmp(value, L"false") != 0) ||
                    FAILED(asb_vm_set_show_desktop_info(vm, enabled)))
                    ui_show_alert(L"The desktop information setting could not be saved.");
            } else if (asb_vm_is_running(vm) || asb_vm_is_building(vm)) {
                ui_show_alert(L"VM settings can only be changed when the VM is stopped and its disk build has finished.");
            } else {
                HRESULT hr = E_INVALIDARG;
                const wchar_t *error = NULL;
                if (wcscmp(field, L"name") == 0) hr = asb_vm_set_name(vm, value);
                else if (wcscmp(field, L"ramMb") == 0) hr = asb_vm_set_ram(vm, (DWORD)_wtoi(value));
                else if (wcscmp(field, L"cpuCores") == 0) hr = asb_vm_set_cpu(vm, (DWORD)_wtoi(value));
                else if (wcscmp(field, L"gpuMode") == 0) {
                    wchar_t gpu_id[512] = {0};
                    int mode = _wtoi(value);
                    if (!json_get_string(json, L"gpuId", gpu_id, ARRAYSIZE(gpu_id)) &&
                        json_has_key(json, L"gpuId"))
                        error = L"GPU selection is invalid or too long.";
                    else
                        error = asb_validate_gpu_selection(mode, gpu_id);
                    if (!error) hr = asb_vm_set_gpu_selection(vm, mode, gpu_id);
                }
                else if (wcscmp(field, L"networkMode") == 0) hr = asb_vm_set_network(vm, _wtoi(value));
                else if (wcscmp(field, L"taskbarBadge") == 0 || wcscmp(field, L"taskbarBadgeGrayscale") == 0) {
                    VmInstance *inst = asb_vm_instance(vm);
                    BOOL on = wcscmp(value, L"true") == 0;
                    if (inst && (on || wcscmp(value, L"false") == 0))
                        hr = wcscmp(field, L"taskbarBadge") == 0
                            ? asb_vm_set_taskbar_badge(vm, on, inst->taskbar_badge_gray)
                            : asb_vm_set_taskbar_badge(vm, !inst->taskbar_badge_off, on);
                }
                else if (wcscmp(field, L"roundRemoteWindowCorners") == 0) {
                    BOOL on = wcscmp(value, L"true") == 0;
                    if (on || wcscmp(value, L"false") == 0)
                        hr = asb_vm_set_remote_windows_round_corners(vm, on);
                }
                if (FAILED(hr)) ui_show_alert(error ? error : L"VM configuration could not be updated.");
                else asb_save();
            }
        } else {
            ui_show_alert(L"VM configuration could not be updated.");
        }
        send_vm_list();
    } else if (wcscmp(action, L"selectVm") == 0) {
    } else if (wcscmp(action, L"getDiskSpace") == 0) {
        wchar_t *copy = _wcsdup(json);
        HANDLE thread = copy ? CreateThread(NULL, 0, disk_space_thread, copy, 0, NULL) : NULL;
        if (thread) CloseHandle(thread);
        else {
            free(copy);
            send_disk_space(json, FALSE);
        }
    } else if (wcscmp(action, L"browseDiskDirectory") == 0) {
        BROWSEINFOW browse;
        PIDLIST_ABSOLUTE selection;
        wchar_t initial[MAX_PATH] = {0}, path[MAX_PATH] = {0};
        json_get_string(json, L"path", initial, MAX_PATH);
        if (!initial[0]) asb_default_disk_directory(initial, MAX_PATH);
        ZeroMemory(&browse, sizeof(browse));
        browse.hwndOwner = g_hwnd_main;
        browse.lpszTitle = L"Choose a folder for VM disks";
        browse.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE | BIF_EDITBOX;
        browse.lpfn = disk_folder_browse_callback;
        browse.lParam = (LPARAM)initial;
        selection = SHBrowseForFolderW(&browse);
        if (selection) {
            if (SHGetPathFromIDListW(selection, path)) {
                wchar_t json_buf[2048];
                JsonBuilder jb;
                jb_init(&jb, json_buf, 2048);
                jb_object_begin(&jb);
                jb_string(&jb, L"type", L"diskDirectoryBrowseResult");
                jb_string(&jb, L"path", path);
                jb_object_end(&jb);
                manager_event(json_buf);
            }
            CoTaskMemFree(selection);
        }
    } else if (wcscmp(action, L"browseImage") == 0) {
        OPENFILENAMEW ofn;
        wchar_t file[MAX_PATH] = { 0 };
        ZeroMemory(&ofn, sizeof(ofn));
        ofn.lStructSize = sizeof(ofn);
        ofn.hwndOwner = g_hwnd_main;
        ofn.lpstrFilter = L"ISO Files (*.iso)\0*.iso\0All Files\0*.*\0";
        ofn.lpstrFile = file;
        ofn.nMaxFile = MAX_PATH;
        ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
        if (GetOpenFileNameW(&ofn)) {
            wchar_t json_buf[2048];
            JsonBuilder jb;
            asb_set_last_iso_path(file);
            jb_init(&jb, json_buf, 2048);
            jb_object_begin(&jb);
            jb_string(&jb, L"type", L"browseResult");
            jb_string(&jb, L"path", file);
            jb_object_end(&jb);
            manager_event(json_buf);
        }
    } else if (wcscmp(action, L"getSnapshots") == 0) {
        int idx;
        if (!json_vm_index(json, &idx)) return;
        AsbVm vm = asb_vm_get(idx);
        SnapshotTree *tree = asb_vm_snap_tree(vm);
        /* One VM can contain up to 584 named branch and snapshot entries. */
        size_t capacity = (MAX_SNAPSHOTS + 1) * (MAX_BRANCHES + 1) * 1024;
        wchar_t *buffer = tree ? malloc(capacity * sizeof(*buffer)) : NULL;
        if (!buffer) {
            ui_show_alert(L"Snapshot information could not be loaded.");
            return;
        }
        JsonBuilder jb;
        jb_init(&jb, buffer, capacity);
        jb_object_begin(&jb);
        jb_string(&jb, L"type", L"snapshots");
        write_snapshot_tree(&jb, asb_vm_instance(vm), tree);
        jb_object_end(&jb);
        manager_event(buffer);
        free(buffer);
    } else if (wcscmp(action, L"snapTake") == 0) {
        int vi;
        wchar_t sname[128] = {0};
        if (json_vm_index(json, &vi)) {
            json_get_string(json, L"name", sname, 128);
            if (FAILED(asb_snap_take(asb_vm_get(vi), sname)))
                ui_show_alert(L"The snapshot could not be created.");
            send_vm_list();
        }
    } else if (wcscmp(action, L"snapDelete") == 0) {
        int vi, si;
        if (json_vm_index(json, &vi) && json_get_int(json, L"snapIndex", &si)) {
            if (FAILED(asb_snap_delete(asb_vm_get(vi), si)))
                ui_show_alert(L"The snapshot could not be deleted.");
            send_vm_list();
        }
    } else if (wcscmp(action, L"snapDeleteBranch") == 0) {
        int vi, si, bi;
        if (json_vm_index(json, &vi) && json_get_int(json, L"snapIndex", &si) &&
            json_get_int(json, L"branchIndex", &bi)) {
            if (FAILED(asb_snap_delete_branch(asb_vm_get(vi), si, bi)))
                ui_show_alert(L"The branch could not be deleted.");
            send_vm_list();
        }
    } else if (wcscmp(action, L"snapRename") == 0) {
        int vi, si, bi = -1;
        wchar_t new_name[128];
        if (json_vm_index(json, &vi) && json_get_int(json, L"snapIndex", &si) &&
            json_get_string(json, L"name", new_name, 128)) {
            json_get_int(json, L"branchIndex", &bi);
            if (FAILED(asb_snap_rename(asb_vm_get(vi), si, bi, new_name)))
                ui_show_alert(L"The selected snapshot or branch could not be renamed.");
            send_vm_list();
        }
    } else if (wcscmp(action, L"enableFeature") == 0) {
        HANDLE h = CreateThread(NULL, 0, enable_feature_thread, NULL, 0, NULL);
        if (h) CloseHandle(h);
        else manager_event(L"{\"type\":\"prereqResult\",\"ok\":false,\"reboot\":false}");
    } else if (wcscmp(action, L"enableFeatureReboot") == 0) {
        if (!prereq_reboot()) ui_show_alert(L"Windows could not be restarted. Restart it from the Start menu.");
    } else if (wcscmp(action, L"getState") == 0) {
        send_full_state();
    }
}

/* ---- Core events delivered on the UI thread ---- */

static void CALLBACK ui_log_callback(const wchar_t *message, void *user_data)
{
    (void)user_data;
    if (GetCurrentThreadId() == g_ui_thread_id) {
        ui_log_post(message);
    } else if (g_hwnd_main) {
        size_t len = wcslen(message) + 1;
        wchar_t *copy = (wchar_t *)malloc(len * sizeof(wchar_t));
        if (copy) {
            wcscpy_s(copy, len, message);
            if (!PostMessageW(g_hwnd_main, WM_MANAGER_LOG, 0, (LPARAM)copy)) free(copy);
        }
    }
}

static void ui_core_event(const CoreVmEvent *event, void *context)
{
    (void)context;
    if (event->type == CORE_VM_EVENT_LOG || event->type == CORE_VM_EVENT_ALERT) {
        wchar_t message[16384] = {0};
        if (event->str_value)
            MultiByteToWideChar(CP_UTF8, 0, event->str_value, -1, message, ARRAYSIZE(message));
        if (event->type == CORE_VM_EVENT_LOG) ui_log_callback(message, NULL);
        else ui_show_alert(message);
    } else ui_refresh_from_core();
}

static void on_manager_command(const wchar_t *json)
{
    if (g_command_depth || asb_api_busy()) {
        ui_show_alert(L"Another VM operation is in progress. Please try again when it finishes.");
        return;
    }
    ++g_command_depth;
    reconcile_displays();
    handle_manager_command(json);
    --g_command_depth;
    ui_refresh_from_core();
}

/* ---- Window creation ---- */

HWND ui_create_main_window(HINSTANCE hInstance, int nCmdShow)
{
    WNDCLASSEXW wc;
    HWND hwnd;
    g_ui_thread_id = GetCurrentThreadId();
    g_hInstance = hInstance;
    app_logo_load_preference();
    g_is_home_edition = detect_home_edition();
    asb_set_hinstance(hInstance);

    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize        = sizeof(wc);
    wc.style         = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc   = main_wnd_proc;
    wc.hInstance     = hInstance;
    wc.hCursor       = LoadCursorW(NULL, IDC_ARROW);
    wc.lpszClassName = L"AppSandbox_Main";
    wc.hIcon         = LoadIconW(hInstance, MAKEINTRESOURCEW(IDI_APPSANDBOX));

    if (!RegisterClassExW(&wc))
        return NULL;

    hwnd = CreateWindowExW(
        0, L"AppSandbox_Main", L"App Sandbox",
        WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
        CW_USEDEFAULT, CW_USEDEFAULT, 1575, 900,
        NULL, NULL, hInstance, NULL);

    if (!hwnd) return NULL;

    g_manager = asb_manager_attach(hwnd, on_manager_command, app_logo_preference());
    if (!g_manager) {
        DestroyWindow(hwnd);
        return NULL;
    }

    g_hwnd_main = hwnd;
    g_core_subscription = asb_events_subscribe(ui_core_event, NULL);
    hcs_set_monitor_hwnd(hwnd);
    vm_agent_set_hwnd(hwnd);
    asb_idd_probe_set_hwnd(hwnd);
    app_logo_attach(hwnd);
    tray_add(hwnd);
    PostMessageW(hwnd, WM_MANAGER_READY, 0, 0);
    ShowWindow(hwnd, nCmdShow);
    UpdateWindow(hwnd);

    return hwnd;
}

/* ---- Window procedure ---- */

static LRESULT CALLBACK main_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {

    case WM_MANAGER_READY:
        on_manager_command(L"{\"action\":\"uiReady\"}");
        send_display_capabilities();
        return 0;

    case WM_DEVICECHANGE:
        if (wp != DBT_DEVNODES_CHANGED) break;
        if (g_prereq_ok) send_display_capabilities();
        return 0;

    case WM_DISPLAYCHANGE:
        tray_update_logo(NIM_MODIFY);
        if (g_prereq_ok) send_display_capabilities();
        return 0;

    case WM_SETTINGCHANGE:
    case WM_THEMECHANGED:
        tray_update_logo(NIM_MODIFY);
        break;

    case WM_SIZE:
        asb_manager_resize(g_manager);
        return 0;

    case WM_MEASUREITEM:
        if (((MEASUREITEMSTRUCT *)lp)->CtlType == ODT_MENU) {
            tray_handle_measure((MEASUREITEMSTRUCT *)lp);
            return TRUE;
        }
        break;

    case WM_DRAWITEM:
        if (((DRAWITEMSTRUCT *)lp)->CtlType == ODT_MENU) {
            tray_handle_draw((DRAWITEMSTRUCT *)lp);
            return TRUE;
        }
        break;

    case WM_GETMINMAXINFO:
    {
        MINMAXINFO *mmi = (MINMAXINFO *)lp;
        UINT dpi = GetDpiForWindow(hwnd);
        if (!dpi) dpi = USER_DEFAULT_SCREEN_DPI;
        mmi->ptMinTrackSize.x = MulDiv(480, dpi, USER_DEFAULT_SCREEN_DPI);
        mmi->ptMinTrackSize.y = MulDiv(420, dpi, USER_DEFAULT_SCREEN_DPI);
        return 0;
    }

    case WM_ASB_API_REQUEST:
        return asb_api_dispatch((void *)lp);

    case WM_ASB_API_SHUTDOWN:
        DestroyWindow(hwnd);
        return 0;

    case WM_CORE_CHANGED:
        InterlockedExchange(&g_refresh_pending, 0);
        reconcile_remote_windows();
        if (g_command_depth || asb_api_busy()) return 0;
        reconcile_displays();
        send_vm_list();
        send_templates();
        return 0;

    case WM_VM_AGENT_STATUS:
    {
        reconcile_displays();
        reconcile_remote_windows();
        VmInstance *inst = asb_find_vm_by_id((UINT64)lp);
        if (inst && inst->running && inst->agent_online && !inst->display_suppressed && !inst->shutdown_requested) {
            int i, count = asb_vm_count();
            for (i = 0; i < count; i++) {
                if (asb_vm_instance(asb_vm_get(i)) != inst) continue;
                if (g_displays[i] && vm_display_is_open(g_displays[i])) {
                    ui_log(L"Agent online - switching \"%s\" from RDP to IDD.", inst->name);
                    safe_destroy_rdp(i);
                    do_connect_idd(i);
                } else if (!g_idd_displays[i] && !inst->shutdown_requested) {
                    do_connect_idd(i);
                }
                break;
            }
        }
        send_vm_list();
        return 0;
    }

    case WM_VM_IDD_READY:
    {
        reconcile_displays();
        /* lp is a stable per-VM id (UINT64), not a VmInstance*. Resolve
           fresh; returns NULL if the VM was deleted between PostMessage
           and our processing. */
        VmInstance *inst = asb_find_vm_by_id((UINT64)lp);
        if (inst && inst->running && !inst->install_complete && !inst->shutdown_requested && !inst->display_suppressed) {
            int i, count = asb_vm_count();
            for (i = 0; i < count; i++) {
                if (asb_vm_instance(asb_vm_get(i)) != inst) continue;
                if (!g_idd_displays[i]) {
                    ui_log(L"VDD ready - opening IDD display for \"%s\".", inst->name);
                    do_connect_idd(i);
                }
                break;
            }
        }
        return 0;
    }

    case WM_VM_HYPERV_VIDEO_OFF:
    {
        reconcile_displays();
        VmInstance *inst = asb_find_vm_by_id((UINT64)lp);
        if (inst && inst->running && !inst->display_suppressed) {
            int i, count = asb_vm_count();
            for (i = 0; i < count; i++) {
                if (asb_vm_instance(asb_vm_get(i)) != inst) continue;
                if (g_displays[i] && vm_display_is_open(g_displays[i])) {
                    ui_log(L"Hyper-V Video disabled - switching to IDD.");
                    safe_destroy_rdp(i);
                    do_connect_idd(i);
                }
                break;
            }
        }
        send_vm_list();
        return 0;
    }

    case WM_VM_DISPLAY_CLOSED:
    {
        reconcile_displays();
        VmInstance *inst = asb_find_vm_by_id((UINT64)lp);
        if (inst) {
            int i, count = asb_vm_count();
            for (i = 0; i < count; i++) {
                if (asb_vm_instance(asb_vm_get(i)) != inst) continue;
                if (wp && wp == vm_display_token(g_displays[i])) safe_destroy_rdp(i);
                else if (wp && wp == vm_display_idd_token(g_idd_displays[i])) safe_destroy_idd(i);
                else break;
                asb_vm_set_display_suppressed((AsbVm)inst, TRUE);
                asb_events_changed();
                break;
            }
        }
        return 0;
    }

    /* Viewer Power menu (AppSandbox-kco.2): the same sequence as the shutdownVm/stopVm actions. */
    case WM_VM_DISPLAY_POWER:
    {
        VmInstance *inst = asb_find_vm_by_id((UINT64)lp);
        if (inst && (wp == VM_DISPLAY_POWER_SHUTDOWN || wp == VM_DISPLAY_POWER_STOP)) {
            int i, count = asb_vm_count();
            for (i = 0; i < count; i++) {
                if (asb_vm_instance(asb_vm_get(i)) != inst) continue;
                safe_destroy_rdp(i);
                safe_destroy_idd(i);
                if (wp == VM_DISPLAY_POWER_STOP) asb_vm_stop(asb_vm_get(i));
                else asb_vm_shutdown(asb_vm_get(i));
                send_vm_list();
                break;
            }
        }
        return 0;
    }

    case WM_VM_SHUTDOWN_TIMEOUT:
    {
        VmInstance *inst = asb_find_vm_by_id((UINT64)lp);
        ULONGLONG elapsed = (ULONGLONG)wp;
        if (inst && inst->running && elapsed % 30 < 3)
            ui_log(L"WARNING: VM \"%s\" still shutting down (%llu seconds).", inst->name, elapsed);
        return 0;
    }

    case WM_VM_AGENT_GPUCOPY:
    {
        reconcile_displays();
        VmInstance *inst = asb_find_vm_by_id((UINT64)lp);
        if (inst) {
            int i, count = asb_vm_count();
            for (i = 0; i < count; i++) {
                if (asb_vm_instance(asb_vm_get(i)) != inst) continue;
                if (g_displays[i]) {
                    safe_destroy_rdp(i);
                    ui_log(L"RDP display torn down for \"%s\" (GPU driver activation).", inst->name);
                }
                break;
            }
        }
        return 0;
    }

    case WM_MANAGER_LOG:
    {
        wchar_t *log_text = (wchar_t *)lp;
        if (log_text) { ui_log_post(log_text); free(log_text); }
        return 0;
    }

    case WM_DISK_SPACE:
    {
        wchar_t *response = (wchar_t *)lp;
        if (response) {
            manager_event(response);
            HeapFree(GetProcessHeap(), 0, response);
        }
        return 0;
    }

    case WM_PREREQ_PROGRESS:
    {
        wchar_t buf[128];
        _snwprintf_s(buf, 128, _TRUNCATE,
            L"{\"type\":\"prereqProgress\",\"pct\":%d}", (int)wp);
        manager_event(buf);
        return 0;
    }

    case WM_PREREQ_DONE:
    {
        BOOL ok = (BOOL)wp;
        BOOL reboot_required = (BOOL)lp;
        if (ok && !reboot_required) {
            /* Feature enabled, no reboot needed - initialize now */
            g_prereq_ok = TRUE;
            manager_event(L"{\"type\":\"prereqResult\",\"ok\":true,\"reboot\":false}");
            asb_init();
            if (!asb_api_start(g_hInstance, g_hwnd_main))
                ui_show_alert(L"The local API could not start. See headless.log for details.");
            send_full_state();
        } else if (ok && reboot_required) {
            g_prereq_reboot_pending = TRUE;
            manager_event(L"{\"type\":\"prereqResult\",\"ok\":true,\"reboot\":true}");
        } else {
            manager_event(L"{\"type\":\"prereqResult\",\"ok\":false,\"reboot\":false}");
        }
        return 0;
    }

    case WM_SHOW_ALERT:
    {
        wchar_t *msg_text = (wchar_t *)lp;
        if (msg_text) { ui_show_alert(msg_text); free(msg_text); }
        return 0;
    }

    case WM_TRAYICON: {
        UINT event = LOWORD(lp);
        if (g_command_depth || asb_api_busy()) return 0;
        if (g_tray_version4) {
            if (event == WM_RBUTTONUP) return 0; /* The shell also sends WM_CONTEXTMENU. */
            if (event == WM_CONTEXTMENU) event = WM_RBUTTONUP;
            if (event == NIN_KEYSELECT) {
                ShowWindow(hwnd, SW_RESTORE);
                SetForegroundWindow(hwnd);
                return 0;
            }
        }
        /* eh6.8: a single left click (deferred by the double-click time) opens the Remote Windows
           selector; double click and the right-click menu keep their actions. */
        switch (asb_rw_tray_event(&g_tray_clicks, event, GetTickCount64(), GetDoubleClickTime())) {
        case ASB_RW_TRAY_ARM:
            SetTimer(hwnd, TIMER_TRAY_CLICK, GetDoubleClickTime(), NULL);
            break;
        case ASB_RW_TRAY_DOUBLE:
            KillTimer(hwnd, TIMER_TRAY_CLICK);
            ShowWindow(hwnd, SW_RESTORE);
            SetForegroundWindow(hwnd);
            break;
        case ASB_RW_TRAY_MENU:
            KillTimer(hwnd, TIMER_TRAY_CLICK);
            ++g_command_depth;
            tray_show_menu(hwnd);
            --g_command_depth;
            ui_refresh_from_core();
            break;
        default:
            break;
        }
        return 0;
    }

    case WM_TIMER:
        if (wp == TIMER_TRAY_THEME) {
            tray_update_logo(NIM_MODIFY);
            return 0;
        }
        if (wp == TIMER_TRAY_CLICK) {
            KillTimer(hwnd, TIMER_TRAY_CLICK);
            if (asb_rw_tray_timer(&g_tray_clicks, GetTickCount64()) == ASB_RW_TRAY_OPEN &&
                !g_command_depth && !asb_api_busy())
                rw_selector_open();
            return 0;
        }
        break;

    case WM_RW_SELECTOR:
        rw_selector_refresh(FALSE);
        return 0;

    case WM_CLOSE:
    {
        if (g_command_depth || asb_api_busy()) return 0;
        int i, count = asb_vm_count();
        BOOL has_running = FALSE;
        for (i = 0; i < count; i++) {
            if (asb_vm_is_running(asb_vm_get(i))) { has_running = TRUE; break; }
        }
        if (has_running) {
            if (asb_get_suppress_tray_warn()) ShowWindow(hwnd, SW_HIDE);
            else asb_manager_confirm_tray(g_manager);
            return 0;
        }
        DestroyWindow(hwnd);
        return 0;
    }

    case WM_DESTROY:
    {
        int i;
        if (!g_manager) return 0;
        asb_api_stop();
        asb_events_unsubscribe(g_core_subscription);
        g_core_subscription = 0;
        tray_remove();
        asb_manager_close(g_manager);
        g_manager = NULL;
        for (i = 0; i < ASB_MAX_VMS; i++) {
            safe_destroy_rdp(i);
            safe_destroy_idd(i);
        }
        asb_rw_flyout_destroy(g_selector);
        g_selector = NULL;
        stop_remote_windows();   /* app exit ends sharing; guests restore their windows */
        asb_cleanup();
        g_hwnd_main = NULL;
        PostQuitMessage(0);
        return 0;
    }
    }

    if (g_taskbar_created && msg == g_taskbar_created) {   /* Explorer restarted */
        tray_add(hwnd);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
