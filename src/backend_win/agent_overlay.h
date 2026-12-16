#pragma once
#include <windows.h>

typedef struct AgentOverlay AgentOverlay;

/* options_message is posted to notify (wParam 0) when the fullscreen strip's Viewer options button is
   pressed; the host opens its native Power/View menu at agent_overlay_options_anchor (kco.2). */
AgentOverlay *agent_overlay_create(HWND render, HWND notify, UINT take_control_message, UINT fullscreen_message, UINT options_message, UINT64 vm_id);
/* Screen rectangle of the visible Viewer options button; FALSE when it is not shown. */
BOOL agent_overlay_options_anchor(AgentOverlay *overlay, RECT *screen);
void agent_overlay_set_native_windowed(AgentOverlay *overlay, BOOL enabled);
void agent_overlay_set_pinned(AgentOverlay *overlay, BOOL pinned);
void agent_overlay_set_fullscreen(AgentOverlay *overlay, BOOL enabled);
BOOL agent_overlay_is_ready(AgentOverlay *overlay);
void agent_overlay_destroy(AgentOverlay *overlay);
void agent_overlay_update(AgentOverlay *overlay, int state, int x, int y,
                          UINT frame_width, UINT frame_height, BOOL waiting, BOOL finished);
void agent_overlay_resize(AgentOverlay *overlay);
BOOL agent_overlay_hit_test(AgentOverlay *overlay, POINT point);
void agent_overlay_pointer_activity(AgentOverlay *overlay);
BOOL agent_overlay_mouse(AgentOverlay *overlay, UINT message, WPARAM keys, LPARAM position);
void agent_overlay_cancel_input(AgentOverlay *overlay);
UINT32 agent_overlay_work_id(AgentOverlay *overlay);

