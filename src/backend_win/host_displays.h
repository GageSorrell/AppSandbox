#ifndef ASB_HOST_DISPLAYS_H
#define ASB_HOST_DISPLAYS_H

#include <stdint.h>
#include <windows.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct HostDisplaySize {
    UINT32 width;
    UINT32 height;
} HostDisplaySize;

typedef struct HostDisplayBox {
    double width;
    double height;
} HostDisplayBox;

typedef struct HostDisplay {
    WCHAR name[64];
    WCHAR brand[32];
    HostDisplaySize size;
    DISPLAYCONFIG_ROTATION rotation;
    UINT scale_percent; /* Zero if the effective DPI is unavailable. */
    BOOL primary;       /* Targets cloned from the primary source share this flag. */
    uint64_t id;        /* Zero if the monitor device path is unavailable. */
} HostDisplay;

/* Returns a Win32 status and a snapshot in display path priority order.
   The caller releases the array with free(). Both outputs are cleared on failure. */
LONG host_displays_enumerate(HostDisplay **displays, UINT32 *count);

/* Decode the little-endian WORD returned in edidManufactureId.
   Returns FALSE and an empty string if the manufacturer code is invalid. */
BOOL host_display_decode_pnp(UINT16 manufacturer_id, WCHAR code[4]);
HostDisplaySize host_display_oriented_size(UINT32 width, UINT32 height, DISPLAYCONFIG_ROTATION rotation);
HostDisplayBox host_display_aspect_box(UINT32 width, UINT32 height, double bound);

#ifdef __cplusplus
}
#endif

#endif
