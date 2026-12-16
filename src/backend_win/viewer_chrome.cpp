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
#include <cmath>
#include <commctrl.h>
#include <cstring>
#include <dwmapi.h>
#include <memory>
#undef GetCurrentTime
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/Windows.UI.h>
#include <winrt/Microsoft.UI.Xaml.h>
#include <winrt/Microsoft.UI.Xaml.Automation.h>
#include <winrt/Microsoft.UI.Xaml.Controls.h>
#include <winrt/Microsoft.UI.Xaml.Controls.Primitives.h>
#include <winrt/Microsoft.UI.Xaml.Media.h>
#include <winrt/Microsoft.UI.Xaml.Media.Imaging.h>
#include <winrt/Microsoft.UI.Xaml.Input.h>
#include <winrt/Windows.System.h>

#pragma comment(lib, "comctl32.lib")

namespace {
using namespace winrt;
using namespace Microsoft::UI::Xaml;
using namespace Microsoft::UI::Xaml::Controls;
using namespace Microsoft::UI::Xaml::Automation;
using namespace Microsoft::UI::Xaml::Controls::Primitives;

constexpr double caption_button_dip = 46;
constexpr double title_icon_dip = 16;
constexpr UINT_PTR frame_subclass_id = 0x7A00;
constexpr wchar_t drag_bar_class[] = L"AppSandboxViewerDragBar";
constexpr wchar_t icon_font[] = L"Segoe Fluent Icons, Segoe MDL2 Assets";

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

FontIcon glyph(const wchar_t *code, double size)
{
    FontIcon icon;
    icon.FontFamily(Media::FontFamily(icon_font));
    icon.Glyph(code);
    icon.FontSize(size);
    return icon;
}

Media::SolidColorBrush brush(uint8_t a, uint8_t r, uint8_t g, uint8_t b)
{
    return Media::SolidColorBrush(Windows::UI::Color{a, r, g, b});
}

// Title bar buttons are subtle, as in other modern Windows title bars; hover keeps the theme fill.
void subtle(const Button &button)
{
    button.Background(brush(0, 0, 0, 0));
    button.BorderThickness({0, 0, 0, 0});
    button.VerticalAlignment(VerticalAlignment::Center);
}

POINT point_of(LPARAM lp)
{
    return {static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp))};
}

bool caption_button(WPARAM hit)
{
    return hit == HTMINBUTTON || hit == HTMAXBUTTON || hit == HTCLOSE;
}

// The custom frame applies while the parent has a caption; fullscreen's WS_POPUP has none.
bool custom_frame(HWND hwnd)
{
    return (GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_CAPTION) == WS_CAPTION;
}

// Native side and bottom resize borders; top is the same thickness, used when maximized
// (the window then overhangs the monitor on every side) and as the top resize band.
RECT frame_insets(HWND hwnd)
{
    RECT frame{};
    AdjustWindowRectExForDpi(&frame, static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_STYLE)), FALSE,
        static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_EXSTYLE)), GetDpiForWindow(hwnd));
    return {-frame.left, frame.bottom, frame.right, frame.bottom};
}

struct DragRegion {
    LONG width, height, band;
    RECT holes[2];
    int count;
};
}

struct ViewerChrome {
    HWND parent;
    ViewerChromeConfig config;
    AsbWinUIIsland *island{};
    HWND drag_bar{};
    Grid root, bar;
    StackPanel left, right, caption, title_panel;
    Image title_icon;
    TextBlock title_text;
    Grid minimize_button, maximize_button, close_button;
    DropDownButton power, view;
    MenuFlyout power_menu, view_menu;
    // Shared with the Opened/Closed handlers, which can outlive the chrome by a dispatch.
    std::shared_ptr<int> open_menus = std::make_shared<int>(0);
    Button fullscreen, details, stop;
    ToggleSwitch toggle;
    StackPanel agent_panel;
    TextBlock agent_name;
    HWND flyout_window{};
    AsbWinUIIsland *flyout_island{};
    FrameworkElement flyout_anchor{nullptr};
    // Fullscreen Viewer options: an invisible owned window over the strip button hosts the
    // MenuFlyout's target, since the title-bar island is hidden in fullscreen.
    HWND options_window{};
    AsbWinUIIsland *options_island{};
    MenuFlyout options_menu{nullptr};
    ViewerChromeAgent agent{};
    DragRegion region{};
    LONG caption_left = -1, caption_width{};
    int hover_hit{}, pressed_hit{};
    bool visible = true;
    bool active = true;
    bool dark = true;
    bool updating{};
    bool showing_details{};
    hstring agent_identity, agent_vendor, agent_model, agent_purpose;

    ViewerChrome(HWND hwnd, const ViewerChromeConfig &configuration);
    ~ViewerChrome()
    {
        viewer_chrome_dismiss_flyouts(this);
        RemoveWindowSubclass(parent, frame_proc, frame_subclass_id);
        if (drag_bar) DestroyWindow(drag_bar);
        asb_winui_island_close(island);
    }
    void show_details(const FrameworkElement &anchor);
    void show_flyout(const FrameworkElement &anchor, const UIElement &content, int width, int height);
    void close_flyout(bool restore_focus);
    void update_theme();
    void post(UINT command) const;
    void post_agent(UINT command) const;
    void fill_items(const Windows::Foundation::Collections::IVector<MenuFlyoutItemBase> &items, UINT which);
    void attach_menu(const DropDownButton &button, const MenuFlyout &menu, UINT which);
    bool show_options_menu(const RECT &anchor);
    void close_options_menu(bool restore_focus);

    bool attach_frame();
    void sync_title();
    void sync_icon();
    void fit_title();
    void update_drag_bar();
    void update_caption();
    void set_caption_state(int hover, int pressed);
    LRESULT hit_test(POINT screen) const;
    void caption_command(int hit) const;
    void show_system_menu(POINT screen) const;
    LONG px(double dip) const { return static_cast<LONG>(std::lround(dip * GetDpiForWindow(parent) / 96.0)); }

    static LRESULT CALLBACK frame_proc(HWND, UINT, WPARAM, LPARAM, UINT_PTR, DWORD_PTR);
    static LRESULT CALLBACK drag_bar_proc(HWND, UINT, WPARAM, LPARAM);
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

// Rebuilds a Power or View menu from the parent's current state each time it opens, so check
// marks and enablement never go stale. Fills the title-bar dropdowns and the fullscreen submenus.
void ViewerChrome::fill_items(const Windows::Foundation::Collections::IVector<MenuFlyoutItemBase> &items,
                              UINT which)
{
    items.Clear();
    ViewerChromeMenuItem list[VIEWER_CHROME_MENU_CAPACITY]{};
    const UINT count = config.menu_items ? std::min<UINT>(VIEWER_CHROME_MENU_CAPACITY,
        config.menu_items(config.menu_context, which, list, VIEWER_CHROME_MENU_CAPACITY)) : 0;
    for (UINT i = 0; i < count; ++i) {
        const auto &item = list[i];
        if (item.flags & VIEWER_MENU_SEPARATOR) {
            items.Append(MenuFlyoutSeparator());
            continue;
        }
        MenuFlyoutItem entry{nullptr};
        if (item.flags & VIEWER_MENU_RADIO) {
            RadioMenuFlyoutItem radio;
            radio.GroupName(which == IDC_CHROME_POWER ? L"AppSandboxViewerPower" : L"AppSandboxViewerView");
            radio.IsChecked(!!(item.flags & VIEWER_MENU_CHECKED));
            entry = radio;
        } else if (item.flags & VIEWER_MENU_TOGGLE) {
            ToggleMenuFlyoutItem toggle_item;
            toggle_item.IsChecked(!!(item.flags & VIEWER_MENU_CHECKED));
            entry = toggle_item;
        } else {
            entry = MenuFlyoutItem();
        }
        entry.Text(value(item.text));
        entry.IsEnabled(!!(item.flags & VIEWER_MENU_ENABLED));
        const UINT id = item.id;
        entry.Click([this, id](const auto &, const auto &) { post(id); });
        items.Append(entry);
    }
    if (!count) {
        MenuFlyoutItem none;
        none.Text(L"No options available");
        none.IsEnabled(false);
        items.Append(none);
    }
}

void ViewerChrome::attach_menu(const DropDownButton &button, const MenuFlyout &menu, UINT which)
{
    // Windowed, so the dropdown extends below the title-bar island over the guest and keeps its
    // own HWND for pointer and keyboard input, like the agent details flyout.
    menu.ShouldConstrainToRootBounds(false);
    menu.Placement(FlyoutPlacementMode::BottomEdgeAlignedLeft);
    menu.Opening([this, which](const auto &sender, const auto &) {
        try { fill_items(sender.template as<MenuFlyout>().Items(), which); } catch (...) {}
    });
    menu.Opened([open = open_menus](const auto &, const auto &) { ++*open; });
    menu.Closed([open = open_menus](const auto &, const auto &) { *open = std::max(0, *open - 1); });
    button.Flyout(menu);
}

static LRESULT CALLBACK options_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_NCCREATE) {
        const auto create = reinterpret_cast<const CREATESTRUCTW *>(lp);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
    }
    auto chrome = reinterpret_cast<ViewerChrome *>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_CLOSE) {
        // Posted by the menu's Closed handler; the island cannot close inside its own event.
        if (chrome && chrome->options_window == hwnd) chrome->close_options_menu(!!wp);
        else DestroyWindow(hwnd);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void ViewerChrome::close_options_menu(bool restore_focus)
{
    if (!options_window) return;
    const HWND window = options_window;
    restore_focus = restore_focus && GetActiveWindow() == window;
    options_window = nullptr;
    if (options_menu) {
        try { options_menu.Hide(); } catch (...) {}
        options_menu = nullptr;
    }
    asb_winui_island_close(options_island);
    options_island = nullptr;
    DestroyWindow(window);
    if (restore_focus && IsWindow(parent)) SetActiveWindow(parent);
}

// Fullscreen Viewer options: Power and View as submenus, centered below the strip button.
bool ViewerChrome::show_options_menu(const RECT &anchor)
{
    close_options_menu(false);
    close_flyout(false);
    auto instance = reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(parent, GWLP_HINSTANCE));
    WNDCLASSW wc{};
    wc.hInstance = instance;
    wc.lpfnWndProc = options_proc;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"AppSandboxViewerOptionsMenu";
    if (!RegisterClassW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;

    const LONG width = std::max<LONG>(1, anchor.right - anchor.left);
    const LONG height = std::max<LONG>(1, anchor.bottom - anchor.top);
    // Layered at zero alpha: the strip's own button stays the visible anchor, and the windowed
    // MenuFlyout (its own owned HWND) draws normally.
    options_window = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_LAYERED, wc.lpszClassName, L"Viewer options",
        WS_POPUP | WS_CLIPCHILDREN, anchor.left, anchor.top, width, height, parent, nullptr, instance, this);
    if (!options_window) return false;
    SetLayeredWindowAttributes(options_window, 0, 0, LWA_ALPHA);
    try {
        Grid target;
        target.Background(brush(0, 0, 0, 0));
        target.RequestedTheme(root.ActualTheme());
        check_hresult(asb_winui_island_attach(options_window, RECT{0, 0, width, height}, target, &options_island));

        MenuFlyout menu;
        menu.ShouldConstrainToRootBounds(false);
        const auto submenu = [this, &menu](const wchar_t *name, UINT which) {
            MenuFlyoutSubItem sub;
            sub.Text(name);
            fill_items(sub.Items(), which);
            menu.Items().Append(sub);
        };
        if (config.power) submenu(L"Power", IDC_CHROME_POWER);
        submenu(L"View", IDC_CHROME_VIEW);
        menu.Closed([window = options_window](const auto &, const auto &) {
            PostMessageW(window, WM_CLOSE, TRUE, 0);
        });
        options_menu = menu;

        ShowWindow(options_window, SW_SHOW);
        SetActiveWindow(options_window);
        asb_winui_island_focus(options_island);
        FlyoutShowOptions show;
        show.Placement(FlyoutPlacementMode::Bottom);
        show.ShowMode(FlyoutShowMode::Standard);
        menu.ShowAt(target, show);
        return true;
    } catch (...) {
        close_options_menu(true);
        return false;
    }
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
    dark = root.ActualTheme() == ElementTheme::Dark;
    if (GetSysColor(COLOR_WINDOW) == RGB(0, 0, 0)) dark = true;
    COLORREF background = GetSysColor(COLOR_WINDOW);
    HIGHCONTRASTW contrast{sizeof(HIGHCONTRASTW)};
    if (!SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(contrast), &contrast, 0) ||
        !(contrast.dwFlags & HCF_HIGHCONTRASTON)) {
        background = dark ? RGB(32, 32, 32) : RGB(249, 249, 249);
    }
    root.Background(brush(255, GetRValue(background), GetGValue(background), GetBValue(background)));
    const BOOL immersive_dark = dark;
    DwmSetWindowAttribute(parent, DWMWA_USE_IMMERSIVE_DARK_MODE, &immersive_dark, sizeof(immersive_dark));
    update_caption();
}

/* ---- Title, icon and caption buttons ---- */

void ViewerChrome::sync_title()
{
    wchar_t text[300]{};
    GetWindowTextW(parent, text, ARRAYSIZE(text));
    if (title_text.Text() != text) title_text.Text(text);
}

// The parent's small icon follows the logo preference and DPI (app_logo re-sends WM_SETICON).
void ViewerChrome::sync_icon()
{
    auto icon = reinterpret_cast<HICON>(SendMessageW(parent, WM_GETICON, ICON_SMALL, 0));
    if (!icon) icon = reinterpret_cast<HICON>(GetClassLongPtrW(parent, GCLP_HICONSM));
    if (!icon) {
        title_icon.Visibility(Visibility::Collapsed);
        return;
    }
    const int size = std::max<int>(1, px(title_icon_dip));
    BITMAPINFO info{};
    info.bmiHeader = {sizeof(BITMAPINFOHEADER), size, -size, 1, 32, BI_RGB};
    void *bits = nullptr;
    const HDC dc = CreateCompatibleDC(nullptr);
    const HBITMAP bitmap = dc ? CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0) : nullptr;
    if (bitmap) {
        const HGDIOBJ previous = SelectObject(dc, bitmap);
        // Alpha icons draw premultiplied onto transparent black, the WriteableBitmap format.
        DrawIconEx(dc, 0, 0, icon, size, size, 0, nullptr, DI_NORMAL);
        GdiFlush();
        try {
            Media::Imaging::WriteableBitmap source(size, size);
            std::memcpy(source.PixelBuffer().data(), bits, static_cast<size_t>(size) * size * 4);
            source.Invalidate();
            title_icon.Source(source);
            title_icon.Visibility(Visibility::Visible);
        } catch (...) {
            title_icon.Visibility(Visibility::Collapsed);
        }
        SelectObject(dc, previous);
        DeleteObject(bitmap);
    }
    if (dc) DeleteDC(dc);
}

// Centered in the whole title bar, never over the menus or the controls on the right.
void ViewerChrome::fit_title()
{
    const double side = std::max(left.ActualWidth() + left.Margin().Left,
        right.ActualWidth() + right.Margin().Right + caption.ActualWidth()) + 12;
    const double room = root.ActualWidth() - 2 * side;
    const double text_room = room - title_icon_dip - title_panel.Spacing();
    title_panel.Visibility(room >= title_icon_dip ? Visibility::Visible : Visibility::Collapsed);
    title_text.Visibility(text_room >= 24 ? Visibility::Visible : Visibility::Collapsed);
    if (text_room >= 24 && title_text.MaxWidth() != text_room) title_text.MaxWidth(text_room);
}

void ViewerChrome::update_caption()
{
    const bool zoomed = IsZoomed(parent) != FALSE;
    auto max_glyph = maximize_button.Children().GetAt(0).as<FontIcon>();
    max_glyph.Glyph(zoomed ? L"" : L"");
    AutomationProperties::SetName(maximize_button, zoomed ? L"Restore" : L"Maximize");
    const std::pair<Grid, int> buttons[]{
        {minimize_button, HTMINBUTTON}, {maximize_button, HTMAXBUTTON}, {close_button, HTCLOSE}};
    for (const auto &[button, hit] : buttons) {
        const bool hover = hover_hit == hit && (!pressed_hit || pressed_hit == hit);
        const bool pressed = hover && pressed_hit == hit;
        auto icon = button.Children().GetAt(0).as<FontIcon>();
        if (hit == HTCLOSE && hover) {
            // Windows 11 close button red.
            button.Background(brush(static_cast<uint8_t>(pressed ? 230 : 255), 196, 43, 28));
            icon.Foreground(brush(255, 255, 255, 255));
        } else {
            const auto alpha = static_cast<uint8_t>(!hover ? 0 : dark ? (pressed ? 0x0A : 0x0F) : (pressed ? 0x06 : 0x09));
            const auto tone = static_cast<uint8_t>(dark ? 255 : 0);
            button.Background(brush(alpha, tone, tone, tone));
            icon.ClearValue(IconElement::ForegroundProperty());
        }
        icon.Opacity(active || hover ? 1.0 : 0.45);
    }
    title_panel.Opacity(active ? 1.0 : 0.6);
}

void ViewerChrome::set_caption_state(int hover, int pressed)
{
    if (hover == hover_hit && pressed == pressed_hit) return;
    hover_hit = hover;
    pressed_hit = pressed;
    update_caption();
}

void ViewerChrome::caption_command(int hit) const
{
    const WPARAM command = hit == HTMINBUTTON ? SC_MINIMIZE : hit == HTCLOSE ? SC_CLOSE :
        IsZoomed(parent) ? SC_RESTORE : SC_MAXIMIZE;
    PostMessageW(parent, WM_SYSCOMMAND, command, 0);
}

// The stock window menu, with item states set as DefWindowProc would for the native caption.
void ViewerChrome::show_system_menu(POINT screen) const
{
    const HMENU menu = GetSystemMenu(parent, FALSE);
    if (!menu) return;
    const LONG_PTR style = GetWindowLongPtrW(parent, GWL_STYLE);
    const bool zoomed = IsZoomed(parent) != FALSE;
    const auto enable = [menu](UINT item, bool enabled) {
        EnableMenuItem(menu, item, MF_BYCOMMAND | (enabled ? MF_ENABLED : MF_GRAYED));
    };
    enable(SC_RESTORE, zoomed);
    enable(SC_MOVE, !zoomed);
    enable(SC_SIZE, !zoomed && (style & WS_THICKFRAME));
    enable(SC_MINIMIZE, (style & WS_MINIMIZEBOX) != 0);
    enable(SC_MAXIMIZE, !zoomed && (style & WS_MAXIMIZEBOX));
    SetMenuDefaultItem(menu, SC_CLOSE, FALSE);
    const UINT align = GetSystemMetrics(SM_MENUDROPALIGNMENT) ? TPM_RIGHTALIGN : TPM_LEFTALIGN;
    const UINT command = static_cast<UINT>(TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY | align,
        screen.x, screen.y, 0, parent, nullptr));
    if (command) PostMessageW(parent, WM_SYSCOMMAND, command, 0);
}

/* ---- Frame and drag bar ----
   The WinUI island would take every pointer message over the title bar. A transparent child
   window above it (as in Windows Terminal) covers the empty title bar, the caption buttons and
   the top resize band; its window region leaves the menus and controls to the island. It answers
   caption, caption button and resize hit codes, so moving, sizing, double-click maximize and
   Snap layouts on the maximize button stay native. */

LRESULT ViewerChrome::hit_test(POINT screen) const
{
    POINT point = screen;
    ScreenToClient(parent, &point);
    if (!IsZoomed(parent) && point.y < frame_insets(parent).top) return HTTOP;
    if (caption_left >= 0 && caption_width > 0 && point.x >= caption_left) {
        const LONG index = (point.x - caption_left) * 3 / caption_width;
        return index <= 0 ? HTMINBUTTON : index == 1 ? HTMAXBUTTON : HTCLOSE;
    }
    return HTCAPTION;
}

LRESULT CALLBACK ViewerChrome::drag_bar_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_NCCREATE) {
        const auto create = reinterpret_cast<const CREATESTRUCTW *>(lp);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
    }
    auto chrome = reinterpret_cast<ViewerChrome *>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (!chrome) return DefWindowProcW(hwnd, msg, wp, lp);
    switch (msg) {
    case WM_NCHITTEST:
        return chrome->hit_test(point_of(lp));
    case WM_NCMOUSEMOVE: {
        TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE | TME_NONCLIENT, hwnd, 0};
        TrackMouseEvent(&track);
        chrome->set_caption_state(caption_button(wp) ? static_cast<int>(wp) : 0, chrome->pressed_hit);
        return 0;
    }
    case WM_NCMOUSELEAVE:
        chrome->set_caption_state(0, 0);
        return 0;
    case WM_NCLBUTTONDOWN:
    case WM_NCLBUTTONDBLCLK:
        if (caption_button(wp)) {
            chrome->set_caption_state(static_cast<int>(wp), static_cast<int>(wp));
            return 0;
        }
        // Caption and top border: the parent's DefWindowProc runs the native move/size loop.
        SendMessageW(chrome->parent, msg, wp, lp);
        return 0;
    case WM_NCLBUTTONUP:
        if (caption_button(wp)) {
            const bool clicked = chrome->pressed_hit == static_cast<int>(wp);
            chrome->set_caption_state(static_cast<int>(wp), 0);
            if (clicked) chrome->caption_command(static_cast<int>(wp));
            return 0;
        }
        SendMessageW(chrome->parent, msg, wp, lp);
        return 0;
    case WM_NCRBUTTONDOWN:
    case WM_NCRBUTTONDBLCLK:
        return 0;
    case WM_NCRBUTTONUP:
        if (wp == HTCAPTION) chrome->show_system_menu(point_of(lp));
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        ValidateRect(hwnd, nullptr);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT CALLBACK ViewerChrome::frame_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp,
                                          UINT_PTR, DWORD_PTR data)
{
    auto chrome = reinterpret_cast<ViewerChrome *>(data);
    switch (msg) {
    case WM_NCCALCSIZE:
        if (wp && custom_frame(hwnd)) {
            // No native caption: the title bar is client area. Side and bottom borders stay
            // nonclient for native resizing and the frame shadow.
            RECT &client = reinterpret_cast<NCCALCSIZE_PARAMS *>(lp)->rgrc[0];
            const RECT insets = frame_insets(hwnd);
            client.left += insets.left;
            client.right -= insets.right;
            client.bottom -= insets.bottom;
            if (IsZoomed(hwnd)) client.top += insets.top;
            return 0;
        }
        break;
    case WM_NCHITTEST:
        if (custom_frame(hwnd)) {
            // Reached only where no child covers the title bar.
            const LRESULT hit = DefSubclassProc(hwnd, msg, wp, lp);
            if (hit != HTCLIENT) return hit;
            POINT point = point_of(lp);
            ScreenToClient(hwnd, &point);
            if (!IsZoomed(hwnd) && point.y < frame_insets(hwnd).top) return HTTOP;
            if (point.y < static_cast<LONG>(viewer_chrome_height_px(chrome))) return HTCAPTION;
            return HTCLIENT;
        }
        break;
    case WM_SETTEXT: {
        const LRESULT result = DefSubclassProc(hwnd, msg, wp, lp);
        chrome->sync_title();
        return result;
    }
    case WM_SETICON: {
        const LRESULT result = DefSubclassProc(hwnd, msg, wp, lp);
        chrome->sync_icon();
        return result;
    }
    case WM_NCACTIVATE:
        chrome->active = wp != FALSE;
        chrome->update_caption();
        break;
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

bool ViewerChrome::attach_frame()
{
    auto instance = reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(parent, GWLP_HINSTANCE));
    WNDCLASSW wc{};
    wc.hInstance = instance;
    wc.lpfnWndProc = drag_bar_proc;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = drag_bar_class;
    if (!RegisterClassW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;
    // Paints nothing: the island's composition content shows through.
    drag_bar = CreateWindowExW(0, drag_bar_class, L"", WS_CHILD | WS_CLIPSIBLINGS,
        0, 0, 0, 0, parent, nullptr, instance, this);
    if (!drag_bar || !SetWindowSubclass(parent, frame_proc, frame_subclass_id, reinterpret_cast<DWORD_PTR>(this)))
        return false;
    const MARGINS margins{0, 0, 1, 0}; // keeps the top border and shadow without a caption
    DwmExtendFrameIntoClientArea(parent, &margins);
    SetWindowPos(parent, nullptr, 0, 0, 0, 0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    return true;
}

void ViewerChrome::update_drag_bar()
{
    if (!drag_bar) return;
    RECT client{};
    GetClientRect(parent, &client);
    const LONG height = static_cast<LONG>(viewer_chrome_height_px(this));
    if (!visible || !height || client.right <= 0 || !custom_frame(parent)) {
        ShowWindow(drag_bar, SW_HIDE);
        caption_left = -1;
        return;
    }
    DragRegion next{client.right, height, IsZoomed(parent) ? 0 : frame_insets(parent).top, {}, 0};
    try {
        const UINT dpi = GetDpiForWindow(parent);
        const auto bounds = [this, dpi](const FrameworkElement &element, RECT &rect) {
            if (element.Visibility() != Visibility::Visible || element.ActualWidth() <= 0) return false;
            const auto box = element.TransformToVisual(root).TransformBounds(
                {0, 0, static_cast<float>(element.ActualWidth()), static_cast<float>(element.ActualHeight())});
            rect = {static_cast<LONG>(std::floor(box.X * dpi / 96.0)),
                    static_cast<LONG>(std::floor(box.Y * dpi / 96.0)),
                    static_cast<LONG>(std::ceil((box.X + box.Width) * dpi / 96.0)),
                    static_cast<LONG>(std::ceil((box.Y + box.Height) * dpi / 96.0))};
            return true;
        };
        for (const FrameworkElement &element : {left.as<FrameworkElement>(), right.as<FrameworkElement>()})
            if (bounds(element, next.holes[next.count])) ++next.count;
        RECT buttons{};
        if (bounds(caption, buttons)) {
            caption_left = buttons.left;
            caption_width = buttons.right - buttons.left;
        } else {
            caption_left = -1;
        }
    } catch (...) {
        return;
    }
    SetWindowPos(drag_bar, HWND_TOP, 0, 0, next.width, next.height, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    if (std::memcmp(&next, &region, sizeof(next)) == 0) return;
    region = next;
    HRGN shape = CreateRectRgn(0, 0, next.width, next.height);
    for (int i = 0; i < next.count; ++i) {
        HRGN hole = CreateRectRgnIndirect(&next.holes[i]);
        CombineRgn(shape, shape, hole, RGN_DIFF);
        DeleteObject(hole);
    }
    if (next.band > 0) {
        HRGN band = CreateRectRgn(0, 0, next.width, next.band);
        CombineRgn(shape, shape, band, RGN_OR);
        DeleteObject(band);
    }
    if (!SetWindowRgn(drag_bar, shape, TRUE)) DeleteObject(shape);
}

ViewerChrome::ViewerChrome(HWND hwnd, const ViewerChromeConfig &configuration)
    : parent(hwnd), config(configuration)
{
    active = GetForegroundWindow() == hwnd;
    root.ActualThemeChanged([this](const auto &, const auto &) { update_theme(); });
    root.Loaded([this](const auto &, const auto &) { update_theme(); });

    // Icon and title, centered across the whole title bar.
    title_panel.Orientation(Orientation::Horizontal);
    title_panel.Spacing(8);
    title_panel.HorizontalAlignment(HorizontalAlignment::Center);
    title_panel.VerticalAlignment(VerticalAlignment::Center);
    title_panel.IsHitTestVisible(false);
    title_icon.Width(title_icon_dip);
    title_icon.Height(title_icon_dip);
    title_icon.VerticalAlignment(VerticalAlignment::Center);
    title_icon.Visibility(Visibility::Collapsed);
    title_text.FontSize(12);
    title_text.VerticalAlignment(VerticalAlignment::Center);
    title_text.TextTrimming(TextTrimming::CharacterEllipsis);
    title_text.TextWrapping(TextWrapping::NoWrap);
    title_panel.Children().Append(title_icon);
    title_panel.Children().Append(title_text);
    root.Children().Append(title_panel);

    // Menus | empty (drag) | agent and fullscreen controls | caption buttons.
    for (const auto width : {GridLength{0, GridUnitType::Auto}, GridLength{1, GridUnitType::Star},
                             GridLength{0, GridUnitType::Auto}, GridLength{0, GridUnitType::Auto}}) {
        ColumnDefinition column;
        column.Width(width);
        bar.ColumnDefinitions().Append(column);
    }
    root.Children().Append(bar);

    left.Orientation(Orientation::Horizontal);
    left.VerticalAlignment(VerticalAlignment::Center);
    left.HorizontalAlignment(HorizontalAlignment::Left);
    left.Spacing(4);
    left.Margin({8, 0, 0, 0});
    // Fluent dropdown buttons; they stay in `left` so the drag bar leaves them clickable.
    const auto menu = [this](const DropDownButton &button, const MenuFlyout &flyout, const wchar_t *name,
                             UINT which) {
        subtle(button);
        button.Content(box_value(name));
        attach_menu(button, flyout, which);
        left.Children().Append(button);
    };
    if (config.power) menu(power, power_menu, L"Power", IDC_CHROME_POWER);
    menu(view, view_menu, L"View", IDC_CHROME_VIEW);
    AutomationProperties::SetHelpText(view, L"Ctrl+Shift+F6 focuses viewer controls");
    Grid::SetColumn(left, 0);
    bar.Children().Append(left);

    right.Orientation(Orientation::Horizontal);
    right.VerticalAlignment(VerticalAlignment::Center);
    right.HorizontalAlignment(HorizontalAlignment::Right);
    right.Spacing(6);
    right.Margin({0, 0, 6, 0});
    agent_panel.Orientation(Orientation::Horizontal);
    agent_panel.Spacing(6);
    agent_panel.VerticalAlignment(VerticalAlignment::Center);
    agent_panel.Visibility(Visibility::Collapsed);

    auto agent_label = StackPanel();
    agent_label.Orientation(Orientation::Horizontal);
    agent_label.Spacing(4);
    agent_label.Children().Append(glyph(L"", 16));
    agent_name.TextTrimming(TextTrimming::CharacterEllipsis);
    agent_name.MaxWidth(160);
    agent_label.Children().Append(agent_name);
    subtle(details);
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

    subtle(stop);
    stop.Content(glyph(L"", 16));
    AutomationProperties::SetName(stop, L"Stop agent");
    stop.Click([this](const auto &, const auto &) { post_agent(ASB_INPUT_USER_CANCEL); });
    agent_panel.Children().Append(stop);
    right.Children().Append(agent_panel);
    if (config.fullscreen) {
        subtle(fullscreen);
        fullscreen.Content(glyph(L"", 16)); // Fluent "FullScreen"
        AutomationProperties::SetName(fullscreen, L"Fullscreen");
        ToolTipService::SetToolTip(fullscreen, box_value(L"Fullscreen"));
        fullscreen.IsEnabled(false);
        fullscreen.Click([this](const auto &, const auto &) { post(IDC_CHROME_FULLSCREEN); });
        right.Children().Append(fullscreen);
    }
    Grid::SetColumn(right, 2);
    bar.Children().Append(right);

    // Drawn here, hit-tested and clicked through the drag bar.
    caption.Orientation(Orientation::Horizontal);
    caption.IsHitTestVisible(false);
    const std::pair<Grid, const wchar_t *> buttons[]{
        {minimize_button, L""}, {maximize_button, L""}, {close_button, L""}};
    for (const auto &[button, code] : buttons) {
        button.Width(caption_button_dip);
        auto icon = glyph(code, 10);
        icon.HorizontalAlignment(HorizontalAlignment::Center);
        icon.VerticalAlignment(VerticalAlignment::Center);
        button.Children().Append(icon);
        caption.Children().Append(button);
    }
    AutomationProperties::SetName(minimize_button, L"Minimize");
    AutomationProperties::SetName(close_button, L"Close");
    Grid::SetColumn(caption, 3);
    bar.Children().Append(caption);

    const auto relayout = [this](const auto &, const auto &) {
        fit_title();
        update_drag_bar();
    };
    root.SizeChanged([this](const auto &, const SizeChangedEventArgs &args) {
        agent_name.Visibility(args.NewSize().Width >= 580 ? Visibility::Visible : Visibility::Collapsed);
        fit_title();
        update_drag_bar();
    });
    left.SizeChanged(relayout);
    right.SizeChanged(relayout);
    caption.SizeChanged(relayout);
    sync_title();
    sync_icon();
    update_caption();
}

ViewerChrome *viewer_chrome_create(HWND parent, const ViewerChromeConfig *config)
{
    try {
        auto chrome = std::make_unique<ViewerChrome>(parent, *config);
        RECT bounds{};
        GetClientRect(parent, &bounds);
        bounds.bottom = viewer_chrome_height_px(chrome.get());
        check_hresult(asb_winui_island_attach(parent, bounds, chrome->root, &chrome->island));
        check_bool(chrome->attach_frame());
        GetClientRect(parent, &bounds);
        viewer_chrome_layout(chrome.get(), static_cast<UINT>(bounds.right));
        return chrome.release();
    } catch (...) { return nullptr; }
}

void viewer_chrome_destroy(ViewerChrome *chrome)
{
    delete chrome;
}

BOOL viewer_chrome_adjust_window_rect(const ViewerChrome *chrome, RECT *rect, DWORD style,
                                      DWORD exstyle, UINT dpi)
{
    if (!rect) return FALSE;
    const LONG top = rect->top;
    if (!AdjustWindowRectExForDpi(rect, style, FALSE, exstyle, dpi)) return FALSE;
    if (chrome && chrome->drag_bar && (style & WS_CAPTION) == WS_CAPTION) rect->top = top;
    return TRUE;
}

BOOL viewer_chrome_focus(ViewerChrome *chrome)
{
    return chrome && chrome->visible && asb_winui_island_focus(chrome->island);
}

BOOL viewer_chrome_has_focus(const ViewerChrome *chrome)
{
    // The fullscreen Viewer options menu counts while the title bar itself is hidden.
    return chrome && (chrome->options_window || (chrome->visible &&
        (chrome->flyout_window || *chrome->open_menus > 0 || asb_winui_island_has_focus(chrome->island))));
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
    try { chrome->update_caption(); } catch (...) {}
    chrome->update_drag_bar();
}

void viewer_chrome_dismiss_flyouts(ViewerChrome *chrome)
{
    if (!chrome) return;
    chrome->close_flyout(false);
    chrome->close_options_menu(false);
    try {
        chrome->power_menu.Hide();
        chrome->view_menu.Hide();
    } catch (...) {}
}

BOOL viewer_chrome_show_options_menu(ViewerChrome *chrome, const RECT *anchor)
{
    if (!chrome || !anchor) return FALSE;
    try { return chrome->show_options_menu(*anchor); }
    catch (...) { return FALSE; }
}

void viewer_chrome_set_visible(ViewerChrome *chrome, BOOL visible)
{
    if (!chrome || chrome->visible == !!visible) return;
    chrome->visible = !!visible;
    // Either way the open menus' anchors move: the title bar or the fullscreen strip goes away.
    viewer_chrome_dismiss_flyouts(chrome);
    RECT bounds{};
    GetClientRect(chrome->parent, &bounds);
    viewer_chrome_layout(chrome, bounds.right);
}

void viewer_chrome_set_fullscreen_available(ViewerChrome *chrome, BOOL available)
{
    if (chrome && chrome->config.fullscreen && chrome->fullscreen.IsEnabled() != !!available)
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
