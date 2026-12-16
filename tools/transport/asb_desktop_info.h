/**
 *
 *
 * @module AppSandbox/tools/transport/asb_desktop_info
 *
 * @file      asb_desktop_info.h
 * @author    Gage Sorrell <gage@sorrell.sh>
 * @copyright (c) 2026 Gage Sorrell
 * @license   MIT
 */

#ifndef ASB_DESKTOP_INFO_H
#define ASB_DESKTOP_INFO_H

#include <stddef.h>
#include <stdint.h>

/* Version 1 preference on the guest control channel. These carry no VM or
 * host metadata. The current preference is sent again after each hello. */
#define ASB_DESKTOP_INFO_ENABLED  "desktop_info_state:1:1"
#define ASB_DESKTOP_INFO_DISABLED "desktop_info_state:1:0"
#define ASB_DESKTOP_INFO_CAPABLE  "desktop_info_cap:1"
#define ASB_DESKTOP_INFO_PREFIX   "desktop_info:1:"
#define ASB_DESKTOP_INFO_LINE_CAP  3072
#define ASB_DESKTOP_INFO_UNAVAILABLE UINT64_MAX

typedef enum {
    ASB_DESKTOP_GPU_UNKNOWN,
    ASB_DESKTOP_GPU_OFF,
    ASB_DESKTOP_GPU_ON,
} AsbDesktopGpu;

typedef struct {
    char vm_name[1024];
    char gpu_model[1024];
    char host_os[64];
    char host_version[128];
    char host_edition[128];
    char host_arch[32];
    AsbDesktopGpu gpu_pv;
    uint64_t ram_mb;
    uint64_t disk_used_bytes;
    uint64_t disk_capacity_bytes;
    uint64_t uptime_ms;
} AsbDesktopInfo;

typedef struct {
    int enabled;
    int available;
    AsbDesktopInfo info;
} AsbDesktopInfoState;

/* UTF-8 text fields are bounded and stripped of ASCII control characters. */
void asb_desktop_info_text(char *out, size_t cap, const char *text);
int asb_desktop_info_encode(const AsbDesktopInfo *info, char *line, size_t cap);
/* Apply v1 state or metadata atomically. An off message clears previous data. */
int asb_desktop_info_receive(AsbDesktopInfoState *state, const char *line);

/* Reconnects send immediately. Subsequent sends align to the VM's run clock. */
uint64_t asb_desktop_info_refresh_delay(uint64_t uptime_ms);
int asb_desktop_info_format_storage(const AsbDesktopInfo *info, char *text, size_t cap);

#endif
