/**
 *
 *
 * @module AppSandbox/tools/agent/remote_windows_tray_icons
 *
 * @file      remote_windows_tray_icons.h
 * @author    Gage Sorrell <gage@sorrell.sh>
 * @copyright (c) 2026 Gage Sorrell
 * @license   MIT
 */

/*
 * Icon resources of the Remote Windows helper (appsandbox-remote-windows.rc): one per host logo
 * choice (ASB_RW_LOGO_*), the same files and IDs as the host app's (src/app_win/resource.h).
 * Only #defines: the resource compiler includes this file.
 */
#ifndef REMOTE_WINDOWS_TRAY_ICONS_H
#define REMOTE_WINDOWS_TRAY_ICONS_H

#define ASB_RW_TRAY_ICON_DEFAULT    1   /* also the executable's icon */
#define ASB_RW_TRAY_ICON_FLUENT     2
#define ASB_RW_TRAY_ICON_MONO_LIGHT 3   /* light glyph, for a dark taskbar */
#define ASB_RW_TRAY_ICON_MONO_DARK  4   /* dark glyph, for a light taskbar */

#endif
