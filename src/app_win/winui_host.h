/**
 *
 *
 * @module AppSandbox/app_win/winui_host
 *
 * @file      winui_host.h
 * @author    Gage Sorrell <gage@sorrell.sh>
 * @copyright (c) 2026 Gage Sorrell
 * @license   MIT
 */

#pragma once

#include <windows.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct AsbWinUIIsland AsbWinUIIsland;

/* Call on the owning STA after COM initialization and before creating islands. */
HRESULT asb_winui_thread_start(void);
void asb_winui_thread_stop(void);
BOOL asb_winui_pretranslate(const MSG *msg);
BOOL asb_winui_island_has_keyboard_message(const MSG *msg);
BOOL asb_winui_island_focus(AsbWinUIIsland *island);
BOOL asb_winui_island_has_focus(const AsbWinUIIsland *island);

/* Coordinates are physical pixels in the parent client area. */
HRESULT asb_winui_island_resize(AsbWinUIIsland *island, const RECT *bounds);
void asb_winui_island_close(AsbWinUIIsland *island);
AsbWinUIIsland *asb_winui_attach_close_button(HWND parent, const RECT *bounds);
int asb_winui_smoke_test(HINSTANCE instance, int show);

#ifdef __cplusplus
}

namespace winrt::Microsoft::UI::Xaml { struct UIElement; }

/* The owning STA must close the island before destroying the parent HWND. */
HRESULT asb_winui_island_attach(HWND parent, const RECT &bounds,
    const winrt::Microsoft::UI::Xaml::UIElement &content, AsbWinUIIsland **island) noexcept;
#endif
