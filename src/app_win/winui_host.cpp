/**
 *
 *
 * @module AppSandbox/app_win/winui_host
 *
 * @file      winui_host.cpp
 * @author    Gage Sorrell <gage@sorrell.sh>
 * @copyright (c) 2026 Gage Sorrell
 * @license   MIT
 */

#include "winui_host.h"

#include <algorithm>
#undef GetCurrentTime
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Microsoft.UI.Content.h>
#include <winrt/Microsoft.UI.Dispatching.h>
#include <winrt/Microsoft.UI.Interop.h>
#include <winrt/Microsoft.UI.Xaml.h>
#include <winrt/Microsoft.UI.Xaml.Controls.h>
#include <winrt/Microsoft.UI.Xaml.Controls.Primitives.h>
#include <winrt/Microsoft.UI.Xaml.Hosting.h>
#include <winrt/Microsoft.UI.Xaml.Markup.h>
#include <winrt/Microsoft.UI.Xaml.XamlTypeInfo.h>
#include <winrt/Windows.UI.Xaml.Interop.h>

using namespace winrt;
using namespace Microsoft::UI;
using namespace Xaml;
using namespace Xaml::Controls;
using namespace Xaml::Hosting;

struct AsbWinUIIsland {
    HWND parent{};
    HWND child{};
    DesktopWindowXamlSource source{nullptr};
    event_token take_focus{};
    AsbWinUIIsland *next{};
};

static thread_local Dispatching::DispatcherQueueController queue{nullptr};
static thread_local WindowsXamlManager xaml{nullptr};
static thread_local Application application{nullptr};
static thread_local AsbWinUIIsland *islands;

// WinUI's control templates resolve metadata against the Application in an island.
struct IslandApplication : ApplicationT<IslandApplication, Markup::IXamlMetadataProvider> {
    XamlTypeInfo::XamlControlsXamlMetaDataProvider provider;

    Markup::IXamlType GetXamlType(const Windows::UI::Xaml::Interop::TypeName &type)
    {
        return provider.GetXamlType(type);
    }

    Markup::IXamlType GetXamlType(const hstring &name)
    {
        return provider.GetXamlType(name);
    }

    com_array<Markup::XmlnsDefinition> GetXmlnsDefinitions()
    {
        return provider.GetXmlnsDefinitions();
    }
};

HRESULT asb_winui_thread_start(void)
{
    if (xaml) return S_FALSE;
    // Load the app-local registration-free WinRT support on interactive paths.
    static const HRESULT runtime = [] {
        return LoadLibraryExW(L"Microsoft.WindowsAppRuntime.dll", nullptr,
            LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32)
            ? S_OK : HRESULT_FROM_WIN32(GetLastError());
    }();
    if (FAILED(runtime)) return runtime;

    try {
        if (!Dispatching::DispatcherQueue::GetForCurrentThread())
            queue = Dispatching::DispatcherQueueController::CreateOnCurrentThread();
        if (!Application::Current())
            application = make<IslandApplication>().as<Application>();
        xaml = WindowsXamlManager::InitializeForCurrentThread();
        // Application is process-wide, but its resource dictionary belongs to the current UI
        // thread. Load the control templates on the main and viewer threads alike.
        Application::Current().Resources().MergedDictionaries().Append(XamlControlsResources());
        return S_OK;
    } catch (...) {
        const HRESULT error = to_hresult();
        asb_winui_thread_stop();
        return error;
    }
}

void asb_winui_thread_stop(void)
{
    while (islands) asb_winui_island_close(islands);
    application = nullptr;
    if (xaml) {
        try { xaml.Close(); } catch (...) {}
        xaml = nullptr;
    }
    if (queue) {
        try { queue.ShutdownQueue(); } catch (...) {}
        queue = nullptr;
    }
}

HRESULT asb_winui_island_resize(AsbWinUIIsland *island, const RECT *bounds)
{
    if (!island || !bounds) return E_INVALIDARG;
    try {
        auto bridge = island->source.SiteBridge();
        if (bounds->right <= bounds->left || bounds->bottom <= bounds->top) {
            bridge.Hide();
        } else {
            bridge.MoveAndResize({bounds->left, bounds->top,
                bounds->right - bounds->left, bounds->bottom - bounds->top});
            bridge.Show();
        }
        return S_OK;
    } catch (...) { return to_hresult(); }
}

HRESULT asb_winui_island_attach(HWND parent, const RECT &bounds,
    const UIElement &content, AsbWinUIIsland **result) noexcept
{
    if (!result) return E_POINTER;
    *result = nullptr;
    if (!xaml || GetWindowThreadProcessId(parent, nullptr) != GetCurrentThreadId())
        return RPC_E_WRONG_THREAD;

    AsbWinUIIsland *island = nullptr;
    try {
        island = new AsbWinUIIsland;
        island->parent = parent;
        island->source = DesktopWindowXamlSource();
        island->source.Initialize(GetWindowIdFromWindow(parent));
        island->child = GetWindowFromWindowId(island->source.SiteBridge().WindowId());
        check_bool(island->child != nullptr);
        SetWindowLongPtrW(island->child, GWL_STYLE,
            GetWindowLongPtrW(island->child, GWL_STYLE) | WS_TABSTOP);
        island->take_focus = island->source.TakeFocusRequested(
            [island](const DesktopWindowXamlSource &,
                     const DesktopWindowXamlSourceTakeFocusRequestedEventArgs &args) {
                const auto reason = args.Request().Reason();
                if (reason != XamlSourceFocusNavigationReason::First &&
                    reason != XamlSourceFocusNavigationReason::Last) return;
                const HWND next = GetNextDlgTabItem(island->parent, island->child,
                    reason == XamlSourceFocusNavigationReason::Last);
                if (next && next != island->child) SetFocus(next);
            });
        island->source.Content(content);
        check_hresult(asb_winui_island_resize(island, &bounds));
        island->next = islands;
        islands = island;
        *result = island;
        return S_OK;
    } catch (...) {
        const HRESULT error = to_hresult();
        asb_winui_island_close(island);
        return error;
    }
}

void asb_winui_island_close(AsbWinUIIsland *island)
{
    if (!island) return;
    AsbWinUIIsland **link = &islands;
    while (*link && *link != island) link = &(*link)->next;
    if (*link) *link = island->next;
    if (island->source) {
        if (island->take_focus.value) island->source.TakeFocusRequested(island->take_focus);
        try { island->source.Close(); } catch (...) {}
    }
    delete island;
}

BOOL asb_winui_island_has_keyboard_message(const MSG *msg)
{
    if (!msg || msg->message < WM_KEYFIRST || msg->message > WM_KEYLAST) return FALSE;
    for (auto *island = islands; island; island = island->next)
        if (msg->hwnd == island->child || IsChild(island->child, msg->hwnd)) return TRUE;
    return FALSE;
}

BOOL asb_winui_island_focus(AsbWinUIIsland *island)
{
    if (!island) return FALSE;
    try {
        return island->source.NavigateFocus(
            XamlSourceFocusNavigationRequest(XamlSourceFocusNavigationReason::First)).WasFocusMoved();
    } catch (...) { return FALSE; }
}

BOOL asb_winui_island_has_focus(const AsbWinUIIsland *island)
{
    if (!island) return FALSE;
    const HWND focus = GetFocus();
    return focus == island->child || IsChild(island->child, focus);
}

BOOL asb_winui_pretranslate(const MSG *msg)
{
    if (!islands || !msg || msg->message != WM_KEYDOWN || msg->wParam != VK_TAB ||
        GetKeyState(VK_CONTROL) < 0 || asb_winui_island_has_keyboard_message(msg))
        return FALSE;

    const bool backwards = GetKeyState(VK_SHIFT) < 0;
    const HWND focus = GetFocus();
    for (auto *island = islands; island; island = island->next) {
        if (focus != island->parent && !IsChild(island->parent, focus)) continue;
        if (GetNextDlgTabItem(island->parent, focus == island->parent ? nullptr : focus,
                             backwards) != island->child) continue;
        try {
            const auto reason = backwards ? XamlSourceFocusNavigationReason::Last
                                          : XamlSourceFocusNavigationReason::First;
            return island->source.NavigateFocus(XamlSourceFocusNavigationRequest(reason)).WasFocusMoved();
        } catch (...) { return FALSE; }
    }
    return FALSE;
}

AsbWinUIIsland *asb_winui_attach_close_button(HWND parent, const RECT *bounds)
{
    if (!xaml) return nullptr;
    try {
        Button button;
        button.Content(box_value(L"Close"));
        button.HorizontalAlignment(HorizontalAlignment::Stretch);
        button.VerticalAlignment(VerticalAlignment::Stretch);
        button.Click([parent](const auto &, const RoutedEventArgs &) {
            PostMessageW(parent, WM_CLOSE, 0, 0);
        });
        AsbWinUIIsland *island = nullptr;
        asb_winui_island_attach(parent, *bounds, button, &island);
        return island;
    } catch (...) { return nullptr; }
}

struct SmokeWindow {
    HWND native_edit{};
    HWND render_child{};
    AsbWinUIIsland *island{};
};

static void smoke_layout(HWND hwnd, SmokeWindow &state)
{
    RECT rect{};
    GetClientRect(hwnd, &rect);
    const int width = rect.right;
    const int height = rect.bottom;
    const RECT bounds{8, 44, width / 2 - 4, height - 8};
    MoveWindow(state.native_edit, 8, 8, (std::max)(0, width - 16), 28, TRUE);
    MoveWindow(state.render_child, width / 2 + 4, 44, (std::max)(0, width / 2 - 12),
        (std::max)(0, height - 52), TRUE);
    asb_winui_island_resize(state.island, &bounds);
}

static LRESULT CALLBACK smoke_wndproc(HWND hwnd, UINT message, WPARAM wp, LPARAM lp)
{
    auto *state = reinterpret_cast<SmokeWindow *>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        state = static_cast<SmokeWindow *>(reinterpret_cast<CREATESTRUCTW *>(lp)->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(state));
    }
    if (state && message == WM_SIZE) smoke_layout(hwnd, *state);
    if (state && message == WM_DESTROY) {
        asb_winui_island_close(state->island);
        state->island = nullptr;
        PostQuitMessage(0);
    }
    return DefWindowProcW(hwnd, message, wp, lp);
}

int asb_winui_smoke_test(HINSTANCE instance, int show)
{
    SmokeWindow state;
    WNDCLASSW wc{};
    wc.lpfnWndProc = smoke_wndproc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = GetSysColorBrush(COLOR_WINDOW);
    wc.lpszClassName = L"AppSandbox_WinUISmoke";
    if (!RegisterClassW(&wc)) return 1;
    const HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"AppSandbox WinUI hosting test",
        WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, CW_USEDEFAULT, CW_USEDEFAULT, 720, 420,
        nullptr, nullptr, instance, &state);
    if (!hwnd) return 1;

    try {
        state.native_edit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"Native input",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
            0, 0, 0, 0, hwnd, nullptr, instance, nullptr);
        state.render_child = CreateWindowExW(0, L"STATIC", L"Native render child",
            WS_CHILD | WS_VISIBLE | SS_CENTER | SS_CENTERIMAGE | WS_BORDER,
            0, 0, 0, 0, hwnd, nullptr, instance, nullptr);
        check_bool(state.native_edit && state.render_child);

        StackPanel panel;
        panel.Spacing(8);
        TextBox input;
        input.Header(box_value(L"WinUI input"));
        Button button;
        button.Content(box_value(L"Apply"));
        button.Click([hwnd, input](const auto &, const RoutedEventArgs &) {
            SetWindowTextW(hwnd, input.Text().c_str());
        });
        panel.Children().Append(input);
        panel.Children().Append(button);
        check_hresult(asb_winui_island_attach(hwnd, {}, panel, &state.island));
        smoke_layout(hwnd, state);
    } catch (...) {
        DestroyWindow(hwnd);
        return 1;
    }
    ShowWindow(hwnd, show);
    SetFocus(state.native_edit);
    MSG msg{};
    int result;
    while ((result = GetMessageW(&msg, nullptr, 0, 0)) > 0) {
        if (asb_winui_pretranslate(&msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (result < 0) DestroyWindow(hwnd);
    return result < 0 ? 1 : static_cast<int>(msg.wParam);
}
