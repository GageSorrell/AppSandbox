#define NOMINMAX
/**
 *
 *
 * @module AppSandbox/app_win/manager_shell
 *
 * @file      manager_shell.cpp
 * @author    Gage Sorrell <gage@sorrell.sh>
 * @copyright (c) 2026 Gage Sorrell
 * @license   MIT
 */

#include "manager_shell.h"
#include "winui_host.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string_view>
#include <string>
#include <vector>

#undef GetCurrentTime
#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.UI.Text.h>
#include <winrt/Microsoft.UI.Text.h>
#include <winrt/Microsoft.UI.Dispatching.h>
#include <winrt/Microsoft.UI.Xaml.h>
#include <winrt/Microsoft.UI.Xaml.Automation.h>
#include <winrt/Microsoft.UI.Xaml.Automation.Peers.h>
#include <winrt/Microsoft.UI.Xaml.Controls.h>
#include <winrt/Microsoft.UI.Xaml.Controls.Primitives.h>
#include <winrt/Microsoft.UI.Xaml.Media.h>

#pragma comment(lib, "windowsapp.lib")
#pragma comment(lib, "dwmapi.lib")
#include <dwmapi.h>

namespace {
using namespace winrt;
using namespace Windows::Data::Json;
using namespace Microsoft::UI::Xaml;
using namespace Microsoft::UI::Xaml::Automation;
using namespace Microsoft::UI::Xaml::Controls;

TextBlock text_block(const hstring &text, double size = 14)
{
    TextBlock block;
    block.Text(text);
    block.FontSize(size);
    block.TextWrapping(TextWrapping::Wrap);
    return block;
}

TextBlock heading(const hstring &text, double size = 28)
{
    auto block = text_block(text, size);
    block.FontWeight(Microsoft::UI::Text::FontWeights::SemiBold());
    AutomationProperties::SetHeadingLevel(block,
        size == 28 ? Peers::AutomationHeadingLevel::Level1 : Peers::AutomationHeadingLevel::Level2);
    return block;
}

template <typename Callback>
Button button(const hstring &label, Callback callback)
{
    Button control;
    control.Content(box_value(label));
    control.Click([callback](const auto &, const RoutedEventArgs &) { callback(); });
    return control;
}

void add_choice(const ComboBox &control, const hstring &label, const hstring &value)
{
    ComboBoxItem item;
    item.Content(box_value(label));
    item.Tag(box_value(value));
    control.Items().Append(item);
}

hstring choice(const ComboBox &control)
{
    auto item = control.SelectedItem().try_as<ComboBoxItem>();
    return item ? unbox_value<hstring>(item.Tag()) : hstring{};
}

void select_choice(const ComboBox &control, const hstring &value)
{
    for (uint32_t index = 0; index < control.Items().Size(); ++index) {
        auto item = control.Items().GetAt(index).as<ComboBoxItem>();
        if (unbox_value<hstring>(item.Tag()) == value) {
            control.SelectedIndex(index);
            return;
        }
    }
}

ComboBox combo(const hstring &label)
{
    ComboBox control;
    control.Header(box_value(label));
    AutomationProperties::SetName(control, label);
    control.HorizontalAlignment(HorizontalAlignment::Stretch);
    return control;
}

void put(const JsonObject &object, const hstring &key, const hstring &value)
{
    object.SetNamedValue(key, JsonValue::CreateStringValue(value));
}

void put(const JsonObject &object, const hstring &key, const wchar_t *value)
{
    put(object, key, hstring(value));
}

void put(const JsonObject &object, const hstring &key, int value)
{
    object.SetNamedValue(key, JsonValue::CreateNumberValue(value));
}

void put(const JsonObject &object, const hstring &key, bool value)
{
    object.SetNamedValue(key, JsonValue::CreateBooleanValue(value));
}

int number(const JsonObject &object, const hstring &key, int fallback = 0)
{
    return static_cast<int>(object.GetNamedNumber(key, fallback));
}

bool flag(const JsonObject &object, const hstring &key)
{
    return object.GetNamedBoolean(key, false);
}

hstring field(const JsonObject &object, const hstring &key)
{
    return object.GetNamedString(key, L"");
}

int whole_number(const NumberBox &control)
{
    double value = control.Value();
    return std::isfinite(value) && value >= 0 && value <= INT_MAX && std::floor(value) == value
        ? static_cast<int>(value) : -1;
}

hstring status(const JsonObject &vm)
{
    if (flag(vm, L"starting")) return L"Starting";
    if (flag(vm, L"buildingVhdx")) {
        if (flag(vm, L"vhdxStaging")) return L"Staging files";
        return L"Building disk (" + to_hstring(number(vm, L"vhdxProgress")) + L"%)";
    }
    if (!flag(vm, L"running")) return L"Stopped";
    if (flag(vm, L"shuttingDown")) return L"Shutting down";
    if (flag(vm, L"isTemplate")) return L"Building template";
    if (!flag(vm, L"installComplete")) return L"Installing " + field(vm, L"osName");
    return L"Running";
}

bool busy(const JsonObject &vm)
{
    return flag(vm, L"starting") || flag(vm, L"buildingVhdx");
}

struct VmRow {
    JsonObject data{nullptr};
    ListViewItem item;
    TextBlock name;
    TextBlock details;
    hstring summary;

    VmRow()
    {
        StackPanel labels;
        labels.Spacing(3);
        name = heading(L"", 16);
        details = text_block(L"");
        labels.Children().Append(name);
        labels.Children().Append(details);
        item.Content(labels);
        item.HorizontalContentAlignment(HorizontalAlignment::Stretch);
    }

    void update(const JsonObject &vm)
    {
        data = vm;
        auto title = field(vm, L"name");
        auto line = field(vm, L"osName") + L"  ·  " + status(vm);
        if (flag(vm, L"running") && !flag(vm, L"isTemplate"))
            line = line + (flag(vm, L"agentOnline") ? L"  ·  Agent online" : L"  ·  Agent offline");
        if (name.Text() != title) name.Text(title);
        if (summary != line) {
            summary = line;
            details.Text(line);
        }
        auto accessible = title + L", " + line;
        if (AutomationProperties::GetName(item) != accessible)
            AutomationProperties::SetName(item, accessible);
    }
};

struct DiskChoice {
    int snapshot;
    int branch;
    hstring label;
    hstring name;
};

struct CreateForm {
    TextBox image{nullptr}, directory{nullptr};
    TextBlock disk_space{nullptr};
    std::optional<int> free_gb;
};
}

struct AsbManagerShell {
    HWND window;
    AsbManagerCommand dispatch;
    AsbWinUIIsland *island{};
    Grid root;
    NavigationView navigation;
    NavigationViewItem sandboxes, activity;
    Grid page, sandbox_page, activity_page;
    ScrollViewer settings_page{nullptr}, editor_page{nullptr};
    StackPanel editor{nullptr};
    Button editor_back{nullptr};
    ListView vm_list, log_list;
    TextBlock empty, vm_details, host_summary;
    InfoBar notice, prerequisite;
    ProgressBar prerequisite_progress;
    Button reopen_setup{nullptr};
    uint64_t alert_count{};
    ComboBox logo, template_list;
    CommandBar actions;
    AppBarButton start, connect, ssh, shutdown, stop, edit, snapshots, remove;
    std::map<hstring, VmRow> vms;
    JsonObject host;
    JsonObject snapshot_tree{nullptr};
    JsonArray adapters, templates, presets;
    hstring last_iso;
    CreateForm create_fields;
    Microsoft::UI::Dispatching::DispatcherQueueTimer disk_check{nullptr};
    int disk_request{};
    std::shared_ptr<int> alive = std::make_shared<int>(0);
    ContentDialog active_dialog{nullptr};
    bool refreshing{};
    bool setting_logo{};
    int saved_logo;
    int default_adapter{};
    Button new_sandbox{nullptr};

    AsbManagerShell(HWND window, AsbManagerCommand dispatch, int logo);
    ~AsbManagerShell()
    {
        alive.reset();
        if (disk_check) disk_check.Stop();
        if (active_dialog) {
            try { active_dialog.Hide(); } catch (...) {}
        }
        asb_winui_island_close(island);
    }
    void send(const wchar_t *action, const JsonObject &args = JsonObject());
    JsonObject vm_args(const JsonObject &vm);
    void event(const JsonObject &event);
    void update_vms(const JsonArray &list);
    JsonObject lookup(const hstring &id);
    JsonObject selected();
    void update_actions();
    void append_log(const hstring &message);
    void alert(const hstring &message);
    void prereq_button(const hstring &message, const wchar_t *label, const wchar_t *action);
    void configure_caption();
    void show_sandboxes(bool restore_focus);
    void open_editor(const hstring &title);
    void create();
    void edit_vm(const JsonObject &vm);
    void snapshot_vm(const JsonObject &vm);
    void power(const wchar_t *action);
    void delete_vm(const JsonObject &vm, bool stop_build);
    fire_and_forget confirm(hstring title, hstring message, hstring action,
                            std::function<void(bool)> accepted, hstring remember = {});
    void confirm_tray();
    ScrollViewer scroll(const UIElement &content);
    void fill_templates();
    void edit_field(const JsonObject &vm, const wchar_t *key, const hstring &value,
                    const hstring &gpu_id = {});
};

ScrollViewer AsbManagerShell::scroll(const UIElement &content)
{
    ScrollViewer view;
    view.Content(content);
    view.HorizontalScrollMode(ScrollMode::Disabled);
    return view;
}

AsbManagerShell::AsbManagerShell(HWND hwnd, AsbManagerCommand command, int logo_value)
    : window(hwnd), dispatch(command), saved_logo(logo_value)
{
    auto nav_item = [](const NavigationViewItem &item, const wchar_t *name, Symbol symbol) {
        item.Content(box_value(name));
        item.Icon(SymbolIcon(symbol));
        AutomationProperties::SetName(item, name);
    };
    nav_item(sandboxes, L"Sandboxes", Symbol::Library);
    nav_item(activity, L"Activity", Symbol::List);
    navigation.MenuItems().Append(sandboxes);
    navigation.MenuItems().Append(activity);
    navigation.IsBackButtonVisible(NavigationViewBackButtonVisible::Collapsed);
    navigation.ExpandedModeThresholdWidth(1000);
    navigation.CompactModeThresholdWidth(640);
    navigation.OpenPaneLength(208);
    navigation.Content(page);

    notice.IsClosable(true);
    notice.HorizontalAlignment(HorizontalAlignment::Stretch);
    RowDefinition banner_row, content_row;
    banner_row.Height({0, GridUnitType::Auto});
    content_row.Height({1, GridUnitType::Star});
    root.RowDefinitions().Append(banner_row);
    root.RowDefinitions().Append(content_row);
    Grid::SetRow(navigation, 1);
    StackPanel notices;
    notices.Children().Append(notice);
    notices.Children().Append(prerequisite);
    prerequisite_progress.Visibility(Visibility::Collapsed);
    AutomationProperties::SetName(prerequisite_progress, L"Virtual Machine Platform setup progress");
    notices.Children().Append(prerequisite_progress);
    root.Children().Append(notices);
    root.Children().Append(navigation);
    root.ActualThemeChanged([this](const auto &, const auto &) { configure_caption(); });

    auto toolbar_item = [this](const AppBarButton &item, const wchar_t *label, Symbol icon,
                               bool primary, auto handler) {
        item.Label(label);
        item.Icon(SymbolIcon(icon));
        item.Click([handler](const auto &, const RoutedEventArgs &) { handler(); });
        if (primary) actions.PrimaryCommands().Append(item);
        else actions.SecondaryCommands().Append(item);
    };
    toolbar_item(start, L"Start", Symbol::Play, true, [this] { power(L"startVm"); });
    toolbar_item(connect, L"Connect", Symbol::View, true, [this] { power(L"connectIddVm"); });
    toolbar_item(shutdown, L"Shutdown", Symbol::DisconnectDrive, true, [this] { power(L"shutdownVm"); });
    toolbar_item(ssh, L"SSH", Symbol::Keyboard, true, [this] { power(L"sshConnect"); });
    toolbar_item(stop, L"Force Stop", Symbol::Stop, false, [this] { power(L"stopVm"); });
    toolbar_item(edit, L"Edit sandbox", Symbol::Edit, false, [this] {
        if (auto vm = selected()) edit_vm(vm);
    });
    toolbar_item(snapshots, L"Snapshots", Symbol::Copy, false, [this] {
        if (auto vm = selected()) snapshot_vm(vm);
    });
    toolbar_item(remove, L"Delete sandbox", Symbol::Delete, false, [this] {
        if (auto vm = selected()) delete_vm(vm, false);
    });
    AutomationProperties::SetName(actions, L"Selected sandbox actions");

    StackPanel header;
    header.Spacing(12);
    header.Children().Append(heading(L"Sandboxes"));
    StackPanel toolbar;
    toolbar.Orientation(Orientation::Horizontal);
    toolbar.Spacing(8);
    new_sandbox = button(L"New sandbox", [this] { create(); });
    new_sandbox.IsEnabled(false);
    toolbar.Children().Append(new_sandbox);
    reopen_setup = button(L"Windows setup", [this] { prerequisite.IsOpen(true); });
    reopen_setup.Visibility(Visibility::Collapsed);
    toolbar.Children().Append(reopen_setup);
    header.Children().Append(toolbar);
    host_summary.TextWrapping(TextWrapping::Wrap);
    header.Children().Append(host_summary);
    vm_details.TextWrapping(TextWrapping::Wrap);
    AutomationProperties::SetName(vm_list, L"Sandboxes");
    vm_list.SelectionMode(ListViewSelectionMode::Single);
    vm_list.SelectionChanged([this](const auto &, const auto &) {
        if (!refreshing) update_actions();
    });
    empty = text_block(L"No sandboxes yet.");
    empty.Margin({0, 16, 0, 0});
    vm_list.Margin({0, 10, 0, 8});

    RowDefinition title_row, list_row, actions_row;
    title_row.Height({0, GridUnitType::Auto});
    list_row.Height({1, GridUnitType::Star});
    actions_row.Height({0, GridUnitType::Auto});
    sandbox_page.RowDefinitions().Append(title_row);
    sandbox_page.RowDefinitions().Append(list_row);
    sandbox_page.RowDefinitions().Append(actions_row);
    sandbox_page.Margin({24, 20, 24, 12});
    sandbox_page.Children().Append(header);
    Grid::SetRow(vm_list, 1);
    Grid::SetRow(empty, 1);
    sandbox_page.Children().Append(vm_list);
    sandbox_page.Children().Append(empty);
    StackPanel details;
    details.Children().Append(vm_details);
    details.Children().Append(actions);
    Grid::SetRow(details, 2);
    sandbox_page.Children().Append(details);
    update_actions();

    AutomationProperties::SetName(log_list, L"Activity log");
    // ListView makes entries individually available to the keyboard and Narrator.
    log_list.SelectionMode(ListViewSelectionMode::Single);
    logo = combo(L"App logo");
    logo.MaxWidth(360);
    logo.HorizontalAlignment(HorizontalAlignment::Left);
    add_choice(logo, L"Default", L"0");
    add_choice(logo, L"Fluent", L"1");
    add_choice(logo, L"Monochrome", L"2");
    logo.SelectedIndex(saved_logo);
    logo.SelectionChanged([this](const auto &, const auto &) {
        if (setting_logo || logo.SelectedIndex() < 0 || logo.SelectedIndex() == saved_logo) return;
        JsonObject args;
        put(args, L"logo", logo.SelectedIndex());
        send(L"setLogo", args);
        // The adapter reports the persisted value, including on failure.
        setting_logo = true;
        logo.SelectedIndex(saved_logo);
        setting_logo = false;
    });

    StackPanel settings;
    settings.Margin({24, 20, 24, 24});
    settings.Spacing(16);
    settings.Children().Append(heading(L"Settings"));
    settings.Children().Append(heading(L"Appearance", 20));
    settings.Children().Append(logo);
    settings_page = scroll(settings);

    activity_page.Margin({24, 20, 24, 12});
    RowDefinition title, entries;
    title.Height({0, GridUnitType::Auto});
    entries.Height({1, GridUnitType::Star});
    activity_page.RowDefinitions().Append(title);
    activity_page.RowDefinitions().Append(entries);
    StackPanel title_panel;
    title_panel.Orientation(Orientation::Horizontal);
    title_panel.Spacing(16);
    title_panel.Children().Append(heading(L"Activity"));
    title_panel.Children().Append(button(L"Copy log", [this] {
        std::wstring content;
        for (auto const &item : log_list.Items()) {
            auto entry = item.as<TextBlock>();
            content += entry.Text().c_str();
            content += L"\r\n";
        }
        if (!OpenClipboard(window)) return;
        size_t bytes = (content.size() + 1) * sizeof(wchar_t);
        HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, bytes);
        bool copied = false;
        if (memory) {
            if (auto target = GlobalLock(memory)) {
                memcpy(target, content.c_str(), bytes);
                GlobalUnlock(memory);
                EmptyClipboard();
                copied = SetClipboardData(CF_UNICODETEXT, memory) != nullptr;
            }
            if (!copied) GlobalFree(memory);
        }
        CloseClipboard();
    }));
    activity_page.Children().Append(title_panel);
    Grid::SetRow(log_list, 1);
    log_list.Margin({0, 12, 0, 0});
    activity_page.Children().Append(log_list);
    page.Children().Append(sandbox_page);
    page.Children().Append(activity_page);
    page.Children().Append(settings_page);
    activity_page.Visibility(Visibility::Collapsed);
    settings_page.Visibility(Visibility::Collapsed);
    navigation.SelectionChanged([this](const auto &, const NavigationViewSelectionChangedEventArgs &args) {
        show_sandboxes(false);
        bool show_activity = args.SelectedItem() == activity;
        bool show_settings = args.IsSettingsSelected();
        sandbox_page.Visibility(show_activity || show_settings ? Visibility::Collapsed : Visibility::Visible);
        activity_page.Visibility(show_activity ? Visibility::Visible : Visibility::Collapsed);
        settings_page.Visibility(show_settings ? Visibility::Visible : Visibility::Collapsed);
    });
    navigation.SelectedItem(sandboxes);
    disk_check = Microsoft::UI::Dispatching::DispatcherQueue::GetForCurrentThread().CreateTimer();
    disk_check.Interval(std::chrono::milliseconds(300));
    disk_check.IsRepeating(false);
    disk_check.Tick([this](const auto &, const auto &) {
        if (!create_fields.directory) return;
        JsonObject args;
        put(args, L"path", create_fields.directory.Text());
        put(args, L"requestId", disk_request);
        send(L"getDiskSpace", args);
    });
}

void AsbManagerShell::configure_caption()
{
    BOOL dark = root.ActualTheme() == ElementTheme::Dark;
    const DWM_SYSTEMBACKDROP_TYPE backdrop = DWMSBT_MAINWINDOW;
    DwmSetWindowAttribute(window, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
    if (SUCCEEDED(DwmSetWindowAttribute(window, DWMWA_SYSTEMBACKDROP_TYPE, &backdrop, sizeof(backdrop)))) {
        const MARGINS frame{-1, -1, -1, -1};
        DwmExtendFrameIntoClientArea(window, &frame);
    }
}

void AsbManagerShell::send(const wchar_t *action, const JsonObject &args)
{
    put(args, L"action", action);
    dispatch(args.Stringify().c_str());
}

JsonObject AsbManagerShell::vm_args(const JsonObject &vm)
{
    JsonObject args;
    put(args, flag(vm, L"isTemplate") ? L"templateId" : L"vmId", field(vm, L"id"));
    return args;
}

JsonObject AsbManagerShell::lookup(const hstring &id)
{
    auto found = vms.find(id);
    return found == vms.end() ? JsonObject{nullptr} : found->second.data;
}

JsonObject AsbManagerShell::selected()
{
    auto item = vm_list.SelectedItem().try_as<ListViewItem>();
    return item ? lookup(unbox_value<hstring>(item.Tag())) : nullptr;
}

void AsbManagerShell::update_vms(const JsonArray &list)
{
    refreshing = true;
    auto prior = selected();
    auto id = prior ? field(prior, L"id") : hstring{};
    std::vector<hstring> ids;
    for (const auto &entry : list) {
        auto vm = entry.GetObject();
        auto key = field(vm, L"id");
        auto [found, added] = vms.try_emplace(key);
        found->second.update(vm);
        if (added) found->second.item.Tag(box_value(key));
        ids.push_back(key);
    }
    // Keep existing containers in place during status refreshes so focus stays put.
    for (uint32_t i = vm_list.Items().Size(); i > 0; --i) {
        auto item = vm_list.Items().GetAt(i - 1).as<ListViewItem>();
        auto key = unbox_value<hstring>(item.Tag());
        if (std::find(ids.begin(), ids.end(), key) == ids.end()) {
            vm_list.Items().RemoveAt(i - 1);
            vms.erase(key);
        }
    }
    for (uint32_t i = 0; i < ids.size(); ++i) {
        const auto &item = vms.at(ids[i]).item;
        uint32_t at;
        if (vm_list.Items().IndexOf(item, at)) {
            if (at == i) continue;
            vm_list.Items().RemoveAt(at);
        }
        vm_list.Items().InsertAt(i, item);
    }
    if (auto found = vms.find(id); found != vms.end() && vm_list.SelectedItem() != found->second.item)
        vm_list.SelectedItem(found->second.item);
    empty.Visibility(ids.empty() ? Visibility::Visible : Visibility::Collapsed);
    refreshing = false;
    update_actions();
}

void AsbManagerShell::update_actions()
{
    auto vm = selected();
    auto visibility = vm ? Visibility::Visible : Visibility::Collapsed;
    actions.Visibility(visibility);
    vm_details.Visibility(visibility);
    if (!vm) return;
    bool running = flag(vm, L"running"), available = !busy(vm);
    start.IsEnabled(!running && available);
    connect.IsEnabled(running && available);
    shutdown.IsEnabled(running && available);
    stop.IsEnabled(running && available);
    ssh.Visibility(flag(vm, L"sshEnabled") ? Visibility::Visible : Visibility::Collapsed);
    int ssh_state = number(vm, L"sshState");
    ssh.IsEnabled(running && available && (ssh_state == 2 || ssh_state == 4));
    edit.IsEnabled((available && !running) || vm.HasKey(L"showDesktopInfo"));
    remove.IsEnabled(available);
    snapshots.IsEnabled(!flag(vm, L"isTemplate"));
    static constexpr std::array network_names{L"None", L"NAT", L"External", L"Internal"};
    auto hardware = to_hstring(number(vm, L"cpuCores")) + L" vCPUs  ·  " +
        to_hstring(number(vm, L"ramMb")) + L" MB RAM  ·  " +
        to_hstring(number(vm, L"hddGb")) + L" GB disk  ·  " +
        network_names[std::clamp(number(vm, L"networkMode"), 0, 3)];
    if (hardware != vm_details.Text()) vm_details.Text(hardware);
}

void AsbManagerShell::append_log(const hstring &message)
{
    if (log_list.Items().Size() == 2000) log_list.Items().RemoveAt(0);
    SYSTEMTIME now;
    GetLocalTime(&now);
    wchar_t time[16];
    swprintf_s(time, L"%02u:%02u:%02u  ", now.wHour, now.wMinute, now.wSecond);
    auto entry = text_block(hstring(time) + message);
    log_list.Items().Append(entry);
    if (page.Children().Size() && navigation.SelectedItem() == activity && log_list.SelectedIndex() < 0)
        log_list.ScrollIntoView(entry);
}

void AsbManagerShell::alert(const hstring &message)
{
    ++alert_count;
    notice.Title(L"AppSandbox");
    notice.Message(message);
    notice.Severity(InfoBarSeverity::Error);
    notice.IsClosable(true);
    notice.ActionButton(nullptr);
    notice.IsOpen(true);
    AutomationProperties::SetLiveSetting(notice, Peers::AutomationLiveSetting::Assertive);
}

void AsbManagerShell::prereq_button(const hstring &message, const wchar_t *label, const wchar_t *action)
{
    reopen_setup.Visibility(Visibility::Visible);
    prerequisite_progress.Visibility(Visibility::Collapsed);
    prerequisite.Title(L"Virtual Machine Platform");
    prerequisite.Message(message);
    prerequisite.Severity(InfoBarSeverity::Warning);
    prerequisite.IsClosable(true);
    prerequisite.ActionButton(button(label, [this, action] {
        if (std::wstring_view(action) == L"enableFeatureReboot") {
            confirm(L"Restart Windows", L"Restart Windows now to finish enabling Virtual Machine Platform?",
                L"Restart now", [this, action](bool) { send(action); });
            return;
        }
        prerequisite.IsOpen(true);
        prerequisite.IsClosable(false);
        prerequisite_progress.Value(0);
        prerequisite_progress.Visibility(Visibility::Visible);
        prerequisite.Message(L"Enabling Virtual Machine Platform…");
        prerequisite.ActionButton(nullptr);
        send(action);
    }));
    prerequisite.IsOpen(true);
}

void AsbManagerShell::event(const JsonObject &data)
{
    auto type = field(data, L"type");
    if (type == L"fullState" || type == L"vmListChanged") {
        if (type == L"fullState") {
            last_iso = field(data, L"lastIsoPath");
            adapters = data.GetNamedArray(L"adapters");
            default_adapter = number(data, L"defaultAdapter");
            templates = data.GetNamedArray(L"templates");
            new_sandbox.IsEnabled(true);
        }
        host = data.GetNamedObject(L"hostInfo");
        int free_gb = number(host, L"freeGb", -1);
        auto summary = to_hstring(number(host, L"vmCores")) + L" / " +
            to_hstring(number(host, L"hostCores")) + L" host cores in use  ·  " +
            to_hstring(number(host, L"vmRamMb")) + L" / " +
            to_hstring(number(host, L"hostRamMb")) + L" MB RAM assigned";
        if (free_gb >= 0) summary = summary + L"  ·  " + to_hstring(free_gb) + L" GB free";
        if (host_summary.Text() != summary) host_summary.Text(summary);
        update_vms(data.GetNamedArray(L"vms"));
    } else if (type == L"createFinished") {
        if (create_fields.image) show_sandboxes(true);
    } else if (type == L"log") {
        append_log(field(data, L"message"));
    } else if (type == L"alert") {
        auto message = field(data, L"message");
        alert(message);
        append_log(message);
    } else if (type == L"adapters") {
        adapters = data.GetNamedArray(L"adapters");
        default_adapter = number(data, L"defaultIndex");
    } else if (type == L"templates") {
        auto next = data.GetNamedArray(L"templates");
        if (next.Stringify() != templates.Stringify()) {
            templates = next;
            fill_templates();
        }
    } else if (type == L"snapshots") {
        snapshot_tree = data;
    } else if (type == L"displayCapabilities") {
        presets = data.GetNamedArray(L"presets");
    } else if (type == L"browseResult") {
        last_iso = field(data, L"path");
        if (create_fields.image) create_fields.image.Text(last_iso);
    } else if (type == L"diskDirectoryBrowseResult") {
        if (create_fields.directory) create_fields.directory.Text(field(data, L"path"));
    } else if (type == L"diskSpace") {
        if (!create_fields.directory || !create_fields.disk_space) return;
        if (number(data, L"requestId", -1) != disk_request ||
            field(data, L"path") != create_fields.directory.Text()) return;
        int free = number(data, L"freeGb", -1);
        create_fields.free_gb = free;
        create_fields.disk_space.Text(free < 0 ? L"Disk folder is unavailable." :
            to_hstring(free) + L" GB available");
    } else if (type == L"prereqRequired") {
        empty.Text(L"Enable Virtual Machine Platform to load your sandboxes.");
        prereq_button(L"Windows needs Virtual Machine Platform to run sandboxes.", L"Enable", L"enableFeature");
    } else if (type == L"prereqReboot" || (type == L"prereqResult" && flag(data, L"reboot"))) {
        prereq_button(L"Restart Windows to finish enabling Virtual Machine Platform.", L"Restart Windows", L"enableFeatureReboot");
    } else if (type == L"prereqProgress") {
        int percent = std::clamp(number(data, L"pct"), 0, 100);
        prerequisite_progress.Value(percent);
        prerequisite.Message(L"Enabling Virtual Machine Platform (" + to_hstring(percent) + L"%)");
    } else if (type == L"prereqResult") {
        if (flag(data, L"ok")) {
            prerequisite.IsOpen(false);
            prerequisite_progress.Visibility(Visibility::Collapsed);
            reopen_setup.Visibility(Visibility::Collapsed);
            empty.Text(L"No sandboxes yet.");
        } else {
            prereq_button(L"Windows could not enable Virtual Machine Platform.", L"Retry", L"enableFeature");
        }
    }
}

namespace {
TextBox text_input(const StackPanel &panel, const wchar_t *label,
                   const hstring &value = {}, int limit = 0)
{
    TextBox input;
    input.Header(box_value(label));
    AutomationProperties::SetName(input, label);
    input.MaxLength(limit);
    input.Text(value);
    panel.Children().Append(input);
    return input;
}

NumberBox number_input(const StackPanel &panel, const wchar_t *label, int value)
{
    NumberBox input;
    input.Header(box_value(label));
    AutomationProperties::SetName(input, label);
    input.Value(value);
    input.SpinButtonPlacementMode(NumberBoxSpinButtonPlacementMode::Compact);
    input.ValidationMode(NumberBoxValidationMode::Disabled);
    panel.Children().Append(input);
    return input;
}

CheckBox check_input(const StackPanel &panel, const wchar_t *label, bool value = false)
{
    CheckBox input;
    input.Content(box_value(label));
    input.IsChecked(value);
    panel.Children().Append(input);
    return input;
}

bool checked(const CheckBox &input)
{
    auto value = input.IsChecked();
    return value && value.Value();
}

ComboBox gpu_input(const StackPanel &panel, const JsonObject &host, int mode, const hstring &id)
{
    auto gpu = combo(L"GPU");
    add_choice(gpu, L"None", L"none");
    add_choice(gpu, L"Default GPU", L"");
    for (auto const &entry : host.GetNamedArray(L"gpus", JsonArray())) {
        auto device = entry.GetObject();
        auto label = field(device, L"name");
        auto location = field(device, L"location");
        if (!location.empty()) label = label + L" (" + location + L")";
        add_choice(gpu, label, field(device, L"id"));
    }
    select_choice(gpu, mode == 0 ? hstring(L"none") : id);
    if (gpu.SelectedIndex() < 0) {
        add_choice(gpu, L"Previously selected GPU", id);
        gpu.SelectedIndex(gpu.Items().Size() - 1);
    }
    panel.Children().Append(gpu);
    return gpu;
}

ComboBox network_input(const StackPanel &panel, int mode)
{
    auto network = combo(L"Networking");
    add_choice(network, L"None", L"0");
    add_choice(network, L"NAT", L"1");
    add_choice(network, L"External (bridged)", L"2");
    add_choice(network, L"Internal (host only)", L"3");
    network.SelectedIndex(std::clamp(mode, 0, 3));
    panel.Children().Append(network);
    return network;
}

struct ResolutionInputs {
    NumberBox width, height;
};

ResolutionInputs resolution_input(const StackPanel &panel, const JsonArray &presets,
                                  const wchar_t *label, int width, int height)
{
    auto list = combo(label);
    add_choice(list, L"Custom", L"");
    for (auto const &entry : presets) {
        auto preset = entry.GetObject();
        auto dimensions = to_hstring(number(preset, L"width")) + L" × " +
            to_hstring(number(preset, L"height"));
        add_choice(list, dimensions, dimensions);
    }
    panel.Children().Append(list);
    ResolutionInputs result{
        number_input(panel, L"Width (pixels)", width),
        number_input(panel, L"Height (pixels)", height)
    };
    auto dimensions = to_hstring(width) + L" × " + to_hstring(height);
    select_choice(list, dimensions);
    if (list.SelectedIndex() < 0) list.SelectedIndex(0);
    list.SelectionChanged([presets, result](const auto &sender, const auto &) {
        auto index = sender.template as<ComboBox>().SelectedIndex();
        if (index <= 0) return;
        auto mode = presets.GetAt(index - 1).GetObject();
        result.width.Value(number(mode, L"width"));
        result.height.Value(number(mode, L"height"));
    });
    AutomationProperties::SetName(result.width, hstring(label) + L" width (pixels)");
    AutomationProperties::SetName(result.height, hstring(label) + L" height (pixels)");
    return result;
}

JsonObject read_resolution(const ResolutionInputs &windowed, const ResolutionInputs &fullscreen,
                           bool override_fullscreen, const JsonObject &original)
{
    int ww = whole_number(windowed.width), wh = whole_number(windowed.height);
    int fw = whole_number(fullscreen.width), fh = whole_number(fullscreen.height);
    if (ww < 640 || ww > 7680 || wh < 480 || wh > 4320) return nullptr;
    if (fw < 640 || fw > 7680 || fh < 480 || fh > 4320) {
        if (override_fullscreen) return nullptr;
        fw = number(original, L"fullscreenWidth");
        fh = number(original, L"fullscreenHeight");
    }
    JsonObject result;
    put(result, L"windowedWidth", ww);
    put(result, L"windowedHeight", wh);
    put(result, L"fullscreenOverride", override_fullscreen);
    put(result, L"fullscreenWidth", fw);
    put(result, L"fullscreenHeight", fh);
    return result;
}
}

void AsbManagerShell::show_sandboxes(bool restore_focus)
{
    if (editor_page) {
        uint32_t index;
        if (page.Children().IndexOf(editor_page, index)) page.Children().RemoveAt(index);
    }
    editor = nullptr;
    editor_page = nullptr;
    editor_back = nullptr;
    if (disk_check) disk_check.Stop();
    create_fields = {};
    template_list = nullptr;
    sandbox_page.Visibility(Visibility::Visible);
    if (restore_focus) {
        if (auto item = vm_list.SelectedItem().try_as<ListViewItem>())
            item.Focus(FocusState::Programmatic);
        else new_sandbox.Focus(FocusState::Programmatic);
    }
}

void AsbManagerShell::open_editor(const hstring &title)
{
    show_sandboxes(false);
    editor = StackPanel();
    editor.Margin({24, 20, 24, 28});
    editor.Spacing(12);
    editor.MaxWidth(620);
    editor.HorizontalAlignment(HorizontalAlignment::Left);
    editor_back = button(L"Back to sandboxes", [this] { show_sandboxes(true); });
    editor.Children().Append(editor_back);
    editor.Children().Append(heading(title));
    editor_page = scroll(editor);
    sandbox_page.Visibility(Visibility::Collapsed);
    page.Children().Append(editor_page);
    editor_back.Focus(FocusState::Programmatic);
}

void AsbManagerShell::fill_templates()
{
    if (!template_list) return;
    auto prior = choice(template_list);
    template_list.Items().Clear();
    add_choice(template_list, L"Installation ISO", L"");
    for (const auto &entry : templates) {
        auto item = entry.GetObject();
        add_choice(template_list, field(item, L"name") + L" · " + field(item, L"osName"),
            field(item, L"id"));
    }
    select_choice(template_list, prior);
    if (template_list.SelectedIndex() < 0) template_list.SelectedIndex(0);
}

void AsbManagerShell::create()
{
    open_editor(L"New sandbox");
    auto name = text_input(editor, L"Sandbox name", {}, 127);
    template_list = combo(L"Installation source");
    fill_templates();
    editor.Children().Append(template_list);

    auto os = combo(L"Guest operating system");
    add_choice(os, L"Windows 11", L"windows11");
    add_choice(os, L"Ubuntu 26.04 LTS", L"ubuntu2604lts");
    os.SelectedIndex(0);
    editor.Children().Append(os);

    auto image = text_input(editor, L"Installation ISO path", last_iso, MAX_PATH - 1);
    auto browse = button(L"Browse for ISO", [this] { send(L"browseImage"); });
    editor.Children().Append(browse);

    auto directory = text_input(editor, L"Disk folder", field(host, L"defaultDiskDirectory"), MAX_PATH);
    auto disk_space = text_block(L"");
    editor.Children().Append(button(L"Browse for disk folder", [this, directory] {
        JsonObject args;
        put(args, L"path", directory.Text());
        send(L"browseDiskDirectory", args);
    }));
    editor.Children().Append(disk_space);
    AutomationProperties::SetLiveSetting(disk_space, Peers::AutomationLiveSetting::Polite);
    create_fields = {image, directory, disk_space, {}};
    auto check_space = [this] {
        disk_check.Stop();
        ++disk_request;
        create_fields.free_gb.reset();
        create_fields.disk_space.Text(L"Checking available disk space…");
        disk_check.Start();
    };
    directory.TextChanged([check_space](const auto &, const auto &) { check_space(); });
    check_space();
    auto disk = number_input(editor, L"Virtual disk (GB)", 64);
    auto ram = number_input(editor, L"RAM (MB)", std::clamp(number(host, L"hostRamMb") / 4 * 2, 4096, 12288));
    auto cpu = number_input(editor, L"CPU cores", std::clamp(number(host, L"hostCores") / 2, 1, 8));
    auto gpu = gpu_input(editor, host, 1, {});
    auto network = network_input(editor, 1);
    auto adapter = combo(L"External network adapter");
    for (const auto &entry : adapters) add_choice(adapter, entry.GetString(), entry.GetString());
    if (adapter.Items().Size()) adapter.SelectedIndex(default_adapter);
    adapter.IsEnabled(false);
    editor.Children().Append(adapter);
    network.SelectionChanged([adapter](const auto &sender, const auto &) {
        adapter.IsEnabled(sender.template as<ComboBox>().SelectedIndex() == 2);
    });
    auto user = text_input(editor, L"Administrator username", L"user", 32);
    PasswordBox password, repeat;
    password.Header(box_value(L"Administrator password"));
    repeat.Header(box_value(L"Confirm password"));
    password.MaxLength(255);
    repeat.MaxLength(255);
    editor.Children().Append(password);
    editor.Children().Append(repeat);
    auto test_mode = check_input(editor, L"Test mode (allows test-signed guest drivers)");
    auto ssh_enabled = check_input(editor, L"Enable SSH server");
    auto ssh_key = check_input(editor, L"Deploy the AppSandbox SSH key");
    ssh_key.IsEnabled(false);
    ssh_enabled.Checked([ssh_key](const auto &, const auto &) { ssh_key.IsEnabled(true); });
    ssh_enabled.Unchecked([ssh_key](const auto &, const auto &) {
        ssh_key.IsEnabled(false);
        ssh_key.IsChecked(false);
    });

    auto create_template = check_input(editor, L"Create a reusable template");
    auto template_selection = template_list;
    auto refresh_source = [this, weak_os = make_weak(os), image, browse, disk, test_mode, create_template] {
        auto os = weak_os.get();
        if (!os || !template_list || template_list.SelectedIndex() < 0) return;
        auto template_id = choice(template_list);
        int minimum = choice(os) == L"ubuntu2604lts" ? 40 : 64;
        bool windows = choice(os) == L"windows11";
        for (const auto &entry : templates) {
            auto item = entry.GetObject();
            if (template_id.empty() || field(item, L"id") != template_id) continue;
            windows = field(item, L"osType") == L"windows11";
            minimum = std::max(windows ? 64 : 40, number(item, L"hddGb"));
            break;
        }
        os.IsEnabled(template_id.empty());
        image.IsEnabled(template_id.empty());
        browse.IsEnabled(template_id.empty());
        create_template.IsEnabled(windows && template_id.empty());
        if (!create_template.IsEnabled()) create_template.IsChecked(false);
        test_mode.IsEnabled(windows && template_id.empty());
        if (!test_mode.IsEnabled()) test_mode.IsChecked(false);
        int prior_minimum = std::isfinite(disk.Minimum()) ? static_cast<int>(disk.Minimum()) : 64;
        if (disk.Value() == prior_minimum || disk.Value() < minimum) disk.Value(minimum);
        disk.Minimum(minimum);
    };
    os.SelectionChanged([refresh_source](const auto &, const auto &) { refresh_source(); });
    template_list.SelectionChanged([refresh_source](const auto &, const auto &) { refresh_source(); });
    refresh_source();
    editor.Children().Append(button(L"Create", [=, this] {
        auto template_id = choice(template_selection);
        if (name.Text().empty() || user.Text().empty() || password.Password().empty() ||
            (template_id.empty() && image.Text().empty())) {
            alert(L"Enter a sandbox name, installation source, username, and password.");
            return;
        }
        if (password.Password() != repeat.Password()) {
            alert(L"The passwords do not match.");
            return;
        }
        int ram_mb = whole_number(ram), cores = whole_number(cpu), disk_gb = whole_number(disk);
        if (ram_mb < 4096 || ram_mb % 2 || cores < 1 || disk_gb < disk.Minimum()) {
            alert(L"Enter whole numbers for CPU cores and disk size, and an even RAM size of at least 4096 MB.");
            return;
        }
        if (!create_fields.free_gb) {
            alert(L"Wait for the disk folder check to finish.");
            return;
        }
        if (*create_fields.free_gb < 0) {
            alert(L"Choose an available disk folder.");
            directory.Focus(FocusState::Programmatic);
            return;
        }
        if (network.SelectedIndex() == 2 && choice(adapter).empty()) {
            alert(L"Select an external network adapter.");
            return;
        }
        JsonObject args;
        put(args, L"name", name.Text());
        auto os_type = choice(os);
        if (!template_id.empty()) {
            for (const auto &entry : templates) {
                auto item = entry.GetObject();
                if (field(item, L"id") == template_id) {
                    os_type = field(item, L"osType");
                    break;
                }
            }
        }
        put(args, L"osType", os_type);
        put(args, L"imagePath", template_id.empty() ? image.Text() : hstring{});
        if (!template_id.empty()) put(args, L"templateId", template_id);
        auto path = directory.Text();
        put(args, L"diskDirectory", path == field(host, L"defaultDiskDirectory") ? hstring{} : path);
        put(args, L"hddGb", disk_gb);
        put(args, L"ramMb", ram_mb);
        put(args, L"cpuCores", cores);
        auto gpu_id = choice(gpu);
        put(args, L"gpuMode", gpu_id == L"none" ? 0 : 1);
        put(args, L"gpuId", gpu_id == L"none" ? hstring{} : gpu_id);
        put(args, L"networkMode", network.SelectedIndex());
        put(args, L"netAdapter", choice(adapter));
        put(args, L"adminUser", user.Text());
        put(args, L"adminPass", password.Password());
        put(args, L"testMode", checked(test_mode));
        put(args, L"sshEnabled", checked(ssh_enabled));
        put(args, L"sshDeployKey", checked(ssh_key));
        put(args, L"isTemplate", checked(create_template));
        password.Password(L"");
        repeat.Password(L"");
        send(L"createVm", args);
    }));

    if (templates.Size()) {
        auto manage = heading(L"Reusable templates", 20);
        editor.Children().Append(manage);
        auto existing = combo(L"Template to delete");
        for (const auto &entry : templates) {
            auto item = entry.GetObject();
            add_choice(existing, field(item, L"name"), field(item, L"id"));
        }
        existing.SelectedIndex(0);
        editor.Children().Append(existing);
        editor.Children().Append(button(L"Delete template", [this, existing] {
            auto id = choice(existing);
            if (id.empty()) return;
            confirm(L"Delete template", L"Permanently delete this template and its virtual disk?",
                L"Delete", [this, existing, id](bool) {
                    JsonObject args;
                    put(args, L"templateId", id);
                    send(L"deleteTemplate", args);
                    for (const auto &entry : templates)
                        if (field(entry.GetObject(), L"id") == id) return;
                    for (uint32_t i = 0; i < existing.Items().Size(); ++i) {
                        if (unbox_value<hstring>(existing.Items().GetAt(i).as<ComboBoxItem>().Tag()) == id) {
                            existing.Items().RemoveAt(i);
                            if (existing.Items().Size()) existing.SelectedIndex(0);
                            break;
                        }
                    }
                });
        }));
    }
    name.Focus(FocusState::Programmatic);
}

fire_and_forget AsbManagerShell::confirm(hstring title, hstring message, hstring action,
                                        std::function<void(bool)> accepted, hstring remember)
{
    if (active_dialog || !root.XamlRoot()) co_return;
    std::weak_ptr<int> lifetime = alive;
    try {
        ContentDialog dialog;
        dialog.XamlRoot(root.XamlRoot());
        dialog.Title(box_value(title));
        dialog.PrimaryButtonText(action);
        dialog.CloseButtonText(L"Cancel");
        dialog.DefaultButton(ContentDialogButton::Close);
        StackPanel content;
        content.Spacing(12);
        content.Children().Append(text_block(message));
        CheckBox option{nullptr};
        if (!remember.empty()) option = check_input(content, remember.c_str());
        dialog.Content(content);
        active_dialog = dialog;
        auto result = co_await dialog.ShowAsync();
        if (lifetime.expired()) co_return;
        active_dialog = nullptr;
        if (result == ContentDialogResult::Primary) accepted(option && checked(option));
    } catch (...) {
        if (lifetime.expired()) co_return;
        active_dialog = nullptr;
        alert(L"The confirmation could not be shown. Try again.");
    }
}

void AsbManagerShell::confirm_tray()
{
    confirm(L"Sandboxes are still running",
        L"AppSandbox will move to the system tray. Your sandboxes will continue running.",
        L"Minimize to tray", [this](bool remember) {
            JsonObject args;
            put(args, L"remember", remember);
            send(L"hideToTray", args);
        }, L"Don't show this again");
}

void AsbManagerShell::delete_vm(const JsonObject &vm, bool stop_build)
{
    auto id = field(vm, L"id");
    auto live = lookup(id);
    if (!live || busy(live)) return;
    auto name = field(live, L"name");
    bool is_template = flag(live, L"isTemplate");
    auto title = stop_build ? L"Cancel template build" : L"Delete sandbox";
    auto message = L"Permanently delete “" + name + L"” and its virtual disk data?";
    if (flag(live, L"running") && !is_template)
        message = message + L" The sandbox will be stopped immediately.";
    confirm(title, message, stop_build ? L"Stop and delete" : L"Delete",
        [this, id, is_template](bool) {
            auto vm = lookup(id);
            if (vm && !busy(vm))
                send(is_template ? L"deleteTemplate" : L"deleteVm", vm_args(vm));
        });
}

void AsbManagerShell::power(const wchar_t *action)
{
    auto vm = selected();
    if (!vm || busy(vm)) return;
    std::wstring_view command(action);
    bool running = flag(vm, L"running");
    if (command == L"startVm") {
        if (!running) send(action, vm_args(vm));
        return;
    }
    if (!running) return;
    if (command == L"sshConnect") {
        int state = number(vm, L"sshState");
        if (!flag(vm, L"sshEnabled") || (state != 2 && state != 4)) return;
    }
    if (command == L"stopVm") {
        if (flag(vm, L"isTemplate")) {
            delete_vm(vm, true);
            return;
        }
        auto id = field(vm, L"id");
        confirm(L"Force Stop", L"Immediately power off “" + field(vm, L"name") +
                L"”? Unsaved guest data may be lost.", L"Force Stop", [this, id](bool) {
            auto vm = lookup(id);
            if (vm && !busy(vm) && flag(vm, L"running")) send(L"stopVm", vm_args(vm));
        });
        return;
    }
    send(action, vm_args(vm));
}

void AsbManagerShell::edit_field(const JsonObject &vm, const wchar_t *key, const hstring &value,
                                 const hstring &gpu_id)
{
    auto args = vm_args(vm);
    put(args, L"field", key);
    put(args, L"value", value);
    if (std::wstring_view(key) == L"gpuMode") put(args, L"gpuId", gpu_id);
    send(L"editVm", args);
}

void AsbManagerShell::edit_vm(const JsonObject &vm)
{
    bool locked = busy(vm) || flag(vm, L"running");
    if (locked && !vm.HasKey(L"showDesktopInfo")) return;
    auto id = field(vm, L"id");
    open_editor(L"Edit " + field(vm, L"name"));
    if (locked)
        editor.Children().Append(text_block(L"Stop the sandbox to change hardware and display settings."));
    auto name = text_input(editor, L"Sandbox name", field(vm, L"name"), 127);
    auto ram = number_input(editor, L"RAM (MB)", number(vm, L"ramMb"));
    auto cpu = number_input(editor, L"CPU cores", number(vm, L"cpuCores"));
    auto gpu = gpu_input(editor, host, number(vm, L"gpuMode"), field(vm, L"gpuId"));
    auto network = network_input(editor, number(vm, L"networkMode"));
    name.IsEnabled(!locked);
    ram.IsEnabled(!locked);
    cpu.IsEnabled(!locked);
    gpu.IsEnabled(!locked);
    network.IsEnabled(!locked);
    CheckBox desktop{nullptr}, badge{nullptr}, gray{nullptr}, round{nullptr};
    if (vm.HasKey(L"showDesktopInfo"))
        desktop = check_input(editor, L"Show VM information on the guest desktop", flag(vm, L"showDesktopInfo"));
    if (flag(vm, L"remoteWindows")) {
        editor.Children().Append(heading(L"Remote Windows", 20));
        badge = check_input(editor, L"Show a taskbar badge", flag(vm, L"taskbarBadge"));
        gray = check_input(editor, L"Use a grayscale badge", flag(vm, L"taskbarBadgeGrayscale"));
        round = check_input(editor, L"Round window corners", flag(vm, L"roundRemoteWindowCorners"));
        badge.IsEnabled(!locked);
        gray.IsEnabled(!locked && checked(badge));
        round.IsEnabled(!locked);
        badge.Checked([gray, locked](const auto &, const auto &) { gray.IsEnabled(!locked); });
        badge.Unchecked([gray](const auto &, const auto &) { gray.IsEnabled(false); });
    }
    auto initial_resolution = vm.GetNamedObject(L"displayResolution", nullptr);
    ResolutionInputs windowed{nullptr, nullptr}, fullscreen{nullptr, nullptr};
    CheckBox override_fullscreen{nullptr};
    if (!locked && initial_resolution) {
        editor.Children().Append(heading(L"Display resolution", 20));
        windowed = resolution_input(editor, presets, L"Windowed resolution",
            number(initial_resolution, L"windowedWidth"), number(initial_resolution, L"windowedHeight"));
        override_fullscreen = check_input(editor, L"Override fullscreen resolution",
            flag(initial_resolution, L"fullscreenOverride"));
        StackPanel fullscreen_fields;
        fullscreen_fields.Spacing(12);
        editor.Children().Append(fullscreen_fields);
        fullscreen = resolution_input(fullscreen_fields, presets, L"Fullscreen resolution",
            number(initial_resolution, L"fullscreenWidth"), number(initial_resolution, L"fullscreenHeight"));
        fullscreen_fields.Visibility(checked(override_fullscreen) ? Visibility::Visible : Visibility::Collapsed);
        override_fullscreen.Checked([fullscreen_fields](const auto &, const auto &) {
            fullscreen_fields.Visibility(Visibility::Visible);
        });
        override_fullscreen.Unchecked([fullscreen_fields](const auto &, const auto &) {
            fullscreen_fields.Visibility(Visibility::Collapsed);
        });
    }
    if (!locked && vm.HasKey(L"displaySettingsError") && !initial_resolution)
        editor.Children().Append(text_block(L"Display settings could not be read. Check the sandbox storage."));
    editor.Children().Append(button(L"Save changes", [=, this] {
        auto live = lookup(id);
        if (!live) {
            alert(L"This sandbox was removed.");
            show_sandboxes(true);
            return;
        }
        if (!locked && (flag(live, L"running") || busy(live))) {
            alert(L"The sandbox started while its settings were open. Reopen its settings.");
            return;
        }
        const auto before_save = alert_count;
        JsonObject resolution{nullptr};
        auto conflict = [&vm, &live, this](const wchar_t *key, const IJsonValue &proposed) {
            if (!vm.HasKey(key) || !live.HasKey(key)) return false;
            auto original = vm.GetNamedValue(key).Stringify();
            auto current = live.GetNamedValue(key).Stringify();
            auto requested = proposed.Stringify();
            if (original == requested || current == original || current == requested) return false;
            alert(L"These settings changed while the editor was open. Reopen it to review the latest settings.");
            return true;
        };
        auto check_conflict = [&conflict](const wchar_t *key, const CheckBox &input) {
            return input && conflict(key, JsonValue::CreateBooleanValue(checked(input)));
        };
        auto update_check = [this, &vm](const wchar_t *key, const CheckBox &input) {
            if (input && checked(input) != flag(vm, key))
                edit_field(vm, key, checked(input) ? L"true" : L"false");
        };
        if (check_conflict(L"showDesktopInfo", desktop)) return;
        if (!locked) {
            int ram_mb = whole_number(ram), cores = whole_number(cpu);
            if (name.Text().empty() || cores < 1 ||
                (ram_mb != number(vm, L"ramMb") && ram_mb < 4096)) {
                alert(L"Enter a name, at least one CPU core, and at least 4096 MB of RAM for a new allocation.");
                return;
            }
            auto gpu_id = choice(gpu);
            int gpu_mode = gpu_id == L"none" ? 0 : 1;
            if (gpu_mode == 0) gpu_id = {};
            if (conflict(L"name", JsonValue::CreateStringValue(name.Text())) ||
                conflict(L"ramMb", JsonValue::CreateNumberValue(ram_mb)) ||
                conflict(L"cpuCores", JsonValue::CreateNumberValue(cores)) ||
                conflict(L"gpuMode", JsonValue::CreateNumberValue(gpu_mode)) ||
                conflict(L"gpuId", JsonValue::CreateStringValue(gpu_id)) ||
                conflict(L"networkMode", JsonValue::CreateNumberValue(network.SelectedIndex())) ||
                check_conflict(L"taskbarBadge", badge) ||
                check_conflict(L"taskbarBadgeGrayscale", gray) ||
                check_conflict(L"roundRemoteWindowCorners", round)) return;
            if (override_fullscreen) {
                resolution = read_resolution(windowed, fullscreen, checked(override_fullscreen), initial_resolution);
                if (!resolution) {
                    alert(L"Enter whole-number resolutions from 640 × 480 through 7680 × 4320.");
                    return;
                }
                if (resolution.Stringify() != initial_resolution.Stringify()) {
                    if (conflict(L"displayResolution", resolution)) return;
                    auto args = vm_args(vm);
                    args.SetNamedValue(L"resolution", resolution);
                    args.SetNamedValue(L"expected", initial_resolution);
                    send(L"setDisplayResolution", args);
                }
            }
            if (name.Text() != field(vm, L"name")) edit_field(vm, L"name", name.Text());
            if (ram_mb != number(vm, L"ramMb")) edit_field(vm, L"ramMb", to_hstring(ram_mb - ram_mb % 2));
            if (cores != number(vm, L"cpuCores")) edit_field(vm, L"cpuCores", to_hstring(cores));
            if (gpu_mode != number(vm, L"gpuMode") || gpu_id != field(vm, L"gpuId"))
                edit_field(vm, L"gpuMode", to_hstring(gpu_mode), gpu_id);
            if (network.SelectedIndex() != number(vm, L"networkMode"))
                edit_field(vm, L"networkMode", to_hstring(network.SelectedIndex()));
            update_check(L"taskbarBadge", badge);
            update_check(L"taskbarBadgeGrayscale", gray);
            update_check(L"roundRemoteWindowCorners", round);
        }
        update_check(L"showDesktopInfo", desktop);
        if (alert_count == before_save) show_sandboxes(true);
    }));
}

namespace {
std::vector<DiskChoice> disk_choices(const JsonObject &tree)
{
    std::vector<DiskChoice> disks{{-1, -1, L"Current disk", L""}};
    if (!flag(tree, L"hasSnapshots")) return disks;
    int current_snapshot = number(tree, L"snapCurrent", -1);
    int current_branch = number(tree, L"snapCurrentBranch", -1);
    auto append = [&](int snapshot, int branch, const hstring &label,
                      const hstring &name, const JsonObject &metadata) {
        auto display = label;
        if (snapshot == current_snapshot && branch == current_branch) display = display + L" (current)";
        if (metadata) {
            auto date = field(metadata, L"date"), size = field(metadata, L"sizeGb");
            if (!date.empty()) display = display + L" · " + date;
            if (!size.empty()) display = display + L" · " + size + L" GB";
        }
        disks.push_back({snapshot, branch, display, name});
    };
    append(-2, -1, L"Base", L"Base", nullptr);
    for (const auto &entry : tree.GetNamedArray(L"baseBranches")) {
        auto branch = entry.GetObject();
        auto name = field(branch, L"name");
        append(-2, number(branch, L"index"), L"Base / " + name, name, branch);
    }
    for (const auto &entry : tree.GetNamedArray(L"snapshots")) {
        auto snapshot = entry.GetObject();
        int snapshot_index = number(snapshot, L"index");
        auto name = field(snapshot, L"name");
        append(snapshot_index, -1, name, name, snapshot);
        for (const auto &child : snapshot.GetNamedArray(L"branches")) {
            auto branch = child.GetObject();
            auto branch_name = field(branch, L"name");
            append(snapshot_index, number(branch, L"index"), name + L" / " + branch_name, branch_name, branch);
        }
    }
    return disks;
}

hstring branch_name()
{
    SYSTEMTIME now;
    GetLocalTime(&now);
    wchar_t date[32];
    swprintf_s(date, L"%04u-%02u-%02u %02u:%02u:%02u", now.wYear, now.wMonth, now.wDay,
        now.wHour, now.wMinute, now.wSecond);
    return date;
}
}

void AsbManagerShell::snapshot_vm(const JsonObject &vm)
{
    auto id = field(vm, L"id");
    snapshot_tree = nullptr;
    send(L"getSnapshots", vm_args(vm));
    if (!snapshot_tree) return;
    auto tree = snapshot_tree;
    open_editor(L"Snapshots for " + field(vm, L"name"));
    auto disks = disk_choices(tree);
    auto disk = combo(L"Disk");
    for (const auto &choice : disks) disk.Items().Append(box_value(choice.label));
    disk.SelectedIndex(0);
    editor.Children().Append(disk);
    bool locked = busy(vm) || flag(vm, L"running");
    if (locked) {
        editor.Children().Append(text_block(L"Stop the sandbox to start from another disk or manage snapshots."));
        return;
    }
    auto name = text_input(editor, L"Snapshot or branch name", {}, 127);
    auto valid = [this, id, tree]() -> JsonObject {
        auto live = lookup(id);
        if (!live || flag(live, L"running") || busy(live)) {
            alert(L"The sandbox must be stopped to manage its snapshots.");
            return nullptr;
        }
        snapshot_tree = nullptr;
        send(L"getSnapshots", vm_args(live));
        if (!snapshot_tree) return nullptr;
        if (snapshot_tree.Stringify() != tree.Stringify()) {
            alert(L"The snapshot tree changed. Review the updated disks and select one again.");
            snapshot_vm(live);
            return nullptr;
        }
        return live;
    };
    auto selection = [disk, disks] { return disks.at(std::max(0, disk.SelectedIndex())); };
    auto boot = button(L"Start from selected disk", [this, name, selection, valid] {
        auto live = valid();
        if (!live) return;
        auto chosen = selection();
        auto args = vm_args(live);
        put(args, L"snapIndex", chosen.snapshot);
        put(args, L"branchIndex", chosen.branch);
        if (chosen.snapshot != -1 && chosen.branch == -1) {
            auto branch = name.Text().empty() ? branch_name() : name.Text();
            confirm(L"Start in a new branch", L"Create and start the branch “" + branch + L"”?",
                L"Start", [this, valid, args, branch](bool) {
                    if (!valid()) return;
                    put(args, L"branchName", branch);
                    show_sandboxes(true);
                    send(L"startVm", args);
                });
            return;
        }
        show_sandboxes(true);
        send(L"startVm", args);
    });
    editor.Children().Append(boot);
    editor.Children().Append(button(L"Take snapshot", [this, name, valid] {
        auto live = valid();
        if (!live) return;
        auto args = vm_args(live);
        put(args, L"name", name.Text());
        send(L"snapTake", args);
        snapshot_vm(live);
    }));
    auto rename = button(L"Rename selected disk", [this, name, selection, valid] {
        if (name.Text().empty()) {
            alert(L"Enter a new name for the selected snapshot or branch.");
            return;
        }
        auto live = valid();
        if (!live) return;
        auto chosen = selection();
        auto args = vm_args(live);
        put(args, L"snapIndex", chosen.snapshot);
        put(args, L"branchIndex", chosen.branch);
        put(args, L"name", name.Text());
        send(L"snapRename", args);
        snapshot_vm(live);
    });
    auto erase = button(L"Delete selected disk", [this, selection, valid] {
        auto chosen = selection();
        confirm(L"Delete disk", L"Permanently delete “" + chosen.name + L"”?", L"Delete",
            [this, chosen, valid](bool) {
                auto live = valid();
                if (!live) return;
                auto args = vm_args(live);
                put(args, L"snapIndex", chosen.snapshot);
                put(args, L"branchIndex", chosen.branch);
                send(chosen.branch < 0 ? L"snapDelete" : L"snapDeleteBranch", args);
                snapshot_vm(live);
            });
    });
    editor.Children().Append(rename);
    editor.Children().Append(erase);
    auto now_snapshot = number(tree, L"snapCurrent", -1);
    auto now_branch = number(tree, L"snapCurrentBranch", -1);
    auto enable = [selection, rename, erase, now_snapshot, now_branch] {
        auto chosen = selection();
        bool named = chosen.snapshot >= 0 || chosen.branch >= 0;
        bool current = chosen.snapshot == now_snapshot &&
            (chosen.branch == now_branch || chosen.branch == -1);
        rename.IsEnabled(named);
        erase.IsEnabled(named && !current);
    };
    // The button callbacks hold the disk control; use weak references in the reverse direction.
    auto weak_rename = make_weak(rename), weak_erase = make_weak(erase);
    disk.SelectionChanged([disks, weak_rename, weak_erase, now_snapshot, now_branch](const auto &sender, const auto &) {
        int index = sender.template as<ComboBox>().SelectedIndex();
        if (index < 0) return;
        auto chosen = disks.at(index);
        bool named = chosen.snapshot >= 0 || chosen.branch >= 0;
        bool current = chosen.snapshot == now_snapshot &&
            (chosen.branch == now_branch || chosen.branch == -1);
        if (auto item = weak_rename.get()) item.IsEnabled(named);
        if (auto item = weak_erase.get()) item.IsEnabled(named && !current);
    });
    enable();
}

AsbManagerShell *asb_manager_attach(HWND window, AsbManagerCommand command, int logo)
{
    try {
        auto shell = std::make_unique<AsbManagerShell>(window, command, logo);
        RECT bounds{};
        GetClientRect(window, &bounds);
        winrt::check_hresult(asb_winui_island_attach(window, bounds, shell->root, &shell->island));
        shell->configure_caption();
        return shell.release();
    } catch (const winrt::hresult_error &error) {
        OutputDebugStringW(error.message().c_str());
        SetLastError(static_cast<DWORD>(error.code().value));
        return nullptr;
    } catch (...) {
        SetLastError(ERROR_GEN_FAILURE);
        return nullptr;
    }
}

void asb_manager_resize(AsbManagerShell *shell)
{
    if (!shell) return;
    RECT bounds{};
    GetClientRect(shell->window, &bounds);
    asb_winui_island_resize(shell->island, &bounds);
}

void asb_manager_close(AsbManagerShell *shell)
{
    delete shell;
}

void asb_manager_event(AsbManagerShell *shell, const wchar_t *message)
{
    if (!shell) return;
    try {
        JsonObject data{nullptr};
        if (JsonObject::TryParse(message, data)) shell->event(data);
        else OutputDebugStringW(L"AppSandbox manager received invalid state JSON.\n");
    } catch (...) {
        OutputDebugStringW(L"AppSandbox could not update the WinUI manager.\n");
    }
}

void asb_manager_settings(AsbManagerShell *shell)
{
    if (!shell) return;
    try {
        shell->navigation.SelectedItem(shell->navigation.SettingsItem());
        shell->logo.Focus(FocusState::Programmatic);
    } catch (...) {}
}

void asb_manager_logo(AsbManagerShell *shell, int logo)
{
    if (!shell) return;
    shell->saved_logo = logo;
    shell->setting_logo = true;
    shell->logo.SelectedIndex(logo);
    shell->setting_logo = false;
}

void asb_manager_confirm_tray(AsbManagerShell *shell)
{
    if (shell) shell->confirm_tray();
}
