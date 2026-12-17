/*
 * vm_display_idd.c -- Host-side IDD frame receiver + D3D11 renderer.
 *
 * Connects to the guest VM over AF_HYPERV sockets:
 *   :0002  Frame channel — receives frames, renders via D3D11 textured quad
 *   :0003  Input channel — forwards keyboard/mouse events to guest
 *
 * Clipboard sync (:0005/:0006) and audio playback (:0004) belong to the VM's shared
 * integration services (vm_integration.c, eh6.7): the viewer is one clipboard focus client and
 * holds a reference, so both survive closing the viewer while Remote Windows shares windows.
 *
 * Pure C, compiled as C.
 */

#include <winsock2.h>
#include <windows.h>

#define COBJMACROS
#include <initguid.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <ksmedia.h>

#pragma warning(push)
#pragma warning(disable: 4201) /* nameless struct/union in SDK headers */
#include <d3d11_4.h>
#include <dxgi1_2.h>
#include <dxgi1_3.h>
#include <dxgi1_5.h>
#include <d3dcompiler.h>
#include <dwmapi.h>
#include <avrt.h>
#include <winternl.h>
#include <d3dkmthk.h>
#pragma warning(pop)

#include <stdio.h>
#include <stdarg.h>

#include "vm_display_idd.h"
#include "asb_core.h"
#include "../core/protocol.h"
#include "../../tools/transport/asb_display_resize.h"
#include "windowed_resolution.h"
#include "fullscreen_resolution.h"
#include <dbt.h>
#include <commctrl.h>
#include "fullscreen_request.h"
#include "../core/api_json.h"
#include "../../tools/transport/asb_automation.h"
#include "vm_integration.h"
#include "vm_agent.h"
#include "hcs_vm.h"
#include "ui.h"
#include "resource.h"
#include "gpu_broker.h"
#include "agent_overlay.h"
#include "viewer_chrome.h"
#include "winui_host.h"
#include "app_logo.h"
#include "asb_events.h"
#include "headless_vm.h"

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "avrt.lib")
#pragma comment(lib, "ole32.lib")

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif


/* ---- Hyper-V socket definitions ---- */

#define AF_HYPERV       34
#define HV_PROTOCOL_RAW 1

typedef struct _SOCKADDR_HV {
    ADDRESS_FAMILY Family;
    USHORT Reserved;
    GUID VmId;
    GUID ServiceId;
} SOCKADDR_HV;

/* These three are superseded by hcs_service_guid(os_type, port, ...) — kept
   for grep. Windows VMs reach byte-identical GUIDs via the helper; Linux
   VMs reach vsock-template GUIDs. */
static const GUID FRAME_SERVICE_GUID =
    { 0xa5b0cafe, 0x0002, 0x4000, { 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01 } };

/* Input channel service GUID — connects to agent for SendInput injection */
static const GUID INPUT_SERVICE_GUID =
    { 0xa5b0cafe, 0x0003, 0x4000, { 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01 } };


/* ---- Frame protocol constants ---- */

#define FRAME_MAGIC         0x52465341  /* "ASFR" little-endian */
#define DEFAULT_WIDTH       1920
#define DEFAULT_HEIGHT      1080
#define MAX_DIRTY_RECTS     64
#define MAX_FRAME_DATA_SIZE (DISPLAY_MAX_WIDTH * DISPLAY_MAX_HEIGHT * 4)

/* ---- Window messages ---- */

#define WM_VM_DISPLAY_CLOSED    (WM_APP + 5)
#define WM_IDD_FRAME_READY      (WM_USER + 100)
#define WM_IDD_TITLE_CHANGED    (WM_USER + 110)
#define WM_IDD_FOCUS            (WM_USER + 101)
#define WM_IDD_INPUT_READY      (WM_USER + 102)
#define WM_IDD_CURSOR_CHANGED   (WM_USER + 103)
#define WM_IDD_DISPLAY_SIZE     (WM_USER + 104)
#define WM_IDD_TAKE_CONTROL     (WM_USER + 105)
#define WM_IDD_SWITCH_FOCUS     (WM_APP + 112)
#define WM_IDD_CLIPBOARD_READY  (WM_USER + 106)
#define WM_IDD_FULLSCREEN       (WM_USER + 107)
#define WM_IDD_VIEWER_OPTIONS   (WM_USER + 108)
#define WM_IDD_LOG              (WM_USER + 111) /* lParam: malloc'd line, freed by the handler */

/* Timer for Present cadence when no frames arrive */
#define IDT_PRESENT     2001
#define PRESENT_MS      16   /* ~60 fps */

/* Debug log window */
#define IDC_LOG_LIST      3001
#define MAX_LOG_LINES     200
#define LOG_WINDOW_W      800
#define LOG_WINDOW_H      300

/* ---- HLSL shaders (inline strings) ---- */

static const char g_vs_hlsl[] =
    "struct VS_OUT { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };\n"
    "VS_OUT main(uint id : SV_VertexID) {\n"
    "    VS_OUT o;\n"
    "    o.uv = float2((id << 1) & 2, id & 2);\n"
    "    o.pos = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);\n"
    "    return o;\n"
    "}\n";

static const char g_ps_hlsl[] =
    "Texture2D tex : register(t0);\n"
    "SamplerState samp : register(s0);\n"
    "float4 main(float4 pos : SV_POSITION, float2 uv : TEXCOORD0) : SV_TARGET {\n"
    "    return tex.Sample(samp, uv);\n"
    "}\n";

/* ---- Frame header from wire ---- */

#pragma pack(push, 1)
typedef struct FrameHeader {
    UINT32 magic;
    UINT32 width;
    UINT32 height;
    UINT32 stride;
    UINT64 frame_seq;
    UINT32 dirty_rect_count;
} FrameHeader;

/* ---- Cursor header from wire (must match VDD_WIRE_CURSOR_HEADER) ---- */

#define CURSOR_MAGIC        0x52435341  /* "ASCR" little-endian */
#define MAX_CURSOR_SIZE     (256 * 256 * 4 * 2)  /* 2x for MASKED_COLOR double-height */
/* After the pointer enters the viewer, the guest cursor is first moved under it and the
   viewer waits this long for the guest's cursor report before capturing a hidden cursor. */
#define IDD_RELATIVE_SETTLE_MS 150

typedef struct CursorHeader {
    UINT32 magic;
    INT32  x;
    INT32  y;
    UINT32 visible;
    UINT32 shape_updated;
    UINT32 shape_id;
    UINT32 width;
    UINT32 height;
    UINT32 pitch;
    UINT32 xhot;
    UINT32 yhot;
    UINT32 cursor_type;     /* 1=MASKED_COLOR, 2=ALPHA */
    UINT32 shape_data_size;
} CursorHeader;
#pragma pack(pop)

/* ---- Display context ---- */

typedef struct {
    ID3D11Texture2D *texture;
    ID3D11ShaderResourceView *srv;
    IDXGIKeyedMutex *mutex;
    ID3D11Fence *fence;
    UINT64 fence_value;
    UINT64 fence_waiting;
    BOOL ready;
    BOOL acquired;
    ULONGLONG screenshot_yielded;
} IddSharedSlot;

struct VmDisplayIdd {
    AsbInputSession *input;
    UINT64       vm_id;
    UINT_PTR     token;
    wchar_t      vm_name[256];     /* copy of vm->name for safe logging after VM teardown */
    GUID         runtime_id;       /* copy of vm->runtime_id for safe HvSocket after teardown */
    wchar_t      os_type[32];      /* copy of vm->os_type for picking the service GUID variant */
    wchar_t      gpu_id[512];
    HINSTANCE    hInstance;
    HWND         main_hwnd;
    HWND         hwnd;
    volatile BOOL open;
    volatile BOOL stop;
    volatile LONG fullscreen;
    BOOL fullscreen_pinned;
    BOOL fullscreen_entry_active,fullscreen_close_pending;
    HWND fullscreen_dialog;
    BOOL fullscreen_override;
    UINT saved_fullscreen_width, saved_fullscreen_height;
    UINT fullscreen_target_width, fullscreen_target_height;
    HMONITOR fullscreen_monitor;
    BOOL fullscreen_fitting;
    WINDOWPLACEMENT windowed_placement;
    LONG_PTR windowed_style;

    /* D3D11 */
    ID3D11Device            *device;
    ID3D11DeviceContext     *ctx;
    IDXGISwapChain          *swap_chain;
    UINT                    swap_flags;
    HANDLE                  present_event;
    BOOL                    present_ready;
    BOOL                    render_pending;
    volatile LONG           render_requested;
    volatile LONG           resize_requested;
    volatile LONG           gpu_refresh_requested;
    CONDITION_VARIABLE      gpu_refresh_done;
    volatile LONG           rendered_size;
    BOOL                    title_muted;
    ID3D11RenderTargetView  *rtv;
    ID3D11Texture2D         *frame_tex;
    ID3D11ShaderResourceView *frame_srv;
    ID3D11VertexShader      *vs;
    ID3D11PixelShader       *ps;
    ID3D11SamplerState      *sampler;
    AgentOverlay           *agent_overlay;
    UINT                    pending_agent_command;
    UINT32                  pending_agent_work;
    IddSharedSlot            shared_slots[DISPLAY_GPU_SLOTS];
    int                     shared_front;
    int                     shared_pending;
    UINT64                  shared_session;
    BOOL                    shared_offered;
    BOOL                    shared_rejected;
    BOOL                    shared_ready;
    BOOL                    shared_disabled;
    BOOL                    shared_resize;
    BOOL                    windows_cpu_resize;
    BOOL                    explicit_size_request;
    BOOL                    windows_control_disabled;
    AsbDisplayResizeState    windows_resize_state;
    BOOL                    shared_refresh;
    BOOL                    shared_screenshot;
    UINT                    shared_refresh_rate;
    UINT                    shared_width;
    UINT                    shared_height;
    UINT                    display_width;
    UINT                    display_height;
    UINT                    guest_size_mode;
    UINT                    size_mode;
    UINT                    saved_windowed_width;
    UINT                    saved_windowed_height;
    BOOL                    windowed_unavailable_reported;
    DisplayGpuPacket        size_request;
    ULONGLONG               size_reconnect_until;
    BOOL                    size_follow_pending;
    BOOL                    size_update_pending;
    SOCKET                  frame_socket;
    UINT                    shared_next;
    HANDLE                  shared_thread;
    HANDLE                  shared_wake;
    HANDLE                  shared_fence_event;
    ID3D11DeviceContext4    *shared_context;
    BOOL                    software_renderer;
    ULONGLONG               render_retry_at;

    /* Frame buffer (CPU-side, updated by recv thread) */
    BYTE          *frame_buf;
    UINT           frame_width;
    UINT           frame_height;
    UINT           frame_stride;
    CRITICAL_SECTION frame_cs;
    volatile BOOL  frame_dirty;

    /* Input forwarding */
    volatile SOCKET input_socket;   /* input socket for keyboard/mouse forwarding */
    SRWLOCK        input_lock;
    volatile LONG  keyboard_version;
    volatile LONG  mouse_version;
    volatile BOOL  frame_connected;
    BOOL           relative_mouse;
    volatile BOOL  input_sizing;
    UINT           mouse_buttons;
    BOOL           raw_absolute_valid;
    HANDLE         raw_absolute_device;
    POINT          raw_absolute_position;
    BOOL           mouse_sync_pending;
    UINT32         mouse_sync_id;
    ULONGLONG      mouse_sync_deadline;
    POINT          mouse_sync_origin;
    SOCKET         mouse_sync_socket;
    volatile LONG  agent_control;
    volatile LONG  agent_x, agent_y;
    LONG           agent_waiting, agent_finished;
    BOOL           mouse_in;        /* TRUE while cursor is inside the render area */
    BOOL           tracking;        /* TrackMouseEvent active */
    /* The guest reports its cursor hidden whenever it is on another guest monitor, e.g. the
       Remote Windows private display after a shared window was used. Relative capture is
       only valid once an absolute move has put the guest cursor back on this display. */
    BOOL           pointer_placed;  /* guest cursor moved under the pointer since it entered */
    ULONGLONG      relative_after;  /* earliest tick a hidden cursor may be captured */

    /* Keyboard hotkey handling */
    wchar_t        vhdx_path[MAX_PATH]; /* copy of vm->vhdx_path for settings file */
    volatile BOOL  transmit_hotkeys; /* TRUE = capture host hotkeys + send to guest */
    volatile BOOL  input_focused;    /* TRUE while our top-level window is active */
    HHOOK          kbd_hook;          /* WH_KEYBOARD_LL handle, NULL when not installed */
    /* Legacy keys use VK indices; physical keys use scan/E0 or 512 + function VK. */
    BYTE           held_down[768];
    InputPacket    held_keys[768];
    BYTE           hook_routes[768];
    BOOL           input_menu_active;

    /* Guest cursor */
    HCURSOR        guest_cursor;    /* current cursor created from guest bitmap */
    UINT32         cursor_shape_id; /* tracks which shape is current */
    BOOL           cursor_visible;  /* guest cursor visibility */

    /* Debug log window (separate top-level window) */
    HWND           log_hwnd;        /* top-level log window */
    HWND           log_list_hwnd;   /* listbox inside log window */
    HWND           render_hwnd;     /* child window for D3D11 rendering */
    ViewerChrome  *chrome;
    BOOL            chrome_focused;
    BOOL            chrome_shortcut_down;
    UINT            chrome_modifiers;

    /* Clipboard and audio: the VM's shared integration services (vm_integration.c) */
    VmIntegration   *integration;
    uint32_t         clip_client;
    BOOL             share_clipboard;
    volatile BOOL    audio_muted;      /* cache of the VM-wide mute */

    /* Threads */
    HANDLE         recv_thread;
    HANDLE         window_thread;
};

/* ---- Forward declarations ---- */

static LRESULT CALLBACK idd_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
static DWORD WINAPI     idd_window_thread_proc(LPVOID param);
static DWORD WINAPI     idd_recv_thread_proc(LPVOID param);
static void d3d_resize_swap_chain(VmDisplayIdd *d);
static void d3d_render_frame(VmDisplayIdd *d);
static void d3d_recover(VmDisplayIdd *d);
static void d3d_refresh_gpu(VmDisplayIdd *d);
static void idd_request_render(VmDisplayIdd *d, BOOL resize);
static void idd_update_relative_mouse(VmDisplayIdd *d);
static void idd_resume_absolute_mouse(VmDisplayIdd *d, const InputPacket *reply);
static void idd_switch_focus(VmDisplayIdd *d);
static void idd_poll_mouse_position(VmDisplayIdd *d);
static BOOL idd_send_size_request(VmDisplayIdd *d, SOCKET s);
static void idd_update_display_size(VmDisplayIdd *d, BOOL follow);
static void idd_enable_dark_menus(HWND hwnd);
static UINT idd_chrome_menu_items(void *context, UINT which, ViewerChromeMenuItem *items, UINT capacity);

/* ---- Window class ---- */

static const wchar_t *IDD_DISPLAY_CLASS = L"AppSandboxIddDisplay";
static const wchar_t *IDD_RENDER_CLASS  = L"AppSandboxIddRender";
static const wchar_t *IDD_LOG_CLASS     = L"AppSandboxIddLog";

/* Power / View menu commands (AppSandbox-kco.2). The window menu is stock; these IDs only reach
   idd_command from the title-bar dropdowns and the fullscreen Viewer options menu. Keep
   IDM_SEND_SAS first and IDM_SHOW_LOG last: the chrome's WM_COMMAND accepts exactly that range. */
enum {
    IDM_SEND_SAS = 0x1000, IDM_POWER_SHUTDOWN, IDM_POWER_STOP, IDM_CLOSE_WINDOW,
    IDM_MODE_RESIZE_GUEST, IDM_MODE_RESIZE_WINDOW, IDM_MODE_FIXED, IDM_SCALE_TO_FIT, IDM_RESIZE_HINT,
    IDM_FULLSCREEN, IDM_PIN_CONTROLS,
    IDM_SHARE_CLIPBOARD, IDM_XMIT_HOTKEYS, IDM_AUDIO_MUTE, IDM_AUTO_DISPLAYS,
    IDM_SHOW_LOG
};
static BOOL g_idd_class_registered;
static WNDPROC g_orig_listbox_proc;
static SRWLOCK g_mouse_capture_lock = SRWLOCK_INIT;
static HWND g_mouse_capture_hwnd;

/* Listbox subclass — handles Ctrl+A / Ctrl+C */
static LRESULT CALLBACK idd_log_listbox_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_KEYDOWN && (GetKeyState(VK_CONTROL) & 0x8000)) {
        if (wp == 'C') {
            LRESULT sel_count = SendMessageW(hwnd, LB_GETSELCOUNT, 0, 0);
            if (sel_count > 0) {
                int *indices = (int *)HeapAlloc(GetProcessHeap(), 0, (SIZE_T)sel_count * sizeof(int));
                if (indices) {
                    LRESULT i;
                    SIZE_T total = 0;
                    wchar_t *text;
                    SendMessageW(hwnd, LB_GETSELITEMS, (WPARAM)sel_count, (LPARAM)indices);
                    for (i = 0; i < sel_count; i++)
                        total += (SIZE_T)SendMessageW(hwnd, LB_GETTEXTLEN, (WPARAM)indices[i], 0) + 2;
                    total++;
                    text = (wchar_t *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, total * sizeof(wchar_t));
                    if (text) {
                        wchar_t *p = text;
                        for (i = 0; i < sel_count; i++) {
                            LRESULT len = SendMessageW(hwnd, LB_GETTEXT, (WPARAM)indices[i], (LPARAM)p);
                            p += len;
                            *p++ = L'\r'; *p++ = L'\n';
                        }
                        if (OpenClipboard(hwnd)) {
                            HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, (SIZE_T)(p - text + 1) * sizeof(wchar_t));
                            if (hMem) {
                                void *dst = GlobalLock(hMem);
                                if (dst) {
                                    memcpy(dst, text, (SIZE_T)(p - text + 1) * sizeof(wchar_t));
                                    GlobalUnlock(hMem);
                                    EmptyClipboard();
                                    SetClipboardData(CF_UNICODETEXT, hMem);
                                } else {
                                    GlobalFree(hMem);
                                }
                            }
                            CloseClipboard();
                        }
                        HeapFree(GetProcessHeap(), 0, text);
                    }
                    HeapFree(GetProcessHeap(), 0, indices);
                }
            }
            return 0;
        }
        if (wp == 'A') {
            LRESULT cnt = SendMessageW(hwnd, LB_GETCOUNT, 0, 0);
            SendMessageW(hwnd, LB_SELITEMRANGE, TRUE, MAKELPARAM(0, (WORD)(cnt - 1)));
            return 0;
        }
    }
    return CallWindowProcW(g_orig_listbox_proc, hwnd, msg, wp, lp);
}

/* Log window proc — resizes listbox child to fill the window */
static LRESULT CALLBACK idd_log_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    static HBRUSH s_dark_brush = NULL;

    switch (msg) {
    case WM_SIZE: {
        HWND list = GetDlgItem(hwnd, IDC_LOG_LIST);
        if (list) {
            RECT rc;
            GetClientRect(hwnd, &rc);
            MoveWindow(list, 0, 0, rc.right, rc.bottom, TRUE);
        }
        return 0;
    }
    case WM_CTLCOLORLISTBOX:
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORBTN: {
        /* Match AppSandbox #log-panel: --ctrl-bg #2d2d2d, text #ccc */
        HDC hdc = (HDC)wp;
        SetTextColor(hdc, RGB(204, 204, 204));
        SetBkColor(hdc, RGB(45, 45, 45));
        if (!s_dark_brush) s_dark_brush = CreateSolidBrush(RGB(45, 45, 45));
        return (LRESULT)s_dark_brush;
    }
    case WM_CLOSE:
        /* Just hide — the main IDD window owns the lifecycle */
        ShowWindow(hwnd, SW_HIDE);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

/* Render child window proc — forwards input + paint to parent for handling */
static LRESULT CALLBACK idd_render_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        /* Validate this window's update region; repaint once for expose/resize
           (rendering is otherwise push-driven by received frames). */
        PAINTSTRUCT ps;
        BeginPaint(hwnd, &ps);
        EndPaint(hwnd, &ps);
        SendMessageW(GetParent(hwnd), WM_IDD_FRAME_READY, 0, 0);
        return 0;
    }
    case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: case WM_MBUTTONDOWN:
        if (GetFocus() != hwnd) SetFocus(hwnd);
        return SendMessageW(GetParent(hwnd), msg, wp, lp);
    case WM_MOUSEMOVE:
    case WM_LBUTTONUP:
    case WM_RBUTTONUP:
    case WM_MBUTTONUP:
    case WM_MOUSEWHEEL:
    case WM_MOUSELEAVE:
    case WM_KEYDOWN: case WM_KEYUP:
    case WM_SYSKEYDOWN: case WM_SYSKEYUP:
    case WM_SETCURSOR:
        return SendMessageW(GetParent(hwnd), msg, wp, lp);
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void ensure_idd_class(HINSTANCE hInst)
{
    WNDCLASSEXW wc;
    if (g_idd_class_registered) return;
    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize        = sizeof(wc);
    wc.style         = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc   = idd_wnd_proc;
    wc.hInstance     = hInst;
    wc.hIcon         = LoadIconW(hInst, MAKEINTRESOURCEW(IDI_APPSANDBOX));
    wc.hIconSm       = LoadIconW(hInst, MAKEINTRESOURCEW(IDI_APPSANDBOX));
    wc.hCursor       = LoadCursorW(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.lpszClassName = IDD_DISPLAY_CLASS;
    RegisterClassExW(&wc);

    /* Render child — D3D11 swap chain targets this window.
       hCursor=NULL so WM_SETCURSOR can set the guest cursor. */
    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize        = sizeof(wc);
    wc.style         = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc   = idd_render_proc;
    wc.hInstance     = hInst;
    wc.hCursor       = NULL;
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.lpszClassName = IDD_RENDER_CLASS;
    RegisterClassExW(&wc);

    /* Separate log window — dark background to match AppSandbox main window */
    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize        = sizeof(wc);
    wc.lpfnWndProc   = idd_log_proc;
    wc.hInstance     = hInst;
    wc.hIcon         = LoadIconW(hInst, MAKEINTRESOURCEW(IDI_APPSANDBOX));
    wc.hIconSm       = LoadIconW(hInst, MAKEINTRESOURCEW(IDI_APPSANDBOX));
    wc.hCursor       = LoadCursorW(NULL, IDC_ARROW);
    wc.hbrBackground = CreateSolidBrush(RGB(30, 30, 30));
    wc.lpszClassName = IDD_LOG_CLASS;
    RegisterClassExW(&wc);

    g_idd_class_registered = TRUE;
}



/* ---- Debug log panel ---- */

static void idd_log_append(VmDisplayIdd *d, const wchar_t *buf)
{
    LRESULT count;

    if (!d->log_list_hwnd) return;
    count = SendMessageW(d->log_list_hwnd, LB_ADDSTRING, 0, (LPARAM)buf);

    /* Trim old entries */
    while (count > MAX_LOG_LINES) {
        SendMessageW(d->log_list_hwnd, LB_DELETESTRING, 0, 0);
        count--;
    }

    /* Scroll to bottom and force repaint even when not focused */
    SendMessageW(d->log_list_hwnd, LB_SETTOPINDEX, (WPARAM)(count - 1), 0);
    UpdateWindow(d->log_list_hwnd);
}

/* Callable from any thread, with any lock held. Only the viewer window thread touches
   the log list directly; other threads post a copy. A synchronous cross-thread send
   deadlocked natively: the render thread logged from d3d_resize_swap_chain() while
   holding frame_cs, and the viewer thread (in the modal size loop) was waiting for
   frame_cs in its IDT_PRESENT timer, so the viewer stopped responding mid-resize. */
static void idd_log(VmDisplayIdd *d, const wchar_t *fmt, ...)
{
    wchar_t buf[512];
    va_list ap;

    if (!d || !d->log_list_hwnd || d->stop) return;

    va_start(ap, fmt);
    vswprintf_s(buf, 512, fmt, ap);
    va_end(ap);

    if (GetWindowThreadProcessId(d->log_list_hwnd, NULL) == GetCurrentThreadId()) {
        idd_log_append(d, buf);
    } else {
        HWND viewer = d->hwnd; /* NULL would post to this thread's own queue */
        wchar_t *line = viewer ? _wcsdup(buf) : NULL;
        if (line && !PostMessageW(viewer, WM_IDD_LOG, 0, (LPARAM)line)) free(line);
    }
}

/* ---- Send input packet to guest ---- */

static BOOL send_input_locked(VmDisplayIdd *d,UINT32 type,UINT32 p1,UINT32 p2,UINT32 p3)
{
    if (!d->input) return FALSE;
    if (d->fullscreen_entry_active &&
        !((type==INPUT_KEY || type==INPUT_KEY_PHYSICAL) && (p3&INPUT_KEY_UP)) &&
        !(type==INPUT_MOUSE_BUTTON && !p2)) return FALSE;
    if (type==ASB_INPUT_USER_GRANT || type==ASB_INPUT_USER_REVOKE || type==ASB_INPUT_USER_CANCEL)
        return !asb_input_control(d->input,type,p1);
    InputPacket packet={INPUT_MAGIC,type,p1,p2,p3};
    DWORD error=asb_input_send(d->input,FALSE,0,&packet);
    return !error || error==ERROR_ACCESS_DENIED;
}

static void send_input(VmDisplayIdd *d, UINT32 type, UINT32 p1, UINT32 p2, UINT32 p3)
{
    AcquireSRWLockExclusive(&d->input_lock);
    send_input_locked(d, type, p1, p2, p3);
    ReleaseSRWLockExclusive(&d->input_lock);
}

static BOOL idd_clip_mouse(VmDisplayIdd *d)
{
    RECT rc;
    if (!GetClientRect(d->render_hwnd, &rc) || IsRectEmpty(&rc)) return FALSE;
    MapWindowPoints(d->render_hwnd, NULL, (POINT *)&rc, 2);
    return ClipCursor(&rc);
}

static void idd_cancel_mouse_sync(VmDisplayIdd *d)
{
    POINT point;
    if (!d->mouse_sync_pending) return;
    d->mouse_sync_pending = FALSE;
    if (GetForegroundWindow() == d->hwnd && GetCursorPos(&point) &&
        WindowFromPoint(point) == d->render_hwnd)
        SetCursor(!d->cursor_visible ? NULL :
                  d->guest_cursor ? d->guest_cursor : LoadCursorW(NULL, IDC_ARROW));
}

static BOOL idd_guest_focused(VmDisplayIdd *d)
{
    HWND focus = GetFocus();
    if (viewer_chrome_has_focus(d->chrome)) return FALSE;
    return focus == d->hwnd || (d->render_hwnd &&
        (focus == d->render_hwnd || IsChild(d->render_hwnd, focus)));
}

static BOOL idd_chrome_shortcut(VmDisplayIdd *d, UINT key, BOOL up)
{
    if (key != VK_F6 || !d->chrome) return FALSE;
    if (up) {
        BOOL consumed = d->chrome_shortcut_down;
        d->chrome_shortcut_down = FALSE;
        return consumed;
    }
    if (d->chrome_shortcut_down) return TRUE;
    if (d->fullscreen || d->fullscreen_entry_active || d->stop ||
        GetForegroundWindow() != d->hwnd ||
        (!(d->chrome_modifiers & 3) && !(GetKeyState(VK_CONTROL) & 0x8000)) ||
        (!(d->chrome_modifiers & 12) && !(GetKeyState(VK_SHIFT) & 0x8000)))
        return FALSE;
    d->chrome_shortcut_down = TRUE;
    PostMessageW(d->hwnd, WM_IDD_SWITCH_FOCUS, 0, 0);
    return TRUE;
}

static void idd_update_relative_mouse(VmDisplayIdd *d)
{
    POINT pt = {0};
    BOOL active = !d->stop && d->frame_connected && d->agent_control!=ASB_CONTROL_AGENT &&
                   d->mouse_version >= INPUT_MOUSE_VERSION &&
                   d->input_socket != INVALID_SOCKET && d->input_focused &&
                   !d->input_menu_active && idd_guest_focused(d) && !d->input_sizing && !d->fullscreen_entry_active &&
                   GetForegroundWindow() == d->hwnd && !IsIconic(d->hwnd) &&
                   GetCursorPos(&pt) && WindowFromPoint(pt) == d->render_hwnd;
    BOOL capture = active && !d->cursor_visible && d->pointer_placed &&
                   GetTickCount64() >= d->relative_after;
    BOOL sync_absolute = FALSE;
    if (!active || capture) idd_cancel_mouse_sync(d);
    AcquireSRWLockExclusive(&g_mouse_capture_lock);
    if (capture == d->relative_mouse &&
        (!capture || g_mouse_capture_hwnd == d->hwnd)) {
        ReleaseSRWLockExclusive(&g_mouse_capture_lock);
        return;
    }
    if (capture) {
        RAWINPUTDEVICE mouse = { 0x01, 0x02, 0, d->hwnd };
        d->relative_mouse = FALSE;
        if (RegisterRawInputDevices(&mouse, 1, sizeof(mouse))) {
            if (idd_clip_mouse(d)) {
                g_mouse_capture_hwnd = d->hwnd;
                d->relative_mouse = TRUE;
                d->mouse_in = TRUE;
                d->raw_absolute_valid = FALSE;
                SetCursor(NULL);
            } else {
                mouse.dwFlags = RIDEV_REMOVE;
                mouse.hwndTarget = NULL;
                RegisterRawInputDevices(&mouse, 1, sizeof(mouse));
            }
        }
    } else {
        if (g_mouse_capture_hwnd == d->hwnd) {
            sync_absolute = d->relative_mouse && active && d->cursor_visible;
            RAWINPUTDEVICE mouse = { 0x01, 0x02, RIDEV_REMOVE, NULL };
            RegisterRawInputDevices(&mouse, 1, sizeof(mouse));
            ClipCursor(NULL);
            g_mouse_capture_hwnd = NULL;
        }
        d->relative_mouse = FALSE;
        d->raw_absolute_valid = FALSE;
    }
    ReleaseSRWLockExclusive(&g_mouse_capture_lock);
    if (sync_absolute && d->frame_width && d->frame_height) {
        if (d->mouse_version >= INPUT_MOUSE_VERSION) {
            if (++d->mouse_sync_id == 0) ++d->mouse_sync_id;
            d->mouse_sync_origin = pt;
            d->mouse_sync_deadline = GetTickCount64() + 250;
            AcquireSRWLockExclusive(&d->input_lock);
            d->mouse_sync_socket = d->input_socket;
            d->mouse_sync_pending = send_input_locked(d, INPUT_MOUSE_POSITION_QUERY,
                                                      d->mouse_sync_id, 0, 0);
            ReleaseSRWLockExclusive(&d->input_lock);
            if (d->mouse_sync_pending) {
                SetCursor(NULL);
                return;
            }
        }
        idd_resume_absolute_mouse(d, NULL);
    }
}

static void idd_flush_mouse_buttons(VmDisplayIdd *d)
{
    for (UINT button = INPUT_BTN_LEFT; button <= INPUT_BTN_MIDDLE; button++) {
        if (d->mouse_buttons & (1u << button))
            send_input(d, INPUT_MOUSE_BUTTON, button, 0, 0);
    }
    d->mouse_buttons = 0;
    if (GetCapture() == d->render_hwnd) ReleaseCapture();
}

/* All persistent preferences share the backend's atomic update path. */
static void idd_display_settings_load(VmDisplayIdd *d)
{
    AsbDisplaySettings settings;
    HRESULT hr = asb_vm_get_display_settings((AsbVm)asb_find_vm_by_id(d->vm_id), &settings);
    d->transmit_hotkeys = FALSE;
    d->share_clipboard = TRUE;
    d->saved_windowed_width = 1920;
    d->saved_windowed_height = 1080;
    d->size_mode = DISPLAY_SIZE_GUEST; /* Match is never persisted. */
    d->fullscreen_override = FALSE;
    d->saved_fullscreen_width = d->fullscreen_target_width = 1920;
    d->saved_fullscreen_height = d->fullscreen_target_height = 1080;
    d->fullscreen_pinned = FALSE;
    if (SUCCEEDED(hr)) {
        d->transmit_hotkeys = settings.transmit_keyboard_hotkeys;
        d->share_clipboard = settings.share_clipboard;
        d->saved_windowed_width = settings.resolution.windowed_width;
        d->saved_windowed_height = settings.resolution.windowed_height;
        d->fullscreen_override = settings.resolution.fullscreen_override;
        d->saved_fullscreen_width = settings.resolution.fullscreen_width;
        d->saved_fullscreen_height = settings.resolution.fullscreen_height;
        d->fullscreen_pinned = settings.fullscreen_pinned;
    } else idd_log(d, L"Could not read viewer settings; using defaults.");
}

/* ==================================================================
 * Keyboard hotkey capture
 * ================================================================== */

/* Host shortcuts withheld from the guest in Default mode.
   alt_down reflects GetKeyState(VK_MENU) in the window procedure. */
static BOOL idd_is_reserved_hotkey(DWORD vk, BOOL alt_down)
{
    switch (vk) {
    case VK_LWIN:
    case VK_RWIN:
    case VK_SNAPSHOT:   /* PrintScreen */
    case VK_APPS:       /* Menu / context key */
        return TRUE;
    case VK_TAB:
        return alt_down;                                  /* Alt+Tab */
    case VK_ESCAPE:
        /* Alt+Esc / Ctrl+Esc. GetAsyncKeyState reads real-time physical state,
           which is reliable both in the wndproc and inside the low-level hook
           (where the synchronized GetKeyState value may not be updated yet). */
        return alt_down || (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
    default:
        return FALSE;
    }
}

/* Forward a key event to the guest and track held state so a later focus
   change can release anything still down. Runs on the window thread only. */
static void idd_forward_key(VmDisplayIdd *d, DWORD vk, DWORD scan, BOOL ext, BOOL up)
{
    if (d->fullscreen_entry_active) return;
    UINT32 type = INPUT_KEY, index = vk;
    InputPacket pkt;
    AcquireSRWLockExclusive(&d->input_lock);
    if (d->keyboard_version == INPUT_KEYBOARD_VERSION) {
        type = INPUT_KEY_PHYSICAL;
        if (vk == VK_PAUSE || vk == VK_CANCEL) { scan = 0; ext = FALSE; }
        /* Windows flags right Shift and Num Lock as extended without a physical E0 prefix. */
        if (scan == 0x36 || scan == 0x45) ext = FALSE;
        if (vk == VK_PACKET || scan > 255) goto done;
        if (scan == 0 && vk != VK_CANCEL && vk != VK_PAUSE &&
            vk != VK_SNAPSHOT && vk != VK_SLEEP &&
            !(vk >= VK_BROWSER_BACK && vk <= VK_LAUNCH_APP2)) goto done;
        index = scan ? scan + (ext ? 256 : 0) : 512 + vk;
    }
    pkt.magic = INPUT_MAGIC;
    pkt.type = type;
    pkt.param1 = vk;
    pkt.param2 = scan;
    pkt.param3 = ext ? INPUT_KEY_EXTENDED : 0;
    if (type == INPUT_KEY_PHYSICAL &&
        index < ARRAYSIZE(d->held_down) && d->held_down[index])
        pkt = d->held_keys[index];
    if (type == INPUT_KEY_PHYSICAL && up && (scan == 0xF1 || scan == 0xF2) &&
        !d->held_down[index]) {
        /* Some Korean keyboard drivers report only the key release. */
        if (!send_input_locked(d, pkt.type, pkt.param1, pkt.param2, pkt.param3)) goto done;
        d->held_down[index] = 1;
        d->held_keys[index] = pkt;
    }
    if (up) pkt.param3 |= INPUT_KEY_UP;
    if (send_input_locked(d, pkt.type, pkt.param1, pkt.param2, pkt.param3) &&
        index < ARRAYSIZE(d->held_down)) {
        d->held_down[index] = !up;
        if (!up) d->held_keys[index] = pkt;
    }
done:
    ReleaseSRWLockExclusive(&d->input_lock);
}

/* Send key-up for every key we believe is still held in the guest, then
   clear tracking. Called when our window loses activation, when Transmit
   mode is turned off, and on teardown. */
static void idd_flush_held_keys(VmDisplayIdd *d)
{
    AcquireSRWLockExclusive(&d->input_lock);
    for (int i = 0; i < ARRAYSIZE(d->held_down); i++) {
        if (d->held_down[i]) {
            const InputPacket *pkt = &d->held_keys[i];
            send_input_locked(d, pkt->type, pkt->param1, pkt->param2,
                              pkt->param3 | INPUT_KEY_UP);
            d->held_down[i] = 0;
        }
    }
    ReleaseSRWLockExclusive(&d->input_lock);
}

/* Thread-local owner: a WH_KEYBOARD_LL callback runs on the thread that
   installed it (our window thread), so this resolves each display's context
   without a global registry, keeping multiple displays independent. */
static __declspec(thread) VmDisplayIdd *t_hook_display;

enum { KEY_ROUTE_HOST = 1, KEY_ROUTE_GUEST, KEY_ROUTE_BOTH };

static BOOL idd_is_modifier(DWORD vk)
{
    return vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU ||
           (vk >= VK_LSHIFT && vk <= VK_RMENU);
}

static LRESULT CALLBACK idd_ll_keyboard_proc(int code, WPARAM wp, LPARAM lp)
{
    VmDisplayIdd *d = t_hook_display;
    if (code == HC_ACTION && d && !d->stop) {
        const KBDLLHOOKSTRUCT *k = (const KBDLLHOOKSTRUCT *)lp;
        BOOL up = (wp == WM_KEYUP || wp == WM_SYSKEYUP);
        BOOL ext = (k->flags & LLKHF_EXTENDED) != 0;
        /* Transmit mode can consume modifiers before this STA receives key messages. */
        UINT bit = k->vkCode == VK_LCONTROL ? 1 : k->vkCode == VK_RCONTROL ? 2 :
            k->vkCode == VK_LSHIFT ? 4 : k->vkCode == VK_RSHIFT ? 8 : 0;
        if (up) d->chrome_modifiers &= ~bit;
        else d->chrome_modifiers |= bit;
        if (idd_chrome_shortcut(d, k->vkCode, up)) return 1;
        BOOL focused = !d->fullscreen_entry_active && d->input_focused &&
            GetForegroundWindow() == d->hwnd && idd_guest_focused(d);
        if (d->keyboard_version != INPUT_KEYBOARD_VERSION) {
            if (focused && d->transmit_hotkeys) {
                idd_forward_key(d, k->vkCode, k->scanCode, ext, up);
                return 1;
            }
        } else {
            DWORD scan = (k->vkCode == VK_PAUSE || k->vkCode == VK_CANCEL)
                         ? 0 : k->scanCode;
            if (scan == 0x36 || scan == 0x45) ext = FALSE;
            if (scan > 255 || k->vkCode > 255) return CallNextHookEx(NULL, code, wp, lp);
            UINT index = scan ? scan + (ext ? 256 : 0) : 512 + k->vkCode;
            BYTE route = d->hook_routes[index];
            BOOL pulse = k->vkCode == VK_PAUSE || k->vkCode == VK_CANCEL;
            if (!focused || d->input_menu_active) {
                d->hook_routes[index] = up || pulse ? 0 : KEY_ROUTE_HOST;
                return CallNextHookEx(NULL, code, wp, lp);
            }
            if (!route) {
                if (up && scan != 0xF1 && scan != 0xF2)
                    return CallNextHookEx(NULL, code, wp, lp);
                if (d->transmit_hotkeys) {
                    route = KEY_ROUTE_GUEST;
                } else if (idd_is_reserved_hotkey(k->vkCode, (k->flags & LLKHF_ALTDOWN) != 0) ||
                           (GetAsyncKeyState(VK_LWIN) & 0x8000) ||
                           (GetAsyncKeyState(VK_RWIN) & 0x8000)) {
                    route = KEY_ROUTE_HOST;
                } else {
                    route = idd_is_modifier(k->vkCode) ? KEY_ROUTE_BOTH : KEY_ROUTE_GUEST;
                }
            }
            /* Releases and repeats follow the key-down destination even if modifiers changed. */
            d->hook_routes[index] = up || pulse ? 0 : route;
            if (route != KEY_ROUTE_HOST)
                idd_forward_key(d, k->vkCode, k->scanCode, ext, up);
            if (route == KEY_ROUTE_GUEST) return 1;
        }
    }
    return CallNextHookEx(NULL, code, wp, lp);
}

static void idd_install_kbd_hook(VmDisplayIdd *d)
{
    if (d->kbd_hook) return;
    ZeroMemory(d->hook_routes, sizeof(d->hook_routes));
    AcquireSRWLockShared(&d->input_lock);
    if (d->keyboard_version == INPUT_KEYBOARD_VERSION) {
        for (UINT i = 0; i < ARRAYSIZE(d->held_down); i++)
            if (d->held_down[i]) d->hook_routes[i] = KEY_ROUTE_BOTH;
    }
    ReleaseSRWLockShared(&d->input_lock);
    t_hook_display = d;
    d->kbd_hook = SetWindowsHookExW(WH_KEYBOARD_LL, idd_ll_keyboard_proc,
                                     d->hInstance, 0);
    if (!d->kbd_hook)
        idd_log(d, L"Hotkey hook install failed (err %lu).", GetLastError());
    else
        idd_log(d, L"Hotkey capture enabled.");
}

static void idd_remove_kbd_hook(VmDisplayIdd *d)
{
    d->chrome_modifiers = 0;
    if (d->kbd_hook) {
        UnhookWindowsHookEx(d->kbd_hook);
        d->kbd_hook = NULL;
        idd_log(d, L"Hotkey capture disabled.");
    }
    t_hook_display = NULL;
}

static void idd_update_kbd_hook(VmDisplayIdd *d)
{
    if (!d->stop && !d->fullscreen_entry_active && (d->transmit_hotkeys || d->keyboard_version == INPUT_KEYBOARD_VERSION))
        idd_install_kbd_hook(d);
    else
        idd_remove_kbd_hook(d);
}

/* Compute letterboxed/pillarboxed viewport within client rect */
static void compute_letterbox(UINT client_w, UINT client_h,
                              UINT frame_w, UINT frame_h,
                              float *out_x, float *out_y,
                              float *out_w, float *out_h)
{
    float scale_x, scale_y, scale;
    if (client_w == 0 || client_h == 0 || frame_w == 0 || frame_h == 0) {
        *out_x = 0; *out_y = 0; *out_w = 0; *out_h = 0;
        return;
    }
    scale_x = (float)client_w / (float)frame_w;
    scale_y = (float)client_h / (float)frame_h;
    scale = scale_x < scale_y ? scale_x : scale_y;
    *out_w = (float)frame_w * scale;
    *out_h = (float)frame_h * scale;
    *out_x = ((float)client_w - *out_w) * 0.5f;
    *out_y = ((float)client_h - *out_h) * 0.5f;
}

/* Map window client coordinates to VM framebuffer coordinates */
static void window_to_vm_coords(HWND hwnd, int wx, int wy,
                                 UINT vm_w, UINT vm_h, BOOL normalized,
                                 UINT *vx, UINT *vy)
{
    RECT rc;
    float vp_x, vp_y, vp_w, vp_h;
    float local_x, local_y;

    GetClientRect(hwnd, &rc);
    compute_letterbox((UINT)rc.right, (UINT)rc.bottom, vm_w, vm_h,
                      &vp_x, &vp_y, &vp_w, &vp_h);

    if (vp_w <= 0 || vp_h <= 0) {
        *vx = 0;
        *vy = 0;
        return;
    }

    local_x = ((float)wx - vp_x) / vp_w;
    local_y = ((float)wy - vp_y) / vp_h;

    if (local_x < 0) local_x = 0;
    if (local_y < 0) local_y = 0;
    if (local_x > 1) local_x = 1;
    if (local_y > 1) local_y = 1;
    *vx = (UINT)(local_x * (normalized ? INPUT_MOUSE_ABSOLUTE_MAX : vm_w));
    *vy = (UINT)(local_y * (normalized ? INPUT_MOUSE_ABSOLUTE_MAX : vm_h));
    if (!normalized) {
        if (*vx >= vm_w) *vx = vm_w - 1;
        if (*vy >= vm_h) *vy = vm_h - 1;
    }
}

static BOOL send_mouse_move(VmDisplayIdd *d, int x, int y, UINT frame_size)
{
    UINT width = LOWORD(frame_size), height = HIWORD(frame_size);
    UINT vx, vy;
    BOOL sent;
    if (!width || !height) return FALSE;
    AcquireSRWLockExclusive(&d->input_lock);
    BOOL normalized = d->mouse_version >= INPUT_MOUSE_NORMALIZED_VERSION;
    window_to_vm_coords(d->render_hwnd, x, y, width, height, normalized, &vx, &vy);
    sent = send_input_locked(d, INPUT_MOUSE_MOVE, vx, vy, normalized ? INPUT_MOUSE_NORMALIZED : 0);
    ReleaseSRWLockExclusive(&d->input_lock);
    return sent;
}

static void idd_resume_absolute_mouse(VmDisplayIdd *d, const InputPacket *reply)
{
    POINT point;
    UINT frame_size = (UINT)InterlockedCompareExchange(&d->rendered_size, 0, 0);
    UINT width = LOWORD(frame_size), height = HIWORD(frame_size);
    if (d->stop || !d->frame_connected || !d->input_focused ||
        d->input_menu_active || d->input_sizing || d->relative_mouse ||
        !d->cursor_visible || !width || !height ||
        GetForegroundWindow() != d->hwnd || IsIconic(d->hwnd) ||
        !GetCursorPos(&point) || WindowFromPoint(point) != d->render_hwnd) {
        idd_cancel_mouse_sync(d);
        return;
    }

    if (reply && reply->param1 < width && reply->param2 < height) {
        RECT rc;
        float x, y, vp_width, vp_height;
        LONG dx = point.x - d->mouse_sync_origin.x;
        LONG dy = point.y - d->mouse_sync_origin.y;
        if (GetClientRect(d->render_hwnd, &rc) && !IsRectEmpty(&rc)) {
            compute_letterbox(rc.right, rc.bottom, width, height,
                              &x, &y, &vp_width, &vp_height);
            POINT target = {
                (LONG)(x + (reply->param1 + 0.5f) * vp_width / width) + dx,
                (LONG)(y + (reply->param2 + 0.5f) * vp_height / height) + dy
            };
            if (target.x < (LONG)x) target.x = (LONG)x;
            if (target.y < (LONG)y) target.y = (LONG)y;
            if (target.x >= (LONG)(x + vp_width)) target.x = (LONG)(x + vp_width) - 1;
            if (target.y >= (LONG)(y + vp_height)) target.y = (LONG)(y + vp_height) - 1;
            if (ClientToScreen(d->render_hwnd, &target)) {
                SetCursorPos(target.x, target.y);
                GetCursorPos(&point);
            }
        }
    }
    d->mouse_sync_pending = FALSE;
    ScreenToClient(d->render_hwnd, &point);
    send_mouse_move(d, point.x, point.y, frame_size);
    SetCursor(d->guest_cursor ? d->guest_cursor : LoadCursorW(NULL, IDC_ARROW));
}

static ViewerChromeAgent idd_chrome_agent(const AsbInputStatus *status)
{
    ViewerChromeAgent agent = {
        status->work_id,
        !!(status->flags & ASB_STATUS_AGENT_HAS_CONTROL),
        !!(status->flags & ASB_STATUS_AGENT_WAITING),
        !!(status->flags & ASB_STATUS_AGENT_FINISHED),
        !!(status->flags & (ASB_STATUS_AGENT_HAS_CONTROL | ASB_STATUS_USER_HAS_CONTROL)),
        status->identity, status->vendor, status->model, status->purpose
    };
    return agent;
}

static void idd_switch_focus(VmDisplayIdd *d)
{
    if (d->fullscreen || !d->chrome) return;
    if (viewer_chrome_has_focus(d->chrome)) {
        viewer_chrome_dismiss_flyouts(d->chrome);
        if (d->render_hwnd) SetFocus(d->render_hwnd);
    } else {
        idd_flush_held_keys(d);
        idd_flush_mouse_buttons(d);
        if (viewer_chrome_focus(d->chrome)) d->chrome_focused = TRUE;
    }
    idd_update_relative_mouse(d);
}

static void idd_poll_mouse_position(VmDisplayIdd *d)
{
    InputPacket position_reply={0},packet;
    BOOL received=FALSE,changed=FALSE;
    BOOL chrome_focused = viewer_chrome_has_focus(d->chrome);
    if (d->chrome_focused != chrome_focused) {
        d->chrome_focused = chrome_focused;
        if (chrome_focused) {
            idd_flush_held_keys(d);
            idd_flush_mouse_buttons(d);
        }
        idd_update_relative_mouse(d);
    }
    ULONGLONG now=GetTickCount64();
    if (d->mouse_sync_pending) idd_update_relative_mouse(d);
    AcquireSRWLockExclusive(&d->input_lock);
    AsbInputStatus status;
    asb_input_status(d->input,&status);
    ViewerChromeAgent agent = idd_chrome_agent(&status);
    LONG state=status.flags&ASB_STATUS_AGENT_HAS_CONTROL?ASB_CONTROL_AGENT:
        status.flags&ASB_STATUS_USER_PAUSED?ASB_CONTROL_USER:ASB_CONTROL_AVAILABLE;
    LONG waiting=!!(status.flags&ASB_STATUS_AGENT_WAITING);
    LONG finished=!!(status.flags&ASB_STATUS_AGENT_FINISHED);
    if (waiting!=d->agent_waiting || finished!=d->agent_finished) changed=TRUE;
    d->agent_waiting=waiting;d->agent_finished=finished;
    if (InterlockedExchange(&d->agent_control,state)!=state) {
        changed=TRUE;
        PostMessageW(d->hwnd,WM_IDD_TITLE_CHANGED,0,0);
        PostMessageW(d->hwnd,WM_IDD_INPUT_READY,0,0);
    }
    if (InterlockedExchange(&d->agent_x,(LONG)status.x)!=(LONG)status.x) changed=TRUE;
    if (InterlockedExchange(&d->agent_y,(LONG)status.y)!=(LONG)status.y) changed=TRUE;
    while (asb_input_poll(d->input,&packet)) {
        if (packet.type==INPUT_MOUSE_POSITION_REPLY && d->mouse_sync_pending &&
            d->input_socket==d->mouse_sync_socket && packet.param3==d->mouse_sync_id) {
            position_reply=packet;received=TRUE;
        }
    }
    if (d->pending_agent_command) {
        if (viewer_agent_command_allowed(&agent, d->pending_agent_command, d->pending_agent_work))
            asb_input_control(d->input, d->pending_agent_command, d->pending_agent_work);
        d->pending_agent_command = 0;
    }
    BOOL disconnected=d->input_socket==INVALID_SOCKET;
    ReleaseSRWLockExclusive(&d->input_lock);
    viewer_chrome_set_agent(d->chrome, &agent);
    viewer_chrome_set_fullscreen_available(d->chrome, agent_overlay_is_ready(d->agent_overlay));
    if (disconnected) idd_cancel_mouse_sync(d);
    else if (received) idd_resume_absolute_mouse(d,&position_reply);
    else if (d->mouse_sync_pending && now>=d->mouse_sync_deadline) idd_resume_absolute_mouse(d,NULL);
    if (changed && d->agent_overlay) {
        UINT size=(UINT)InterlockedCompareExchange(&d->rendered_size,0,0);
        agent_overlay_update(d->agent_overlay,d->agent_control,d->agent_x,d->agent_y,
            LOWORD(size),HIWORD(size),d->agent_waiting,d->agent_finished);
    }
}

/* ---- Reliable recv: read exactly `len` bytes ---- */

static BOOL recv_exact(VmDisplayIdd *d, SOCKET s, void *buf, int len, BOOL idle)
{
    char *p = (char *)buf;
    int remaining = len;
    ULONGLONG deadline = GetTickCount64() + 5000;
    while (remaining > 0) {
        fd_set readable;
        struct timeval timeout = {0, 100000};
        int n;
        if (d->stop) return FALSE;
        if (idle && remaining == len && s == d->frame_socket &&
            !idd_send_size_request(d, s)) return FALSE;
        if ((!idle || remaining != len) && GetTickCount64() >= deadline)
            return FALSE;
        FD_ZERO(&readable);
        FD_SET(s, &readable);
        n = select(0, &readable, NULL, NULL, &timeout);
        if (n == SOCKET_ERROR) return FALSE;
        if (n == 0) continue;
        if (idle && remaining == len) deadline = GetTickCount64() + 5000;
        n = recv(s, p, remaining, 0);
        if (n <= 0) return FALSE;
        p += n;
        remaining -= n;
    }
    return TRUE;
}

/* ---- Non-blocking connect with timeout ---- */

static SOCKET connect_to_hv_service(const GUID *vm_runtime_id, const GUID *service_guid, int timeout_ms)
{
    SOCKET s;
    SOCKADDR_HV addr;
    u_long nonblock;
    fd_set wfds, efds;
    struct timeval tv;
    DWORD sock_timeout;
    static const GUID zero_guid = {0};

    if (memcmp(vm_runtime_id, &zero_guid, sizeof(GUID)) == 0)
        return INVALID_SOCKET;

    s = socket(AF_HYPERV, SOCK_STREAM, HV_PROTOCOL_RAW);
    if (s == INVALID_SOCKET) return INVALID_SOCKET;

    /* Non-blocking connect */
    nonblock = 1;
    ioctlsocket(s, FIONBIO, &nonblock);

    memset(&addr, 0, sizeof(addr));
    addr.Family   = AF_HYPERV;
    addr.VmId     = *vm_runtime_id;
    addr.ServiceId = *service_guid;

    if (connect(s, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        if (WSAGetLastError() != WSAEWOULDBLOCK) {
            closesocket(s);
            return INVALID_SOCKET;
        }

        FD_ZERO(&wfds);
        FD_ZERO(&efds);
        FD_SET(s, &wfds);
        FD_SET(s, &efds);
        tv.tv_sec  = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;

        if (select(0, NULL, &wfds, &efds, &tv) <= 0 || FD_ISSET(s, &efds)) {
            closesocket(s);
            return INVALID_SOCKET;
        }
    }

    /* Back to blocking with recv timeout */
    nonblock = 0;
    ioctlsocket(s, FIONBIO, &nonblock);
    sock_timeout = 5000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (char *)&sock_timeout, sizeof(sock_timeout));

    return s;
}

static DWORD WINAPI idd_input_thread_proc(LPVOID param)
{
    VmDisplayIdd *d=param;
    AsbHeadlessTarget target={0};
    target.id=d->vm_id;target.runtime=d->runtime_id;
    wcscpy_s(target.name,ARRAYSIZE(target.name),d->vm_name);
    wcscpy_s(target.os_type,ARRAYSIZE(target.os_type),d->os_type);
    AsbInputSession *input=asb_input_session(&target);
    asb_input_viewer(input,TRUE);
    AcquireSRWLockExclusive(&d->input_lock);
    d->input=input;
    ReleaseSRWLockExclusive(&d->input_lock);
    while (!d->stop) {
        AsbInputStatus status;
        asb_input_status(input,&status);
        AcquireSRWLockExclusive(&d->input_lock);
        BOOL changed=d->input_socket!=status.connection || d->keyboard_version!=(int)status.keyboard_version;
        if (changed) ZeroMemory(d->held_down,sizeof(d->held_down));
        d->input_socket=status.connection;
        d->keyboard_version=status.keyboard_version?status.keyboard_version:1;
        d->mouse_version=status.mouse_version;
        ReleaseSRWLockExclusive(&d->input_lock);
        if (changed) PostMessageW(d->hwnd,WM_IDD_INPUT_READY,0,0);
        Sleep(100);
    }
    AcquireSRWLockExclusive(&d->input_lock);
    d->input=NULL;d->input_socket=INVALID_SOCKET;
    d->keyboard_version=1;d->mouse_version=0;
    ZeroMemory(d->held_down,sizeof(d->held_down));
    ReleaseSRWLockExclusive(&d->input_lock);
    asb_input_viewer(input,FALSE);
    asb_input_release(input);
    PostMessageW(d->hwnd,WM_IDD_INPUT_READY,0,0);
    return 0;
}

/* ==================================================================
 * D3D11 initialization and teardown
 * ================================================================== */

static BOOL d3d_compile_shader(const char *hlsl, const char *entry,
                               const char *target, ID3DBlob **out)
{
    ID3DBlob *errors = NULL;
    HRESULT hr = D3DCompile(hlsl, strlen(hlsl), NULL, NULL, NULL,
                            entry, target, 0, 0, out, &errors);
    if (FAILED(hr)) {
        if (errors) {
            ui_log(L"Shader compile error: %S",
                   (const char *)errors->lpVtbl->GetBufferPointer(errors));
            errors->lpVtbl->Release(errors);
        }
        return FALSE;
    }
    if (errors) errors->lpVtbl->Release(errors);
    return TRUE;
}

typedef struct {
    HANDLE resource;
    GUID vm_id;
    UINT64 process_id;
    UINT64 guest_handle;
    ACCESS_MASK access;
    UINT flags;
} IddDuplicateResource;

C_ASSERT(sizeof(IddDuplicateResource) == 48);
C_ASSERT(sizeof(DisplayGpuPacket) == 68);

static HRESULT idd_shared_unlock(VmDisplayIdd *d, IddSharedSlot *slot)
{
    HRESULT hr = S_OK;
    if (slot->acquired) {
        if (slot->mutex) hr = slot->mutex->lpVtbl->ReleaseSync(slot->mutex, 0);
        else if (slot->fence && d->shared_context) {
            hr = ID3D11DeviceContext4_Signal(d->shared_context, slot->fence, slot->fence_value + 1);
            slot->fence_value += 2;
            d->ctx->lpVtbl->Flush(d->ctx);
        } else hr = E_FAIL;
        slot->acquired = FALSE;
    }
    return hr;
}

static void idd_shared_release(VmDisplayIdd *d)
{
    UINT i;
    for (i = 0; i < DISPLAY_GPU_SLOTS; ++i) {
        IddSharedSlot *slot = &d->shared_slots[i];
        idd_shared_unlock(d, slot);
        if (slot->srv) slot->srv->lpVtbl->Release(slot->srv);
        if (slot->mutex) slot->mutex->lpVtbl->Release(slot->mutex);
        if (slot->fence) ID3D11Fence_Release(slot->fence);
        if (slot->texture) slot->texture->lpVtbl->Release(slot->texture);
        ZeroMemory(slot, sizeof(*slot));
    }
    d->shared_front = -1;
    d->shared_pending = -1;
    d->shared_ready = FALSE;
    if (_wcsicmp(d->os_type, L"windows") != 0) d->shared_resize = FALSE;
    d->shared_refresh = FALSE;
    d->shared_screenshot = FALSE;
    d->shared_refresh_rate = 0;
    if (_wcsicmp(d->os_type, L"windows") != 0)
        ZeroMemory(&d->size_request, sizeof(d->size_request));
    d->shared_next = 0;
    if (d->shared_context) ID3D11DeviceContext4_Release(d->shared_context);
    d->shared_context = NULL;
    if (d->shared_wake) SetEvent(d->shared_wake);
}

static void idd_shared_fail(VmDisplayIdd *d)
{
    d->shared_disabled = TRUE;
    idd_shared_release(d);
    if (d->frame_socket != INVALID_SOCKET) shutdown(d->frame_socket, SD_BOTH);
}

static HRESULT idd_shared_acquire(VmDisplayIdd *d, DWORD timeout)
{
    IDXGIKeyedMutex *mutex;
    ID3D11Fence *fence;
    UINT index;
    UINT64 session, value;
    HRESULT hr;
    EnterCriticalSection(&d->frame_cs);
    if (d->stop || !d->shared_ready || d->shared_slots[d->shared_next].acquired ||
        d->shared_slots[d->shared_next].screenshot_yielded) {
        LeaveCriticalSection(&d->frame_cs);
        return S_FALSE;
    }
    index = d->shared_next;
    session = d->shared_session;
    mutex = d->shared_slots[index].mutex;
    fence = d->shared_slots[index].fence;
    value = d->shared_slots[index].fence_value;
    hr = S_OK;
    if (mutex) mutex->lpVtbl->AddRef(mutex);
    else if (fence) {
        ID3D11Fence_AddRef(fence);
        if (d->shared_slots[index].fence_waiting != value) {
            hr = ID3D11Fence_SetEventOnCompletion(fence, value, d->shared_fence_event);
            if (SUCCEEDED(hr)) d->shared_slots[index].fence_waiting = value;
        }
    } else hr = E_FAIL;
    LeaveCriticalSection(&d->frame_cs);

    if (mutex) hr = mutex->lpVtbl->AcquireSync(mutex, 1, timeout);
    else if (fence && SUCCEEDED(hr)) {
        UINT64 completed = ID3D11Fence_GetCompletedValue(fence);
        if (completed < value && timeout) {
            WaitForSingleObject(d->shared_fence_event, timeout);
            completed = ID3D11Fence_GetCompletedValue(fence);
        }
        hr = completed == UINT64_MAX ? DXGI_ERROR_DEVICE_REMOVED :
             completed >= value ? S_OK : WAIT_TIMEOUT;
    }

    EnterCriticalSection(&d->frame_cs);
    if (d->stop || !d->shared_ready || d->shared_session != session ||
        d->shared_slots[index].mutex != mutex || d->shared_slots[index].fence != fence) {
        if (hr == S_OK && mutex) mutex->lpVtbl->ReleaseSync(mutex, 0);
        LeaveCriticalSection(&d->frame_cs);
        if (mutex) mutex->lpVtbl->Release(mutex);
        if (fence) ID3D11Fence_Release(fence);
        return S_FALSE;
    }
    if (hr == WAIT_TIMEOUT && d->device)
        hr = FAILED(d->device->lpVtbl->GetDeviceRemovedReason(d->device))
            ? DXGI_ERROR_DEVICE_REMOVED : hr;
    if (hr == S_OK && fence)
        hr = ID3D11DeviceContext4_Wait(d->shared_context, fence, value);
    if (hr == S_OK) {
        BOOL first_frame = d->shared_front < 0 && d->shared_pending < 0;
        d->shared_slots[index].acquired = TRUE;
        if (d->shared_pending >= 0) {
            IddSharedSlot *old = &d->shared_slots[d->shared_pending];
            hr = idd_shared_unlock(d, old);
            d->shared_pending = -1;
        }
        if (hr == S_OK) {
            d->shared_pending = (int)index;
            if (first_frame) {
                BOOL size_changed = d->display_width != d->shared_width ||
                    d->display_height != d->shared_height;
                if (d->frame_buf) HeapFree(GetProcessHeap(), 0, d->frame_buf);
                d->frame_buf = NULL;
                if (d->frame_srv) d->frame_srv->lpVtbl->Release(d->frame_srv);
                d->frame_srv = NULL;
                if (d->frame_tex) d->frame_tex->lpVtbl->Release(d->frame_tex);
                d->frame_tex = NULL;
                asb_resize_observe(&d->windows_resize_state, d->shared_width, d->shared_height, d->guest_size_mode);
                d->frame_width = d->shared_width;
                d->frame_height = d->shared_height;
                d->frame_stride = d->frame_width * 4;
                d->display_width = d->shared_width;
                d->display_height = d->shared_height;
                PostMessageW(d->hwnd, WM_IDD_DISPLAY_SIZE, size_changed, 0);
            }
            d->shared_next = (index + 1) % DISPLAY_GPU_SLOTS;
            d->frame_dirty = TRUE;
        }
    }
    if (hr != S_OK && hr != WAIT_TIMEOUT) idd_shared_fail(d);
    LeaveCriticalSection(&d->frame_cs);
    if (mutex) mutex->lpVtbl->Release(mutex);
    if (fence) ID3D11Fence_Release(fence);
    return hr;
}

static DWORD WINAPI idd_shared_thread_proc(LPVOID parameter)
{
    VmDisplayIdd *d = (VmDisplayIdd *)parameter;
    DWORD task_index = 0;
    HANDLE task = AvSetMmThreadCharacteristicsW(L"Playback", &task_index);
    while (!d->stop) {
        HANDLE events[2] = { d->shared_wake, NULL };
        DWORD count = 1, wait, timeout;
        UINT i;
        BOOL can_acquire;
        BOOL screenshot_pending = FALSE;
        BOOL render = InterlockedExchange(&d->render_requested, 0) != 0;
        if (InterlockedCompareExchange(&d->gpu_refresh_requested, 0, 0)) {
            d3d_refresh_gpu(d);
            render = TRUE;
        }
        if (InterlockedExchange(&d->resize_requested, 0)) {
            EnterCriticalSection(&d->frame_cs);
            d3d_resize_swap_chain(d);
            LeaveCriticalSection(&d->frame_cs);
            render = TRUE;
        }
        EnterCriticalSection(&d->frame_cs);
        for (i = 0; i < DISPLAY_GPU_SLOTS; ++i) {
            IddSharedSlot *slot = &d->shared_slots[i];
            if (!slot->screenshot_yielded) continue;
            HRESULT hr = slot->mutex->lpVtbl->AcquireSync(slot->mutex, 1, 0);
            if (hr == S_OK) {
                slot->screenshot_yielded = 0;
                slot->acquired = TRUE;
                if ((int)i != d->shared_front && (int)i != d->shared_pending)
                    hr = idd_shared_unlock(d, slot);
                render = TRUE;
            } else if (hr == (HRESULT)WAIT_TIMEOUT &&
                GetTickCount64() - slot->screenshot_yielded < 2000) {
                screenshot_pending = TRUE;
                continue;
            }
            if (hr != S_OK) { idd_shared_fail(d); break; }
        }
        render = render || (d->frame_dirty && d->rtv != NULL);
        LeaveCriticalSection(&d->frame_cs);
        timeout = render || d->render_pending ? 0 : 16;
        for (i = 0; i < DISPLAY_GPU_SLOTS; ++i) {
            if (idd_shared_acquire(d, timeout) != S_OK) break;
            render = TRUE;
            timeout = 0;
        }
        if (render || d->render_pending) d3d_render_frame(d);
        if (d->stop) break;
        EnterCriticalSection(&d->frame_cs);
        can_acquire = d->shared_ready && !d->shared_slots[d->shared_next].acquired &&
            !d->shared_slots[d->shared_next].screenshot_yielded;
        LeaveCriticalSection(&d->frame_cs);
        if (can_acquire && !d->render_pending) continue;
        if (d->render_pending && d->present_event) {
            events[count++] = d->present_event;
        }
        wait = WaitForMultipleObjects(count, events, FALSE, screenshot_pending ? 1 : 1000);
        if (count == 2 && wait == WAIT_OBJECT_0 + 1) d->present_ready = TRUE;
        else if (wait == WAIT_TIMEOUT) InterlockedExchange(&d->render_requested, 1);
        else if (wait == WAIT_FAILED) d3d_recover(d);
    }
    if (task) AvRevertMmThreadCharacteristics(task);
    return 0;
}

static void idd_request_render(VmDisplayIdd *d, BOOL resize)
{
    if (!d || d->stop) return;
    if (!d->shared_thread && d->shared_disabled) {
        if (resize) d3d_resize_swap_chain(d);
        d3d_render_frame(d);
        return;
    }
    if (resize) InterlockedExchange(&d->resize_requested, 1);
    InterlockedExchange(&d->render_requested, 1);
    if (d->shared_wake) SetEvent(d->shared_wake);
}

static BOOL idd_send_gpu(SOCKET s, const DisplayGpuPacket *packet)
{
    const char *bytes = (const char *)packet;
    int remaining = sizeof(*packet);
    while (remaining) {
        int sent = send(s, bytes, remaining, 0);
        if (sent <= 0) return FALSE;
        bytes += sent;
        remaining -= sent;
    }
    return TRUE;
}

static BOOL idd_shared_start_linux(VmDisplayIdd *d, SOCKET socket,
                                    const DisplayGpuPacket *caps, AsbGpuBroker **broker)
{
    IDXGIDevice *dxgi = NULL;
    IDXGIAdapter *adapter = NULL;
    ID3D11Device5 *device = NULL;
    ID3D11DeviceContext4 *context = NULL;
    DXGI_ADAPTER_DESC desc = {0};
    HRESULT hr = E_INVALIDARG;
    EnterCriticalSection(&d->frame_cs);
    if (!d->stop && d->device && d->ctx && d->shared_thread && d->shared_fence_event &&
        !d->shared_disabled && caps->width && caps->height &&
        caps->width <= DISPLAY_MAX_WIDTH && caps->height <= DISPLAY_MAX_HEIGHT &&
        caps->format == DXGI_FORMAT_B8G8R8A8_UNORM && !caps->status) {
        hr = d->device->lpVtbl->QueryInterface(d->device, &IID_ID3D11Device5, (void **)&device);
        if (SUCCEEDED(hr)) hr = d->ctx->lpVtbl->QueryInterface(d->ctx,
            &IID_ID3D11DeviceContext4, (void **)&context);
        if (SUCCEEDED(hr)) hr = d->device->lpVtbl->QueryInterface(d->device, &IID_IDXGIDevice, (void **)&dxgi);
    }
    LeaveCriticalSection(&d->frame_cs);
    if (SUCCEEDED(hr)) hr = IDXGIDevice_GetAdapter(dxgi, &adapter);
    if (SUCCEEDED(hr)) hr = IDXGIAdapter_GetDesc(adapter, &desc);
    if (SUCCEEDED(hr)) {
        *broker = asb_gpu_broker_open(&d->runtime_id, desc.AdapterLuid);
        if (!*broker) hr = E_ACCESSDENIED;
    }
    EnterCriticalSection(&d->frame_cs);
    if (d->stop || d->frame_socket != socket || d->shared_disabled) hr = E_ABORT;
    if (SUCCEEDED(hr)) {
        d->shared_context = context;
        context = NULL;
        d->shared_width = caps->width;
        d->shared_height = caps->height;
        d->shared_resize = (caps->reserved & DISPLAY_GPU_CAP_RESIZE) != 0;
        d->shared_refresh = (caps->reserved & DISPLAY_GPU_CAP_REFRESH) != 0;
        d->shared_refresh_rate = d->shared_refresh ? (UINT)caps->handle : 60;
        d->guest_size_mode = caps->slot == DISPLAY_SIZE_WINDOW ? DISPLAY_SIZE_WINDOW : DISPLAY_SIZE_GUEST;
    }
    LeaveCriticalSection(&d->frame_cs);
    DisplayGpuPacket reply = *caps;
    reply.type = DISPLAY_GPU_OFFER;
    reply.status = (UINT32)hr;
    reply.handle = 0;
    if (FAILED(hr)) {
        asb_gpu_broker_close(*broker);
        *broker = NULL;
        ui_log(L"IDD: Linux GPU import unavailable (0x%08X); using socket frames.", hr);
    }
    if (context) ID3D11DeviceContext4_Release(context);
    if (device) ID3D11Device5_Release(device);
    if (adapter) IDXGIAdapter_Release(adapter);
    if (dxgi) IDXGIDevice_Release(dxgi);
    return idd_send_gpu(socket, &reply);
}

static BOOL idd_shared_import_linux(VmDisplayIdd *d, SOCKET socket,
                                    const DisplayGpuPacket *offer, AsbGpuBroker *broker)
{
    DisplayGpuPacket reply = *offer;
    ID3D11Device5 *device = NULL;
    ID3D11Texture2D *texture = NULL;
    ID3D11ShaderResourceView *srv = NULL;
    ID3D11Fence *fence = NULL;
    HANDLE handle = NULL;
    HRESULT hr = E_INVALIDARG;
    UINT index = offer->slot % DISPLAY_GPU_SLOTS;
    BOOL is_fence = offer->slot >= DISPLAY_GPU_SLOTS;
    reply.type = DISPLAY_GPU_READY;
    reply.handle = 0;
    EnterCriticalSection(&d->frame_cs);
    if (!d->stop && !d->shared_disabled && d->device && d->shared_context && !d->shared_ready &&
        offer->slot < DISPLAY_GPU_FENCE_SLOTS && offer->width == d->shared_width &&
        offer->height == d->shared_height && offer->format == DXGI_FORMAT_B8G8R8A8_UNORM &&
        !(is_fence ? d->shared_slots[index].fence != NULL : d->shared_slots[index].texture != NULL))
        hr = d->device->lpVtbl->QueryInterface(d->device, &IID_ID3D11Device5, (void **)&device);
    LeaveCriticalSection(&d->frame_cs);
    if (SUCCEEDED(hr)) hr = asb_gpu_broker_import(broker, offer->handle, is_fence,
        offer->width, offer->height, &handle);
    if (SUCCEEDED(hr)) {
        if (is_fence) hr = ID3D11Device5_OpenSharedFence(device, handle, &IID_ID3D11Fence, (void **)&fence);
        else hr = ID3D11Device5_OpenSharedResource1(device, handle, &IID_ID3D11Texture2D, (void **)&texture);
    }
    if (SUCCEEDED(hr) && texture) {
        D3D11_TEXTURE2D_DESC desc;
        ID3D11Texture2D_GetDesc(texture, &desc);
        if (desc.Width != offer->width || desc.Height != offer->height || (UINT)desc.Format != offer->format ||
            desc.Usage != D3D11_USAGE_DEFAULT || desc.CPUAccessFlags || desc.SampleDesc.Count != 1)
            hr = E_INVALIDARG;
        else hr = ID3D11Device5_CreateShaderResourceView(device, (ID3D11Resource *)texture, NULL, &srv);
    }
    EnterCriticalSection(&d->frame_cs);
    if (d->stop || d->frame_socket != socket || d->shared_disabled || !d->shared_context) hr = E_ABORT;
    if (SUCCEEDED(hr)) {
        IddSharedSlot *slot = &d->shared_slots[index];
        if (is_fence) { slot->fence = fence; slot->fence_value = 1; fence = NULL; }
        else { slot->texture = texture; slot->srv = srv; texture = NULL; srv = NULL; }
        BOOL ready = TRUE;
        for (UINT i = 0; i < DISPLAY_GPU_SLOTS; ++i) {
            d->shared_slots[i].ready = d->shared_slots[i].texture && d->shared_slots[i].fence;
            ready = ready && d->shared_slots[i].ready;
        }
        d->shared_ready = ready;
        if (ready) SetEvent(d->shared_wake);
    }
    LeaveCriticalSection(&d->frame_cs);
    if (handle) CloseHandle(handle);
    if (texture) ID3D11Texture2D_Release(texture);
    if (srv) ID3D11ShaderResourceView_Release(srv);
    if (fence) ID3D11Fence_Release(fence);
    if (device) ID3D11Device5_Release(device);
    reply.status = (UINT32)hr;
    BOOL sent = idd_send_gpu(socket, &reply);
    return sent && SUCCEEDED(hr);
}

/* frame_cs must be held. CPU control is separate from texture import. */
static BOOL idd_resize_available(VmDisplayIdd *d)
{
    return (d->windows_cpu_resize && !d->windows_control_disabled && d->shared_session &&
            d->frame_socket != INVALID_SOCKET) ||
        (d->shared_ready && d->shared_resize && !d->shared_disabled &&
         (d->shared_front >= 0 || d->shared_pending >= 0));
}

static BOOL idd_send_size_request(VmDisplayIdd *d, SOCKET s)
{
    DisplayGpuPacket packet = {0};
    EnterCriticalSection(&d->frame_cs);
    if (!d->input_sizing && idd_resize_available(d) &&
        d->frame_socket == s && d->size_request.type) {
        packet = d->size_request;
        packet.session = d->shared_session;
        if (_wcsicmp(d->os_type, L"windows") == 0) {
            int started = asb_resize_begin(&d->windows_resize_state, &packet, GetTickCount64());
            if (started != 1) packet.type = 0;
        }
        ZeroMemory(&d->size_request, sizeof(d->size_request));
        d->explicit_size_request = FALSE;
        if (packet.type) d->size_reconnect_until = GetTickCount64() + 10000;
    }
    LeaveCriticalSection(&d->frame_cs);
    BOOL sent = !packet.type || idd_send_gpu(s, &packet);
    if (!sent && _wcsicmp(d->os_type, L"windows") == 0) {
        EnterCriticalSection(&d->frame_cs);
        asb_resize_fail(&d->windows_resize_state, (UINT32)HRESULT_FROM_WIN32(ERROR_CONNECTION_ABORTED));
        d->size_reconnect_until = 0;
        LeaveCriticalSection(&d->frame_cs);
        idd_log(d, L"Display resize could not be sent; keeping the last working display.");
    }
    return sent;
}

HRESULT vm_display_idd_request_resolution(VmDisplayIdd *d, UINT width, UINT height)
{
    if (!d || !asb_windows_display_dimensions(width, height)) return E_INVALIDARG;
    if (_wcsicmp(d->os_type, L"windows") != 0) return E_NOTIMPL;
    HRESULT result = S_OK;
    EnterCriticalSection(&d->frame_cs);
    if (!idd_resize_available(d)) result = HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
    else if (!d->windows_cpu_resize)
        result = HRESULT_FROM_WIN32(ERROR_REVISION_MISMATCH);
    else {
        DisplayGpuPacket packet = {0};
        packet.magic = DISPLAY_GPU_MAGIC;
        packet.version = DISPLAY_GPU_VERSION;
        packet.type = DISPLAY_GPU_RESIZE;
        packet.session = d->shared_session;
        packet.width = width;
        packet.height = height;
        packet.slot = DISPLAY_SIZE_GUEST;
        if (d->windows_resize_state.failed.type && asb_resize_same(&packet, &d->windows_resize_state.failed))
            result = (HRESULT)d->windows_resize_state.failure;
        else if (d->windows_resize_state.pending.type || d->size_request.type)
            result = HRESULT_FROM_WIN32(ERROR_BUSY);
        else {
            d->size_request = packet;
            d->explicit_size_request = TRUE;
            d->size_mode = DISPLAY_SIZE_GUEST;
        }
    }
    LeaveCriticalSection(&d->frame_cs);
    if (FAILED(result)) idd_log(d, L"Display resize unavailable (0x%08X); keeping the last working mode. CPU resize and smaller modes require the updated guest VDD.", result);
    return result;
}

static UINT idd_monitor_refresh(HWND hwnd)
{
    MONITORINFOEXW monitor = {0};
    DEVMODEW settings = {0};
    UINT refresh = 60;
    monitor.cbSize = sizeof(monitor);
    settings.dmSize = sizeof(settings);
    if (!GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), (MONITORINFO *)&monitor))
        return refresh;
    if (EnumDisplaySettingsW(monitor.szDevice, ENUM_CURRENT_SETTINGS, &settings))
        refresh = settings.dmDisplayFrequency;
    return refresh >= DISPLAY_MIN_REFRESH ? min(refresh, DISPLAY_MAX_REFRESH) : 60;
}

static UINT idd_chrome_px(VmDisplayIdd *d)
{
    return d->fullscreen ? 0 : viewer_chrome_height_px(d->chrome);
}

/* Guest content area: the client area below the title bar, in client coordinates. The client
   area no longer equals the guest display, so sizing code must use this, never GetClientRect. */
static BOOL idd_content_rect(VmDisplayIdd *d, RECT *rc)
{
    LONG chrome;
    if (!GetClientRect(d->hwnd, rc)) return FALSE;
    chrome = (LONG)idd_chrome_px(d);
    rc->top = rc->bottom < chrome ? rc->bottom : chrome;
    return TRUE;
}

/* Keep guest pixels below the title bar and inside the side and bottom resize borders. */
static BOOL idd_window_size_for_content(VmDisplayIdd *d, UINT width, UINT height, SIZE *size)
{
    DWORD window_style = (DWORD)GetWindowLongW(d->hwnd, GWL_STYLE);
    RECT rc = {0, 0, (LONG)width, (LONG)(height + idd_chrome_px(d))};
    if (!viewer_chrome_adjust_window_rect(d->chrome, &rc, window_style,
        (DWORD)GetWindowLongW(d->hwnd, GWL_EXSTYLE), GetDpiForWindow(d->hwnd)))
        return FALSE;
    size->cx = rc.right - rc.left;
    size->cy = rc.bottom - rc.top;
    return TRUE;
}

/* Guest pixels are physical client pixels; only the nonclient frame scales. */
static void idd_size_window_content(VmDisplayIdd *d, UINT width, UINT height)
{
    SIZE size;
    if (!idd_window_size_for_content(d, width, height, &size)) {
        idd_log(d, L"Could not size viewer content (0x%08X).", GetLastError());
        return;
    }
    if (IsZoomed(d->hwnd)) ShowWindow(d->hwnd, SW_RESTORE);
    if (!SetWindowPos(d->hwnd, NULL, 0, 0, size.cx, size.cy,
        SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE))
        idd_log(d, L"Could not size viewer content (0x%08X).", GetLastError());
}

static void idd_update_windowed_resolution(VmDisplayIdd *d)
{
    RECT client;
    DisplayGpuPacket target;
    /* Evaluate on the timer too: CAPS may arrive well after viewer creation. */
    if (d->fullscreen || d->input_sizing || IsIconic(d->hwnd)) return;
    if (!TryEnterCriticalSection(&d->frame_cs)) return;
    idd_content_rect(d, &client);
    target = asb_windowed_target(d->saved_windowed_width, d->saved_windowed_height,
        d->size_mode, (UINT)(client.right - client.left), (UINT)(client.bottom - client.top));
    if (d->shared_offered && !d->windows_cpu_resize && !d->windowed_unavailable_reported) {
        d->windowed_unavailable_reported = TRUE;
        idd_log(d, L"Saved windowed resolution could not be applied; update the guest VDD. Keeping the working frame and saved preference.");
    }
    if (idd_resize_available(d) && d->windows_cpu_resize &&
        asb_windowed_needs_request(&target, d->shared_width, d->shared_height,
            d->guest_size_mode, &d->size_request, &d->windows_resize_state)) {
        target.session = d->shared_session;
        d->size_request = target;
        d->explicit_size_request = TRUE;
    }
    LeaveCriticalSection(&d->frame_cs);
}

static void idd_update_fullscreen_resolution(VmDisplayIdd *d)
{
    DisplayGpuPacket target;
    if (!d->fullscreen || d->input_sizing || IsIconic(d->hwnd)) return;
    if (!TryEnterCriticalSection(&d->frame_cs)) return;
    target = asb_windowed_target(d->fullscreen_target_width, d->fullscreen_target_height,
        DISPLAY_SIZE_GUEST, 0, 0);
    if (d->shared_offered && !d->windows_cpu_resize && !d->windowed_unavailable_reported) {
        d->windowed_unavailable_reported = TRUE;
        idd_log(d, L"Fullscreen resolution could not be applied; update the guest VDD. Keeping the working frame and saved preference.");
    }
    if (idd_resize_available(d) && d->windows_cpu_resize &&
        asb_windowed_needs_request(&target, d->shared_width, d->shared_height,
            d->guest_size_mode, &d->size_request, &d->windows_resize_state)) {
        target.session = d->shared_session;
        d->size_request = target;
        d->explicit_size_request = TRUE;
    }
    LeaveCriticalSection(&d->frame_cs);
}

static BOOL idd_windowed_match_available(VmDisplayIdd *d)
{
    /* An active session override can always be turned off after a disconnect. */
    return !d->fullscreen && (d->size_mode == DISPLAY_SIZE_WINDOW ||
        (idd_resize_available(d) && d->windows_cpu_resize));
}

static void idd_toggle_windowed_match(VmDisplayIdd *d)
{
    BOOL fixed;
    EnterCriticalSection(&d->frame_cs);
    if (!idd_windowed_match_available(d)) {
        LeaveCriticalSection(&d->frame_cs);
        return;
    }
    fixed = d->size_mode == DISPLAY_SIZE_WINDOW;
    d->size_mode = fixed ? DISPLAY_SIZE_GUEST : DISPLAY_SIZE_WINDOW;
    /* Supersede an unsent target; an in-flight target must finish or time out. */
    ZeroMemory(&d->size_request, sizeof(d->size_request));
    d->explicit_size_request = FALSE;
    LeaveCriticalSection(&d->frame_cs);
    if (fixed) idd_size_window_content(d, d->saved_windowed_width, d->saved_windowed_height);
    idd_update_windowed_resolution(d);
}

static void idd_update_display_size(VmDisplayIdd *d, BOOL follow)
{
    RECT rc;
    UINT width, height, mode, refresh;
    BOOL active, resize_window = FALSE;
    if (!d || !d->hwnd) return;
    if (_wcsicmp(d->os_type, L"windows") == 0) {
        if (d->fullscreen) idd_update_fullscreen_resolution(d);
        else idd_update_windowed_resolution(d);
        return;
    }
    d->size_update_pending = TRUE;
    if (follow) d->size_follow_pending = TRUE;
    if (!TryEnterCriticalSection(&d->frame_cs)) return;
    active = idd_resize_available(d);
    if (d->explicit_size_request) {
        LeaveCriticalSection(&d->frame_cs);
        return;
    }
    mode = d->size_mode;
    if ((mode == DISPLAY_SIZE_WINDOW && !active) ||
        d->input_sizing || IsIconic(d->hwnd)) {
        if (mode == DISPLAY_SIZE_WINDOW && !active) d->size_update_pending = FALSE;
        LeaveCriticalSection(&d->frame_cs);
        return;
    }
    d->size_update_pending = FALSE;
    width = d->frame_width;
    height = d->frame_height;
    refresh = 60;
    if (mode == DISPLAY_SIZE_WINDOW) {
        if (d->shared_refresh && (_wcsicmp(d->os_type, L"windows") != 0 || d->shared_ready))
            refresh = idd_monitor_refresh(d->hwnd);
        idd_content_rect(d, &rc);
        OffsetRect(&rc, -rc.left, -rc.top);
        BOOL windows = _wcsicmp(d->os_type, L"windows") == 0;
        width = max(windows && d->windows_cpu_resize ? ASB_WINDOWS_MIN_WIDTH : DISPLAY_MIN_WIDTH, min(DISPLAY_MAX_WIDTH, (UINT)rc.right));
        height = max(windows && d->windows_cpu_resize ? ASB_WINDOWS_MIN_HEIGHT : DISPLAY_MIN_HEIGHT, min(DISPLAY_MAX_HEIGHT, (UINT)rc.bottom));
        resize_window = width != (UINT)rc.right || height != (UINT)rc.bottom;
    } else if (d->size_follow_pending) {
        resize_window = TRUE;
    }
    d->size_follow_pending = FALSE;
    ZeroMemory(&d->size_request, sizeof(d->size_request));
    if (active && ((mode == DISPLAY_SIZE_WINDOW && d->shared_refresh && refresh != d->shared_refresh_rate) ||
        mode != d->guest_size_mode || (mode == DISPLAY_SIZE_WINDOW &&
        (width != d->shared_width || height != d->shared_height)))) {
        DisplayGpuPacket *packet = &d->size_request;
        ZeroMemory(packet, sizeof(*packet));
        packet->magic = DISPLAY_GPU_MAGIC;
        packet->type = DISPLAY_GPU_RESIZE;
        packet->version = DISPLAY_GPU_VERSION;
        packet->width = width;
        packet->height = height;
        packet->slot = mode;
        packet->handle = d->shared_refresh ? refresh : 0;
    }
    LeaveCriticalSection(&d->frame_cs);
    if (resize_window && !d->fullscreen) {
        SIZE size;
        if (idd_window_size_for_content(d, width, height, &size)) {
            if (IsZoomed(d->hwnd)) ShowWindow(d->hwnd, SW_RESTORE);
            SetWindowPos(d->hwnd, NULL, 0, 0, size.cx, size.cy,
                SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        }
    }
}

/* WinUI toolbar at (0,0,w,H) and render child below it. Fullscreen hides the toolbar.
   Mouse input is already relative to the render child (idd_render_proc forwards its lParam). */
static void idd_layout_children(VmDisplayIdd *d)
{
    RECT rc;
    if (!d->hwnd) return;
    if (d->chrome && GetClientRect(d->hwnd, &rc)) {
        viewer_chrome_set_visible(d->chrome, !d->fullscreen);
        viewer_chrome_layout(d->chrome, (UINT)rc.right);
    }
    if (d->render_hwnd && idd_content_rect(d, &rc))
        MoveWindow(d->render_hwnd, rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top, TRUE);
}


static BOOL idd_shared_offer(VmDisplayIdd *d, SOCKET s, const DisplayGpuPacket *caps, UINT index)
{
    typedef LONG (WINAPI *DuplicateFn)(IddDuplicateResource *);
    HMODULE gdi = GetModuleHandleW(L"gdi32.dll");
    DuplicateFn duplicate = gdi ? (DuplicateFn)GetProcAddress(gdi, "D3DKMTDuplicateHandle") : NULL;
    ID3D11Texture2D *texture = NULL;
    ID3D11ShaderResourceView *srv = NULL;
    IDXGIKeyedMutex *mutex = NULL;
    IDXGIResource1 *resource = NULL;
    IDXGIDevice *dxgi_device = NULL;
    IDXGIAdapter *adapter = NULL;
    DXGI_ADAPTER_DESC adapter_desc;
    D3D11_TEXTURE2D_DESC desc = {0};
    IddDuplicateResource args = {0};
    DisplayGpuPacket offer = {0};
    HANDLE handle = NULL;
    HRESULT hr = E_NOTIMPL;
    LONG status;

    EnterCriticalSection(&d->frame_cs);
    offer.magic = DISPLAY_GPU_MAGIC;
    offer.type = DISPLAY_GPU_OFFER;
    offer.version = DISPLAY_GPU_VERSION;
    offer.session = caps->session;
    offer.process_id = caps->process_id;
    offer.slot = index;
    if (caps->status != S_OK) {
        hr = (HRESULT)caps->status;
        goto done;
    }
    if (d->shared_disabled || !d->device || !d->shared_thread || !duplicate || !caps->process_id ||
        !caps->width || !caps->height || caps->width > DISPLAY_MAX_WIDTH ||
        caps->height > DISPLAY_MAX_HEIGHT ||
        caps->format != DXGI_FORMAT_B8G8R8A8_UNORM) goto done;

    hr = d->device->lpVtbl->QueryInterface(d->device, &IID_IDXGIDevice, (void **)&dxgi_device);
    if (FAILED(hr)) goto done;
    hr = dxgi_device->lpVtbl->GetAdapter(dxgi_device, &adapter);
    if (FAILED(hr)) goto done;
    hr = adapter->lpVtbl->GetDesc(adapter, &adapter_desc);
    if (FAILED(hr)) goto done;
    if (adapter_desc.VendorId != caps->vendor_id || adapter_desc.DeviceId != caps->device_id) {
        hr = DXGI_ERROR_UNSUPPORTED;
        goto done;
    }

    desc.Width = caps->width;
    desc.Height = caps->height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = (DXGI_FORMAT)caps->format;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
    hr = d->device->lpVtbl->CreateTexture2D(d->device, &desc, NULL, &texture);
    if (FAILED(hr)) goto done;
    hr = d->device->lpVtbl->CreateShaderResourceView(d->device, (ID3D11Resource *)texture, NULL, &srv);
    if (FAILED(hr)) goto done;
    hr = texture->lpVtbl->QueryInterface(texture, &IID_IDXGIKeyedMutex, (void **)&mutex);
    if (FAILED(hr)) goto done;
    hr = texture->lpVtbl->QueryInterface(texture, &IID_IDXGIResource1, (void **)&resource);
    if (FAILED(hr)) goto done;
    hr = resource->lpVtbl->CreateSharedHandle(resource, NULL,
            DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, NULL, &handle);
    if (FAILED(hr)) goto done;

    args.resource = handle;
    args.vm_id = d->runtime_id;
    args.process_id = caps->process_id;
    args.flags = 1;
    status = duplicate(&args);
    hr = status < 0 ? HRESULT_FROM_NT(status) : (args.guest_handle ? S_OK : E_FAIL);
    if (FAILED(hr)) goto done;
    offer.handle = args.guest_handle;
    offer.width = caps->width;
    offer.height = caps->height;
    offer.format = caps->format;
    d->shared_slots[index].texture = texture;
    d->shared_slots[index].srv = srv;
    d->shared_slots[index].mutex = mutex;
    texture = NULL;
    srv = NULL;
    mutex = NULL;

done:
    if (handle) CloseHandle(handle);
    if (resource) resource->lpVtbl->Release(resource);
    if (adapter) adapter->lpVtbl->Release(adapter);
    if (dxgi_device) dxgi_device->lpVtbl->Release(dxgi_device);
    if (mutex) mutex->lpVtbl->Release(mutex);
    if (srv) srv->lpVtbl->Release(srv);
    if (texture) texture->lpVtbl->Release(texture);
    offer.status = (UINT32)hr;
    LeaveCriticalSection(&d->frame_cs);
    return idd_send_gpu(s, &offer);
}

static IDXGIAdapter *idd_gpu_adapter(const wchar_t *device_path)
{
    HMODULE gdi = GetModuleHandleW(L"gdi32.dll");
    PFND3DKMT_OPENADAPTERFROMDEVICENAME open_adapter = gdi
        ? (PFND3DKMT_OPENADAPTERFROMDEVICENAME)GetProcAddress(gdi, "D3DKMTOpenAdapterFromDeviceName") : NULL;
    PFND3DKMT_CLOSEADAPTER close_adapter = gdi
        ? (PFND3DKMT_CLOSEADAPTER)GetProcAddress(gdi, "D3DKMTCloseAdapter") : NULL;
    D3DKMT_OPENADAPTERFROMDEVICENAME opened = {0};
    D3DKMT_CLOSEADAPTER closed = {0};
    IDXGIFactory4 *factory = NULL;
    IDXGIAdapter *selected = NULL;
    NTSTATUS status;

    if (!device_path || !device_path[0] || !open_adapter || !close_adapter)
        return NULL;
    opened.pDeviceName = device_path;
    status = open_adapter(&opened);
    if (status < 0) {
        ui_log(L"IDD: selected GPU adapter lookup failed (0x%08X)", (UINT)status);
        return NULL;
    }
    closed.hAdapter = opened.hAdapter;
    close_adapter(&closed);

    if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory4, (void **)&factory)))
        return NULL;
    factory->lpVtbl->EnumAdapterByLuid(factory, opened.AdapterLuid,
        &IID_IDXGIAdapter, (void **)&selected);
    factory->lpVtbl->Release(factory);
    return selected;
}

static HRESULT d3d_frame_texture(VmDisplayIdd *d)
{
    D3D11_TEXTURE2D_DESC desc = {0};
    ID3D11Texture2D *texture = NULL;
    ID3D11ShaderResourceView *srv = NULL;
    HRESULT hr;
    if (d->frame_tex) {
        d->frame_tex->lpVtbl->GetDesc(d->frame_tex, &desc);
        if (desc.Width == d->frame_width && desc.Height == d->frame_height) return S_OK;
    }
    ZeroMemory(&desc, sizeof(desc));
    desc.Width = d->frame_width;
    desc.Height = d->frame_height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DYNAMIC;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    hr = d->device->lpVtbl->CreateTexture2D(d->device, &desc, NULL, &texture);
    if (SUCCEEDED(hr))
        hr = d->device->lpVtbl->CreateShaderResourceView(d->device,
            (ID3D11Resource *)texture, NULL, &srv);
    if (FAILED(hr)) {
        if (texture) texture->lpVtbl->Release(texture);
        return hr;
    }
    if (d->frame_srv) d->frame_srv->lpVtbl->Release(d->frame_srv);
    if (d->frame_tex) d->frame_tex->lpVtbl->Release(d->frame_tex);
    d->frame_srv = srv;
    d->frame_tex = texture;
    return S_OK;
}

static BOOL d3d_init(VmDisplayIdd *d)
{
    DXGI_SWAP_CHAIN_DESC scd;
    D3D_FEATURE_LEVEL feature_level;
    D3D11_SAMPLER_DESC sd;
    ID3DBlob *vs_blob = NULL;
    ID3DBlob *ps_blob = NULL;
    HRESULT hr;

    /* Create device and swap chain */
    ZeroMemory(&scd, sizeof(scd));
    scd.BufferCount                        = 2;
    scd.BufferDesc.Width                   = DEFAULT_WIDTH;
    scd.BufferDesc.Height                  = DEFAULT_HEIGHT;
    scd.BufferDesc.Format                  = DXGI_FORMAT_B8G8R8A8_UNORM;
    scd.BufferUsage                        = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.OutputWindow                       = d->render_hwnd;
    scd.SampleDesc.Count                   = 1;
    scd.Windowed                           = TRUE;
    scd.SwapEffect                         = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    scd.Flags                              = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;

    if (!d->software_renderer) {
        IDXGIFactory5 *factory = NULL;
        BOOL supported = FALSE;
        if (SUCCEEDED(CreateDXGIFactory1(&IID_IDXGIFactory5, (void **)&factory))) {
            hr = factory->lpVtbl->CheckFeatureSupport(factory,
                DXGI_FEATURE_PRESENT_ALLOW_TEARING, &supported, sizeof(supported));
            if (SUCCEEDED(hr) && supported) scd.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
            factory->lpVtbl->Release(factory);
        }
    }

    {
        IDXGIAdapter *adapter = d->software_renderer ? NULL : idd_gpu_adapter(d->gpu_id);
        hr = E_FAIL;
        if (adapter) {
            hr = D3D11CreateDeviceAndSwapChain(
                adapter, D3D_DRIVER_TYPE_UNKNOWN, NULL, 0,
                NULL, 0, D3D11_SDK_VERSION,
                &scd, &d->swap_chain, &d->device, &feature_level, &d->ctx);
            adapter->lpVtbl->Release(adapter);
            if (FAILED(hr)) {
                ui_log(L"IDD: selected GPU device creation failed (0x%08X); using raw display", hr);
                if (d->swap_chain) { d->swap_chain->lpVtbl->Release(d->swap_chain); d->swap_chain = NULL; }
                if (d->ctx) { d->ctx->lpVtbl->Release(d->ctx); d->ctx = NULL; }
                if (d->device) { d->device->lpVtbl->Release(d->device); d->device = NULL; }
            }
        }
        if (FAILED(hr)) {
            if (d->gpu_id[0]) d->shared_disabled = TRUE;
            hr = D3D11CreateDeviceAndSwapChain(
                NULL, d->software_renderer ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_HARDWARE, NULL, 0,
                NULL, 0, D3D11_SDK_VERSION,
                &scd, &d->swap_chain, &d->device, &feature_level, &d->ctx);
        }
        if (FAILED(hr) && !d->software_renderer) {
            if (d->swap_chain) { d->swap_chain->lpVtbl->Release(d->swap_chain); d->swap_chain = NULL; }
            if (d->ctx) { d->ctx->lpVtbl->Release(d->ctx); d->ctx = NULL; }
            if (d->device) { d->device->lpVtbl->Release(d->device); d->device = NULL; }
            d->software_renderer = TRUE;
            d->shared_disabled = TRUE;
            scd.Flags &= ~DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
            hr = D3D11CreateDeviceAndSwapChain(NULL, D3D_DRIVER_TYPE_WARP, NULL, 0,
                NULL, 0, D3D11_SDK_VERSION, &scd, &d->swap_chain,
                &d->device, &feature_level, &d->ctx);
        }
    }

    if (FAILED(hr)) {
        ui_log(L"IDD: D3D11CreateDeviceAndSwapChain failed (0x%08X)", hr);
        return FALSE;
    }

    d->swap_flags = scd.Flags;

    {
        IDXGISwapChain2 *swap = NULL;
        hr = d->swap_chain->lpVtbl->QueryInterface(d->swap_chain, &IID_IDXGISwapChain2,
            (void **)&swap);
        if (SUCCEEDED(hr)) {
            hr = swap->lpVtbl->SetMaximumFrameLatency(swap, 1);
            if (SUCCEEDED(hr)) d->present_event = swap->lpVtbl->GetFrameLatencyWaitableObject(swap);
            swap->lpVtbl->Release(swap);
        }
        if (FAILED(hr) || !d->present_event) return FALSE;
    }

    /* Create render target view from back buffer */
    {
        ID3D11Texture2D *back_buf = NULL;
        hr = d->swap_chain->lpVtbl->GetBuffer(d->swap_chain, 0,
                                       &IID_ID3D11Texture2D, (void **)&back_buf);
        if (FAILED(hr)) {
            ui_log(L"IDD: GetBuffer failed (0x%08X)", hr);
            return FALSE;
        }
        hr = d->device->lpVtbl->CreateRenderTargetView(d->device,
                (ID3D11Resource *)back_buf, NULL, &d->rtv);
        back_buf->lpVtbl->Release(back_buf);
        if (FAILED(hr)) {
            ui_log(L"IDD: CreateRenderTargetView failed (0x%08X)", hr);
            return FALSE;
        }
    }

    hr = d3d_frame_texture(d);
    if (FAILED(hr)) {
        ui_log(L"IDD: CreateShaderResourceView failed (0x%08X)", hr);
        return FALSE;
    }

    /* Compile and create vertex shader */
    if (!d3d_compile_shader(g_vs_hlsl, "main", "vs_4_0", &vs_blob))
        return FALSE;
    hr = d->device->lpVtbl->CreateVertexShader(d->device,
            vs_blob->lpVtbl->GetBufferPointer(vs_blob),
            vs_blob->lpVtbl->GetBufferSize(vs_blob),
            NULL, &d->vs);
    vs_blob->lpVtbl->Release(vs_blob);
    if (FAILED(hr)) {
        ui_log(L"IDD: CreateVertexShader failed (0x%08X)", hr);
        return FALSE;
    }

    /* Compile and create pixel shader */
    if (!d3d_compile_shader(g_ps_hlsl, "main", "ps_4_0", &ps_blob))
        return FALSE;
    hr = d->device->lpVtbl->CreatePixelShader(d->device,
            ps_blob->lpVtbl->GetBufferPointer(ps_blob),
            ps_blob->lpVtbl->GetBufferSize(ps_blob),
            NULL, &d->ps);
    ps_blob->lpVtbl->Release(ps_blob);
    if (FAILED(hr)) {
        ui_log(L"IDD: CreatePixelShader failed (0x%08X)", hr);
        return FALSE;
    }

    /* Sampler state (linear filtering) */
    ZeroMemory(&sd, sizeof(sd));
    sd.Filter         = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU       = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressV       = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressW       = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sd.MaxLOD         = D3D11_FLOAT32_MAX;

    hr = d->device->lpVtbl->CreateSamplerState(d->device, &sd, &d->sampler);
    if (FAILED(hr)) {
        ui_log(L"IDD: CreateSamplerState failed (0x%08X)", hr);
        return FALSE;
    }

    return TRUE;
}

static void d3d_resize_swap_chain(VmDisplayIdd *d)
{
    RECT rc;
    HRESULT hr;
    ID3D11Texture2D *back_buf = NULL;

    if (!d->swap_chain) return;

    /* Release old render target */
    if (d->rtv) {
        d->ctx->lpVtbl->OMSetRenderTargets(d->ctx, 0, NULL, NULL);
        d->rtv->lpVtbl->Release(d->rtv);
        d->rtv = NULL;
    }

    GetClientRect(d->render_hwnd, &rc);
    idd_log(d, L"Resize: render_hwnd client=%dx%d, frame=%ux%u",
            rc.right, rc.bottom, d->frame_width, d->frame_height);
    if (rc.right == 0 || rc.bottom == 0) {
        d->render_pending = FALSE;
        if (d->shared_front >= 0) {
            IddSharedSlot *front = &d->shared_slots[d->shared_front];
            if (d->shared_pending >= 0) {
                hr = idd_shared_unlock(d, front);
                if (hr != S_OK) idd_shared_fail(d);
            } else {
                d->shared_pending = d->shared_front;
                d->frame_dirty = TRUE;
            }
            d->shared_front = -1;
        }
        return;
    }

    hr = d->swap_chain->lpVtbl->ResizeBuffers(d->swap_chain, 0,
            (UINT)rc.right, (UINT)rc.bottom,
            DXGI_FORMAT_UNKNOWN, d->swap_flags);
    if (FAILED(hr)) {
        ui_log(L"IDD: ResizeBuffers failed (0x%08X)", hr);
        return;
    }

    hr = d->swap_chain->lpVtbl->GetBuffer(d->swap_chain, 0,
                                   &IID_ID3D11Texture2D, (void **)&back_buf);
    if (SUCCEEDED(hr)) {
        d->device->lpVtbl->CreateRenderTargetView(d->device,
                (ID3D11Resource *)back_buf, NULL, &d->rtv);
        back_buf->lpVtbl->Release(back_buf);
    }
}

static void d3d_render_frame(VmDisplayIdd *d)
{
    D3D11_MAPPED_SUBRESOURCE mapped = {0};
    D3D11_VIEWPORT vp;
    RECT rc;
    HRESULT hr;
    float clear_color[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    BOOL frame_uploaded = FALSE;
    BOOL shared = FALSE;
    ID3D11ShaderResourceView *frame_srv;
    ID3D11ShaderResourceView *null_srv = NULL;

    if (d->stop) return;
    if (!d->device || !d->ctx || !d->swap_chain) {
        if (GetTickCount64() >= d->render_retry_at) d3d_recover(d);
        return;
    }
    if (FAILED(d->device->lpVtbl->GetDeviceRemovedReason(d->device))) {
        d3d_recover(d);
        return;
    }
    if (!d->rtv) {
        GetClientRect(d->render_hwnd, &rc);
        if (rc.right > 0 && rc.bottom > 0) d3d_recover(d);
        return;
    }

    if (d->present_event && !d->present_ready) {
        DWORD wait = WaitForSingleObject(d->present_event, 0);
        if (wait == WAIT_TIMEOUT) {
            d->render_pending = TRUE;
            return;
        }
        if (wait != WAIT_OBJECT_0) {
            d3d_recover(d);
            return;
        }
    }
    d->present_ready = FALSE;
    d->render_pending = FALSE;

    EnterCriticalSection(&d->frame_cs);
    shared = d->shared_ready;
    if (shared) {
        d->frame_dirty = FALSE;
        if (d->shared_pending >= 0 && !d->shared_slots[d->shared_pending].screenshot_yielded) {
            if (!d->shared_slots[d->shared_pending].acquired) goto shared_error;
            if (d->shared_front >= 0) {
                IddSharedSlot *old = &d->shared_slots[d->shared_front];
                hr = idd_shared_unlock(d, old);
                if (hr != S_OK) goto shared_error;
            }
            d->shared_front = d->shared_pending;
            d->shared_pending = -1;
            frame_uploaded = TRUE;
        }
        if (d->shared_front < 0 || !d->shared_slots[d->shared_front].acquired) {
            d->present_ready = d->present_event != NULL;
            LeaveCriticalSection(&d->frame_cs);
            return;
        }
        if (!d->frame_connected) {
            d->frame_connected = TRUE;
            PostMessageW(d->hwnd, WM_IDD_CURSOR_CHANGED, 0, 0);
        }
    } else if (d->frame_dirty && d->frame_buf) {
        hr = d3d_frame_texture(d);
        if (SUCCEEDED(hr)) hr = d->ctx->lpVtbl->Map(d->ctx,
                (ID3D11Resource *)d->frame_tex, 0,
                D3D11_MAP_WRITE_DISCARD, 0, &mapped);
        if (SUCCEEDED(hr)) {
            UINT row;
            UINT copy_stride = d->frame_width * 4;
            if (copy_stride > mapped.RowPitch)
                copy_stride = mapped.RowPitch;
            if (copy_stride > d->frame_stride)
                copy_stride = d->frame_stride;

            for (row = 0; row < d->frame_height; row++) {
                memcpy((BYTE *)mapped.pData + row * mapped.RowPitch,
                       d->frame_buf + row * d->frame_stride,
                       copy_stride);
            }
            d->ctx->lpVtbl->Unmap(d->ctx,
                    (ID3D11Resource *)d->frame_tex, 0);
        }
        if (FAILED(hr)) {
            LeaveCriticalSection(&d->frame_cs);
            d3d_recover(d);
            return;
        }
        d->frame_dirty = FALSE;
        frame_uploaded = TRUE;
    }

    /* Compute letterboxed viewport within client area */
    GetClientRect(d->render_hwnd, &rc);
    {
        float vp_x, vp_y, vp_w, vp_h;
        compute_letterbox((UINT)rc.right, (UINT)rc.bottom,
                          d->frame_width, d->frame_height,
                          &vp_x, &vp_y, &vp_w, &vp_h);
        ZeroMemory(&vp, sizeof(vp));
        vp.TopLeftX = vp_x;
        vp.TopLeftY = vp_y;
        vp.Width    = vp_w;
        vp.Height   = vp_h;
        vp.MaxDepth = 1.0f;
    }

    if (frame_uploaded && d->hwnd) {
        LONG size = MAKELONG(d->frame_width, d->frame_height);
        if (InterlockedExchange(&d->rendered_size, size) != size ||
            d->title_muted != d->audio_muted) {
            d->title_muted = d->audio_muted;
            PostMessageW(d->hwnd, WM_IDD_TITLE_CHANGED, 0, 0);
        }
    }
    d->ctx->lpVtbl->OMSetRenderTargets(d->ctx, 1, &d->rtv, NULL);
    d->ctx->lpVtbl->RSSetViewports(d->ctx, 1, &vp);
    d->ctx->lpVtbl->ClearRenderTargetView(d->ctx, d->rtv, clear_color);

    d->ctx->lpVtbl->IASetPrimitiveTopology(d->ctx,
            D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    d->ctx->lpVtbl->IASetInputLayout(d->ctx, NULL);

    d->ctx->lpVtbl->VSSetShader(d->ctx, d->vs, NULL, 0);
    d->ctx->lpVtbl->PSSetShader(d->ctx, d->ps, NULL, 0);
    frame_srv = shared ? d->shared_slots[d->shared_front].srv : d->frame_srv;
    d->ctx->lpVtbl->PSSetShaderResources(d->ctx, 0, 1, &frame_srv);
    d->ctx->lpVtbl->PSSetSamplers(d->ctx, 0, 1, &d->sampler);

    /* Draw fullscreen triangle (3 vertices, no vertex buffer) */
    d->ctx->lpVtbl->Draw(d->ctx, 3, 0);
    d->ctx->lpVtbl->PSSetShaderResources(d->ctx, 0, 1, &null_srv);
    if (shared) {
        d->ctx->lpVtbl->Flush(d->ctx);
    }

    LeaveCriticalSection(&d->frame_cs);
    hr = d->swap_chain->lpVtbl->Present(d->swap_chain,
        (d->swap_flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) ? 0 : 1,
        (d->swap_flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) ? DXGI_PRESENT_ALLOW_TEARING : 0);
    if (FAILED(hr)) d3d_recover(d);
    return;

shared_error:
    d->present_ready = d->present_event != NULL;
    idd_shared_fail(d);
    LeaveCriticalSection(&d->frame_cs);
}

static void d3d_cleanup(VmDisplayIdd *d)
{
    if (d->present_event) CloseHandle(d->present_event);
    d->present_event = NULL;
    d->swap_flags = 0;
    d->present_ready = FALSE;
    d->render_pending = FALSE;
    idd_shared_release(d);
    if (d->ctx) d->ctx->lpVtbl->ClearState(d->ctx);
    if (d->sampler)    { d->sampler->lpVtbl->Release(d->sampler);       d->sampler = NULL; }
    if (d->ps)         { d->ps->lpVtbl->Release(d->ps);                 d->ps = NULL; }
    if (d->vs)         { d->vs->lpVtbl->Release(d->vs);                 d->vs = NULL; }
    if (d->frame_srv)  { d->frame_srv->lpVtbl->Release(d->frame_srv);   d->frame_srv = NULL; }
    if (d->frame_tex)  { d->frame_tex->lpVtbl->Release(d->frame_tex);   d->frame_tex = NULL; }
    if (d->rtv)        { d->rtv->lpVtbl->Release(d->rtv);               d->rtv = NULL; }
    if (d->swap_chain) { d->swap_chain->lpVtbl->Release(d->swap_chain); d->swap_chain = NULL; }
    if (d->ctx)        { d->ctx->lpVtbl->Release(d->ctx);               d->ctx = NULL; }
    if (d->device)     { d->device->lpVtbl->Release(d->device);         d->device = NULL; }
}

static void d3d_recover(VmDisplayIdd *d)
{
    EnterCriticalSection(&d->frame_cs);
    idd_shared_fail(d);
    d->software_renderer = TRUE;
    d3d_cleanup(d);
    if (!d3d_init(d)) d3d_cleanup(d);
    d->render_retry_at = GetTickCount64() + 1000;
    d->frame_dirty = TRUE;
    LeaveCriticalSection(&d->frame_cs);
}

static void d3d_refresh_gpu(VmDisplayIdd *d)
{
    EnterCriticalSection(&d->frame_cs);
    d3d_cleanup(d);
    d->software_renderer = FALSE;
    d->shared_disabled = FALSE;
    if (!d3d_init(d)) {
        d3d_cleanup(d);
        d->software_renderer = TRUE;
        d->shared_disabled = TRUE;
        d->render_retry_at = GetTickCount64() + 1000;
    } else {
        d3d_resize_swap_chain(d);
    }
    d->frame_dirty = TRUE;
    InterlockedExchange(&d->gpu_refresh_requested, 0);
    WakeAllConditionVariable(&d->gpu_refresh_done);
    LeaveCriticalSection(&d->frame_cs);
}

/* ==================================================================
 * Guest cursor — create HCURSOR from received bitmap
 * ================================================================== */

/* Cursor types from IddCx IDDCX_CURSOR_SHAPE_TYPE */
#define CURSOR_TYPE_MASKED_COLOR  1
#define CURSOR_TYPE_ALPHA         2

static HCURSOR create_cursor_from_bitmap(UINT width, UINT height,
                                          UINT xhot, UINT yhot,
                                          UINT cursor_type, UINT pitch,
                                          UINT shape_data_size,
                                          const BYTE *shape_data)
{
    HCURSOR result = NULL;
    BITMAPINFO bmi;
    HBITMAP hColor = NULL, hMask = NULL;
    ICONINFO ii;
    HDC hdc;

    if (width == 0 || height == 0 || width > 256 || height > 256)
        return NULL;

    /* shape_data holds exactly shape_data_size bytes; both copy paths read up
       to (height-1)*pitch + width*4 bytes. Require the stride to cover a row
       and the total to cover all rows, else a tiny buffer with large
       width/height/pitch would over-read. */
    if (pitch < width * 4 || (UINT64)pitch * height > (UINT64)shape_data_size)
        return NULL;

    hdc = GetDC(NULL);

    if (cursor_type == CURSOR_TYPE_MASKED_COLOR) {
        /* MASKED_COLOR (IddCx 1.10 / QueryHardwareCursor3): single 32bpp BGRA
           image where the alpha channel encodes the AND mask.
           Height is the ACTUAL cursor height (not doubled).
           Per pixel: A = AND mask (0xFF = transparent/XOR, 0x00 = opaque),
                      B,G,R = XOR color values.
           We extract A into a 1bpp monochrome hbmMask and BGR into hbmColor. */
        UINT mask_row_bytes = (width + 7) / 8;
        /* CreateBitmap consumes WORD-aligned rows, unlike a DWORD-aligned
           DIB. */
        UINT mask_pitch = (mask_row_bytes + 1) & ~1u;
        void *color_bits = NULL;
        BYTE *mask_buf;
        UINT row, col;

        /* Build 1bpp AND mask from alpha channel */
        mask_buf = (BYTE *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                                      mask_pitch * height);
        if (!mask_buf) { ReleaseDC(NULL, hdc); return NULL; }

        for (row = 0; row < height; row++) {
            const BYTE *src_row = shape_data + row * pitch;
            BYTE *dst_row = mask_buf + row * mask_pitch;
            for (col = 0; col < width; col++) {
                BYTE alpha = src_row[col * 4 + 3];  /* A channel */
                if (alpha != 0)
                    dst_row[col / 8] |= (0x80 >> (col & 7));
            }
        }
        hMask = CreateBitmap((int)width, (int)height, 1, 1, mask_buf);
        HeapFree(GetProcessHeap(), 0, mask_buf);

        /* XOR color bitmap (32bpp, top-down) — copy full BGRA data */
        ZeroMemory(&bmi, sizeof(bmi));
        bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth       = (LONG)width;
        bmi.bmiHeader.biHeight      = -(LONG)height;
        bmi.bmiHeader.biPlanes      = 1;
        bmi.bmiHeader.biBitCount    = 32;
        bmi.bmiHeader.biCompression = BI_RGB;

        hColor = CreateDIBSection(hdc, &bmi, DIB_RGB_COLORS, &color_bits, NULL, 0);
        if (hColor && color_bits) {
            UINT dst_pitch = width * 4;
            for (row = 0; row < height; row++) {
                const BYTE *src = shape_data + row * pitch;
                BYTE *dst = (BYTE *)color_bits + row * dst_pitch;
                for (col = 0; col < width; col++) {
                    dst[col * 4 + 0] = src[col * 4 + 0];  /* B */
                    dst[col * 4 + 1] = src[col * 4 + 1];  /* G */
                    dst[col * 4 + 2] = src[col * 4 + 2];  /* R */
                    dst[col * 4 + 3] = 0;                  /* A = 0, AND mask handles transparency */
                }
            }
        }

        ReleaseDC(NULL, hdc);

        if (!hColor || !hMask) {
            if (hColor) DeleteObject(hColor);
            if (hMask)  DeleteObject(hMask);
            return NULL;
        }

        ii.fIcon    = FALSE;
        ii.xHotspot = xhot;
        ii.yHotspot = yhot;
        ii.hbmMask  = hMask;
        ii.hbmColor = hColor;

    } else {
        /* ALPHA (type 2): 32bpp BGRA with premultiplied alpha.
           Height is the real cursor height.

           The 32-bpp DIB section with BI_RGB doesn't tell Windows that
           the top byte is alpha — Windows treats it as 24-bit RGB +
           padding and, with an all-zero AND mask, renders EVERY pixel
           opaque. For cursors whose transparent regions are stored as
           (0,0,0,0) (e.g. ours from Linux), that paints a black square
           around the cursor. Windows-VDD cursors happen not to trigger
           this because their transparent regions have non-zero RGB.

           Fix: build the AND mask from the alpha channel — bit set
           (1) = transparent, bit cleared (0) = opaque. Threshold low
           (any alpha > 0 = opaque) preserves anti-aliased edges, the
           alpha channel then handles smooth blending of those edges.

           Use BITMAPV4HEADER with explicit alpha mask instead of
           BITMAPINFOHEADER+BI_RGB. The latter is ambiguous at 32-bpp:
           some Windows paths treat it as XRGB (alpha ignored, RGB
           rendered at full opacity → cursor body looks too bright).
           V4 with bV4AlphaMask = 0xFF000000 settles it. */
        void *color_bits = NULL;
        UINT row, col, dst_pitch;
        UINT mask_row_bytes, mask_pitch;
        BYTE *mask_buf;
        BITMAPV4HEADER bv4;

        ZeroMemory(&bv4, sizeof(bv4));
        bv4.bV4Size          = sizeof(BITMAPV4HEADER);
        bv4.bV4Width         = (LONG)width;
        bv4.bV4Height        = -(LONG)height;
        bv4.bV4Planes        = 1;
        bv4.bV4BitCount      = 32;
        bv4.bV4V4Compression = BI_BITFIELDS;
        bv4.bV4RedMask       = 0x00FF0000;
        bv4.bV4GreenMask     = 0x0000FF00;
        bv4.bV4BlueMask      = 0x000000FF;
        bv4.bV4AlphaMask     = 0xFF000000;

        hColor = CreateDIBSection(hdc, (BITMAPINFO *)&bv4,
                                  DIB_RGB_COLORS, &color_bits, NULL, 0);
        if (!hColor || !color_bits) {
            ReleaseDC(NULL, hdc);
            return NULL;
        }

        dst_pitch = width * 4;
        for (row = 0; row < height; row++) {
            memcpy((BYTE *)color_bits + row * dst_pitch,
                   shape_data + row * pitch,
                   dst_pitch);
        }

        /* AND mask, 1bpp, WORD-aligned for CreateBitmap. Bit set = transparent. */
        mask_row_bytes = (width + 7) / 8;
        mask_pitch     = (mask_row_bytes + 1) & ~1u;
        mask_buf = (BYTE *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                                      (size_t)mask_pitch * height);
        if (!mask_buf) {
            DeleteObject(hColor);
            ReleaseDC(NULL, hdc);
            return NULL;
        }
        for (row = 0; row < height; row++) {
            const BYTE *src_row = shape_data + row * pitch;
            BYTE *dst_row = mask_buf + row * mask_pitch;
            for (col = 0; col < width; col++) {
                if (src_row[col * 4 + 3] == 0)
                    dst_row[col / 8] |= (0x80 >> (col & 7));
            }
        }
        hMask = CreateBitmap((int)width, (int)height, 1, 1, mask_buf);
        HeapFree(GetProcessHeap(), 0, mask_buf);

        ReleaseDC(NULL, hdc);

        if (!hMask) {
            DeleteObject(hColor);
            return NULL;
        }

        ii.fIcon    = FALSE;
        ii.xHotspot = xhot;
        ii.yHotspot = yhot;
        ii.hbmMask  = hMask;
        ii.hbmColor = hColor;
    }

    result = (HCURSOR)CreateIconIndirect(&ii);

    DeleteObject(hColor);
    DeleteObject(hMask);

    return result;
}

/* ==================================================================
 * Recv thread - connects to VM, receives frames, updates frame_buf
 * ================================================================== */

static void integration_log_callback(void *user_data, const wchar_t *msg)
{
    VmDisplayIdd *d = (VmDisplayIdd *)user_data;
    idd_log(d, L"%s", msg);
}

/* Clipboard focus: this viewer is one focus client of the VM's clipboard coordinator. */
static void idd_clipboard_focus(VmDisplayIdd *d, HWND hwnd)
{
    if (d && d->integration)
        vm_integration_client_focus(d->integration, d->clip_client, d->input_focused && !IsIconic(hwnd));
}

static DWORD WINAPI idd_recv_thread_proc(LPVOID param)
{
    VmDisplayIdd *d = (VmDisplayIdd *)param;
    WSADATA wsa;
    BYTE *recv_buf = NULL;
    AsbGpuBroker *broker = NULL;
    HANDLE input_thread;
    UINT recv_capacity = DEFAULT_WIDTH * DEFAULT_HEIGHT * 4;

    WSAStartup(MAKEWORD(2, 2), &wsa);

    /* Allocate receive buffer for frame pixel data */
    recv_buf = (BYTE *)HeapAlloc(GetProcessHeap(), 0, recv_capacity);
    if (!recv_buf) {
        ui_log(L"IDD recv: failed to allocate receive buffer");
        return 1;
    }

    /* Tell the agent to respawn input helper in console session */
    VmInstance *vm = asb_find_vm_by_id(d->vm_id);
    if (!d->stop && vm && vm->agent_online) {
        idd_log(d, L"Sending idd_connect to agent...");
        vm_agent_send(vm, "idd_connect", NULL, 0, 5000);
    }

    input_thread = CreateThread(NULL, 0, idd_input_thread_proc, d, 0, NULL);
    if (!input_thread) {
        ui_log(L"IDD: Failed to create input thread.");
        HeapFree(GetProcessHeap(), 0, recv_buf);
        WSACleanup();
        PostMessageW(d->hwnd, WM_CLOSE, 0, 0);
        return 1;
    }

    while (!d->stop) {
        SOCKET s;
        FrameHeader hdr;

        /* Try to connect frame channel (VDD driver, GUID :0002) */
        idd_log(d, L"Connecting to frame service...");
        {
            GUID svc; hcs_service_guid(d->os_type, 2, &svc);
            s = connect_to_hv_service(&d->runtime_id, &svc, 3000);
        }
        if (s == INVALID_SOCKET) {
            int wait;
            idd_log(d, L"Connection failed, retrying in 3s.");
            for (wait = 0; wait < 3000 && !d->stop; wait += 500)
                Sleep(500);
            continue;
        }

        vm = asb_find_vm_by_id(d->vm_id);
        EnterCriticalSection(&d->frame_cs);
        if (!d->stop && d->shared_thread && vm && vm->running &&
            wcscmp(d->gpu_id, vm->gpu_id) != 0) {
            wcscpy_s(d->gpu_id, ARRAYSIZE(d->gpu_id), vm->gpu_id);
            InterlockedExchange(&d->gpu_refresh_requested, 1);
            SetEvent(d->shared_wake);
            while (d->gpu_refresh_requested && !d->stop)
                SleepConditionVariableCS(&d->gpu_refresh_done, &d->frame_cs, 100);
        }
        if (d->stop) {
            LeaveCriticalSection(&d->frame_cs);
            closesocket(s);
            break;
        }
        d->frame_socket = s;
        d->shared_offered = FALSE;
        d->shared_rejected = FALSE;
        d->shared_session = 0;
        d->windows_cpu_resize = FALSE;
        d->shared_resize = FALSE;
        LeaveCriticalSection(&d->frame_cs);
        if (vm && ((_wcsicmp(d->os_type, L"windows") == 0 && !d->windows_control_disabled) ||
            (_wcsicmp(d->os_type, L"windows") != 0 && vm->gpu_mode == GPU_DEFAULT && !d->shared_disabled))) {
            static volatile LONG gpu_session_id;
            DisplayGpuPacket query = {0};
            DWORD send_timeout = 1000;
            query.magic = DISPLAY_GPU_MAGIC;
            query.type = DISPLAY_GPU_QUERY;
            query.version = DISPLAY_GPU_VERSION;
            query.reserved = _wcsicmp(d->os_type, L"windows") == 0
                ? DISPLAY_GPU_CAP_RESIZE : DISPLAY_GPU_CAP_FENCE | DISPLAY_GPU_CAP_RESIZE;
            if (_wcsicmp(d->os_type, L"windows") == 0) query.reserved |= DISPLAY_GPU_CAP_CPU_RESIZE;
            query.reserved |= DISPLAY_GPU_CAP_REFRESH;
            query.reserved |= DISPLAY_GPU_CAP_SNAPSHOT;
            query.session = ((UINT64)GetCurrentProcessId() << 32) |
                            (UINT32)InterlockedIncrement(&gpu_session_id);
            d->shared_session = query.session;
            setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&send_timeout, sizeof(send_timeout));
            if (!idd_send_gpu(s, &query)) shutdown(s, SD_BOTH);
        }

        idd_log(d, L"Frame channel connected.");
        d->cursor_visible = TRUE;
        PostMessageW(d->hwnd, WM_IDD_CURSOR_CHANGED, 0, 0);

        /* Receive loop — reads magic first to dispatch frame vs cursor */
        while (!d->stop) {
            RECT dirty_rects[MAX_DIRTY_RECTS];
            UINT32 data_size;
            UINT32 rect_count;
            UINT32 i;
            UINT32 magic;
            BOOL resolution_changed = FALSE;

            /* Peek at magic to determine message type */
            if (!recv_exact(d, s, &magic, sizeof(magic), d->shared_ready || d->windows_cpu_resize))
                break;

            if (magic == DISPLAY_GPU_MAGIC) {
                DisplayGpuPacket packet;
                packet.magic = magic;
                if (!recv_exact(d, s, (BYTE *)&packet + sizeof(magic), sizeof(packet) - sizeof(magic), FALSE))
                    break;
                if (packet.version != DISPLAY_GPU_VERSION) {
                    d->shared_disabled = TRUE;
                    if (_wcsicmp(d->os_type, L"windows") == 0) {
                        d->windows_control_disabled = TRUE;
                        idd_log(d, L"Guest display protocol is incompatible; update the guest VDD. Using CPU frames without resize.");
                    }
                    break;
                }
                if (!d->shared_session || packet.session != d->shared_session) break;
                if (packet.type == DISPLAY_GPU_CAPS) {
                    UINT slot;
                    if (d->shared_offered) break;
                    d->shared_offered = TRUE;
                    if (_wcsicmp(d->os_type, L"windows") != 0 &&
                        (packet.reserved & DISPLAY_GPU_CAP_FENCE)) {
                        if (!idd_shared_start_linux(d, s, &packet, &broker)) break;
                        continue;
                    }
                    EnterCriticalSection(&d->frame_cs);
                    d->shared_resize = (packet.reserved & DISPLAY_GPU_CAP_RESIZE) != 0;
                    d->windows_cpu_resize = _wcsicmp(d->os_type, L"windows") == 0 &&
                        asb_windows_cpu_resize_capability(packet.version, packet.reserved);
                    d->shared_refresh = (packet.reserved & DISPLAY_GPU_CAP_REFRESH) != 0;
                    d->shared_screenshot = (packet.reserved & DISPLAY_GPU_CAP_SNAPSHOT) != 0;
                    d->shared_refresh_rate = d->shared_refresh ? (UINT)packet.handle : 60;
                    d->shared_width = packet.width;
                    d->shared_height = packet.height;
                    d->guest_size_mode = packet.slot;
                    LeaveCriticalSection(&d->frame_cs);
                    if (_wcsicmp(d->os_type, L"windows") == 0 &&
                        (d->shared_disabled || !vm || vm->gpu_mode != GPU_DEFAULT)) continue;
                    for (slot = 0; slot < DISPLAY_GPU_SLOTS; ++slot) {
                        if (!idd_shared_offer(d, s, &packet, slot)) break;
                    }
                    if (slot != DISPLAY_GPU_SLOTS) break;
                } else if (packet.type == DISPLAY_GPU_OFFER && broker) {
                    if (!idd_shared_import_linux(d, s, &packet, broker)) break;
                } else if (packet.type == DISPLAY_GPU_READY && !broker) {
                    BOOL ready = TRUE;
                    UINT slot;
                    if (packet.slot >= DISPLAY_GPU_SLOTS) break;
                    EnterCriticalSection(&d->frame_cs);
                    if (packet.status != S_OK) {
                        d->shared_rejected = TRUE;
                        idd_shared_release(d);
                        LeaveCriticalSection(&d->frame_cs);
                        continue;
                    }
                    if (d->shared_disabled || d->shared_rejected || d->shared_ready || !d->shared_offered) {
                        LeaveCriticalSection(&d->frame_cs);
                        break;
                    }
                    d->shared_slots[packet.slot].ready = d->shared_slots[packet.slot].texture != NULL;
                    for (slot = 0; slot < DISPLAY_GPU_SLOTS; ++slot)
                        ready = ready && d->shared_slots[slot].ready;
                    d->shared_ready = ready;
                    if (ready) SetEvent(d->shared_wake);
                    LeaveCriticalSection(&d->frame_cs);
                } else if (packet.type == DISPLAY_GPU_SNAPSHOT && !broker) {
                    HRESULT status = S_FALSE;
                    EnterCriticalSection(&d->frame_cs);
                    if (d->shared_screenshot && d->shared_ready && packet.slot < DISPLAY_GPU_SLOTS) {
                        IddSharedSlot *slot = &d->shared_slots[packet.slot];
                        if (slot->acquired && slot->mutex && !slot->screenshot_yielded) {
                            status = slot->mutex->lpVtbl->ReleaseSync(slot->mutex, 2);
                            if (status == S_OK) {
                                slot->acquired = FALSE;
                                slot->screenshot_yielded = GetTickCount64();
                                SetEvent(d->shared_wake);
                            }
                        }
                    }
                    LeaveCriticalSection(&d->frame_cs);
                    packet.status = status;
                    if (!idd_send_gpu(s, &packet)) break;
                } else if (packet.type == DISPLAY_GPU_RESIZED) {
                    if (_wcsicmp(d->os_type, L"windows") == 0) {
                        EnterCriticalSection(&d->frame_cs);
                        BOOL matched = asb_resize_reply(&d->windows_resize_state, &packet);
                        if (matched && packet.status == S_OK) d->guest_size_mode = packet.slot;
                        LeaveCriticalSection(&d->frame_cs);
                        if (!matched) continue;
                    }
                    if (packet.status != S_OK) {
                        d->size_reconnect_until = 0;
                        idd_log(d, L"Display resize rejected (0x%08X); keeping the last working display. The guest VDD may need updating.", packet.status);
                        if (broker) PostMessageW(d->hwnd, WM_IDD_DISPLAY_SIZE, TRUE, packet.status);
                    } else if (broker && packet.slot <= DISPLAY_SIZE_WINDOW) {
                        EnterCriticalSection(&d->frame_cs);
                        d->guest_size_mode = packet.slot;
                        if (d->shared_refresh && packet.handle) d->shared_refresh_rate = (UINT)packet.handle;
                        LeaveCriticalSection(&d->frame_cs);
                    }
                } else {
                    break;
                }
                continue;
            }

            if (magic == CURSOR_MAGIC) {
                /* Read rest of cursor header (already read magic) */
                CursorHeader chdr;
                chdr.magic = magic;
                if (!recv_exact(d, s, (BYTE *)&chdr + sizeof(UINT32),
                                sizeof(CursorHeader) - sizeof(UINT32), FALSE))
                    break;

                BOOL cursor_changed = d->cursor_visible != (chdr.visible != 0);
                d->cursor_visible = chdr.visible != 0;

                if (chdr.shape_updated && chdr.shape_data_size > 0) {
                    BYTE *cursor_buf;
                    if (chdr.shape_data_size > MAX_CURSOR_SIZE) {
                        idd_log(d, L"Cursor data too large (%u), reconnecting.",
                               chdr.shape_data_size);
                        break;
                    }
                    cursor_buf = (BYTE *)HeapAlloc(GetProcessHeap(), 0,
                                                    chdr.shape_data_size);
                    if (!cursor_buf) break;

                    if (!recv_exact(d, s, cursor_buf, (int)chdr.shape_data_size, FALSE)) {
                        HeapFree(GetProcessHeap(), 0, cursor_buf);
                        break;
                    }

                    /* Create new cursor from bitmap */
                    {
                        HCURSOR new_cursor = create_cursor_from_bitmap(
                            chdr.width, chdr.height, chdr.xhot, chdr.yhot,
                            chdr.cursor_type, chdr.pitch,
                            chdr.shape_data_size, cursor_buf);
                        if (new_cursor) {
                            HCURSOR old = d->guest_cursor;
                            d->guest_cursor = new_cursor;
                            d->cursor_shape_id = chdr.shape_id;
                            if (old) DestroyCursor(old);
                            cursor_changed = TRUE;
                        }
                    }

                    HeapFree(GetProcessHeap(), 0, cursor_buf);
                }
                if (cursor_changed)
                    PostMessageW(d->hwnd, WM_IDD_CURSOR_CHANGED, 0, 0);
                continue;  /* back to message loop */
            }

            if (magic != FRAME_MAGIC) {
                idd_log(d, L"Bad magic 0x%08X, reconnecting.", magic);
                break;
            }

            /* Read rest of frame header (already read magic) */
            hdr.magic = magic;
            if (!recv_exact(d, s, (BYTE *)&hdr + sizeof(UINT32),
                            sizeof(FrameHeader) - sizeof(UINT32), FALSE))
                break;

            /* Sanity checks */
            if (hdr.width == 0 || hdr.height == 0 ||
                hdr.width > 7680 || hdr.height > 4320 ||
                hdr.stride < hdr.width * 4) {
                idd_log(d, L"Invalid frame dimensions %ux%u stride %u.",
                       hdr.width, hdr.height, hdr.stride);
                break;
            }

            rect_count = hdr.dirty_rect_count;
            if (rect_count > MAX_DIRTY_RECTS) {
                idd_log(d, L"Too many dirty rects (%u), reconnecting.", rect_count);
                break;
            }

            /* Read dirty rects */
            if (rect_count > 0) {
                if (!recv_exact(d, s, dirty_rects, (int)(rect_count * sizeof(RECT)), FALSE))
                    break;
            }

            /* Read data_size */
            if (!recv_exact(d, s, &data_size, 4, FALSE))
                break;

            if (data_size > MAX_FRAME_DATA_SIZE) {
                idd_log(d, L"Frame data too large (%u bytes), reconnecting.", data_size);
                break;
            }
            if (data_size > recv_capacity) {
                BYTE *new_buf = (BYTE *)HeapReAlloc(GetProcessHeap(), 0, recv_buf, data_size);
                if (!new_buf) break;
                recv_buf = new_buf;
                recv_capacity = data_size;
            }

            /* Read pixel data */
            if (data_size > 0) {
                if (!recv_exact(d, s, recv_buf, (int)data_size, FALSE))
                    break;
            }

            /* Update CPU-side frame buffer */
            EnterCriticalSection(&d->frame_cs);

            /* Reallocate frame_buf if resolution changed */
            if (!d->frame_buf || hdr.width != d->frame_width || hdr.height != d->frame_height) {
                UINT new_stride = hdr.width * 4;
                UINT new_size   = new_stride * hdr.height;
                BYTE *new_buf   = (BYTE *)HeapAlloc(GetProcessHeap(),
                                                     HEAP_ZERO_MEMORY, new_size);
                if (new_buf) {
                    if (d->frame_buf)
                        HeapFree(GetProcessHeap(), 0, d->frame_buf);
                    d->frame_buf    = new_buf;
                    d->frame_width  = hdr.width;
                    d->frame_height = hdr.height;
                    d->frame_stride = new_stride;
                    resolution_changed = TRUE;
                } else {
                    LeaveCriticalSection(&d->frame_cs);
                    break;
                }
            }

            if (rect_count == 0) {
                /* Full frame update */
                UINT row;
                UINT copy_w = hdr.width * 4;
                BYTE *src = recv_buf;
                /* Bound source rows by the bytes actually received: width/height/
                   stride and data_size are independent guest-controlled fields, so
                   only data_size/stride rows of recv_buf hold valid pixels. */
                UINT src_rows = hdr.stride ? (UINT)(data_size / hdr.stride) : 0;
                if (copy_w > d->frame_stride) copy_w = d->frame_stride;
                if (copy_w > hdr.stride)      copy_w = hdr.stride;

                for (row = 0; row < hdr.height && row < d->frame_height &&
                              row < src_rows; row++) {
                    memcpy(d->frame_buf + row * d->frame_stride,
                           src + row * hdr.stride,
                           copy_w);
                }
            } else {
                /* Dirty rect updates — pixel data is per-rect rows concatenated */
                BYTE *src = recv_buf;
                for (i = 0; i < rect_count; i++) {
                    LONG left   = dirty_rects[i].left;
                    LONG top    = dirty_rects[i].top;
                    LONG right  = dirty_rects[i].right;
                    LONG bottom = dirty_rects[i].bottom;
                    UINT rect_w, rect_h, row;
                    UINT rect_row_bytes;

                    /* Clamp to frame bounds */
                    if (left < 0) left = 0;
                    if (top  < 0) top  = 0;
                    if (right  > (LONG)d->frame_width)  right  = (LONG)d->frame_width;
                    if (bottom > (LONG)d->frame_height) bottom = (LONG)d->frame_height;
                    if (left >= right || top >= bottom) continue;

                    rect_w = (UINT)(right - left);
                    rect_h = (UINT)(bottom - top);
                    rect_row_bytes = rect_w * 4;

                    /* Refuse to read past the bytes actually received into recv_buf. */
                    if ((size_t)(src - recv_buf) + (size_t)rect_row_bytes * rect_h >
                        (size_t)data_size)
                        break;

                    for (row = 0; row < rect_h; row++) {
                        UINT dst_y = (UINT)top + row;
                        memcpy(d->frame_buf + dst_y * d->frame_stride + (UINT)left * 4,
                               src + row * rect_row_bytes,
                               rect_row_bytes);
                    }
                    src += rect_row_bytes * rect_h;
                }
            }

            if (d->windows_cpu_resize) {
                d->shared_width = d->frame_width;
                d->shared_height = d->frame_height;
                asb_resize_observe(&d->windows_resize_state, d->frame_width, d->frame_height, d->guest_size_mode);
            }
            d->frame_dirty = TRUE;
            if (d->display_width != d->frame_width || d->display_height != d->frame_height) {
                d->display_width = d->frame_width;
                d->display_height = d->frame_height;
                PostMessageW(d->hwnd, WM_IDD_DISPLAY_SIZE, TRUE, 0);
            }
            LeaveCriticalSection(&d->frame_cs);
            if (resolution_changed) {
                idd_log(d, L"Frame resolution changed: %ux%u (stride=%u)",
                        hdr.width, hdr.height, hdr.stride);
                idd_log(d, L"Resolution changed to %ux%u.", hdr.width, hdr.height);
            }
            if (!d->frame_connected) {
                d->frame_connected = TRUE;
                PostMessageW(d->hwnd, WM_IDD_CURSOR_CHANGED, 0, 0);
            }

            /* Signal the window thread to repaint */
            if (d->hwnd && IsWindow(d->hwnd))
                PostMessageW(d->hwnd, WM_IDD_FRAME_READY, 0, 0);
        }

        /* Frame channel lost — close it but keep input alive */
        EnterCriticalSection(&d->frame_cs);
        if (d->explicit_size_request && d->size_request.type && !d->windows_resize_state.pending.type) {
            d->size_request.session = d->shared_session;
            if (asb_resize_begin(&d->windows_resize_state, &d->size_request, GetTickCount64()) == 1)
                asb_resize_fail(&d->windows_resize_state, (UINT32)HRESULT_FROM_WIN32(ERROR_CONNECTION_ABORTED));
            ZeroMemory(&d->size_request, sizeof(d->size_request));
            d->explicit_size_request = FALSE;
            idd_log(d, L"Display disconnected before resize could be sent; keeping the last working mode.");
        }
        if (_wcsicmp(d->os_type, L"windows") != 0 && d->shared_ready && !d->shared_disabled)
            d->size_reconnect_until = GetTickCount64() + 10000;
        d->frame_socket = INVALID_SOCKET;
        d->windows_cpu_resize = FALSE;
        d->shared_resize = FALSE;
        idd_shared_release(d);
        LeaveCriticalSection(&d->frame_cs);
        asb_gpu_broker_close(broker);
        broker = NULL;
        d->frame_connected = FALSE;
        d->cursor_visible = TRUE;
        PostMessageW(d->hwnd, WM_IDD_CURSOR_CHANGED, 0, 0);
        closesocket(s);
        idd_log(d, L"Frame channel disconnected, reconnecting...");

        /* Wait before reconnecting frame channel */
        {
            int wait;
            int delay = GetTickCount64() < d->size_reconnect_until ? 100 : 3000;
            for (wait = 0; wait < delay && !d->stop; wait += 100)
                Sleep(100);
        }
    }

    WaitForSingleObject(input_thread, INFINITE);
    CloseHandle(input_thread);

    if (recv_buf)
        HeapFree(GetProcessHeap(), 0, recv_buf);

    WSACleanup();
    return 0;
}

/* ==================================================================
 * Window thread — creates window, initializes D3D11, runs message pump
 * ================================================================== */

static DWORD WINAPI idd_window_thread_proc(LPVOID param)
{
    VmDisplayIdd *d = (VmDisplayIdd *)param;
    wchar_t title[300];
    MSG msg;
    HRESULT apartment = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    BOOL winui = SUCCEEDED(apartment) && SUCCEEDED(asb_winui_thread_start());

    ensure_idd_class(d->hInstance);

    swprintf_s(title, 300, L"%s - IDD Display", d->vm_name);

    /* Correct the Windows client size using the created window's actual DPI. */
    {
        /* WS_OVERLAPPEDWINDOW stays so snapping, animations and resizing remain native; the
           custom title bar replaces only the caption. Shown once sized for the title bar. */
        DWORD style   = WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN;
        DWORD exstyle = 0;
        BOOL windows = _wcsicmp(d->os_type, L"windows") == 0;
        RECT wr = { 0, 0, 1920, 1080 };
        if (windows) {
            wr.right = (LONG)d->saved_windowed_width;
            wr.bottom = (LONG)d->saved_windowed_height;
        }
        if (windows) AdjustWindowRectExForDpi(&wr, style, FALSE, exstyle, GetDpiForSystem());
        else AdjustWindowRectEx(&wr, style, FALSE, exstyle);

        d->hwnd = CreateWindowExW(
            exstyle, IDD_DISPLAY_CLASS, title, style,
            CW_USEDEFAULT, CW_USEDEFAULT,
            wr.right - wr.left, wr.bottom - wr.top,
            NULL, NULL, d->hInstance, d);
    }

    if (!d->hwnd) {
        ui_log(L"IDD: CreateWindowEx failed (0x%08X)", GetLastError());
        d->open = FALSE;
        asb_fullscreen_discard_requests(WM_IDD_FULLSCREEN);
        if (winui) asb_winui_thread_stop();
        if (SUCCEEDED(apartment)) CoUninitialize();
        return 1;
    }

    BOOL dark_caption = TRUE;
    app_logo_attach(d->hwnd);
    DwmSetWindowAttribute(d->hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark_caption, sizeof(dark_caption));
    if (winui) {
        ViewerChromeConfig chrome = { TRUE, TRUE, WM_IDD_TAKE_CONTROL, idd_chrome_menu_items, d, d->vm_name };
        d->chrome = viewer_chrome_create(d->hwnd, &chrome);
    }
    if (!d->chrome) ui_log(L"IDD: The WinUI viewer toolbar could not be created.");
    if (_wcsicmp(d->os_type, L"windows") == 0)
        idd_size_window_content(d, d->saved_windowed_width, d->saved_windowed_height);
    else
        idd_size_window_content(d, 1920, 1080);
    ShowWindow(d->hwnd, SW_SHOW);

    /* The window menu stays stock; viewer options live in the Power and View menus. */
    idd_enable_dark_menus(d->hwnd);

    /* Bring the display window to the foreground on open */
    ShowWindow(d->hwnd, SW_SHOW);
    BringWindowToTop(d->hwnd);
    SetForegroundWindow(d->hwnd);

    /* Render child fills the content area below the title bar */
    {
        RECT rc;
        idd_content_rect(d, &rc);

        d->render_hwnd = CreateWindowExW(
            0, IDD_RENDER_CLASS, NULL,
            WS_CHILD | WS_VISIBLE,
            rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top,
            d->hwnd, NULL, d->hInstance, NULL);
        idd_layout_children(d);
    }

    /* Separate top-level log window */
    {
        wchar_t log_title[300];
        HFONT font;
        swprintf_s(log_title, 300, L"%s - IDD Log", d->vm_name);

        /* Created hidden — shown on demand via the "Show Log" system-menu item. */
        d->log_hwnd = CreateWindowExW(
            0, L"AppSandboxIddLog", log_title,
            WS_OVERLAPPEDWINDOW | WS_VSCROLL,
            CW_USEDEFAULT, CW_USEDEFAULT, LOG_WINDOW_W, LOG_WINDOW_H,
            NULL, NULL, d->hInstance, NULL);

        if (d->log_hwnd) {
            /* Dark mode title bar to match AppSandbox main window */
            BOOL dark = TRUE;
            app_logo_attach(d->log_hwnd);
            DwmSetWindowAttribute(d->log_hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));

            /* Fill the log window with a listbox */
            RECT lrc;
            GetClientRect(d->log_hwnd, &lrc);
            d->log_list_hwnd = CreateWindowExW(
                0, L"LISTBOX", NULL,
                WS_CHILD | WS_VISIBLE | WS_VSCROLL | LBS_EXTENDEDSEL | LBS_HASSTRINGS,
                0, 0, lrc.right, lrc.bottom,
                d->log_hwnd, (HMENU)(INT_PTR)IDC_LOG_LIST, d->hInstance, NULL);

            /* Subclass the listbox so Ctrl+A / Ctrl+C work when it has focus */
            if (d->log_list_hwnd)
                g_orig_listbox_proc = (WNDPROC)SetWindowLongPtrW(
                    d->log_list_hwnd, GWLP_WNDPROC, (LONG_PTR)idd_log_listbox_proc);

            font = CreateFontW(-12, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                               DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                               CLIP_DEFAULT_PRECIS, DEFAULT_QUALITY,
                               FIXED_PITCH | FF_MODERN, L"Consolas");
            if (font && d->log_list_hwnd)
                SendMessageW(d->log_list_hwnd, WM_SETFONT, (WPARAM)font, TRUE);
        }
        idd_log(d, L"IDD display started.");
    }

    /* Initialize D3D11 */
    if (!d3d_init(d)) {
        ui_log(L"IDD: D3D11 initialization failed.");
        d3d_cleanup(d);
        d->software_renderer = TRUE;
        d->shared_disabled = TRUE;
        d->render_retry_at = GetTickCount64() + 1000;
    }
    if (SUCCEEDED(apartment))
        d->agent_overlay = agent_overlay_create(d->render_hwnd,d->hwnd,WM_IDD_TAKE_CONTROL,WM_IDD_FULLSCREEN,WM_IDD_VIEWER_OPTIONS,d->vm_id);

    agent_overlay_set_native_windowed(d->agent_overlay, d->chrome != NULL);
    agent_overlay_set_pinned(d->agent_overlay,d->fullscreen_pinned);

    /* Start the recv thread now that the window and D3D11 are ready */
    d->shared_wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    d->shared_fence_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (d->shared_wake)
        d->shared_thread = CreateThread(NULL, 0, idd_shared_thread_proc, d, 0, NULL);
    if (!d->shared_thread) d->shared_disabled = TRUE;
    d->recv_thread = CreateThread(NULL, 0, idd_recv_thread_proc, d, 0, NULL);
    if (!d->recv_thread) {
        ui_log(L"IDD: Failed to create recv thread.");
        d->stop = TRUE;
        if (d->shared_wake) SetEvent(d->shared_wake);
        if (d->shared_thread) {
            WaitForSingleObject(d->shared_thread, INFINITE);
            CloseHandle(d->shared_thread);
            d->shared_thread = NULL;
        }
        if (d->shared_fence_event) CloseHandle(d->shared_fence_event);
        d->shared_fence_event = NULL;
        if (d->shared_wake) CloseHandle(d->shared_wake);
        d->shared_wake = NULL;
        agent_overlay_destroy(d->agent_overlay);
        d->agent_overlay = NULL;
        d3d_cleanup(d);
        DestroyWindow(d->hwnd);
        d->hwnd = NULL;
        d->open = FALSE;
        asb_fullscreen_discard_requests(WM_IDD_FULLSCREEN);
        if (winui) asb_winui_thread_stop();
        if (SUCCEEDED(apartment)) CoUninitialize();
        return 1;
    }

    /* Start a present timer for steady rendering */
    SetTimer(d->hwnd, IDT_PRESENT, PRESENT_MS, NULL);

    idd_update_kbd_hook(d);

    if (d->stop)
        PostMessageW(d->hwnd, WM_CLOSE, 0, 0);

    int result;
    while ((result = GetMessageW(&msg, NULL, 0, 0)) > 0) {
        if (!d->kbd_hook && (msg.message == WM_KEYDOWN || msg.message == WM_KEYUP) &&
            idd_chrome_shortcut(d, (UINT)msg.wParam, msg.message == WM_KEYUP)) continue;
        if (asb_winui_pretranslate(&msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (result < 0 && d->hwnd) SendMessageW(d->hwnd, WM_CLOSE, 0, 0);
    if (winui) asb_winui_thread_stop();
    /* Quit can precede already-posted requests. Complete their retained references. */
    asb_fullscreen_discard_requests(WM_IDD_FULLSCREEN);
    if (SUCCEEDED(apartment)) CoUninitialize();
    return 0;
}

/* ==================================================================
 * Window procedure
 * ================================================================== */

static void idd_join_thread(HANDLE thread)
{
    while (MsgWaitForMultipleObjects(1, &thread, FALSE, INFINITE, QS_SENDMESSAGE) == WAIT_OBJECT_0 + 1) {
        MSG msg;
        PeekMessageW(&msg, NULL, 0, 0, PM_NOREMOVE);
    }
}

static void idd_select_fullscreen_resolution(VmDisplayIdd *d, HMONITOR target)
{
    UINT width = d->saved_fullscreen_width, height = d->saved_fullscreen_height;
    if (!d->fullscreen_override) {
        AsbDisplayCapabilities caps = {0};
        AsbDisplayMode maximum = {0};
        HRESULT hr = asb_get_host_display_capabilities(&caps);
        if (SUCCEEDED(hr)) hr = asb_get_host_monitor_maximum(&caps, target, &maximum);
        asb_free_host_display_capabilities(&caps);
        if (SUCCEEDED(hr)) {
            width = (UINT)maximum.width;
            height = (UINT)maximum.height;
        } else {
            MONITORINFO current = {sizeof(current)};
            DisplayGpuPacket fallback = asb_fullscreen_fallback(0, 0);
            if (GetMonitorInfoW(target, &current))
                fallback = asb_fullscreen_fallback(
                    (int64_t)current.rcMonitor.right - current.rcMonitor.left,
                    (int64_t)current.rcMonitor.bottom - current.rcMonitor.top);
            width = fallback.width;
            height = fallback.height;
            idd_log(d, L"Automatic fullscreen resolution detection failed (0x%08X); using %ux%u. Saved preferences are unchanged.",
                hr, width, height);
        }
    }
    EnterCriticalSection(&d->frame_cs);
    if (width != d->fullscreen_target_width || height != d->fullscreen_target_height) {
        /* Supersede queued requests, but allow an in-flight mode to settle. */
        ZeroMemory(&d->size_request, sizeof(d->size_request));
        d->explicit_size_request = FALSE;
    }
    d->fullscreen_target_width = width;
    d->fullscreen_target_height = height;
    LeaveCriticalSection(&d->frame_cs);
}

static BOOL idd_fit_fullscreen(VmDisplayIdd *d,HMONITOR target)
{
    MONITORINFO monitor={sizeof(monitor)};
    BOOL result;
    /* SetWindowPos synchronously generates move/size/DPI messages. */
    if (d->fullscreen_fitting) return TRUE;
    if (!GetMonitorInfoW(target,&monitor)) return FALSE;
    d->fullscreen_fitting = TRUE;
    if (_wcsicmp(d->os_type,L"windows") == 0) idd_select_fullscreen_resolution(d,target);
    d->fullscreen_monitor = target;
    result = SetWindowPos(d->hwnd,NULL,monitor.rcMonitor.left,monitor.rcMonitor.top,
        monitor.rcMonitor.right-monitor.rcMonitor.left,monitor.rcMonitor.bottom-monitor.rcMonitor.top,
        SWP_NOZORDER|SWP_NOACTIVATE|SWP_FRAMECHANGED);
    d->fullscreen_fitting = FALSE;
    if (!result) idd_log(d,L"Could not fit fullscreen viewer to the target monitor (0x%08X).",GetLastError());
    if (_wcsicmp(d->os_type,L"windows") == 0) idd_update_fullscreen_resolution(d);
    return result;
}

static BOOL idd_set_fullscreen(VmDisplayIdd *d,BOOL enabled)
{
    if (d->fullscreen==enabled) return TRUE;
    if (enabled && !agent_overlay_is_ready(d->agent_overlay)) return FALSE;
    if (enabled) {
        d->windowed_placement.length=sizeof(d->windowed_placement);
        if (!GetWindowPlacement(d->hwnd,&d->windowed_placement)) return FALSE;
        d->windowed_style=GetWindowLongPtrW(d->hwnd,GWL_STYLE);
    }
    if (_wcsicmp(d->os_type,L"windows") == 0) {
        EnterCriticalSection(&d->frame_cs);
        ZeroMemory(&d->size_request,sizeof(d->size_request));
        d->explicit_size_request=FALSE;
        LeaveCriticalSection(&d->frame_cs);
    }
    d->input_sizing=TRUE;
    idd_update_relative_mouse(d);
    agent_overlay_cancel_input(d->agent_overlay);
    InterlockedExchange(&d->fullscreen,enabled);
    if (enabled) {
        SetWindowLongPtrW(d->hwnd,GWL_STYLE,(d->windowed_style & ~(WS_OVERLAPPEDWINDOW|WS_MAXIMIZE))|WS_POPUP);
        if (!idd_fit_fullscreen(d,MonitorFromWindow(d->hwnd,MONITOR_DEFAULTTONEAREST))) {
            InterlockedExchange(&d->fullscreen,FALSE);
            SetWindowLongPtrW(d->hwnd,GWL_STYLE,d->windowed_style);
            SetWindowPlacement(d->hwnd,&d->windowed_placement);
        }
    } else {
        SetWindowLongPtrW(d->hwnd,GWL_STYLE,d->windowed_style);
        SetWindowPlacement(d->hwnd,&d->windowed_placement);
        SetWindowPos(d->hwnd,NULL,0,0,0,0,SWP_NOMOVE|SWP_NOSIZE|SWP_NOZORDER|SWP_NOACTIVATE|SWP_FRAMECHANGED);
    }
    d->input_sizing=FALSE;
    idd_layout_children(d);
    agent_overlay_set_fullscreen(d->agent_overlay,d->fullscreen);
    if (d->fullscreen && d->render_hwnd && GetForegroundWindow() == d->hwnd)
        SetFocus(d->render_hwnd);
    idd_update_display_size(d,FALSE);
    idd_update_relative_mouse(d);
    asb_events_changed();
    return d->fullscreen==enabled;
}

/* BEGIN FULLSCREEN ENTRY GATE */
typedef struct IddFullscreenPrompt {
    VmDisplayIdd *display;
    AsbFullscreenRequest *request;
} IddFullscreenPrompt;

static HRESULT CALLBACK idd_fullscreen_dialog_callback(HWND hwnd,UINT notification,WPARAM wp,LPARAM lp,LONG_PTR data)
{
    IddFullscreenPrompt *prompt=(IddFullscreenPrompt*)data;
    VmDisplayIdd *d=prompt->display;
    (void)wp;(void)lp;
    if (notification==TDN_CREATED) d->fullscreen_dialog=hwnd;
    if ((notification==TDN_CREATED || notification==TDN_TIMER) &&
        (d->stop || d->fullscreen_close_pending || asb_fullscreen_request_cancelled(prompt->request)))
        SendMessageW(hwnd,TDM_CLICK_BUTTON,IDCANCEL,0);
    if (notification==TDN_DESTROYED) d->fullscreen_dialog=NULL;
    return S_OK;
}

static BOOL idd_request_fullscreen(VmDisplayIdd *d,BOOL enabled,AsbFullscreenRequest *request)
{
    AsbDisplaySettings settings;
    BOOL checked=FALSE,result=FALSE;
    if (d->fullscreen_entry_active || d->stop || !IsWindow(d->hwnd)) return FALSE;
    if (asb_fullscreen_request_cancelled(request)) return FALSE;
    if (d->fullscreen==enabled) return TRUE;
    if (!enabled) return asb_fullscreen_request_commit(request) && idd_set_fullscreen(d,FALSE);
    if (!agent_overlay_is_ready(d->agent_overlay)) return FALSE;
    d->fullscreen_entry_active=TRUE;
    idd_remove_kbd_hook(d);
    agent_overlay_cancel_input(d->agent_overlay);
    idd_flush_held_keys(d);
    idd_flush_mouse_buttons(d);
    idd_update_relative_mouse(d);
    /* Read again for each entry, including suppression saved by another viewer. */
    HRESULT hr=asb_vm_get_display_settings((AsbVm)asb_find_vm_by_id(d->vm_id),&settings);
    if (FAILED(hr) || !settings.suppress_fullscreen_reminder) {
        TASKDIALOG_BUTTON enter={IDOK,L"Enter fullscreen"};
        TASKDIALOGCONFIG config={0};
        IddFullscreenPrompt prompt={d,request};
        int button=IDCANCEL;
        config.cbSize=sizeof(config);
        config.hwndParent=d->hwnd;
        config.hInstance=d->hInstance;
        config.dwFlags=TDF_ALLOW_DIALOG_CANCELLATION|TDF_POSITION_RELATIVE_TO_WINDOW|TDF_CALLBACK_TIMER;
        config.dwCommonButtons=TDCBF_CANCEL_BUTTON;
        config.pszWindowTitle=L"Before entering fullscreen";
        config.pszMainInstruction=L"Before entering fullscreen";
        config.pszContent=L"Fullscreen controls are hidden by default. Hold the pointer at the top-center screen edge for half a second to reveal Viewer options and Exit fullscreen. Use View > Pin Fullscreen Controls (also under Viewer options) to keep both controls visible.";
        if (d->fullscreen_pinned)
            config.pszFooter=L"Pin Fullscreen Controls is currently enabled for this VM. Both controls will stay visible.";
        config.cButtons=1;config.pButtons=&enter;config.nDefaultButton=IDOK;
        config.pszVerificationText=L"Don't show this again for this VM";
        config.pfCallback=idd_fullscreen_dialog_callback;config.lpCallbackData=(LONG_PTR)&prompt;
        hr=TaskDialogIndirect(&config,&button,NULL,&checked);
        d->fullscreen_dialog=NULL;
        if (FAILED(hr)) idd_log(d,L"Could not show the fullscreen reminder (0x%08X).",hr);
        if (FAILED(hr) || button!=IDOK) goto done;
    }
    if (d->stop || d->fullscreen_close_pending || !IsWindow(d->hwnd) ||
        !asb_fullscreen_request_commit(request)) goto done;
    result=idd_set_fullscreen(d,TRUE);
    if (result && checked && FAILED(asb_vm_set_fullscreen_reminder_suppressed(
            (AsbVm)asb_find_vm_by_id(d->vm_id),TRUE)))
        idd_log(d,L"Could not save fullscreen reminder suppression; it will be shown again.");
done:
    d->fullscreen_entry_active=FALSE;
    idd_update_kbd_hook(d);
    idd_update_relative_mouse(d);
    if (d->fullscreen_close_pending) {
        d->fullscreen_close_pending=FALSE;
        PostMessageW(d->hwnd,WM_CLOSE,0,0);
    }
    return result;
}
/* END FULLSCREEN ENTRY GATE */

/* ---- Power / View menus (AppSandbox-kco.2) ---- */

/* Dark popup menus: the undocumented uxtheme ordinals Explorer uses (Windows 10 1903, build 18362,
   and later): 135 SetPreferredAppMode(AllowDark), 133 AllowDarkModeForWindow, 136 FlushMenuThemes.
   Missing ordinals or an older build leave the menus light. */
static INIT_ONCE g_dark_menus_once = INIT_ONCE_STATIC_INIT;
typedef BOOL (WINAPI *IddAllowDarkModeForWindowFn)(HWND, BOOL);
static IddAllowDarkModeForWindowFn g_allow_dark_mode_for_window;

static BOOL CALLBACK idd_dark_menus_init(PINIT_ONCE once, PVOID parameter, PVOID *context)
{
    typedef LONG (WINAPI *RtlGetVersionFn)(PRTL_OSVERSIONINFOW);
    typedef int (WINAPI *SetPreferredAppModeFn)(int);
    typedef void (WINAPI *FlushMenuThemesFn)(void);
    RTL_OSVERSIONINFOW version = { sizeof(version) };
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll"), uxtheme;
    RtlGetVersionFn get_version;
    SetPreferredAppModeFn set_mode;
    FlushMenuThemesFn flush;
    IddAllowDarkModeForWindowFn allow;
    (void)once; (void)parameter; (void)context;
    get_version = ntdll ? (RtlGetVersionFn)(void *)GetProcAddress(ntdll, "RtlGetVersion") : NULL;
    if (!get_version || get_version(&version) != 0 || version.dwBuildNumber < 18362) return TRUE;
    uxtheme = LoadLibraryExW(L"uxtheme.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!uxtheme) return TRUE;
    set_mode = (SetPreferredAppModeFn)(void *)GetProcAddress(uxtheme, MAKEINTRESOURCEA(135));
    allow = (IddAllowDarkModeForWindowFn)(void *)GetProcAddress(uxtheme, MAKEINTRESOURCEA(133));
    flush = (FlushMenuThemesFn)(void *)GetProcAddress(uxtheme, MAKEINTRESOURCEA(136));
    if (!set_mode || !allow || !flush) return TRUE;
    set_mode(1); /* AllowDark: follow the system app theme */
    flush();
    g_allow_dark_mode_for_window = allow;
    return TRUE;
}

static void idd_enable_dark_menus(HWND hwnd)
{
    InitOnceExecuteOnce(&g_dark_menus_once, idd_dark_menus_init, NULL, NULL);
    if (g_allow_dark_mode_for_window && hwnd) g_allow_dark_mode_for_window(hwnd, TRUE);
}

/* Display modes before AppSandbox-eh6.14: Windows guests choose between Resize Display to Window
   (WINDOW slot) and a fixed resolution (GUEST slot with the saved size); Linux guests between
   Resize Display to Window and following the guest (GUEST slot), which is Resize Window to Display.
   eh6.14 adds the missing mode per guest type and the 1:1 (unscaled) rendering behind Scale to Fit. */
static UINT idd_current_mode_command(VmDisplayIdd *d)
{
    if (d->size_mode == DISPLAY_SIZE_WINDOW) return IDM_MODE_RESIZE_GUEST;
    return _wcsicmp(d->os_type, L"windows") == 0 ? IDM_MODE_FIXED : IDM_MODE_RESIZE_WINDOW;
}

static BOOL idd_mode_command_available(VmDisplayIdd *d, UINT id)
{
    BOOL windows = _wcsicmp(d->os_type, L"windows") == 0;
    if (id == (UINT)(windows ? IDM_MODE_RESIZE_WINDOW : IDM_MODE_FIXED)) return FALSE;
    return windows ? idd_windowed_match_available(d) : idd_resize_available(d);
}

/* Switches between the two modes the guest type supports (see idd_current_mode_command). */
static void idd_toggle_match(VmDisplayIdd *d)
{
    BOOL enabled;
    if (_wcsicmp(d->os_type,L"windows") == 0) {
        idd_toggle_windowed_match(d);
        return;
    }
    enabled = idd_resize_available(d);
    if (enabled) {
        d->size_mode = d->size_mode == DISPLAY_SIZE_WINDOW ? DISPLAY_SIZE_GUEST : DISPLAY_SIZE_WINDOW;
    }
    if (enabled) idd_update_display_size(d, TRUE);
}

#define IDD_MENU_CAPACITY 24

static void idd_menu_item(ViewerChromeMenuItem *items, UINT *count, UINT id, const wchar_t *text,
                          UINT kind, BOOL enabled, BOOL checked)
{
    if (*count >= IDD_MENU_CAPACITY) return;
    items[*count].id = id;
    items[*count].text = text;
    items[*count].group = NULL;
    items[*count].flags = kind | (enabled ? VIEWER_MENU_ENABLED : 0) | (checked ? VIEWER_MENU_CHECKED : 0);
    (*count)++;
}

static void idd_menu_separator(ViewerChromeMenuItem *items, UINT *count)
{
    idd_menu_item(items, count, 0, NULL, VIEWER_MENU_SEPARATOR, FALSE, FALSE);
}

/* Describes a menu from the current state; every open gets a fresh one, so checks never go stale.
   The title-bar dropdowns and the fullscreen Viewer options menu share this list. */
static UINT idd_menu_items(VmDisplayIdd *d, UINT which, ViewerChromeMenuItem *items, UINT capacity)
{
    AsbVm vm = (AsbVm)asb_find_vm_by_id(d->vm_id);
    BOOL windows = _wcsicmp(d->os_type, L"windows") == 0;
    UINT count = 0;
    if (capacity < IDD_MENU_CAPACITY) return 0;
    if (which == IDC_CHROME_POWER) {
        if (windows) {
            idd_menu_item(items, &count, IDM_SEND_SAS, L"Send Ctrl+Alt+Del", VIEWER_MENU_COMMAND,
                          asb_vm_sas_supported(vm), FALSE);
            idd_menu_separator(items, &count);
        }
        idd_menu_item(items, &count, IDM_POWER_SHUTDOWN, L"Shut Down", VIEWER_MENU_COMMAND, TRUE, FALSE);
        idd_menu_item(items, &count, IDM_POWER_STOP, L"Force Stop", VIEWER_MENU_COMMAND, TRUE, FALSE);
        idd_menu_separator(items, &count);
        idd_menu_item(items, &count, IDM_CLOSE_WINDOW, L"Close Window", VIEWER_MENU_COMMAND, TRUE, FALSE);
        return count;
    }
    {
        UINT current = idd_current_mode_command(d), first = count, i;
        idd_menu_item(items, &count, IDM_MODE_RESIZE_GUEST, L"Resize Display to Window", VIEWER_MENU_RADIO,
                      idd_mode_command_available(d, IDM_MODE_RESIZE_GUEST), current == IDM_MODE_RESIZE_GUEST);
        idd_menu_item(items, &count, IDM_MODE_RESIZE_WINDOW, L"Resize Window to Display", VIEWER_MENU_RADIO,
                      idd_mode_command_available(d, IDM_MODE_RESIZE_WINDOW), current == IDM_MODE_RESIZE_WINDOW);
        idd_menu_item(items, &count, IDM_MODE_FIXED, L"Fixed Resolution", VIEWER_MENU_RADIO,
                      idd_mode_command_available(d, IDM_MODE_FIXED), current == IDM_MODE_FIXED);
        /* Fixed mode always scales to fit until eh6.14 adds unscaled (1:1) rendering. */
        idd_menu_item(items, &count, IDM_SCALE_TO_FIT, L"Scale to Fit", VIEWER_MENU_TOGGLE, FALSE, TRUE);
        if (!idd_resize_available(d))
            idd_menu_item(items, &count, IDM_RESIZE_HINT,
                          L"Resizing modes need the AppSandbox display driver in the guest",
                          VIEWER_MENU_COMMAND, FALSE, FALSE);
        /* The palette shows the mode radios as one "View: Display Sizing…" flow, with the
           disabled hint as that flow's note. */
        for (i = first; i < count; ++i)
            if (items[i].id != IDM_SCALE_TO_FIT) items[i].group = L"Display Sizing";
    }
    idd_menu_separator(items, &count);
    idd_menu_item(items, &count, IDM_FULLSCREEN, L"Fullscreen", VIEWER_MENU_TOGGLE,
                  d->fullscreen || agent_overlay_is_ready(d->agent_overlay), d->fullscreen);
    idd_menu_item(items, &count, IDM_PIN_CONTROLS, L"Pin Fullscreen Controls", VIEWER_MENU_TOGGLE,
                  TRUE, d->fullscreen_pinned);
    idd_menu_separator(items, &count);
    idd_menu_item(items, &count, IDM_SHARE_CLIPBOARD, L"Share Clipboard", VIEWER_MENU_TOGGLE,
                  TRUE, d->share_clipboard);
    idd_menu_item(items, &count, IDM_XMIT_HOTKEYS, L"Transmit Keyboard Hotkeys", VIEWER_MENU_TOGGLE,
                  TRUE, d->transmit_hotkeys);
    idd_menu_item(items, &count, IDM_AUDIO_MUTE, L"Mute Audio", VIEWER_MENU_TOGGLE, TRUE, d->audio_muted);
    if (windows) {
        int state = asb_vm_display_monitor_state(vm);
        idd_menu_item(items, &count, IDM_AUTO_DISPLAYS, L"Automatically Disable Non-AppSandbox Displays",
                      VIEWER_MENU_TOGGLE, state >= 0, state > 0);
    }
    idd_menu_separator(items, &count);
    idd_menu_item(items, &count, IDM_SHOW_LOG, L"Show Log", VIEWER_MENU_COMMAND, TRUE, FALSE);
    return count;
}

/* Viewer-thread callback: the title-bar dropdowns ask for their items each time they open. */
static UINT idd_chrome_menu_items(void *context, UINT which, ViewerChromeMenuItem *items, UINT capacity)
{
    VmDisplayIdd *d = (VmDisplayIdd *)context;
    return d && !d->stop && !d->fullscreen_entry_active ? idd_menu_items(d, which, items, capacity) : 0;
}

static BOOL idd_confirm_force_stop(VmDisplayIdd *d)
{
    TASKDIALOG_BUTTON stop = { IDOK, L"Force Stop" };
    TASKDIALOGCONFIG config = {0};
    int button = IDCANCEL;
    config.cbSize = sizeof(config);
    config.hwndParent = d->hwnd;
    config.hInstance = d->hInstance;
    config.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW;
    config.dwCommonButtons = TDCBF_CANCEL_BUTTON;
    config.pszWindowTitle = d->vm_name;
    config.pszMainIcon = TD_WARNING_ICON;
    config.pszMainInstruction = L"Force stop this VM?";
    config.pszContent = L"Unsaved work in the VM will be lost.";
    config.cButtons = 1;
    config.pButtons = &stop;
    config.nDefaultButton = IDCANCEL;
    if (FAILED(TaskDialogIndirect(&config, &button, NULL, NULL))) return FALSE;
    return button == IDOK && !d->stop;
}

/* One dispatch for the Power and View menus and the fullscreen Viewer options menu. */
static void idd_command(VmDisplayIdd *d, UINT id)
{
    AsbVm vm = (AsbVm)asb_find_vm_by_id(d->vm_id);
    switch (id) {
    case IDM_SEND_SAS:
        if (FAILED(asb_vm_send_sas(vm)))
            idd_log(d, L"Could not queue Ctrl+Alt+Del.");
        break;
    case IDM_POWER_SHUTDOWN:
    case IDM_POWER_STOP:
        /* The UI thread tears the viewer down with the VM; the viewer never destroys itself. */
        if (id == IDM_POWER_STOP && !idd_confirm_force_stop(d)) break;
        if (d->main_hwnd && !d->stop)
            PostMessageW(d->main_hwnd, WM_VM_DISPLAY_POWER,
                id == IDM_POWER_STOP ? VM_DISPLAY_POWER_STOP : VM_DISPLAY_POWER_SHUTDOWN, (LPARAM)d->vm_id);
        break;
    case IDM_CLOSE_WINDOW:
        PostMessageW(d->hwnd, WM_CLOSE, 0, 0);
        break;
    case IDM_MODE_RESIZE_GUEST:
    case IDM_MODE_RESIZE_WINDOW:
    case IDM_MODE_FIXED:
        if (id != idd_current_mode_command(d) && idd_mode_command_available(d, id)) idd_toggle_match(d);
        break;
    case IDM_FULLSCREEN:
        vm_display_idd_set_fullscreen(d, !d->fullscreen);
        break;
    case IDM_PIN_CONTROLS: {
        BOOL pinned = !d->fullscreen_pinned;
        if (SUCCEEDED(asb_vm_set_fullscreen_pinned(vm, pinned))) {
            d->fullscreen_pinned = pinned;
            agent_overlay_set_pinned(d->agent_overlay, pinned);
        } else idd_log(d, L"Could not save fullscreen control pinning.");
        break;
    }
    case IDM_SHARE_CLIPBOARD:
        d->share_clipboard = !d->share_clipboard;
        vm_integration_set_clipboard_sharing(d->integration, d->share_clipboard);
        SendMessageW(d->hwnd, WM_IDD_CLIPBOARD_READY, 0, 0);
        if (FAILED(asb_vm_set_display_clipboard(vm, d->share_clipboard)))
            idd_log(d, L"Could not save viewer settings.");
        idd_log(d, d->share_clipboard ? L"Clipboard sharing: ON." : L"Clipboard sharing: OFF.");
        break;
    case IDM_XMIT_HOTKEYS:
        d->transmit_hotkeys = !d->transmit_hotkeys;
        if (!d->transmit_hotkeys) {
            /* Release anything the guest may be holding from this mode. */
            idd_flush_held_keys(d);
        }
        idd_update_kbd_hook(d);
        if (FAILED(asb_vm_set_display_hotkeys(vm, d->transmit_hotkeys)))
            idd_log(d, L"Could not save viewer settings.");
        idd_log(d, d->transmit_hotkeys
                    ? L"Transmit Keyboard Hotkeys: ON."
                    : L"Transmit Keyboard Hotkeys: OFF.");
        break;
    case IDM_AUDIO_MUTE: {
        wchar_t title[300];
        d->audio_muted = !d->audio_muted;
        vm_integration_set_audio_muted(d->integration, d->audio_muted);   /* VM-wide */
        if (d->audio_muted)
            swprintf_s(title, 300, L"\U0001F507 %s - IDD Display", d->vm_name);
        else
            swprintf_s(title, 300, L"%s - IDD Display", d->vm_name);
        SetWindowTextW(d->hwnd, title);
        idd_log(d, d->audio_muted ? L"Audio muted." : L"Audio unmuted.");
        break;
    }
    case IDM_AUTO_DISPLAYS: {
        int state = asb_vm_display_monitor_state(vm);
        if (state >= 0 && FAILED(asb_vm_set_display_monitor_enabled(vm, !state)))
            idd_log(d, L"Could not queue the display watcher setting.");
        break;
    }
    case IDM_SHOW_LOG:
        /* Reveal the log window (hidden by default). Closing it via its own [X] just hides it
           again (see idd_log_proc WM_CLOSE), so this item can re-open it any number of times. */
        if (d->log_hwnd && IsWindow(d->log_hwnd)) {
            if (IsIconic(d->log_hwnd))
                ShowWindow(d->log_hwnd, SW_RESTORE);
            else
                ShowWindow(d->log_hwnd, SW_SHOW);
            BringWindowToTop(d->log_hwnd);
            SetForegroundWindow(d->log_hwnd);
        }
        break;
    }
}

/* Fullscreen strip Viewer options button: Power and View as WinUI submenus, centered below the
   button. Chosen items come back through WM_COMMAND from the chrome, as in the title bar. */
static void idd_show_fullscreen_menu(VmDisplayIdd *d)
{
    RECT anchor;
    if (!d->chrome) {
        idd_log(d, L"Viewer options need the WinUI viewer controls, which could not be created.");
        return;
    }
    if (!agent_overlay_options_anchor(d->agent_overlay, &anchor)) {
        POINT cursor = {0};
        GetCursorPos(&cursor);
        SetRect(&anchor, cursor.x, cursor.y, cursor.x + 1, cursor.y + 1);
    }
    /* Release what the guest holds before the menu takes keyboard and pointer input. */
    idd_flush_held_keys(d);
    idd_flush_mouse_buttons(d);
    if (!viewer_chrome_show_options_menu(d->chrome, &anchor))
        idd_log(d, L"Could not open Viewer options.");
    idd_update_relative_mouse(d);
}

static LRESULT CALLBACK idd_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    VmDisplayIdd *d;

    if (msg == WM_CREATE) {
        CREATESTRUCTW *cs = (CREATESTRUCTW *)lp;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)cs->lpCreateParams);
        if (cs->lpCreateParams) ((VmDisplayIdd *)cs->lpCreateParams)->hwnd = hwnd;
        return 0;
    }

    d = (VmDisplayIdd *)GetWindowLongPtrW(hwnd, GWLP_USERDATA);

    if (d && d->fullscreen_entry_active &&
        ((msg>=WM_KEYFIRST && msg<=WM_KEYLAST) || (msg>=WM_MOUSEFIRST && msg<=WM_MOUSELAST) ||
         msg==WM_INPUT || msg==WM_IDD_VIEWER_OPTIONS || msg==WM_IDD_TAKE_CONTROL)) return 0;

    if (d && msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST &&
        viewer_chrome_has_focus(d->chrome)) return 0;
    if (d && (msg==WM_MOUSEMOVE || msg==WM_NCMOUSEMOVE)) agent_overlay_pointer_activity(d->agent_overlay);
    if (d && !d->mouse_buttons && agent_overlay_mouse(d->agent_overlay, msg, wp, lp)) return 0;

    if (d && d->mouse_sync_pending &&
        (msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN ||
         msg == WM_MBUTTONDOWN || msg == WM_MOUSEWHEEL))
        idd_resume_absolute_mouse(d, NULL);

    switch (msg) {
    case WM_COMMAND:
        if (d && !d->stop && !d->fullscreen_entry_active && d->chrome && (ViewerChrome *)lp == d->chrome) {
            /* The Fullscreen button, or an item chosen in the title-bar Power and View dropdowns. */
            if (LOWORD(wp) == IDC_CHROME_FULLSCREEN) vm_display_idd_set_fullscreen(d, TRUE);
            else if (LOWORD(wp) >= IDM_SEND_SAS && LOWORD(wp) <= IDM_SHOW_LOG) idd_command(d, LOWORD(wp));
            return 0;
        }
        break;
    case WM_IDD_SWITCH_FOCUS:
        if (d) idd_switch_focus(d);
        return 0;
    case WM_IDD_VIEWER_OPTIONS:
        if (d && d->fullscreen) idd_show_fullscreen_menu(d);
        return 0;
    case WM_IDD_FULLSCREEN:
        if (lp) {
            AsbFullscreenRequest *request=(AsbFullscreenRequest*)lp;
            BOOL result=FALSE;
            if (asb_fullscreen_request_begin(request) && d)
                result=idd_request_fullscreen(d,!!wp,request);
            asb_fullscreen_request_finish(request,result);
            return result;
        }
        return d && idd_request_fullscreen(d,!!wp,NULL);
    case WM_IDD_TAKE_CONTROL:
        if (d && lp && !d->stop) {
            if (wp == ASB_INPUT_USER_GRANT || wp == ASB_INPUT_USER_REVOKE || wp == ASB_INPUT_USER_CANCEL) {
                d->pending_agent_command=(UINT)wp;
                d->pending_agent_work=(UINT32)lp;
            }
        }
        return 0;
    case WM_CLOSE:
        if (d && d->fullscreen_entry_active) {
            d->fullscreen_close_pending=TRUE;
            if (d->fullscreen_dialog) SendMessageW(d->fullscreen_dialog,TDM_CLICK_BUTTON,IDCANCEL,0);
            return 0;
        }
        if (d) {
            BOOL user_initiated = d->open;

            /* Remove the hotkey hook and release any keys still held in the
               guest before tearing the window down. */
            idd_remove_kbd_hook(d);
            idd_flush_held_keys(d);
            idd_flush_mouse_buttons(d);

            /* Stop recv threads */
            d->stop = TRUE;
            idd_update_relative_mouse(d);
            if (d->shared_wake) SetEvent(d->shared_wake);
            if (d->shared_thread) {
                idd_join_thread(d->shared_thread);
                CloseHandle(d->shared_thread);
                d->shared_thread = NULL;
            }

            EnterCriticalSection(&d->frame_cs);
            if (d->frame_socket != INVALID_SOCKET)
                shutdown(d->frame_socket, SD_BOTH);
            LeaveCriticalSection(&d->frame_cs);
            if (d->recv_thread) {
                idd_join_thread(d->recv_thread);
                CloseHandle(d->recv_thread);
                d->recv_thread = NULL;
            }

            /* Leave the VM's clipboard/audio to their other holders (Remote Windows). */
            if (d->integration) {
                vm_integration_set_log(d->integration, NULL, NULL);
                vm_integration_client_remove(d->integration, d->clip_client);
                vm_integration_release(d->integration);
                d->integration = NULL;
                d->clip_client = 0;
            }

            d->open = FALSE;

            /* Close the separate log window */
            if (d->log_hwnd && IsWindow(d->log_hwnd))
                DestroyWindow(d->log_hwnd);
            d->log_hwnd = NULL;
            d->log_list_hwnd = NULL;

            /* Clean up D3D11 */
            agent_overlay_destroy(d->agent_overlay);
            d->agent_overlay = NULL;
            d3d_cleanup(d);
            if (d->shared_fence_event) CloseHandle(d->shared_fence_event);
        d->shared_fence_event = NULL;
        if (d->shared_wake) CloseHandle(d->shared_wake);
            d->shared_wake = NULL;

            /* Clean up guest cursor */
            if (d->guest_cursor) {
                DestroyCursor(d->guest_cursor);
                d->guest_cursor = NULL;
            }

            /* Notify main UI only if user closed the window */
            if (user_initiated && d->main_hwnd && d->vm_id)
                PostMessageW(d->main_hwnd, WM_VM_DISPLAY_CLOSED,
                             (WPARAM)d->token, (LPARAM)d->vm_id);
        }
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        KillTimer(hwnd, IDT_PRESENT);
        if (d) idd_remove_kbd_hook(d);  /* safety net if WM_CLOSE was bypassed */
        if (d) {
            agent_overlay_destroy(d->agent_overlay);
            d->agent_overlay = NULL;
            viewer_chrome_destroy(d->chrome);
            d->chrome = NULL;
            d->stop = TRUE;
            idd_update_relative_mouse(d);
        }
        if (d) d->hwnd = NULL;
        PostQuitMessage(0);
        return 0;

    case WM_GETMINMAXINFO:
    {
        MINMAXINFO *mmi = (MINMAXINFO *)lp;
        if (d && d->fullscreen) return 0;
        DWORD style   = (DWORD)GetWindowLongW(hwnd, GWL_STYLE);
        DWORD exstyle = (DWORD)GetWindowLongW(hwnd, GWL_EXSTYLE);
        RECT wr;
        BOOL match_window = FALSE;
        if (d) {
            match_window = d->size_mode == DISPLAY_SIZE_WINDOW &&
                idd_resize_available(d);
        }
        wr.left = 0; wr.top = 0;
        wr.right = match_window ? (d->windows_cpu_resize ? ASB_WINDOWS_MIN_WIDTH : DISPLAY_MIN_WIDTH) : 320;
        wr.bottom = match_window ? (d->windows_cpu_resize ? ASB_WINDOWS_MIN_HEIGHT : DISPLAY_MIN_HEIGHT) : 180;
        if (d && d->hwnd) {
            /* Content minimum plus the title bar, which keeps every control reachable. */
            SIZE size;
            UINT chrome_min = viewer_chrome_min_width_px(d->chrome);
            if ((UINT)wr.right < chrome_min) wr.right = (LONG)chrome_min;
            if (idd_window_size_for_content(d, (UINT)wr.right, (UINT)wr.bottom, &size)) {
                wr.right = size.cx;
                wr.bottom = size.cy;
            }
        } else {
            AdjustWindowRectExForDpi(&wr, style, FALSE, exstyle, GetDpiForWindow(hwnd));
        }
        mmi->ptMinTrackSize.x = wr.right - wr.left;
        mmi->ptMinTrackSize.y = wr.bottom - wr.top;
        if (d && d->hwnd && d->frame_width > 0 && d->frame_height > 0) {
            SIZE size;
            BOOL windows = _wcsicmp(d->os_type,L"windows") == 0;
            if (idd_window_size_for_content(d,
                    match_window || windows ? DISPLAY_MAX_WIDTH : d->frame_width,
                    match_window || windows ? DISPLAY_MAX_HEIGHT : d->frame_height, &size)) {
                mmi->ptMaxTrackSize.x = max(size.cx, mmi->ptMinTrackSize.x);
                mmi->ptMaxTrackSize.y = max(size.cy, mmi->ptMinTrackSize.y);
            }
        }
        return 0;
    }

    case WM_SIZE:
        if (d) {
            idd_layout_children(d);
            agent_overlay_resize(d->agent_overlay);
            idd_request_render(d, TRUE);
            if (d->size_mode == DISPLAY_SIZE_WINDOW) idd_update_display_size(d, FALSE);
            if (d->relative_mouse) {
                AcquireSRWLockExclusive(&g_mouse_capture_lock);
                if (g_mouse_capture_hwnd == hwnd) idd_clip_mouse(d);
                ReleaseSRWLockExclusive(&g_mouse_capture_lock);
            }
            idd_update_relative_mouse(d);
        }
        return 0;

    case WM_DPICHANGED:
        if (d && d->fullscreen) {
            idd_fit_fullscreen(d,MonitorFromRect((RECT *)lp,MONITOR_DEFAULTTONEAREST));
            agent_overlay_resize(d->agent_overlay);
            return 0;
        }
        if (d && _wcsicmp(d->os_type,L"windows") == 0) {
            RECT *suggested = (RECT *)lp;
            BOOL sizing = d->input_sizing;
            /* Honor the DPI transition while keeping the fixed guest target. */
            d->input_sizing = TRUE;
            SetWindowPos(hwnd, NULL, suggested->left, suggested->top,
                suggested->right - suggested->left, suggested->bottom - suggested->top,
                SWP_NOZORDER | SWP_NOACTIVATE);
            d->input_sizing = sizing;
            idd_update_display_size(d, FALSE);
            return 0;
        }
        if (d) idd_layout_children(d);
        break;

    case WM_DISPLAYCHANGE:
        if (d && d->fullscreen) idd_fit_fullscreen(d,MonitorFromWindow(hwnd,MONITOR_DEFAULTTONEAREST));
    case WM_MOVE:
        if (d && d->fullscreen && !d->fullscreen_fitting && !d->input_sizing &&
            _wcsicmp(d->os_type,L"windows") == 0) {
            HMONITOR target = MonitorFromWindow(hwnd,MONITOR_DEFAULTTONEAREST);
            if (target != d->fullscreen_monitor) idd_fit_fullscreen(d,target);
        }
        if (d) agent_overlay_resize(d->agent_overlay);
        if (d && d->size_mode == DISPLAY_SIZE_WINDOW && !d->input_sizing)
            idd_update_display_size(d, FALSE);
        if (d && d->relative_mouse) {
            AcquireSRWLockExclusive(&g_mouse_capture_lock);
            if (g_mouse_capture_hwnd == hwnd) idd_clip_mouse(d);
            ReleaseSRWLockExclusive(&g_mouse_capture_lock);
            idd_update_relative_mouse(d);
        }
        break;

    case WM_DEVICECHANGE:
        if (d && d->fullscreen && wp == DBT_DEVNODES_CHANGED &&
            _wcsicmp(d->os_type,L"windows") == 0)
            idd_fit_fullscreen(d,MonitorFromWindow(hwnd,MONITOR_DEFAULTTONEAREST));
        break;

    case WM_ENTERSIZEMOVE:
    case WM_EXITSIZEMOVE:
        if (d) {
            d->input_sizing = msg == WM_ENTERSIZEMOVE;
            if (d->size_mode == DISPLAY_SIZE_WINDOW && d->input_sizing &&
                TryEnterCriticalSection(&d->frame_cs)) {
                ZeroMemory(&d->size_request, sizeof(d->size_request));
                LeaveCriticalSection(&d->frame_cs);
            } else if (!d->input_sizing &&
                (d->size_mode == DISPLAY_SIZE_WINDOW || d->size_follow_pending))
                idd_update_display_size(d, FALSE);
            if (!d->input_sizing && d->fullscreen && _wcsicmp(d->os_type,L"windows") == 0)
                idd_fit_fullscreen(d,MonitorFromWindow(hwnd,MONITOR_DEFAULTTONEAREST));
            idd_update_relative_mouse(d);
        }
        break;

    case WM_IDD_DISPLAY_SIZE:
        if (d && _wcsicmp(d->os_type,L"windows") == 0) {
            idd_update_display_size(d,FALSE);
            return 0;
        }
        if (d && lp) d->size_mode = DISPLAY_SIZE_GUEST;
        if (d && (wp || d->shared_refresh || d->size_mode == DISPLAY_SIZE_WINDOW || d->guest_size_mode != DISPLAY_SIZE_GUEST))
            idd_update_display_size(d, wp != 0);
        return 0;

    case WM_PAINT:
    {
        PAINTSTRUCT ps;
        BeginPaint(hwnd, &ps);
        if (d) idd_request_render(d, FALSE);
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_TIMER:
        if (wp == IDT_PRESENT && d) {
            EnterCriticalSection(&d->frame_cs);
            BOOL expired = asb_resize_expire(&d->windows_resize_state, GetTickCount64(), (UINT32)HRESULT_FROM_WIN32(ERROR_TIMEOUT));
            if (expired) d->size_reconnect_until = 0;
            LeaveCriticalSection(&d->frame_cs);
            if (expired) idd_log(d, L"Guest display resize timed out; keeping the last working display and blocking retries for that target.");
            if ((_wcsicmp(d->os_type,L"windows") == 0 || d->size_update_pending) &&
                !d->input_sizing && !IsIconic(hwnd))
                idd_update_display_size(d, FALSE);
            idd_poll_mouse_position(d);
            {
                UINT size = (UINT)InterlockedCompareExchange(&d->rendered_size, 0, 0);
                agent_overlay_update(d->agent_overlay, d->agent_control, d->agent_x, d->agent_y,
                    LOWORD(size), HIWORD(size), d->agent_waiting, d->agent_finished);
            }
            if ((!d->shared_ready && d->frame_dirty) || !d->device ||
                (!d->rtv && !IsIconic(hwnd)))
                idd_request_render(d, FALSE);
        }
        return 0;

    case WM_IDD_FRAME_READY:
        if (d) idd_request_render(d, FALSE);
        return 0;

    case WM_IDD_LOG:
        if (d && !d->stop) idd_log_append(d, (const wchar_t *)lp);
        free((void *)lp);
        return 0;

    case WM_IDD_TITLE_CHANGED:
        if (d) {
            wchar_t title[300];
            UINT size = (UINT)InterlockedCompareExchange(&d->rendered_size, 0, 0);
            swprintf_s(title, ARRAYSIZE(title), L"%s%s Display %ux%u",
                d->audio_muted ? L"\U0001F507 " : L"",
                d->vm_name, (UINT)LOWORD(size), (UINT)HIWORD(size));
            SetWindowTextW(hwnd, title);
        }
        return 0;


    /* Posted by vm_display_idd_focus() from another thread to raise an
       already-open window. Runs on the window's own thread. Restores from
       minimized (the creation path never had to handle that) then brings
       the window forward; SetForegroundWindow succeeds because the user
       just clicked our foreground main window to trigger this. */
    case WM_IDD_FOCUS:
        if (IsIconic(hwnd))
            ShowWindow(hwnd, SW_RESTORE);
        BringWindowToTop(hwnd);
        SetForegroundWindow(hwnd);
        return 0;

    case WM_IDD_INPUT_READY:
        if (d && !d->stop) {
            idd_cancel_mouse_sync(d);
            idd_update_kbd_hook(d);
            idd_update_relative_mouse(d);
        }
        return 0;

    case WM_IDD_CURSOR_CHANGED:
        if (d && d->render_hwnd) {
            idd_update_relative_mouse(d);
            POINT pt;
            if (GetCursorPos(&pt) && WindowFromPoint(pt) == d->render_hwnd)
                SendMessageW(d->render_hwnd, WM_SETCURSOR,
                             (WPARAM)d->render_hwnd,
                             MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
        }
        return 0;

    case WM_ENTERMENULOOP:
        if (d) {
            d->input_menu_active = TRUE;
            if (d->keyboard_version == INPUT_KEYBOARD_VERSION) idd_flush_held_keys(d);
            idd_flush_mouse_buttons(d);
            idd_update_relative_mouse(d);
        }
        break;

    case WM_EXITMENULOOP:
        if (d) {
            d->input_menu_active = FALSE;
            idd_update_relative_mouse(d);
        }
        break;

    case WM_IDD_CLIPBOARD_READY:
    case WM_SETFOCUS:
    case WM_KILLFOCUS:
        idd_clipboard_focus(d, hwnd);
        break;

    /* Top-level activation gates keyboard forwarding. Tracking activation
       (not WM_KILLFOCUS) is correct because focus moves between this window
       and its render child without losing activation. Losing activation —
       e.g. the user clicks another window or Alt+Tabs away with a key held —
       flushes held keys so nothing sticks down in the guest. */
    case WM_ACTIVATE:
        if (d) {
            d->input_focused = (LOWORD(wp) != WA_INACTIVE);
            idd_clipboard_focus(d, hwnd);
            if (d->input_focused) {
                /* The viewer becomes the VM's current user input source: whatever a shared
                   window held is released, and shared windows give up the guest foreground
                   before keys typed here are delivered (eh6.7). */
                AcquireSRWLockExclusive(&d->input_lock);
                if (d->input) asb_input_focus(d->input, ASB_INPUT_SOURCE_VIEWER, FALSE);
                ReleaseSRWLockExclusive(&d->input_lock);
            }
            if (!d->input_focused) {
                agent_overlay_cancel_input(d->agent_overlay);
                idd_flush_held_keys(d);
                idd_flush_mouse_buttons(d);
            }
            idd_update_relative_mouse(d);
        }
        break;

    case WM_ERASEBKGND:
        return 1;  /* We handle all painting via D3D11 */

    /* ---- Mouse tracking (events forwarded from render child) ---- */
    case WM_INPUT:
        if (d && d->relative_mouse && d->input_focused && idd_guest_focused(d) &&
            d->frame_connected && !d->cursor_visible &&
            d->mouse_version >= INPUT_MOUSE_VERSION &&
            GetForegroundWindow() == hwnd) {
            RAWINPUT raw = {0};
            UINT size = sizeof(raw);
            if (GetRawInputData((HRAWINPUT)lp, RID_INPUT, &raw, &size,
                                sizeof(RAWINPUTHEADER)) != (UINT)-1 &&
                raw.header.dwType == RIM_TYPEMOUSE) {
                LONG dx = raw.data.mouse.lLastX, dy = raw.data.mouse.lLastY;
                if (raw.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE) {
                    BOOL virtual_desktop = (raw.data.mouse.usFlags & MOUSE_VIRTUAL_DESKTOP) != 0;
                    POINT pt = {
                        MulDiv(dx, GetSystemMetrics(virtual_desktop ? SM_CXVIRTUALSCREEN : SM_CXSCREEN), 65535),
                        MulDiv(dy, GetSystemMetrics(virtual_desktop ? SM_CYVIRTUALSCREEN : SM_CYSCREEN), 65535)
                    };
                    dx = dy = 0;
                    if (d->raw_absolute_valid && d->raw_absolute_device == raw.header.hDevice) {
                        dx = pt.x - d->raw_absolute_position.x;
                        dy = pt.y - d->raw_absolute_position.y;
                    }
                    d->raw_absolute_valid = TRUE;
                    d->raw_absolute_device = raw.header.hDevice;
                    d->raw_absolute_position = pt;
                } else {
                    d->raw_absolute_valid = FALSE;
                }
                if (dx || dy) {
                    send_input(d, INPUT_MOUSE_RELATIVE, (UINT32)dx, (UINT32)dy, 0);
                }
            }
        }
        break;

    case WM_MOUSEMOVE:
        if (d) {
            if (!d->tracking && d->render_hwnd) {
                TRACKMOUSEEVENT tme;
                tme.cbSize = sizeof(tme);
                tme.dwFlags = TME_LEAVE;
                tme.hwndTrack = d->render_hwnd;
                tme.dwHoverTime = 0;
                TrackMouseEvent(&tme);
                d->tracking = TRUE;
            }
            d->mouse_in = TRUE;
            /* Absolute first: a guest cursor parked on another guest monitor (a Remote
               Windows share) reads as hidden here, and capturing it would trap the host
               pointer while relative motion wanders that other monitor. */
            if (!d->relative_mouse && !d->mouse_sync_pending) {
                UINT size = (UINT)InterlockedCompareExchange(&d->rendered_size, 0, 0);
                if (send_mouse_move(d, (int)(short)LOWORD(lp), (int)(short)HIWORD(lp), size) &&
                    !d->pointer_placed) {
                    d->pointer_placed = TRUE;
                    d->relative_after = GetTickCount64() + IDD_RELATIVE_SETTLE_MS;
                }
            }
            if (!d->relative_mouse && !d->cursor_visible)
                idd_update_relative_mouse(d);
        }
        return 0;

    case WM_MOUSELEAVE:
        if (d) {
            d->mouse_in = FALSE;
            d->tracking = FALSE;
            d->pointer_placed = FALSE;
            idd_update_relative_mouse(d);
        }
        return 0;

    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT) {
            POINT point;
            BOOL menu = d && GetCursorPos(&point) && ScreenToClient(d->render_hwnd, &point) &&
                agent_overlay_hit_test(d->agent_overlay, point);
            if (menu)
                SetCursor(LoadCursorW(NULL, IDC_HAND));
            else if (d && d->agent_control == ASB_CONTROL_AGENT)
                SetCursor(LoadCursorW(NULL, IDC_ARROW));
            else if (d && (!d->cursor_visible || d->mouse_sync_pending))
                SetCursor(NULL);
            else if (d && d->guest_cursor)
                SetCursor(d->guest_cursor);
            else
                SetCursor(LoadCursorW(NULL, IDC_ARROW));
            return TRUE;
        }
        break;

    /* ---- Mouse button/wheel forwarding (only when cursor is in render area) ---- */
    case WM_LBUTTONDOWN:
        if (d && d->mouse_in) {
            if (d->render_hwnd) SetCapture(d->render_hwnd);
            send_input(d, INPUT_MOUSE_BUTTON, INPUT_BTN_LEFT, 1, 0);
            d->mouse_buttons |= 1u << INPUT_BTN_LEFT;
        }
        return 0;
    case WM_LBUTTONUP:
        ReleaseCapture();
        if (d && (d->mouse_in || (d->mouse_buttons & (1u << INPUT_BTN_LEFT)))) {
            send_input(d, INPUT_MOUSE_BUTTON, INPUT_BTN_LEFT, 0, 0);
            d->mouse_buttons &= ~(1u << INPUT_BTN_LEFT);
        }
        return 0;

    case WM_RBUTTONDOWN:
        if (d && d->mouse_in) {
            send_input(d, INPUT_MOUSE_BUTTON, INPUT_BTN_RIGHT, 1, 0);
            d->mouse_buttons |= 1u << INPUT_BTN_RIGHT;
        }
        return 0;
    case WM_RBUTTONUP:
        if (d && (d->mouse_in || (d->mouse_buttons & (1u << INPUT_BTN_RIGHT)))) {
            send_input(d, INPUT_MOUSE_BUTTON, INPUT_BTN_RIGHT, 0, 0);
            d->mouse_buttons &= ~(1u << INPUT_BTN_RIGHT);
        }
        return 0;

    case WM_MBUTTONDOWN:
        if (d && d->mouse_in) {
            send_input(d, INPUT_MOUSE_BUTTON, INPUT_BTN_MIDDLE, 1, 0);
            d->mouse_buttons |= 1u << INPUT_BTN_MIDDLE;
        }
        return 0;
    case WM_MBUTTONUP:
        if (d && (d->mouse_in || (d->mouse_buttons & (1u << INPUT_BTN_MIDDLE)))) {
            send_input(d, INPUT_MOUSE_BUTTON, INPUT_BTN_MIDDLE, 0, 0);
            d->mouse_buttons &= ~(1u << INPUT_BTN_MIDDLE);
        }
        return 0;

    case WM_MOUSEWHEEL:
        if (d && d->mouse_in) send_input(d, INPUT_MOUSE_WHEEL, (UINT32)(INT32)GET_WHEEL_DELTA_WPARAM(wp), 0, 0);
        return 0;

    /* ---- Keyboard input forwarding (gated on window activation) ----
       In Transmit mode key events are captured by the low-level hook
       and never reach here. The mode check below covers Default mode: a
       reserved hotkey is neither forwarded to the guest nor consumed — it
       falls through to DefWindowProc so the host handles it normally (this
       is what avoids the old stuck-key bug). Normal keys are forwarded while
       the window is the active foreground window. */
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
    case WM_KEYUP:
    case WM_SYSKEYUP:
    {
        UINT32 scan = (UINT32)((lp >> 16) & 0xFF);
        BOOL ext = (lp & (1 << 24)) != 0;
        BOOL up  = (msg == WM_KEYUP || msg == WM_SYSKEYUP);
        if (!d) break;
        if (!d->transmit_hotkeys &&
            idd_is_reserved_hotkey((DWORD)wp, (GetKeyState(VK_MENU) & 0x8000) != 0))
            break;  /* Default mode: let the host handle this hotkey. */
        if (d->kbd_hook && d->keyboard_version == INPUT_KEYBOARD_VERSION)
            return 0;  /* The hook already forwarded modifiers passed through to the host. */
        if (d->input_focused && idd_guest_focused(d))
            idd_forward_key(d, (DWORD)wp, scan, ext, up);
        return 0;
    }
    }

    return DefWindowProcW(hwnd, msg, wp, lp);
}

/* ==================================================================
 * Public API
 * ================================================================== */

static volatile LONG64 g_next_display_token;
UINT_PTR vm_display_idd_token(VmDisplayIdd *display) { return display ? display->token : 0; }

VmDisplayIdd *vm_display_idd_create(VmInstance *vm, HINSTANCE hInstance, HWND main_hwnd)
{
    VmDisplayIdd *d;

    if (!vm) return NULL;

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    d = (VmDisplayIdd *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                                   sizeof(VmDisplayIdd));
    if (!d) return NULL;

    d->vm_id        = vm->unique_id;
    d->token        = ((UINT_PTR)InterlockedIncrement64(&g_next_display_token) << 1) | 1;
    wcscpy_s(d->vm_name, 256, vm->name);
    wcscpy_s(d->vhdx_path, MAX_PATH, vm->vhdx_path);
    d->runtime_id   = vm->runtime_id;
    wcscpy_s(d->os_type, 32, vm->os_type);
    wcscpy_s(d->gpu_id, 512, vm->gpu_id);
    d->hInstance    = hInstance;
    d->main_hwnd   = main_hwnd;
    d->open         = TRUE;
    d->stop         = FALSE;
    InitializeSRWLock(&d->input_lock);
    d->keyboard_version   = 1;
    d->input_socket       = INVALID_SOCKET;
    d->frame_socket       = INVALID_SOCKET;
    d->shared_front       = -1;
    d->shared_pending     = -1;
    d->cursor_visible     = TRUE;
    d->agent_control = d->agent_x = d->agent_y = -1;
    d->agent_finished = TRUE;

    idd_display_settings_load(d);

    /* Initialize frame buffer at default resolution */
    d->frame_width  = DEFAULT_WIDTH;
    d->frame_height = DEFAULT_HEIGHT;
    d->frame_stride = DEFAULT_WIDTH * 4;
    d->frame_buf    = (BYTE *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                                         d->frame_stride * d->frame_height);
    if (!d->frame_buf) {
        HeapFree(GetProcessHeap(), 0, d);
        return NULL;
    }

    InitializeCriticalSection(&d->frame_cs);
    InitializeConditionVariable(&d->gpu_refresh_done);

    /* The VM's clipboard coordinator and audio stream (shared with Remote Windows). */
    d->integration = vm_integration_acquire(d->vm_id, &d->runtime_id, d->os_type, d->vm_name);
    if (d->integration) {
        d->clip_client = vm_integration_client_add(d->integration);
        vm_integration_set_clipboard_sharing(d->integration, d->share_clipboard);
        vm_integration_set_log(d->integration, integration_log_callback, d);
        d->audio_muted = vm_integration_audio_muted(d->integration);
    }

    /* Start the window thread (which will then start the recv thread) */
    d->window_thread = CreateThread(NULL, 0, idd_window_thread_proc, d, 0, NULL);
    if (!d->window_thread) {
        ui_log(L"IDD: Failed to create window thread.");
        if (d->integration) {
            vm_integration_set_log(d->integration, NULL, NULL);
            vm_integration_release(d->integration);
        }
        DeleteCriticalSection(&d->frame_cs);
        HeapFree(GetProcessHeap(), 0, d->frame_buf);
        HeapFree(GetProcessHeap(), 0, d);
        return NULL;
    }

    return d;
}

void vm_display_idd_destroy(VmDisplayIdd *display)
{
    if (!display) return;

    /* Signal stop */
    display->stop = TRUE;
    display->open = FALSE;
    if (display->shared_wake) SetEvent(display->shared_wake);

    EnterCriticalSection(&display->frame_cs);
    if (display->frame_socket != INVALID_SOCKET)
        shutdown(display->frame_socket, SD_BOTH);
    LeaveCriticalSection(&display->frame_cs);

    /* Close the window to unblock the message pump */
    if (display->hwnd && IsWindow(display->hwnd))
        PostMessageW(display->hwnd, WM_CLOSE, 0, 0);

    /* Wait for window thread (pumping messages to stay responsive) */
    if (display->window_thread) {
        idd_join_thread(display->window_thread);
        CloseHandle(display->window_thread);
    }

    /* recv_thread is cleaned up by WM_CLOSE handler, but guard just in case */
    if (display->recv_thread) {
        idd_join_thread(display->recv_thread);
        CloseHandle(display->recv_thread);
    }

    /* The integration reference is dropped by WM_CLOSE, but guard */
    if (display->integration) {
        vm_integration_set_log(display->integration, NULL, NULL);
        vm_integration_client_remove(display->integration, display->clip_client);
        vm_integration_release(display->integration);
        display->integration = NULL;
    }

    DeleteCriticalSection(&display->frame_cs);

    if (display->frame_buf)
        HeapFree(GetProcessHeap(), 0, display->frame_buf);

    HeapFree(GetProcessHeap(), 0, display);
}

BOOL vm_display_idd_is_active(VmDisplayIdd *display)
{
    return display && display->open && !display->stop;
}

BOOL vm_display_idd_is_open(VmDisplayIdd *display)
{
    if (!display) return FALSE;
    return display->open && display->hwnd && IsWindow(display->hwnd);
}

void vm_display_idd_focus(VmDisplayIdd *display)
{
    if (!display || !display->open ||
        !display->hwnd || !IsWindow(display->hwnd))
        return;
    /* Marshal to the window thread; that thread owns the window and runs
       the activation (restore-if-minimized + foreground) in WM_IDD_FOCUS. */
    PostMessageW(display->hwnd, WM_IDD_FOCUS, 0, 0);
}

BOOL vm_display_idd_is_fullscreen(VmDisplayIdd *display)
{
    return vm_display_idd_is_open(display) && InterlockedCompareExchange(&display->fullscreen,0,0);
}

BOOL vm_display_idd_set_fullscreen(VmDisplayIdd *display,BOOL enabled)
{
    return vm_display_idd_set_fullscreen_cancellable(display,enabled,NULL);
}

BOOL vm_display_idd_set_fullscreen_cancellable(VmDisplayIdd *display,BOOL enabled,HANDLE cancel)
{
    if (!vm_display_idd_is_open(display)) return FALSE;
    return asb_fullscreen_call(display->hwnd,WM_IDD_FULLSCREEN,enabled,cancel);
}
