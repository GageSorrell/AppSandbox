#define COBJMACROS
#include "app_logo.h"
#include "resource.h"
#include <commctrl.h>
#include <knownfolders.h>
#include <objidl.h>
#include <shlobj.h>
#include <stdlib.h>
#include <wchar.h>

static const wchar_t preference_key[] = L"Software\\AppSandbox";
static const wchar_t preference_name[] = L"Logo";
static const wchar_t window_property[] = L"AppSandbox.AppLogo";

/* VM viewers have their own window threads. */
static volatile LONG selected_logo = APP_LOGO_DEFAULT;
#define WM_APP_LOGO_CHANGED (WM_APP + 75)

static UINT window_resource(AppLogo logo)
{
    switch (logo) {
    case APP_LOGO_FLUENT: return IDI_APPSANDBOX_FLUENT;
    case APP_LOGO_MONOCHROME: return IDI_APPSANDBOX_MONO_LIGHT;
    default: return IDI_APPSANDBOX;
    }
}

void app_logo_load_preference(void)
{
    DWORD logo, size = sizeof(logo);
    if (RegGetValueW(HKEY_CURRENT_USER, preference_key, preference_name,
                     RRF_RT_REG_DWORD, NULL, &logo, &size) != ERROR_SUCCESS ||
        logo >= APP_LOGO_COUNT)
        logo = APP_LOGO_DEFAULT;
    InterlockedExchange(&selected_logo, (LONG)logo);
}

AppLogo app_logo_preference(void)
{
    return (AppLogo)InterlockedCompareExchange(&selected_logo, 0, 0);
}

static BOOL CALLBACK notify_logo_window(HWND hwnd, LPARAM param)
{
    DWORD process_id = 0;
    GetWindowThreadProcessId(hwnd, &process_id);
    if (process_id == (DWORD)param && GetPropW(hwnd, window_property))
        PostMessageW(hwnd, WM_APP_LOGO_CHANGED, 0, 0);
    return TRUE;
}

LSTATUS app_logo_set_preference(AppLogo logo)
{
    DWORD value = (DWORD)logo;
    LSTATUS status;
    if (value >= APP_LOGO_COUNT) return ERROR_INVALID_PARAMETER;
    if (logo == app_logo_preference()) return ERROR_SUCCESS;

    status = RegSetKeyValueW(HKEY_CURRENT_USER, preference_key, preference_name,
                            REG_DWORD, &value, sizeof(value));
    if (status == ERROR_SUCCESS) {
        InterlockedExchange(&selected_logo, (LONG)logo);
        EnumWindows(notify_logo_window, (LPARAM)GetCurrentProcessId());
    }
    return status;
}

UINT app_logo_tray_resource(void)
{
    AppLogo logo = app_logo_preference();
    if (logo == APP_LOGO_MONOCHROME) {
        DWORD light = 1, size = sizeof(light);
        if (RegGetValueW(HKEY_CURRENT_USER,
                         L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                         L"SystemUsesLightTheme", RRF_RT_REG_DWORD,
                         NULL, &light, &size) != ERROR_SUCCESS)
            light = 1;
        if (light) return IDI_APPSANDBOX_MONO_DARK;
    }
    return window_resource(logo);
}

HICON app_logo_load_icon(HINSTANCE instance, UINT resource, int width, int height)
{
    HICON icon = NULL;
    LoadIconWithScaleDown(instance, MAKEINTRESOURCEW(resource), width, height, &icon);
    return icon;
}

/* ---- Pinned taskbar shortcut ----
   A pinned taskbar button shows its shortcut's icon, not the window's, so the shortcuts in the
   User Pinned\TaskBar folder that launch this exe are pointed at the selected icon resource.
   Explorer redraws the button only after an icon-cache flush (SHCNE_ASSOCCHANGED), a pause, and
   update notifications for the link and its folder; index-only changes are otherwise ignored. */

static volatile LONG taskbar_sync_requested;
static volatile LONG taskbar_sync_running;

static BOOL file_identity(const wchar_t *path, BY_HANDLE_FILE_INFORMATION *info)
{
    HANDLE file = CreateFileW(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    BOOL ok;
    if (file == INVALID_HANDLE_VALUE) return FALSE;
    ok = GetFileInformationByHandle(file, info);
    CloseHandle(file);
    return ok;
}

static BOOL same_file(const BY_HANDLE_FILE_INFORMATION *exe, const wchar_t *path)
{
    BY_HANDLE_FILE_INFORMATION other;
    return path[0] && file_identity(path, &other) &&
           other.dwVolumeSerialNumber == exe->dwVolumeSerialNumber &&
           other.nFileIndexHigh == exe->nFileIndexHigh &&
           other.nFileIndexLow == exe->nFileIndexLow;
}

/* Points one shortcut at the icon; TRUE only when it was rewritten. */
static BOOL update_pinned_link(const wchar_t *link_path, const wchar_t *exe,
                               const BY_HANDLE_FILE_INFORMATION *exe_info, int icon_index)
{
    IShellLinkW *link = NULL;
    IPersistFile *file = NULL;
    wchar_t target[MAX_PATH * 2], location[MAX_PATH * 2];
    int index = 0;
    BOOL changed = FALSE;

    if (FAILED(CoCreateInstance(&CLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER,
                                &IID_IShellLinkW, (void **)&link)))
        return FALSE;
    if (SUCCEEDED(IShellLinkW_QueryInterface(link, &IID_IPersistFile, (void **)&file)) &&
        SUCCEEDED(IPersistFile_Load(file, link_path, STGM_READWRITE)) &&
        IShellLinkW_GetPath(link, target, ARRAYSIZE(target), NULL, 0) == S_OK &&
        same_file(exe_info, target)) {
        location[0] = 0;
        IShellLinkW_GetIconLocation(link, location, ARRAYSIZE(location), &index);
        if (index != icon_index || CompareStringOrdinal(location, -1, exe, -1, TRUE) != CSTR_EQUAL) {
            changed = SUCCEEDED(IShellLinkW_SetIconLocation(link, exe, icon_index)) &&
                      SUCCEEDED(IPersistFile_Save(file, NULL, TRUE));
        }
    }
    if (file) IPersistFile_Release(file);
    IShellLinkW_Release(link);
    return changed;
}

static void sync_pinned_links(UINT resource)
{
    wchar_t exe[MAX_PATH * 2], pattern[MAX_PATH * 2], path[MAX_PATH * 2];
    wchar_t (*changed)[MAX_PATH * 2] = NULL;
    size_t changed_count = 0, changed_capacity = 0, i;
    BY_HANDLE_FILE_INFORMATION exe_info;
    PWSTR pinned = NULL;
    WIN32_FIND_DATAW found;
    HANDLE find;
    DWORD exe_len = GetModuleFileNameW(NULL, exe, ARRAYSIZE(exe));

    if (!exe_len || exe_len >= ARRAYSIZE(exe) || !file_identity(exe, &exe_info)) return;
    if (FAILED(SHGetKnownFolderPath(&FOLDERID_UserPinned, 0, NULL, &pinned))) return;
    swprintf_s(pattern, ARRAYSIZE(pattern), L"%s\\TaskBar\\*.lnk", pinned);
    find = FindFirstFileW(pattern, &found);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            if (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            if (swprintf_s(path, ARRAYSIZE(path), L"%s\\TaskBar\\%s", pinned, found.cFileName) < 0)
                continue;
            if (!update_pinned_link(path, exe, &exe_info, -(int)resource)) continue;
            if (changed_count == changed_capacity) {
                size_t capacity = changed_capacity ? changed_capacity * 2 : 4;
                void *grown = realloc(changed, capacity * sizeof(*changed));
                if (!grown) continue;   /* the link is updated; it just misses the redraw */
                changed = grown;
                changed_capacity = capacity;
            }
            wcscpy_s(changed[changed_count++], ARRAYSIZE(changed[0]), path);
        } while (FindNextFileW(find, &found));
        FindClose(find);
    }

    if (changed_count) {
        SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST | SHCNF_FLUSH, NULL, NULL);
        Sleep(2000);
        for (i = 0; i < changed_count; ++i) {
            SHChangeNotify(SHCNE_UPDATEITEM, SHCNF_PATHW | SHCNF_FLUSH, changed[i], NULL);
            SHChangeNotify(SHCNE_ATTRIBUTES, SHCNF_PATHW | SHCNF_FLUSH, changed[i], NULL);
        }
        swprintf_s(path, ARRAYSIZE(path), L"%s\\TaskBar", pinned);
        SHChangeNotify(SHCNE_UPDATEDIR, SHCNF_PATHW | SHCNF_FLUSH, path, NULL);
    }
    free(changed);
    CoTaskMemFree(pinned);
}

static void CALLBACK taskbar_sync_worker(PTP_CALLBACK_INSTANCE instance, void *context)
{
    HRESULT com = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    (void)instance; (void)context;
    for (;;) {
        /* Reads the preference each pass, so rapid changes collapse into the latest one. */
        while (InterlockedExchange(&taskbar_sync_requested, 0))
            sync_pinned_links(app_logo_tray_resource());
        InterlockedExchange(&taskbar_sync_running, 0);
        if (!InterlockedCompareExchange(&taskbar_sync_requested, 0, 0) ||
            InterlockedCompareExchange(&taskbar_sync_running, 1, 0) != 0)
            break;
    }
    if (SUCCEEDED(com)) CoUninitialize();
}

void app_logo_sync_taskbar(void)
{
    InterlockedExchange(&taskbar_sync_requested, 1);
    if (InterlockedCompareExchange(&taskbar_sync_running, 1, 0) == 0 &&
        !TrySubmitThreadpoolCallback(taskbar_sync_worker, NULL, NULL))
        InterlockedExchange(&taskbar_sync_running, 0);
}

typedef struct {
    HICON small_icon, large_icon;
} WindowLogo;

static void update_window_logo(HWND hwnd, WindowLogo *logo)
{
    HINSTANCE instance = (HINSTANCE)GetWindowLongPtrW(hwnd, GWLP_HINSTANCE);
    UINT resource = window_resource(app_logo_preference());
    UINT dpi = GetDpiForWindow(hwnd);
    HICON small_icon = app_logo_load_icon(instance, resource,
        GetSystemMetricsForDpi(SM_CXSMICON, dpi), GetSystemMetricsForDpi(SM_CYSMICON, dpi));
    HICON large_icon = app_logo_load_icon(instance, resource,
        GetSystemMetricsForDpi(SM_CXICON, dpi), GetSystemMetricsForDpi(SM_CYICON, dpi));

    if (small_icon) {
        SendMessageW(hwnd, WM_SETICON, ICON_SMALL, (LPARAM)small_icon);
        if (logo->small_icon) DestroyIcon(logo->small_icon);
        logo->small_icon = small_icon;
    }
    if (large_icon) {
        SendMessageW(hwnd, WM_SETICON, ICON_BIG, (LPARAM)large_icon);
        if (logo->large_icon) DestroyIcon(logo->large_icon);
        logo->large_icon = large_icon;
    }
}

static LRESULT CALLBACK logo_subclass(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp,
                                      UINT_PTR id, DWORD_PTR data)
{
    WindowLogo *logo = (WindowLogo *)data;
    LRESULT result = DefSubclassProc(hwnd, msg, wp, lp);
    if (msg == WM_APP_LOGO_CHANGED || msg == WM_DPICHANGED)
        update_window_logo(hwnd, logo);
    else if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(hwnd, logo_subclass, id);
        RemovePropW(hwnd, window_property);
        if (logo->small_icon) DestroyIcon(logo->small_icon);
        if (logo->large_icon) DestroyIcon(logo->large_icon);
        free(logo);
    }
    return result;
}

void app_logo_attach(HWND hwnd)
{
    WindowLogo *logo = calloc(1, sizeof(*logo));
    if (!logo) return;
    if (SetPropW(hwnd, window_property, logo) &&
        SetWindowSubclass(hwnd, logo_subclass, 0, (DWORD_PTR)logo)) {
        update_window_logo(hwnd, logo);
    } else {
        RemovePropW(hwnd, window_property);
        free(logo);
    }
}
