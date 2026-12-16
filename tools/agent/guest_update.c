/*
 * guest_update.c -- installs a staged AppSandbox Guest Add-on update.
 *
 * appsandbox-agent.exe --apply-update <package id> runs from
 * %SystemRoot%\AppSandbox\update\staging\resources, so the installed files are free
 * to replace. It:
 *   1. stops the AppSandboxAgent service and any helper still running from
 *      %SystemRoot%\AppSandbox,
 *   2. replaces the Guest Add-on files, keeping the previous ones in update\backup,
 *   3. updates each AppSandbox driver whose catalog changed and whose device exists,
 *   4. runs appsandbox-agent.exe --install, which starts the service again,
 *   5. leaves update\result.txt for the restarted service to report to the host.
 * If replacing the files or restarting the service fails, the previous files are
 * restored and the service is started again. A driver that fails to update is
 * reported but doesn't undo the rest of the update.
 */

#include <windows.h>
#include <setupapi.h>
#include <tlhelp32.h>
#include <wincrypt.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include "guest_update.h"
#include "../provision/win_provision.h"

#pragma comment(lib, "crypt32.lib")
#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "advapi32.lib")

#define GU_SERVICE L"AppSandboxAgent"

#define GU_FILE(name) L##name,
static const wchar_t *const k_files[] = {
    L"" ASB_WIN_GUEST_SERVICE_EXE, ASB_WIN_GUEST_HELPERS(GU_FILE)
};
#undef GU_FILE

typedef struct {
    const wchar_t *name;
    const wchar_t *hardware_id;
    const wchar_t *binary;
} GuDriver;

/* Mirrors SetupComplete.cmd. SHM only exists on Mac-hosted VMs, so it is skipped
   elsewhere because its device is absent. */
static const GuDriver k_drivers[] = {
    { L"AppSandboxVDD", L"Root\\AppSandboxVDD", L"AppSandboxVDD.dll" },
    { L"AppSandboxVAD", L"Root\\AppSandboxVAD", L"AppSandboxVAD.sys" },
    { L"AppSandboxSHM", L"PCI\\VEN_1AF4&DEV_1110&SUBSYS_11001AF4&REV_01", L"AppSandboxSHM.sys" },
};

/* ---- paths ---- */

static void path_install(wchar_t out[MAX_PATH])
{
    UINT n = GetWindowsDirectoryW(out, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) wcscpy_s(out, MAX_PATH, L"C:\\Windows");
    wcscat_s(out, MAX_PATH, L"\\AppSandbox");
}

static void path_join(wchar_t out[MAX_PATH], const wchar_t *a, const wchar_t *b)
{
    swprintf_s(out, MAX_PATH, L"%s\\%s", a, b);
}

static void path_update(wchar_t out[MAX_PATH], const wchar_t *leaf)
{
    wchar_t install[MAX_PATH], update[MAX_PATH];
    path_install(install);
    path_join(update, install, L"update");
    if (leaf) path_join(out, update, leaf);
    else wcscpy_s(out, MAX_PATH, update);
}

/* ---- log ---- */

static void gu_log(const char *fmt, ...)
{
    wchar_t path[MAX_PATH];
    FILE *f;
    SYSTEMTIME st;
    va_list ap;
    path_update(path, L"update.log");
    if (_wfopen_s(&f, path, L"a") != 0 || !f) return;
    GetLocalTime(&st);
    fprintf(f, "[%04d-%02d-%02d %02d:%02d:%02d] ", st.wYear, st.wMonth, st.wDay,
            st.wHour, st.wMinute, st.wSecond);
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}

/* ---- small file helpers ---- */

BOOL guest_update_valid_id(const char *id)
{
    size_t i, n = id ? strlen(id) : 0;
    if (n != GUEST_UPDATE_ID_CAP - 1) return FALSE;
    for (i = 0; i < n; i++)
        if (!((id[i] >= '0' && id[i] <= '9') || (id[i] >= 'a' && id[i] <= 'f'))) return FALSE;
    return TRUE;
}

static BOOL file_exists(const wchar_t *path)
{
    DWORD a = GetFileAttributesW(path);
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

static BOOL write_text(const wchar_t *path, const char *text)
{
    FILE *f;
    if (_wfopen_s(&f, path, L"wb") != 0 || !f) return FALSE;
    fputs(text, f);
    return fclose(f) == 0;
}

static BOOL read_text(const wchar_t *path, char *out, size_t cap)
{
    FILE *f;
    size_t n;
    if (cap == 0) return FALSE;
    out[0] = '\0';
    if (_wfopen_s(&f, path, L"rb") != 0 || !f) return FALSE;
    n = fread(out, 1, cap - 1, f);
    fclose(f);
    out[n] = '\0';
    while (n && (out[n - 1] == '\r' || out[n - 1] == '\n' || out[n - 1] == ' ')) out[--n] = '\0';
    return TRUE;
}

static BOOL same_contents(const wchar_t *a, const wchar_t *b)
{
    HANDLE fa, fb;
    BOOL same = FALSE;
    LARGE_INTEGER sa, sb;
    static char ba[65536], bb[65536];
    fa = CreateFileW(a, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (fa == INVALID_HANDLE_VALUE) return FALSE;
    fb = CreateFileW(b, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (fb == INVALID_HANDLE_VALUE) { CloseHandle(fa); return FALSE; }
    if (GetFileSizeEx(fa, &sa) && GetFileSizeEx(fb, &sb) && sa.QuadPart == sb.QuadPart) {
        same = TRUE;
        for (;;) {
            DWORD ra = 0, rb = 0;
            if (!ReadFile(fa, ba, sizeof(ba), &ra, NULL) || !ReadFile(fb, bb, sizeof(bb), &rb, NULL) ||
                ra != rb || memcmp(ba, bb, ra) != 0) {
                same = FALSE;
                break;
            }
            if (ra == 0) break;   /* both at end of file */
        }
    }
    CloseHandle(fa);
    CloseHandle(fb);
    return same;
}

static void delete_tree(const wchar_t *dir)
{
    wchar_t pattern[MAX_PATH], child[MAX_PATH];
    WIN32_FIND_DATAW fd;
    HANDLE h;
    path_join(pattern, dir, L"*");
    h = FindFirstFileW(pattern, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
            path_join(child, dir, fd.cFileName);
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) delete_tree(child);
            else {
                SetFileAttributesW(child, FILE_ATTRIBUTE_NORMAL);
                DeleteFileW(child);
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryW(dir);
}

/* Copies source over target. A target that is in use (for example a DLL loaded by
   another process) is renamed out of the way first and deleted at the next restart. */
static BOOL replace_file(const wchar_t *source, const wchar_t *target)
{
    wchar_t aside[MAX_PATH];
    DWORD error;
    if (CopyFileW(source, target, FALSE)) return TRUE;
    error = GetLastError();
    if (error != ERROR_SHARING_VIOLATION && error != ERROR_ACCESS_DENIED && error != ERROR_USER_MAPPED_FILE) {
        gu_log("Copy %ls -> %ls failed (%lu).", source, target, error);
        return FALSE;
    }
    swprintf_s(aside, MAX_PATH, L"%s.old-%llu", target, (unsigned long long)GetTickCount64());
    if (!MoveFileExW(target, aside, MOVEFILE_REPLACE_EXISTING)) {
        gu_log("%ls is in use and can't be moved aside (%lu).", target, GetLastError());
        return FALSE;
    }
    MoveFileExW(aside, NULL, MOVEFILE_DELAY_UNTIL_REBOOT);
    if (!CopyFileW(source, target, FALSE)) {
        gu_log("Copy %ls -> %ls failed after moving the old file aside (%lu).", source, target, GetLastError());
        MoveFileExW(aside, target, MOVEFILE_REPLACE_EXISTING);
        return FALSE;
    }
    gu_log("%ls was in use; the old copy is deleted at the next restart.", target);
    return TRUE;
}

/* ---- staging and results (used by the running service) ---- */

BOOL guest_update_prepare_staging(wchar_t staging[MAX_PATH])
{
    wchar_t update[MAX_PATH], sub[MAX_PATH];
    path_update(update, NULL);
    path_update(staging, L"staging");
    CreateDirectoryW(update, NULL);
    delete_tree(staging);
    if (!CreateDirectoryW(staging, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) return FALSE;
    path_join(sub, staging, L"resources");
    if (!CreateDirectoryW(sub, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) return FALSE;
    path_join(sub, staging, L"drivers");
    if (!CreateDirectoryW(sub, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) return FALSE;
    return TRUE;
}

void guest_update_installed_id(char *out, size_t cap)
{
    wchar_t install[MAX_PATH], path[MAX_PATH];
    path_install(install);
    path_join(path, install, L"guest-package.id");
    if (!read_text(path, out, cap) || !guest_update_valid_id(out)) strcpy_s(out, cap, "none");
}

BOOL guest_update_take_result(char *out, size_t cap)
{
    wchar_t path[MAX_PATH];
    path_update(path, L"result.txt");
    if (!read_text(path, out, cap)) return FALSE;
    DeleteFileW(path);
    return out[0] != '\0';
}

/* ---- service control ---- */

static BOOL wait_service_state(SC_HANDLE svc, DWORD state, DWORD timeout_ms)
{
    ULONGLONG deadline = GetTickCount64() + timeout_ms;
    SERVICE_STATUS ss;
    for (;;) {
        if (!QueryServiceStatus(svc, &ss)) return FALSE;
        if (ss.dwCurrentState == state) return TRUE;
        if (GetTickCount64() >= deadline) return FALSE;
        Sleep(250);
    }
}

static BOOL stop_service(void)
{
    SC_HANDLE scm, svc;
    SERVICE_STATUS ss;
    BOOL ok;
    scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    if (!scm) { gu_log("OpenSCManager failed (%lu).", GetLastError()); return FALSE; }
    svc = OpenServiceW(scm, GU_SERVICE, SERVICE_STOP | SERVICE_QUERY_STATUS);
    if (!svc) { gu_log("OpenService failed (%lu).", GetLastError()); CloseServiceHandle(scm); return FALSE; }
    if (!ControlService(svc, SERVICE_CONTROL_STOP, &ss) && GetLastError() != ERROR_SERVICE_NOT_ACTIVE)
        gu_log("Stopping the service returned %lu.", GetLastError());
    ok = wait_service_state(svc, SERVICE_STOPPED, 60000);
    gu_log(ok ? "Service stopped." : "The service didn't stop within 60 seconds.");
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return ok;
}

static void start_service(void)
{
    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT), svc;
    if (!scm) return;
    svc = OpenServiceW(scm, GU_SERVICE, SERVICE_START);
    if (svc) {
        if (StartServiceW(svc, 0, NULL) || GetLastError() == ERROR_SERVICE_ALREADY_RUNNING)
            gu_log("Service started.");
        else
            gu_log("Starting the service failed (%lu).", GetLastError());
        CloseServiceHandle(svc);
    }
    CloseServiceHandle(scm);
}

/* Ends every process still running from %SystemRoot%\AppSandbox (outside update\),
   giving them a few seconds to exit on their own after the service stopped. */
static void stop_install_processes(void)
{
    wchar_t install[MAX_PATH], update[MAX_PATH];
    size_t install_len, update_len;
    int round;
    path_install(install);
    path_update(update, NULL);
    install_len = wcslen(install);
    update_len = wcslen(update);
    for (round = 0; round < 12; round++) {
        PROCESSENTRY32W pe;
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        int found = 0;
        if (snap == INVALID_HANDLE_VALUE) return;
        pe.dwSize = sizeof(pe);
        if (Process32FirstW(snap, &pe)) {
            do {
                wchar_t image[MAX_PATH];
                DWORD len = MAX_PATH;
                HANDLE p;
                if (pe.th32ProcessID == GetCurrentProcessId()) continue;
                p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pe.th32ProcessID);
                if (!p) continue;
                if (QueryFullProcessImageNameW(p, 0, image, &len) &&
                    !_wcsnicmp(image, install, install_len) && image[install_len] == L'\\' &&
                    !(!_wcsnicmp(image, update, update_len) && image[update_len] == L'\\')) {
                    found++;
                    if (round >= 8) {   /* about 4 seconds of grace */
                        gu_log("Ending %ls (process %lu).", image, pe.th32ProcessID);
                        TerminateProcess(p, 1);
                        WaitForSingleObject(p, 5000);
                    }
                }
                CloseHandle(p);
            } while (Process32NextW(snap, &pe));
        }
        CloseHandle(snap);
        if (!found) return;
        Sleep(500);
    }
}

/* ---- drivers ---- */

static BOOL device_present(const wchar_t *hardware_id)
{
    HDEVINFO devs = SetupDiGetClassDevsW(NULL, NULL, NULL, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    SP_DEVINFO_DATA info;
    DWORD i;
    BOOL found = FALSE;
    if (devs == INVALID_HANDLE_VALUE) return FALSE;
    info.cbSize = sizeof(info);
    for (i = 0; !found && SetupDiEnumDeviceInfo(devs, i, &info); i++) {
        wchar_t ids[2048];
        const wchar_t *id;
        if (!SetupDiGetDeviceRegistryPropertyW(devs, &info, SPDRP_HARDWAREID, NULL, (PBYTE)ids, sizeof(ids) - 4, NULL))
            continue;
        ids[ARRAYSIZE(ids) - 1] = ids[ARRAYSIZE(ids) - 2] = L'\0';
        for (id = ids; *id; id += wcslen(id) + 1)
            if (!_wcsicmp(id, hardware_id)) { found = TRUE; break; }
    }
    SetupDiDestroyDeviceInfoList(devs);
    return found;
}

static void trust_certificate(const wchar_t *cer)
{
    static const wchar_t *const stores[] = { L"Root", L"TrustedPublisher" };
    BYTE data[16384];
    DWORD size = 0;
    HANDLE f = CreateFileW(cer, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    size_t i;
    if (f == INVALID_HANDLE_VALUE) return;
    if (!ReadFile(f, data, sizeof(data), &size, NULL)) size = 0;
    CloseHandle(f);
    if (!size) return;
    for (i = 0; i < ARRAYSIZE(stores); i++) {
        HCERTSTORE store = CertOpenStore(CERT_STORE_PROV_SYSTEM_W, 0, 0,
                                         CERT_SYSTEM_STORE_LOCAL_MACHINE, stores[i]);
        if (!store) { gu_log("Opening the %ls certificate store failed (%lu).", stores[i], GetLastError()); continue; }
        if (!CertAddEncodedCertificateToStore(store, X509_ASN_ENCODING, data, size,
                                              CERT_STORE_ADD_REPLACE_EXISTING, NULL))
            gu_log("Adding %ls to %ls failed (%lu).", cer, stores[i], GetLastError());
        CertCloseStore(store, 0);
    }
}

static DWORD run_and_wait(const wchar_t *exe, const wchar_t *args, DWORD timeout_ms)
{
    wchar_t cmd[1024];
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    DWORD code = (DWORD)-1;
    swprintf_s(cmd, ARRAYSIZE(cmd), L"\"%s\" %s", exe, args);
    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    ZeroMemory(&pi, sizeof(pi));
    if (!CreateProcessW(exe, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        gu_log("Running %ls failed (%lu).", exe, GetLastError());
        return code;
    }
    if (WaitForSingleObject(pi.hProcess, timeout_ms) == WAIT_OBJECT_0) GetExitCodeProcess(pi.hProcess, &code);
    else gu_log("%ls didn't finish within %lu seconds.", exe, timeout_ms / 1000);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return code;
}

/* Updates the drivers whose staged catalog differs from the installed copy. Appends
   a short note about each driver that couldn't be updated to `note`. */
static void update_drivers(const wchar_t *staged_dir, const wchar_t *drivers_dir, char *note, size_t note_cap)
{
    static const wchar_t *const exts[] = { L"inf", L"cat", L"cer" };
    wchar_t devcon[MAX_PATH], staged_devcon[MAX_PATH];
    size_t d, e;
    CreateDirectoryW(drivers_dir, NULL);
    path_join(staged_devcon, staged_dir, L"devcon.exe");
    path_join(devcon, drivers_dir, L"devcon.exe");
    if (file_exists(staged_devcon) && !same_contents(staged_devcon, devcon)) replace_file(staged_devcon, devcon);

    for (d = 0; d < ARRAYSIZE(k_drivers); d++) {
        const GuDriver *drv = &k_drivers[d];
        wchar_t name[MAX_PATH], src[MAX_PATH], dst[MAX_PATH], inf[MAX_PATH], args[1024];
        DWORD code;
        swprintf_s(name, MAX_PATH, L"%s.cat", drv->name);
        path_join(src, staged_dir, name);
        path_join(dst, drivers_dir, name);
        if (!file_exists(src)) continue;
        if (same_contents(src, dst)) { gu_log("%ls is unchanged.", drv->name); continue; }
        if (!device_present(drv->hardware_id)) { gu_log("%ls has no device in this VM; skipped.", drv->name); continue; }

        path_join(src, staged_dir, drv->binary);
        path_join(dst, drivers_dir, drv->binary);
        if (!replace_file(src, dst)) goto failed;
        for (e = 0; e < ARRAYSIZE(exts); e++) {
            swprintf_s(name, MAX_PATH, L"%s.%s", drv->name, exts[e]);
            path_join(src, staged_dir, name);
            path_join(dst, drivers_dir, name);
            if (file_exists(src) && !replace_file(src, dst)) goto failed;
        }
        swprintf_s(name, MAX_PATH, L"%s.cer", drv->name);
        path_join(dst, drivers_dir, name);
        if (file_exists(dst)) trust_certificate(dst);

        swprintf_s(name, MAX_PATH, L"%s.inf", drv->name);
        path_join(inf, drivers_dir, name);
        swprintf_s(args, ARRAYSIZE(args), L"update \"%s\" \"%s\"", inf, drv->hardware_id);
        code = run_and_wait(devcon, args, 180000);
        if (code == 0 || code == 1) {   /* 1: updated, restart required */
            gu_log("%ls updated%s.", drv->name, code == 1 ? " (takes effect after a restart)" : "");
            if (code == 1) {
                size_t len = strlen(note);
                sprintf_s(note + len, note_cap - len, "%s%ls needs a restart", len ? "; " : "", drv->name);
            }
            continue;
        }
        gu_log("devcon update for %ls returned %lu.", drv->name, code);
    failed:
        {
            size_t len = strlen(note);
            sprintf_s(note + len, note_cap - len, "%s%ls wasn't updated", len ? "; " : "", drv->name);
        }
    }
}

/* ---- apply ---- */

static void write_result(const char *status, const char *id, const char *text)
{
    wchar_t path[MAX_PATH];
    char line[512];
    size_t i;
    sprintf_s(line, sizeof(line), "%s:%s:%s", status, id, text ? text : "");
    for (i = 0; line[i]; i++) if (line[i] == '\r' || line[i] == '\n') line[i] = ' ';
    path_update(path, L"result.txt");
    write_text(path, line);
    gu_log("Result: %s", line);
}

int guest_update_apply(const char *id)
{
    wchar_t install[MAX_PATH], staging[MAX_PATH], staged_res[MAX_PATH], staged_drv[MAX_PATH];
    wchar_t backup[MAX_PATH], package_file[MAX_PATH], package_backup[MAX_PATH], agent[MAX_PATH];
    BOOL had_file[ARRAYSIZE(k_files)] = { 0 }, copied[ARRAYSIZE(k_files)] = { 0 };
    char note[400] = "", message[256] = "";
    size_t i;
    DWORD code;

    path_install(install);
    path_update(staging, L"staging");
    path_join(staged_res, staging, L"resources");
    path_join(staged_drv, staging, L"drivers");
    path_update(backup, L"backup");
    path_join(package_file, install, L"guest-package.id");
    path_join(package_backup, backup, L"guest-package.id");
    path_join(agent, install, L"" ASB_WIN_GUEST_SERVICE_EXE);

    gu_log("==== Applying Guest Add-on package %s", id ? id : "(none)");
    if (!guest_update_valid_id(id)) { gu_log("Invalid package id."); return 2; }
    for (i = 0; i < ARRAYSIZE(k_files); i++) {
        wchar_t src[MAX_PATH];
        path_join(src, staged_res, k_files[i]);
        if (!file_exists(src)) {
            sprintf_s(message, sizeof(message), "the update is missing %ls", k_files[i]);
            write_result("error", id, message);
            return 3;
        }
    }

    if (!stop_service()) {
        start_service();
        write_result("error", id, "the AppSandboxAgent service didn't stop");
        return 4;
    }
    stop_install_processes();

    delete_tree(backup);
    CreateDirectoryW(backup, NULL);
    if (file_exists(package_file)) CopyFileW(package_file, package_backup, FALSE);

    for (i = 0; i < ARRAYSIZE(k_files); i++) {
        wchar_t src[MAX_PATH], dst[MAX_PATH], keep[MAX_PATH];
        path_join(src, staged_res, k_files[i]);
        path_join(dst, install, k_files[i]);
        path_join(keep, backup, k_files[i]);
        had_file[i] = file_exists(dst);
        if (had_file[i] && !CopyFileW(dst, keep, FALSE)) {
            sprintf_s(message, sizeof(message), "backing up %ls failed (%lu)", k_files[i], GetLastError());
            goto rollback;
        }
        if (!replace_file(src, dst)) {
            sprintf_s(message, sizeof(message), "replacing %ls failed", k_files[i]);
            goto rollback;
        }
        copied[i] = TRUE;
        gu_log("Installed %ls.", k_files[i]);
    }

    {
        wchar_t drivers[MAX_PATH];
        path_join(drivers, install, L"drivers");
        update_drivers(staged_drv, drivers, note, sizeof(note));
    }

    /* Record the outcome before the service starts, so it is there to report. */
    {
        char line[GUEST_UPDATE_ID_CAP + 2];
        sprintf_s(line, sizeof(line), "%s\n", id);
        write_text(package_file, line);
    }
    write_result("ok", id, note);

    code = run_and_wait(agent, L"--install", 120000);
    if (code == 0) {
        gu_log("Update complete.");
        return 0;
    }
    sprintf_s(message, sizeof(message), "the updated service didn't start (appsandbox-agent --install returned %lu)", code);
    stop_service();
    stop_install_processes();

rollback:
    gu_log("Rolling back: %s", message);
    for (i = 0; i < ARRAYSIZE(k_files); i++) {
        wchar_t dst[MAX_PATH], keep[MAX_PATH];
        if (!copied[i]) continue;
        path_join(dst, install, k_files[i]);
        path_join(keep, backup, k_files[i]);
        if (had_file[i]) replace_file(keep, dst);
        else DeleteFileW(dst);
    }
    if (file_exists(package_backup)) CopyFileW(package_backup, package_file, FALSE);
    else DeleteFileW(package_file);
    write_result("error", id, message);
    start_service();
    return 5;
}
