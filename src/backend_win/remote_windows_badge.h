/**
 *
 *
 * @module AppSandbox/src/backend_win/remote_windows_badge
 *
 * @file      remote_windows_badge.h
 * @author    Gage Sorrell <gage@sorrell.sh>
 * @copyright (c) 2026 Gage Sorrell
 * @license   MIT
 */

/*
 * Remote Windows taskbar badge: the overlay icon the host sets on the taskbar button of every
 * guest window proxy (remote_windows_proxy.cpp, ITaskbarList3::SetOverlayIcon).
 *
 * The badge is a filled circle in the host theme's accent color holding the Fluent "Remote" glyph
 * (U+E8AF, Segoe Fluent Icons; Segoe MDL2 Assets on Windows 10) in the foreground Windows uses on
 * that accent: black on a light accent, white on a dark one. Grayscale mode replaces the accent with
 * its gray of the same lightness, so the foreground choice is the same in both modes.
 *
 * Colors are 0x00RRGGBB. Rendering and the accent lookup need COM on the calling thread.
 */
#ifndef REMOTE_WINDOWS_BADGE_H
#define REMOTE_WINDOWS_BADGE_H

#include <windows.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ASB_RW_BADGE_GLYPH          0xE8AFu      /* "Remote" */
#define ASB_RW_BADGE_DEFAULT_ACCENT 0x0078D4u    /* Windows default blue */
#define ASB_RW_BADGE_LIGHT_TEXT     0xFFFFFFu
#define ASB_RW_BADGE_DARK_TEXT      0x000000u

typedef struct AsbRwBadgeColors {
    uint32_t background, foreground;
} AsbRwBadgeColors;

/* The host theme's accent color (UISettings UIColorType_Accent; the Explorer accent registry value
   or the DWM colorization color when that is unavailable; ASB_RW_BADGE_DEFAULT_ACCENT last). */
uint32_t asb_rw_badge_accent(void);
/* Windows' light-color test for a background: (5G + 2R + B) > 8 * 128. */
int asb_rw_badge_is_light(uint32_t rgb);
/* The badge colors for an accent; grayscale != 0 uses the accent's gray of equal lightness. */
void asb_rw_badge_colors(uint32_t accent, int grayscale, AsbRwBadgeColors *out);
/* Overlay icon size in pixels: the small icon size at the taskbar's DPI. */
uint32_t asb_rw_badge_size(void);
/* A size x size badge icon (caller destroys); NULL on failure. Without either icon font the
   badge is the circle alone. */
HICON asb_rw_badge_icon(uint32_t size, const AsbRwBadgeColors *colors);

#ifdef __cplusplus
}
#endif
#endif
