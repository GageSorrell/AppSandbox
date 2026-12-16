#include <windows.h>
#include <ole2.h>
#include <stdio.h>
#include "ui.h"
#include "headless.h"
#include "winui_host.h"
#include "../backend_win/gpu_broker.h"

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, PWSTR pCmdLine, int nCmdShow)
{
    HWND hwnd;
    MSG msg;
    int broker_result;
    int message_result;
    HRESULT apartment;

    if (asb_gpu_broker_dispatch(&broker_result)) return broker_result;

    (void)hPrevInstance;
    /* Per-monitor DPI awareness (Windows 10 1703+) */
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    /* Initialize OLE/COM for the UI STA */
    apartment = OleInitialize(NULL);

    /* Headless daemon mode: appsandbox.exe --headless
       (normal launches pass no args, so the GUI path below is unaffected). */
    if (pCmdLine && wcsstr(pCmdLine, L"-headless")) {
        int rc = run_headless(hInstance, pCmdLine);
        if (SUCCEEDED(apartment)) OleUninitialize();
        return rc;
    }

    if (pCmdLine && wcscmp(pCmdLine, L"--winui-smoke-test") == 0) {
        int rc = 1;
        if (SUCCEEDED(apartment) && SUCCEEDED(asb_winui_thread_start())) {
            rc = asb_winui_smoke_test(hInstance, nCmdShow);
            asb_winui_thread_stop();
        }
        if (SUCCEEDED(apartment)) OleUninitialize();
        return rc;
    }

    /* Single-instance: one AppSandbox (GUI or headless) at a time. The headless
       daemon (headless.c) acquires this SAME mutex, so GUI + headless are mutually
       exclusive -- required because both touch the one %ProgramData%\AppSandbox\
       vms.cfg (no file locking) and the machine-global HCN networks that asb_init
       wipes (hcn_cleanup_stale_networks). Global\ name = machine-wide (any folder),
       fixed string = path-independent. OS auto-releases on crash.
       The handle is intentionally held (leaked) for the process lifetime. */
    {
        HANDLE inst_mutex = CreateMutexW(NULL, FALSE, L"Global\\AppSandboxCoreHost");
        if (inst_mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
            MessageBoxW(NULL,
                L"AppSandbox is already running (either the app window or the "
                L"headless service). Only one can run at a time.",
                L"App Sandbox", MB_ICONINFORMATION | MB_OK);
            CloseHandle(inst_mutex);
            if (SUCCEEDED(apartment)) OleUninitialize();
            return 0;
        }
    }

    HRESULT winui = SUCCEEDED(apartment) ? asb_winui_thread_start() : apartment;
    if (FAILED(winui)) {
        wchar_t message[160];
        swprintf_s(message, ARRAYSIZE(message),
            L"The Windows UI runtime could not start (0x%08lX).", (unsigned long)winui);
        MessageBoxW(NULL, message, L"App Sandbox", MB_ICONERROR);
        if (SUCCEEDED(apartment)) OleUninitialize();
        return 1;
    }

    hwnd = ui_create_main_window(hInstance, nCmdShow);
    if (!hwnd) {
        MessageBoxW(NULL, L"Failed to create main window.", L"App Sandbox", MB_ICONERROR);
        asb_winui_thread_stop();
        if (SUCCEEDED(apartment)) OleUninitialize();
        return 1;
    }

    /* Message loop */
    while ((message_result = GetMessageW(&msg, NULL, 0, 0)) > 0) {
        if (asb_winui_pretranslate(&msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (message_result < 0 && IsWindow(hwnd)) DestroyWindow(hwnd);
    asb_winui_thread_stop();
    if (SUCCEEDED(apartment)) OleUninitialize();
    return message_result < 0 ? 1 : (int)msg.wParam;
}
