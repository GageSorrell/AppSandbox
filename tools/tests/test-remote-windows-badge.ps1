param([string]$VisualStudioPath, [string]$Evidence)
# Remote Windows taskbar badge: color rules, host accent lookup and the rendered overlay icon.
$ErrorActionPreference='Stop'
$repo=(Resolve-Path (Join-Path $PSScriptRoot '../..')).Path
if (!$VisualStudioPath) {
    $vswhere="${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    $VisualStudioPath=& $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
}
$output=Join-Path $repo 'bin/tests/remote-windows-badge'
New-Item -ItemType Directory -Force $output | Out-Null
$vcvars=Join-Path $VisualStudioPath 'VC/Auxiliary/Build/vcvars64.bat'
$b="$repo/src/backend_win"
$evidenceArg = if ($Evidence) { New-Item -ItemType Directory -Force $Evidence | Out-Null; "--evidence `"$((Resolve-Path $Evidence).Path)`"" } else { '' }
$commands=@"
@echo off
call "$vcvars" >nul
if errorlevel 1 exit /b %errorlevel%
cl /nologo /c /W4 /WX /std:c++20 /EHsc /permissive- /DUNICODE /D_UNICODE /Fo:badge.obj "$b/remote_windows_badge.cpp"
if errorlevel 1 exit /b %errorlevel%
cl /nologo /c /W4 /WX /TC /DUNICODE /D_UNICODE /Fo:badge_test.obj "$repo/tools/tests/remote_windows_badge_test.c"
if errorlevel 1 exit /b %errorlevel%
link /nologo /out:remote-windows-badge-test.exe badge_test.obj badge.obj
if errorlevel 1 exit /b %errorlevel%
.\remote-windows-badge-test.exe $evidenceArg
if errorlevel 1 exit /b %errorlevel%
exit /b 0
"@
Set-Content "$output/run.cmd" $commands -Encoding ascii
Push-Location $output
try {
    $env:NoDefaultCurrentDirectoryInExePath=$null
    & $env:ComSpec /d /c "$output/run.cmd"
    if ($LASTEXITCODE -ne 0) { throw 'Remote Windows badge tests failed.' }
} finally { Pop-Location }
