#define NOMINMAX
#include "viewer_chrome.h"
#include "../../tools/transport/asb_automation.h"

BOOL viewer_agent_command_allowed(const ViewerChromeAgent *agent, UINT command, UINT32 work)
{
    if (!agent || !work || work != agent->work || agent->finished || !agent->acknowledged ||
        (!agent->waiting && !agent->granted)) return FALSE;

    switch (command) {
    case ASB_INPUT_USER_REVOKE: return agent->granted;
    case ASB_INPUT_USER_GRANT: return agent->waiting && !agent->granted;
    case ASB_INPUT_USER_CANCEL: return !agent->granted;
    default: return FALSE;
    }
}

#ifndef VIEWER_CHROME_STATE_ONLY

#include "winui_host.h"

#include <algorithm>
#include <dwmapi.h>
#include <memory>
#undef GetCurrentTime
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.UI.h>
#include <winrt/Microsoft.UI.Xaml.h>
#include <winrt/Microsoft.UI.Xaml.Automation.h>
#include <winrt/Microsoft.UI.Xaml.Controls.h>
#include <winrt/Microsoft.UI.Xaml.Controls.Primitives.h>
#include <winrt/Microsoft.UI.Xaml.Media.h>
#include <winrt/Microsoft.UI.Xaml.Input.h>
#include <winrt/Windows.System.h>

namespace {
using namespace winrt;
using namespace Microsoft::UI::Xaml;
using namespace Microsoft::UI::Xaml::Controls;
using namespace Microsoft::UI::Xaml::Automation;
using namespace Microsoft::UI::Xaml::Controls::Primitives;

TextBlock label(const hstring &value)
{
    TextBlock text;
    text.Text(value);
    text.TextWrapping(TextWrapping::Wrap);
    return text;
}

const wchar_t *value(const wchar_t *text)
{
    return text ? text : L"";
}
}

struct ViewerChrome {
    HWND parent;
    ViewerChromeConfig config;
    AsbWinUIIsland *island{};
    Grid root;
    Button power, view, fullscreen, details, stop;
    ToggleSwitch toggle;
    StackPanel agent_panel;
    TextBlock agent_name;
    HWND flyout_window{};
    AsbWinUIIsland *flyout_island{};
    FrameworkElement flyout_anchor{nullptr};
    ViewerChromeAgent agent{};
    bool visible = true;
    bool updating{};
    bool showing_details{};
    hstring agent_identity, agent_vendor, agent_model, agent_purpose;

    ViewerChrome(HWND hwnd, const ViewerChromeConfig &configuration);
    ~ViewerChrome()
    {
        viewer_chrome_dismiss_flyouts(this);
        asb_winui_island_close(island);
    }
    void show_details(const FrameworkElement &anchor);
    void show_flyout(const FrameworkElement &anchor, const UIElement &content, int width, int height);
    void close_flyout(bool restore_focus);
    void update_theme();
    void post(UINT command) const;
    void post_agent(UINT command) const;
};

void ViewerChrome::post(UINT command) const
{
    PostMessageW(parent, WM_COMMAND, MAKEWPARAM(command, 0), reinterpret_cast<LPARAM>(this));
}

void ViewerChrome::post_agent(UINT command) const
{
    if (config.agent_message && viewer_agent_command_allowed(&agent, command, agent.work))
        PostMessageW(parent, config.agent_message, command, agent.work);
}

// The flyout is a WinUI island in an owned popup. Its own HWND keeps pointer and keyboard
// input outside the guest render child, including on secondary viewer STAs.
static LRESULT CALLBACK flyout_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_NCCREATE) {
        const auto create = reinterpret_cast<const CREATESTRUCTW *>(lp);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
    }
    auto chrome = reinterpret_cast<ViewerChrome *>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (chrome && msg == WM_ACTIVATE && LOWORD(wp) == WA_INACTIVE)
        PostMessageW(hwnd, WM_APP, 0, 0);
    if (chrome && msg == WM_APP) {
        if (GetActiveWindow() != hwnd) chrome->close_flyout(false);
        return 0;
    }
    if (chrome && msg == WM_CLOSE) {
        chrome->close_flyout(!!wp);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void ViewerChrome::close_flyout(bool restore_focus)
{
    if (!flyout_window) return;
    const HWND window = flyout_window;
    restore_focus = restore_focus && GetActiveWindow() == window;
    flyout_window = nullptr;
    showing_details = false;
    asb_winui_island_close(flyout_island);
    flyout_island = nullptr;
    DestroyWindow(window);
    if (restore_focus && IsWindow(parent)) {
        SetActiveWindow(parent);
        if (flyout_anchor) flyout_anchor.Focus(FocusState::Programmatic);
    }
    flyout_anchor = nullptr;
}

void ViewerChrome::show_flyout(const FrameworkElement &anchor, const UIElement &content,
                               int width_dip, int height_dip)
{
    close_flyout(false);
    auto instance = reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(parent, GWLP_HINSTANCE));
    WNDCLASSW wc{};
    wc.hInstance = instance;
    wc.lpfnWndProc = flyout_proc;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"AppSandboxViewerFlyout";
    if (!RegisterClassW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return;

    const UINT dpi = GetDpiForWindow(parent);
    auto element = content.as<FrameworkElement>();
    element.KeyDown([this](const auto &, const Input::KeyRoutedEventArgs &args) {
        if (args.Key() == Windows::System::VirtualKey::Escape && flyout_window) {
            args.Handled(true);
            PostMessageW(flyout_window, WM_CLOSE, TRUE, 0);
        }
    });
    const auto anchor_position = anchor.TransformToVisual(root).TransformPoint(
        {0, static_cast<float>(anchor.ActualHeight())});
    POINT position{MulDiv(static_cast<int>(anchor_position.X), dpi, 96),
                   MulDiv(static_cast<int>(anchor_position.Y), dpi, 96)};
    ClientToScreen(parent, &position);
    MONITORINFO monitor{sizeof(monitor)};
    if (!GetMonitorInfoW(MonitorFromPoint(position, MONITOR_DEFAULTTONEAREST), &monitor)) return;
    const auto work = monitor.rcWork;
    const LONG width = std::min<LONG>(MulDiv(width_dip, dpi, 96), work.right - work.left);
    const LONG height = std::min<LONG>(MulDiv(height_dip, dpi, 96), work.bottom - work.top);
    position.x = std::clamp(position.x, work.left, work.right - width);
    position.y = std::clamp(position.y, work.top, work.bottom - height);

    flyout_window = CreateWindowExW(WS_EX_TOOLWINDOW, wc.lpszClassName, L"Viewer options",
        WS_POPUP | WS_CLIPCHILDREN, position.x, position.y, width, height,
        parent, nullptr, instance, this);
    if (!flyout_window) return;
    flyout_anchor = anchor;
    const DWORD corner = 3; // DWMWCP_ROUNDSMALL
    DwmSetWindowAttribute(flyout_window, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof(corner));
    RECT bounds{0, 0, width, height};
    if (FAILED(asb_winui_island_attach(flyout_window, bounds, content, &flyout_island))) {
        close_flyout(false);
        return;
    }
    ShowWindow(flyout_window, SW_SHOW);
    SetActiveWindow(flyout_window);
    asb_winui_island_focus(flyout_island);
}

static ScrollViewer flyout_content(const StackPanel &panel)
{
    ScrollViewer scroll;
    scroll.HorizontalScrollMode(ScrollMode::Disabled);
    scroll.Content(panel);
    return scroll;
}

static StackPanel flyout_panel(const Grid &root)
{
    StackPanel panel;
    panel.Padding({8, 8, 8, 8});
    panel.Spacing(4);
    panel.Background(root.Background());
    return panel;
}

void ViewerChrome::show_details(const FrameworkElement &anchor)
{
    auto panel = flyout_panel(root);
    auto name = agent_identity.empty() ? hstring(L"Agent") : agent_identity;
    panel.Children().Append(label(name));
    auto model = agent_vendor;
    if (!agent_model.empty()) model = model.empty() ? agent_model : model + L" " + agent_model;
    if (!model.empty()) panel.Children().Append(label(model));
    if (!agent_purpose.empty()) panel.Children().Append(label(agent_purpose));
    Button close;
    close.Content(box_value(L"Close"));
    close.Click([this](const auto &, const auto &) {
        if (flyout_window) PostMessageW(flyout_window, WM_CLOSE, TRUE, 0);
    });
    panel.Children().Append(close);
    int height = 84 + (model.empty() ? 0 : 28);
    if (!agent_purpose.empty()) height += std::min(240, 24 + static_cast<int>(agent_purpose.size() / 42) * 22);
    show_flyout(anchor, flyout_content(panel), 340, height);
    showing_details = flyout_window != nullptr;
}

void ViewerChrome::update_theme()
{
    BOOL dark = root.ActualTheme() == ElementTheme::Dark;
    if (GetSysColor(COLOR_WINDOW) == RGB(0, 0, 0)) dark = TRUE;
    COLORREF background = GetSysColor(COLOR_WINDOW);
    HIGHCONTRASTW contrast{sizeof(HIGHCONTRASTW)};
    if (!SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(contrast), &contrast, 0) ||
        !(contrast.dwFlags & HCF_HIGHCONTRASTON)) {
        background = dark ? RGB(32, 32, 32) : RGB(249, 249, 249);
    }
    root.Background(Media::SolidColorBrush({255, GetRValue(background), GetGValue(background), GetBValue(background)}));
    DwmSetWindowAttribute(parent, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
}

ViewerChrome::ViewerChrome(HWND hwnd, const ViewerChromeConfig &configuration)
    : parent(hwnd), config(configuration)
{
    root.Padding({8, 0, 8, 0});
    root.ActualThemeChanged([this](const auto &, const auto &) { update_theme(); });
    root.Loaded([this](const auto &, const auto &) { update_theme(); });
    auto left = StackPanel();
    left.Orientation(Orientation::Horizontal);
    left.VerticalAlignment(VerticalAlignment::Center);
    left.HorizontalAlignment(HorizontalAlignment::Left);
    left.Spacing(4);
    const auto menu = [this, left](const Button &button, const wchar_t *name, UINT which) {
        button.Content(box_value(name));
        button.Click([this, which](const auto &, const auto &) { post(which); });
        left.Children().Append(button);
    };
    if (config.power) menu(power, L"Power", IDC_CHROME_POWER);
    menu(view, L"View", IDC_CHROME_VIEW);
    AutomationProperties::SetHelpText(view, L"Ctrl+Shift+F6 focuses viewer controls");

    auto right = StackPanel();
    right.Orientation(Orientation::Horizontal);
    right.VerticalAlignment(VerticalAlignment::Center);
    right.HorizontalAlignment(HorizontalAlignment::Right);
    right.Spacing(6);
    agent_panel.Orientation(Orientation::Horizontal);
    agent_panel.Spacing(6);
    agent_panel.VerticalAlignment(VerticalAlignment::Center);
    agent_panel.Visibility(Visibility::Collapsed);

    auto agent_label = StackPanel();
    agent_label.Orientation(Orientation::Horizontal);
    agent_label.Spacing(4);
    FontIcon glyph;
    glyph.FontFamily(Media::FontFamily(L"Segoe Fluent Icons"));
    glyph.Glyph(L"\uE99A");
    glyph.FontSize(16);
    agent_label.Children().Append(glyph);
    agent_name.TextTrimming(TextTrimming::CharacterEllipsis);
    agent_name.MaxWidth(160);
    agent_label.Children().Append(agent_name);
    details.Content(agent_label);
    AutomationProperties::SetName(details, L"Agent details");
    details.Click([this](const auto &sender, const auto &) {
        try { show_details(sender.template as<FrameworkElement>()); }
        catch (...) { close_flyout(false); }
    });
    agent_panel.Children().Append(details);

    toggle.VerticalAlignment(VerticalAlignment::Center);
    toggle.MinWidth(0);
    toggle.OnContent(box_value(L""));
    toggle.OffContent(box_value(L""));
    toggle.Toggled([this](const auto &, const auto &) {
        if (updating || toggle.IsOn() == !!agent.granted) return;
        post_agent(toggle.IsOn() ? ASB_INPUT_USER_GRANT : ASB_INPUT_USER_REVOKE);
        updating = true;
        toggle.IsOn(!!agent.granted);
        updating = false;
    });
    agent_panel.Children().Append(toggle);

    FontIcon stop_glyph;
    stop_glyph.FontFamily(Media::FontFamily(L"Segoe Fluent Icons"));
    stop_glyph.Glyph(L"\uE711");
    stop_glyph.FontSize(16);
    stop.Content(stop_glyph);
    AutomationProperties::SetName(stop, L"Stop agent");
    stop.Click([this](const auto &, const auto &) { post_agent(ASB_INPUT_USER_CANCEL); });
    agent_panel.Children().Append(stop);
    right.Children().Append(agent_panel);
    if (config.fullscreen) {
        fullscreen.Content(box_value(L"Fullscreen"));
        fullscreen.IsEnabled(false);
        fullscreen.Click([this](const auto &, const auto &) { post(IDC_CHROME_FULLSCREEN); });
        right.Children().Append(fullscreen);
    }
    root.Children().Append(left);
    root.Children().Append(right);
    root.SizeChanged([this](const auto &, const SizeChangedEventArgs &args) {
        agent_name.Visibility(args.NewSize().Width >= 580 ? Visibility::Visible : Visibility::Collapsed);
    });
}

ViewerChrome *viewer_chrome_create(HWND parent, const ViewerChromeConfig *config)
{
    try {
        auto chrome = std::make_unique<ViewerChrome>(parent, *config);
        RECT bounds{};
        GetClientRect(parent, &bounds);
        bounds.bottom = viewer_chrome_height_px(chrome.get());
        check_hresult(asb_winui_island_attach(parent, bounds, chrome->root, &chrome->island));
        return chrome.release();
    } catch (...) { return nullptr; }
}

void viewer_chrome_destroy(ViewerChrome *chrome)
{
    delete chrome;
}

BOOL viewer_chrome_focus(ViewerChrome *chrome)
{
    return chrome && chrome->visible && asb_winui_island_focus(chrome->island);
}

BOOL viewer_chrome_has_focus(const ViewerChrome *chrome)
{
    return chrome && chrome->visible &&
        (chrome->flyout_window || asb_winui_island_has_focus(chrome->island));
}

UINT viewer_chrome_height_px(const ViewerChrome *chrome)
{
    return chrome && chrome->visible
        ? MulDiv(VIEWER_CHROME_HEIGHT_DIP, GetDpiForWindow(chrome->parent), USER_DEFAULT_SCREEN_DPI) : 0;
}

UINT viewer_chrome_min_width_px(const ViewerChrome *chrome)
{
    return chrome
        ? MulDiv(VIEWER_CHROME_MIN_WIDTH_DIP, GetDpiForWindow(chrome->parent), USER_DEFAULT_SCREEN_DPI) : 0;
}

void viewer_chrome_layout(ViewerChrome *chrome, UINT width)
{
    if (!chrome) return;
    const RECT bounds{0, 0, static_cast<LONG>(width), static_cast<LONG>(viewer_chrome_height_px(chrome))};
    asb_winui_island_resize(chrome->island, &bounds);
}

void viewer_chrome_dismiss_flyouts(ViewerChrome *chrome)
{
    if (chrome) chrome->close_flyout(false);
}

BOOL viewer_chrome_menu_anchor(const ViewerChrome *chrome, UINT which, RECT *screen)
{
    if (!chrome || !chrome->visible || !screen ||
        (which != IDC_CHROME_POWER && which != IDC_CHROME_VIEW)) return FALSE;
    try {
        const auto button = which == IDC_CHROME_POWER ? chrome->power : chrome->view;
        const auto transform = button.TransformToVisual(chrome->root);
        const auto xaml = transform.TransformBounds(
            {0, 0, static_cast<float>(button.ActualWidth()), static_cast<float>(button.ActualHeight())});
        const UINT dpi = GetDpiForWindow(chrome->parent);
        auto px = [dpi](float dip) { return MulDiv(static_cast<int>(dip), dpi, USER_DEFAULT_SCREEN_DPI); };
        *screen = {px(xaml.X), px(xaml.Y), px(xaml.X + xaml.Width), px(xaml.Y + xaml.Height)};
        MapWindowPoints(chrome->parent, nullptr, reinterpret_cast<POINT *>(screen), 2);
        return !IsRectEmpty(screen);
    } catch (...) { return FALSE; }
}

void viewer_chrome_set_visible(ViewerChrome *chrome, BOOL visible)
{
    if (!chrome || chrome->visible == !!visible) return;
    chrome->visible = !!visible;
    if (!visible) viewer_chrome_dismiss_flyouts(chrome);
    RECT bounds{};
    GetClientRect(chrome->parent, &bounds);
    viewer_chrome_layout(chrome, bounds.right);
}

void viewer_chrome_set_fullscreen_available(ViewerChrome *chrome, BOOL available)
{
    if (chrome && chrome->fullscreen.IsEnabled() != !!available)
        chrome->fullscreen.IsEnabled(!!available);
}

void viewer_chrome_set_agent(ViewerChrome *chrome, const ViewerChromeAgent *agent)
{
    if (!chrome || !agent) return;
    const auto who = value(agent->identity);
    const auto vendor = value(agent->vendor);
    const auto model = value(agent->model);
    const auto purpose = value(agent->purpose);
    const BOOL granted = !agent->acknowledged && agent->work == chrome->agent.work
        ? chrome->agent.granted : agent->granted;
    if (agent->work == chrome->agent.work && granted == chrome->agent.granted &&
        agent->waiting == chrome->agent.waiting && agent->finished == chrome->agent.finished &&
        agent->acknowledged == chrome->agent.acknowledged &&
        who == chrome->agent_identity && vendor == chrome->agent_vendor && model == chrome->agent_model &&
        purpose == chrome->agent_purpose) return;

    const bool show = agent->work && !agent->finished && (agent->granted || agent->waiting);
    if (chrome->showing_details && (!show || agent->work != chrome->agent.work))
        chrome->close_flyout(true);
    chrome->agent = {agent->work, granted, agent->waiting, agent->finished, agent->acknowledged,
        nullptr, nullptr, nullptr, nullptr};
    chrome->agent_identity = who;
    chrome->agent_vendor = vendor;
    chrome->agent_model = model;
    chrome->agent_purpose = purpose;
    chrome->agent_panel.Visibility(show ? Visibility::Visible : Visibility::Collapsed);
    if (!show) return;
    const auto name = *who ? hstring(who) : hstring(L"Agent");
    chrome->agent_name.Text(name);
    chrome->updating = true;
    chrome->toggle.IsOn(!!granted);
    chrome->updating = false;
    chrome->toggle.IsEnabled(!!agent->acknowledged && (granted || agent->waiting));
    chrome->stop.IsEnabled(!!agent->acknowledged && !granted);
    const auto state = !agent->acknowledged ? L"Waiting for control acknowledgement" :
        granted ? L"Agent has control" : L"You have control";
    AutomationProperties::SetName(chrome->toggle, state);
}
#endif
