/**
 *
 *
 * @module AppSandbox/tools/agent/guest_update
 *
 * @file      guest_update.h
 * @author    Gage Sorrell <gage@sorrell.sh>
 * @copyright (c) 2026 Gage Sorrell
 * @license   MIT
 */

#ifndef GUEST_UPDATE_H
#define GUEST_UPDATE_H

#include <windows.h>

/*
 * Guest Add-on self-update.
 *
 * The host shares its resources\ and drivers\ folders with the VM as the read-only
 * Plan9 shares below. On "guest_update:<package id>" the service copies both into
 * %SystemRoot%\AppSandbox\update\staging and starts the staged appsandbox-agent.exe
 * with --apply-update <package id>. That process replaces the installed files and
 * restarts the service (guest_update_apply). The restarted service reports the
 * installed package and the outcome to the host after "hello".
 */

#define GUEST_UPDATE_SHARE_RESOURCES "AppSandbox.GuestUpdate.Resources"
#define GUEST_UPDATE_SHARE_DRIVERS   "AppSandbox.GuestUpdate.Drivers"

/* Package IDs are 32 lowercase hex digits. */
#define GUEST_UPDATE_ID_CAP 33

BOOL guest_update_valid_id(const char *id);

/* %SystemRoot%\AppSandbox\update\staging, emptied and recreated. Its resources\ and
   drivers\ subfolders receive the shares. Returns FALSE if it can't be prepared. */
BOOL guest_update_prepare_staging(wchar_t staging[MAX_PATH]);

/* The package installed by the last successful update, or "none". */
void guest_update_installed_id(char *out, size_t cap);

/* Reads and deletes the result the updater left for the restarted service:
   "ok:<id>:<note>" or "error:<id>:<message>". Returns FALSE if there is none. */
BOOL guest_update_take_result(char *out, size_t cap);

/* Entry point for appsandbox-agent.exe --apply-update <package id>. Returns the
   process exit code. */
int guest_update_apply(const char *id);

#endif /* GUEST_UPDATE_H */
