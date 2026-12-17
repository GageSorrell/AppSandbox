#include "host_displays.h"
#include <shellscalingapi.h>
#include <stdlib.h>
#include <wchar.h>

#pragma comment(lib, "shcore.lib")
#pragma comment(lib, "user32.lib")

BOOL host_display_decode_pnp(UINT16 manufacturer_id, WCHAR code[4])
{
    /* EDID stores the manufacturer bits most significant byte first. */
    UINT16 bits = (UINT16)((manufacturer_id << 8) | (manufacturer_id >> 8));
    code[0] = L'\0';
    if (bits & 0x8000) return FALSE;

    WCHAR decoded[4] = {0};
    for (int i = 0; i < 3; ++i) {
        unsigned letter = (bits >> (10 - 5 * i)) & 31u;
        if (letter < 1 || letter > 26) return FALSE;
        decoded[i] = (WCHAR)(L'A' + letter - 1);
    }
    wcscpy_s(code, 4, decoded);
    return TRUE;
}

HostDisplaySize host_display_oriented_size(UINT32 width, UINT32 height, DISPLAYCONFIG_ROTATION rotation)
{
    if (rotation == DISPLAYCONFIG_ROTATION_ROTATE90 || rotation == DISPLAYCONFIG_ROTATION_ROTATE270) {
        HostDisplaySize size = {height, width};
        return size;
    }
    HostDisplaySize size = {width, height};
    return size;
}

HostDisplayBox host_display_aspect_box(UINT32 width, UINT32 height, double bound)
{
    HostDisplayBox box = {0};
    if (!width || !height || !(bound > 0)) return box;

    if (width >= height) {
        box.width = bound;
        box.height = bound * ((double)height / width);
    } else {
        box.width = bound * ((double)width / height);
        box.height = bound;
    }
    return box;
}

static const WCHAR *display_brand(const WCHAR *code)
{
    static const struct {
        const WCHAR *code;
        const WCHAR *name;
    } vendors[] = {
        {L"DEL", L"Dell"},     {L"SAM", L"Samsung"}, {L"SEC", L"Samsung"},
        {L"GSM", L"LG"},       {L"ACR", L"Acer"},    {L"AUS", L"ASUS"},
        {L"BNQ", L"BenQ"},     {L"HWP", L"HP"},      {L"LEN", L"Lenovo"},
        {L"AOC", L"AOC"},      {L"PHL", L"Philips"}, {L"VSC", L"ViewSonic"},
        {L"SNY", L"Sony"},     {L"APP", L"Apple"},   {L"MSI", L"MSI"},
        {L"BOE", L"BOE"},      {L"AUO", L"AU Optronics"},
        {L"LGD", L"LG Display"},                    {L"SHP", L"Sharp"},
        {L"SDC", L"Samsung Display"}
    };
    for (size_t i = 0; i < ARRAYSIZE(vendors); ++i) {
        if (wcscmp(code, vendors[i].code) == 0) return vendors[i].name;
    }
    return code;
}

static uint64_t monitor_path_id(const WCHAR *path)
{
    if (!*path) return 0;

    /* Hash the UTF-16LE bytes, excluding the terminator. */
    uint64_t hash = UINT64_C(14695981039346656037);
    for (; *path; ++path) {
        hash = (hash ^ (*path & 0xffu)) * UINT64_C(1099511628211);
        hash = (hash ^ (*path >> 8)) * UINT64_C(1099511628211);
    }
    return hash;
}

static void read_display(HostDisplay *display, const DISPLAYCONFIG_PATH_INFO *path,
                         const DISPLAYCONFIG_MODE_INFO *modes, UINT32 mode_count, BOOL dpi_aware)
{
    display->rotation = path->targetInfo.rotation;

    DISPLAYCONFIG_TARGET_DEVICE_NAME target = {0};
    target.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
    target.header.size = sizeof(target);
    target.header.adapterId = path->targetInfo.adapterId;
    target.header.id = path->targetInfo.id;
    if (DisplayConfigGetDeviceInfo(&target.header) == ERROR_SUCCESS) {
        wcscpy_s(display->name, ARRAYSIZE(display->name), target.monitorFriendlyDeviceName);
        display->id = monitor_path_id(target.monitorDevicePath);

        WCHAR code[4];
        if (target.flags.edidIdsValid && host_display_decode_pnp(target.edidManufactureId, code))
            wcscpy_s(display->brand, ARRAYSIZE(display->brand), display_brand(code));
    }

    UINT32 index = path->sourceInfo.modeInfoIdx;
    if (index >= mode_count || modes[index].infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE) return;

    const DISPLAYCONFIG_SOURCE_MODE *source = &modes[index].sourceMode;
    display->size = host_display_oriented_size(source->width, source->height, display->rotation);
    display->primary = source->position.x == 0 && source->position.y == 0;

    if (dpi_aware) {
        POINT origin = {source->position.x, source->position.y};
        HMONITOR monitor = MonitorFromPoint(origin, MONITOR_DEFAULTTONULL);
        UINT dpi_x = 0, dpi_y = 0;
        if (monitor && SUCCEEDED(GetDpiForMonitor(monitor, MDT_EFFECTIVE_DPI, &dpi_x, &dpi_y)))
            display->scale_percent = (UINT)MulDiv((int)dpi_x, 100, USER_DEFAULT_SCREEN_DPI);
    }
}

LONG host_displays_enumerate(HostDisplay **displays, UINT32 *count)
{
    if (displays) *displays = NULL;
    if (count) *count = 0;
    if (!displays || !count) return ERROR_INVALID_PARAMETER;

    LONG status = ERROR_INSUFFICIENT_BUFFER;
    /* A hotplug between sizing and querying can invalidate both buffer sizes. */
    for (int attempt = 0; attempt < 4 && status == ERROR_INSUFFICIENT_BUFFER; ++attempt) {
        UINT32 path_count = 0, mode_count = 0;
        status = GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count);
        if (status != ERROR_SUCCESS) continue;
        if (!path_count) return ERROR_SUCCESS;

        DISPLAYCONFIG_PATH_INFO *paths = calloc(path_count, sizeof(*paths));
        DISPLAYCONFIG_MODE_INFO *modes = calloc(mode_count ? mode_count : 1, sizeof(*modes));
        if (!paths || !modes) {
            free(paths);
            free(modes);
            return ERROR_NOT_ENOUGH_MEMORY;
        }

        status = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths, &mode_count, modes, NULL);
        if (status == ERROR_SUCCESS && path_count) {
            HostDisplay *result = calloc(path_count, sizeof(*result));
            if (result) {
                DPI_AWARENESS_CONTEXT previous =
                    SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
                for (UINT32 i = 0; i < path_count; ++i)
                    read_display(&result[i], &paths[i], modes, mode_count, previous != NULL);
                if (previous) SetThreadDpiAwarenessContext(previous);
                *displays = result;
                *count = path_count;
            } else {
                status = ERROR_NOT_ENOUGH_MEMORY;
            }
        }
        free(paths);
        free(modes);
    }
    return status;
}
