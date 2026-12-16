/**
 *
 *
 * @module AppSandbox/app_win/manager_shell
 *
 * @file      manager_shell.h
 * @author    Gage Sorrell <gage@sorrell.sh>
 * @copyright (c) 2026 Gage Sorrell
 * @license   MIT
 */

#pragma once

#include <windows.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct AsbManagerShell AsbManagerShell;
typedef void (*AsbManagerCommand)(const wchar_t *command);

AsbManagerShell *asb_manager_attach(HWND window, AsbManagerCommand command, int logo);
void asb_manager_resize(AsbManagerShell *shell);
void asb_manager_close(AsbManagerShell *shell);
void asb_manager_event(AsbManagerShell *shell, const wchar_t *event);
void asb_manager_confirm_tray(AsbManagerShell *shell);
void asb_manager_settings(AsbManagerShell *shell);
void asb_manager_logo(AsbManagerShell *shell, int logo);

#ifdef __cplusplus
}
#endif
