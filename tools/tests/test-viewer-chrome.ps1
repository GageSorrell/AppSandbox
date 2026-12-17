param([string]$VisualStudioPath)
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '../..')).Path
if (!$VisualStudioPath) {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    $VisualStudioPath = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
}
if (!$VisualStudioPath) { throw 'MSVC x64 C++ build tools are required.' }
$vcvars = Join-Path $VisualStudioPath 'VC\Auxiliary\Build\vcvars64.bat'
$output = Join-Path $repo 'bin\tests\viewer-chrome'
New-Item -ItemType Directory -Force -Path $output | Out-Null
# The WinUI chrome is the viewer's title bar: it removes the native caption while the window has
# WS_CAPTION and keeps native resize borders, moving, Snap layouts and the stock window menu.
$viewer = Get-Content (Join-Path $repo 'src/backend_win/vm_display_idd.c') -Raw
$chrome = Get-Content (Join-Path $repo 'src/backend_win/viewer_chrome.cpp') -Raw
$chromeChecks = @(
    'case WM_NCCALCSIZE:\s*if \(wp && custom_frame\(hwnd\)\)',
    'return index <= 0 \? HTMINBUTTON : index == 1 \? HTMAXBUTTON : HTCLOSE;',
    'SendMessageW\(chrome->parent, msg, wp, lp\);',
    'GetSystemMenu\(parent, FALSE\)',
    'SetWindowSubclass\(parent, frame_proc'
)
foreach ($pattern in $chromeChecks) {
    if ($chrome -notmatch $pattern) { throw "Viewer title bar integration missing: $pattern" }
}
$checks = @(
    'WS_OVERLAPPEDWINDOW \| WS_CLIPCHILDREN',
    'viewer_chrome_create\(d->hwnd, &chrome\)',
    'height \+ idd_chrome_px\(d\)',
    'viewer_chrome_adjust_window_rect\(d->chrome, &rc, window_style',
    'idd_content_rect\(d, &rc\)\)\s*MoveWindow\(d->render_hwnd',
    'GetForegroundWindow\(\) == d->hwnd && idd_guest_focused\(d\)',
    'viewer_agent_command_allowed\(&agent, d->pending_agent_command, d->pending_agent_work\)',
    'd->input_sizing=FALSE;\s*idd_layout_children\(d\);'
)
foreach ($pattern in $checks) {
    if ($viewer -notmatch $pattern) { throw "Viewer integration missing: $pattern" }
}
if ($viewer -match 'case WM_NCCALCSIZE|case WM_NCHITTEST') { throw 'The viewer chrome owns the custom frame; keep nonclient handling out of the viewer.' }

# Power / View menus (AppSandbox-kco.2): compile the actual menu item list and the mode helpers.
$capacity = [regex]::Match($viewer, '(?m)^#define IDD_MENU_CAPACITY \d+')
if (!$capacity.Success) { throw 'IDD_MENU_CAPACITY not found; update harness extraction.' }
$functions = foreach ($name in @('idd_resize_available', 'idd_windowed_match_available', 'idd_current_mode_command', 'idd_mode_command_available', 'idd_toggle_match', 'idd_menu_item', 'idd_menu_separator', 'idd_menu_items')) {
    $match = [regex]::Match($viewer, "(?ms)^static (?:void|BOOL|UINT|HMENU) $name\(.*?^}")
    if (!$match.Success) { throw "Viewer function $name not found; update harness extraction." }
    $match.Value
}
Set-Content (Join-Path $output 'viewer_menu_functions.inc') ((@($capacity.Value) + $functions) -join "`r`n") -Encoding ascii
# The title bar opens WinUI dropdowns filled from idd_menu_items on every open; chosen items come
# back as WM_COMMAND from the chrome and reach idd_command directly.
$dropdownChecks = @(
    'DropDownButton power, view;',
    'MenuFlyout power_menu, view_menu;',
    'menu\.ShouldConstrainToRootBounds\(false\);',
    'menu\.Opening\(\[this, which\]',
    'config\.menu_items\(config\.menu_context, which, list, VIEWER_CHROME_MENU_CAPACITY\)',
    'RadioMenuFlyoutItem radio;', 'ToggleMenuFlyoutItem toggle_item;',
    'entry\.Click\(\[this, id\]\(const auto &, const auto &\) \{ post\(id\); \}\);',
    '\*chrome->open_menus > 0',
    'chrome->power_menu\.Hide\(\);\s*chrome->view_menu\.Hide\(\);',
    # Fullscreen Viewer options: the same items as WinUI submenus, hosted while the title bar is
    # hidden, counted as chrome focus, and closed by dismiss and by any visibility change.
    'MenuFlyoutSubItem sub;\s*sub\.Text\(name\);\s*fill_items\(sub\.Items\(\), which\);',
    'menu\.ShowAt\(target, show\);',
    'return chrome && \(chrome->options_window \|\|',
    'chrome->close_options_menu\(false\);',
    '// Either way the open menus.*\s*viewer_chrome_dismiss_flyouts\(chrome\);'
)
foreach ($pattern in $dropdownChecks) {
    if ($chrome -notmatch $pattern) { throw "Viewer dropdown integration missing: $pattern" }
}
if ($chrome -match 'viewer_chrome_menu_anchor' -or
    $viewer -match 'viewer_chrome_menu_anchor|idd_show_chrome_menu|idd_build_menu|idd_track_menu|TrackPopupMenu') {
    throw 'The viewer menus are WinUI; do not reintroduce Win32 popup menus.'
}
$menuChecks = @(
    'ViewerChromeConfig chrome = \{ TRUE, TRUE, WM_IDD_TAKE_CONTROL, idd_chrome_menu_items, d, d->vm_name \};',
    # Command palette (AppSandbox-d2d.6): the sizing radios form one palette flow.
    'if \(items\[i\]\.id != IDM_SCALE_TO_FIT\) items\[i\]\.group = L"Display Sizing";',
    'else if \(LOWORD\(wp\) >= IDM_SEND_SAS && LOWORD\(wp\) <= IDM_SHOW_LOG\) idd_command\(d, LOWORD\(wp\)\);',
    'if \(!viewer_chrome_show_options_menu\(d->chrome, &anchor\)\)',
    'case WM_IDD_VIEWER_OPTIONS:\s*if \(d && d->fullscreen\) idd_show_fullscreen_menu\(d\);',
    'MAKEINTRESOURCEA\(135\)', 'MAKEINTRESOURCEA\(133\)', 'MAKEINTRESOURCEA\(136\)', 'dwBuildNumber < 18362',
    'config.pszContent = L"Unsaved work in the VM will be lost.";',
    'if \(id == IDM_POWER_STOP && !idd_confirm_force_stop\(d\)\) break;',
    'case IDM_CLOSE_WINDOW:\s*PostMessageW\(d->hwnd, WM_CLOSE, 0, 0\);'
)
foreach ($pattern in $menuChecks) {
    if ($viewer -notmatch $pattern) { throw "Viewer menu integration missing: $pattern" }
}
if ($viewer -match 'GetSystemMenu|WM_INITMENU') { throw 'The window menu must stay stock.' }
# Command palette (AppSandbox-d2d.6): the idle palette box replaces the centered title, shows the
# configured guest name (not the window text), is a drag-bar hole, and opens an owned popup whose
# chosen rows run from a posted message after it closes.
$rdp = Get-Content (Join-Path $repo 'src/backend_win/vm_display.c') -Raw
if ($rdp -notmatch 'ViewerChromeConfig chrome = \{FALSE, FALSE, 0, display_menu_items, d, d->vm_name\};') {
    throw 'RDP viewer palette integration missing: guest name in the chrome config.'
}
$paletteChecks = @(
    'Button palette_box;',
    'RECT holes\[3\];',
    'palette_box\.as<FrameworkElement>\(\)\}\)\s*if \(bounds\(element, next\.holes\[next\.count\]\)\) \+\+next\.count;',
    'left\.Children\(\)\.Append\(title_icon\);',
    'const double width = std::floor\(std::min\(palette_box_dip, room\)\);',
    '"Command palette, " \+ guest_name',
    'AutomationProperties::SetHelpText\(palette_box, palette_keybind\);',
    'guest_name = value\(config\.guest_name\);',
    'viewer_palette_root\(power_items, power_count, view_items, view_count,',
    'palette_filter_score\(query\.c_str\(\), level\.rows\[i\]\.text\.c_str\(\)',
    'PostMessageW\(parent, palette_run_message\(\), 0, 0\);',
    'if \(msg == palette_run_message\(\)\)',
    'PostMessageW\(parent, config\.palette_message, pending_id, reinterpret_cast<LPARAM>\(choice\)\)',
    'case VirtualKey::Escape: palette_back\(\); break;',
    'if \(!open_popup\(position, width, height, content\)\)',
    'return chrome && \(chrome->options_window \|\| chrome->palette_open \|\|'
)
foreach ($pattern in $paletteChecks) {
    if ($chrome -notmatch $pattern) { throw "Viewer command palette integration missing: $pattern" }
}
if ($chrome -match 'title_panel|title_text|fit_title|sync_title|GetWindowTextW\(parent') {
    throw 'The palette box replaces the centered title; the chrome no longer reads the window text.'
}
$commands = @"
@echo off
call "$vcvars" >nul
if errorlevel 1 exit /b %errorlevel%
cl /nologo /W4 /WX /DUNICODE /D_UNICODE /DVIEWER_CHROME_STATE_ONLY /I"$repo\src\app_win" /Fe:viewer-chrome-test.exe "$repo\tools\tests\viewer_chrome_test.c" "$repo\src\backend_win\viewer_chrome.cpp" /link user32.lib
if errorlevel 1 exit /b %errorlevel%
.\viewer-chrome-test.exe
if errorlevel 1 exit /b %errorlevel%
cl /nologo /W4 /WX /DUNICODE /D_UNICODE /DVIEWER_CHROME_STATE_ONLY /I"$output" /I"$repo\src\app_win" /Fe:viewer-menu-test.exe "$repo\tools\tests\viewer_menu_test.c" "$repo\src\backend_win\viewer_chrome.cpp" /link user32.lib
if errorlevel 1 exit /b %errorlevel%
.\viewer-menu-test.exe
if errorlevel 1 exit /b %errorlevel%
cl /nologo /W4 /WX /DUNICODE /D_UNICODE /Fe:palette-filter-test.exe "$repo\tools\tests\palette_filter_test.c" "$repo\src\backend_win\palette_filter.c"
if errorlevel 1 exit /b %errorlevel%
.\palette-filter-test.exe
exit /b %errorlevel%
"@
$script = Join-Path $output 'run.cmd'
Set-Content -LiteralPath $script -Value $commands -Encoding ascii
Push-Location $output
try {
    & $env:ComSpec /d /c $script
    if ($LASTEXITCODE -ne 0) { throw "Viewer title bar tests failed ($LASTEXITCODE)." }
} finally { Pop-Location }
