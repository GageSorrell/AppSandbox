@echo off
REM Build appsandbox-agent.exe and appsandbox-displays.exe (guest side).
REM Run from VS Developer Command Prompt or after calling vcvarsall.bat
REM Optional argument: output folder (default release\resources).
setlocal
cd /d "%~dp0"
set "OUT=..\..\release\resources"
if not "%~1"=="" set "OUT=%~1"
set "OBJ=..\..\obj\agent-build-cmd"
if not exist "%OUT%" mkdir "%OUT%"
if not exist "%OBJ%" mkdir "%OBJ%"
set CFLAGS=/nologo /O2 /W4 /MT /DUNICODE /D_UNICODE /DNDEBUG /D_CONSOLE "/Fo%OBJ%\\"

cl %CFLAGS% "/Fe:%OUT%\appsandbox-agent.exe" agent.c remote_windows_display.c gl_vk_provision.c p9copy.c guest_update.c ..\transport\asb_transport.c ..\transport\asb_desktop_info.c ws2_32.lib iphlpapi.lib advapi32.lib setupapi.lib cfgmgr32.lib wtsapi32.lib userenv.lib user32.lib
if errorlevel 1 goto failed
cl %CFLAGS% "/Fe:%OUT%\appsandbox-displays.exe" appsandbox-displays.c user32.lib
if errorlevel 1 goto failed
echo Built: %OUT%\appsandbox-agent.exe, %OUT%\appsandbox-displays.exe
exit /b 0

:failed
echo Build failed.
exit /b 1
