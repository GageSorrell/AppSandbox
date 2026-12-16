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
# The viewer keeps the native nonclient frame and reserves a separate client strip for WinUI.
$viewer = Get-Content (Join-Path $repo 'src/backend_win/vm_display_idd.c') -Raw
$checks = @(
    'WS_OVERLAPPEDWINDOW \| WS_CLIPCHILDREN',
    'viewer_chrome_create\(d->hwnd, &chrome\)',
    'height \+ idd_chrome_px\(d\)',
    'idd_content_rect\(d, &rc\)\)\s*MoveWindow\(d->render_hwnd',
    'GetForegroundWindow\(\) == d->hwnd && idd_guest_focused\(d\)',
    'viewer_agent_command_allowed\(&agent, d->pending_agent_command, d->pending_agent_work\)',
    'd->input_sizing=FALSE;\s*idd_layout_children\(d\);'
)
foreach ($pattern in $checks) {
    if ($viewer -notmatch $pattern) { throw "Viewer integration missing: $pattern" }
}
if ($viewer -match 'case WM_NCCALCSIZE|case WM_NCHITTEST') { throw 'Keep standard caption buttons and Snap behavior.' }

# Power / View menus (AppSandbox-kco.2): compile the actual menu builder and mode helpers.
$functions = foreach ($name in @('idd_resize_available', 'idd_windowed_match_available', 'idd_current_mode_command', 'idd_mode_command_available', 'idd_toggle_match', 'idd_menu_item', 'idd_build_menu')) {
    $match = [regex]::Match($viewer, "(?ms)^static (?:void|BOOL|UINT|HMENU) $name\(.*?^}")
    if (!$match.Success) { throw "Viewer function $name not found; update harness extraction." }
    $match.Value
}
Set-Content (Join-Path $output 'viewer_menu_functions.inc') ($functions -join "`r`n") -Encoding ascii
$menuChecks = @(
    'case IDC_CHROME_POWER:\s*case IDC_CHROME_VIEW:\s*idd_show_chrome_menu\(d, LOWORD\(wp\)\);',
    'TrackPopupMenuEx\(menu, TPM_RETURNCMD',
    'if \(command && !d->stop && d->hwnd\) idd_command\(d, command\);',
    'MAKEINTRESOURCEA\(135\)', 'MAKEINTRESOURCEA\(133\)', 'MAKEINTRESOURCEA\(136\)', 'dwBuildNumber < 18362',
    'config.pszContent = L"Unsaved work in the VM will be lost.";',
    'if \(id == IDM_POWER_STOP && !idd_confirm_force_stop\(d\)\) break;',
    'case IDM_CLOSE_WINDOW:\s*PostMessageW\(d->hwnd, WM_CLOSE, 0, 0\);'
)
foreach ($pattern in $menuChecks) {
    if ($viewer -notmatch $pattern) { throw "Viewer menu integration missing: $pattern" }
}
if ($viewer -match 'GetSystemMenu|WM_INITMENU') { throw 'The window menu must stay stock.' }
$commands = @"
@echo off
call "$vcvars" >nul
if errorlevel 1 exit /b %errorlevel%
cl /nologo /W4 /WX /DUNICODE /D_UNICODE /DVIEWER_CHROME_STATE_ONLY /I"$repo\src\app_win" /Fe:viewer-chrome-test.exe "$repo\tools\tests\viewer_chrome_test.c" "$repo\src\backend_win\viewer_chrome.cpp" /link user32.lib
if errorlevel 1 exit /b %errorlevel%
.\viewer-chrome-test.exe
if errorlevel 1 exit /b %errorlevel%
cl /nologo /W4 /WX /TC /DUNICODE /D_UNICODE /I"$output" /Fe:viewer-menu-test.exe "$repo\tools\tests\viewer_menu_test.c" /link user32.lib
if errorlevel 1 exit /b %errorlevel%
.\viewer-menu-test.exe
exit /b %errorlevel%
"@
$script = Join-Path $output 'run.cmd'
Set-Content -LiteralPath $script -Value $commands -Encoding ascii
Push-Location $output
try {
    & $env:ComSpec /d /c $script
    if ($LASTEXITCODE -ne 0) { throw "Viewer title bar tests failed ($LASTEXITCODE)." }
} finally { Pop-Location }
