/**
 *
 *
 * @module AppSandbox/backend_win/guest_update_host
 *
 * @file      guest_update_host.h
 * @author    Gage Sorrell <gage@sorrell.sh>
 * @copyright (c) 2026 Gage Sorrell
 * @license   MIT
 */

#ifndef GUEST_UPDATE_HOST_H
#define GUEST_UPDATE_HOST_H

#include <windows.h>
#include "hcs_vm.h"

/* Handles the agent's Guest Add-on update messages (guest_package:, guest_update_*).
   Returns TRUE if `line` was one of them. Called on the VM's agent thread. */
BOOL guest_update_on_agent_message(VmInstance *vm, const char *line);

#endif /* GUEST_UPDATE_HOST_H */
