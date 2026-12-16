/*
 * Host side of the Guest Add-on update (guest side: tools/agent/guest_update.h).
 *
 * Every non-template Windows VM starts with two read-only Plan9 shares: this host's
 * resources\ and drivers\ folders (hcs_vm.c). asb_vm_guest_update fingerprints the
 * files the guest installs from them (the "package") and sends the running agent
 * "guest_update:<package>". The agent copies the shares into the guest, starts its
 * updater, and the service restarts. The restarted agent reports the installed
 * package, which completes the update.
 */

#include <windows.h>
#include <bcrypt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "asb_core.h"
#include "asb_events.h"
#include "guest_update_host.h"
#include "vm_agent.h"
#include "ui.h"
#include "../../tools/provision/win_provision.h"

#pragma comment(lib, "bcrypt.lib")

#define GUEST_UPDATE_TIMEOUT_MS (20ull * 60 * 1000)
#define MAX_DRIVER_FILES 128

#define GUEST_FILE(name) L##name,
static const wchar_t *const k_guest_files[] = {
    L"" ASB_WIN_GUEST_SERVICE_EXE, ASB_WIN_GUEST_HELPERS(GUEST_FILE)
};
#undef GUEST_FILE

/* ---- package fingerprint ---- */

static BOOL hash_file(BCRYPT_HASH_HANDLE hash, const wchar_t *dir, const wchar_t *name)
{
    wchar_t path[MAX_PATH];
    static BYTE buffer[1 << 16];
    HANDLE f;
    DWORD read;
    BOOL ok = TRUE;
    swprintf_s(path, MAX_PATH, L"%s\\%s", dir, name);
    f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (f == INVALID_HANDLE_VALUE) return FALSE;
    if (BCryptHashData(hash, (PUCHAR)name, (ULONG)((wcslen(name) + 1) * sizeof(wchar_t)), 0) != 0) ok = FALSE;
    while (ok && ReadFile(f, buffer, sizeof(buffer), &read, NULL) && read > 0)
        if (BCryptHashData(hash, buffer, read, 0) != 0) ok = FALSE;
    CloseHandle(f);
    return ok;
}

static int compare_names(const void *a, const void *b)
{
    return _wcsicmp((const wchar_t *)a, (const wchar_t *)b);
}

/* The package is the first 16 bytes of a SHA-256 over the Guest Add-on files in
   resources\ and every file in drivers\, as 32 lowercase hex digits. */
static BOOL compute_package(char out[40])
{
    static SRWLOCK lock = SRWLOCK_INIT;   /* hash_file's buffer is shared */
    wchar_t resources[MAX_PATH], drivers[MAX_PATH], pattern[MAX_PATH];
    wchar_t (*names)[MAX_PATH] = NULL;
    BCRYPT_ALG_HANDLE alg = NULL;
    BCRYPT_HASH_HANDLE hash = NULL;
    UCHAR digest[32];
    WIN32_FIND_DATAW fd;
    HANDLE h;
    size_t i, count = 0;
    BOOL ok = FALSE;

    AcquireSRWLockExclusive(&lock);

    if (!hcs_guest_update_dirs(resources, drivers)) goto done;
    names = calloc(MAX_DRIVER_FILES, sizeof(*names));
    if (!names) goto done;
    swprintf_s(pattern, MAX_PATH, L"%s\\*", drivers);
    h = FindFirstFileW(pattern, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && count < MAX_DRIVER_FILES)
                wcscpy_s(names[count++], MAX_PATH, fd.cFileName);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    qsort(names, count, sizeof(*names), compare_names);

    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, 0) != 0 ||
        BCryptCreateHash(alg, &hash, NULL, 0, NULL, 0, 0) != 0) goto done;
    for (i = 0; i < ARRAYSIZE(k_guest_files); i++)
        if (!hash_file(hash, resources, k_guest_files[i])) {
            ui_log(L"Guest Add-on update: %s\\%s is missing.", resources, k_guest_files[i]);
            goto done;
        }
    for (i = 0; i < count; i++)
        if (!hash_file(hash, drivers, names[i])) goto done;
    if (BCryptFinishHash(hash, digest, sizeof(digest), 0) != 0) goto done;
    for (i = 0; i < 16; i++) sprintf_s(out + i * 2, 40 - i * 2, "%02x", digest[i]);
    ok = TRUE;

done:
    if (hash) BCryptDestroyHash(hash);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    free(names);
    ReleaseSRWLockExclusive(&lock);
    return ok;
}

/* ---- state ---- */

static BOOL is_active(VmInstance *vm)
{
    LONG s = InterlockedCompareExchange(&vm->guest_update_state, 0, 0);
    return s == HCS_GUEST_UPDATE_PENDING || s == HCS_GUEST_UPDATE_COPYING || s == HCS_GUEST_UPDATE_INSTALLING;
}

static void finish(VmInstance *vm, LONG state, const char *message)
{
    strncpy_s(vm->guest_update_message, sizeof(vm->guest_update_message), message ? message : "", _TRUNCATE);
    InterlockedExchange(&vm->guest_update_state, state);
    if (state == HCS_GUEST_UPDATE_FAILED)
        ui_log(L"Guest Add-on update failed for \"%s\": %S", vm->name, vm->guest_update_message);
    else if (state == HCS_GUEST_UPDATE_SUCCEEDED)
        ui_log(L"Guest Add-on updated for \"%s\" (package %S).", vm->name, vm->guest_update_target);
    asb_events_changed();
}

/* Fails an update the VM can no longer finish. */
static void expire(VmInstance *vm)
{
    if (!is_active(vm)) return;
    if (!vm->running)
        finish(vm, HCS_GUEST_UPDATE_FAILED, "The VM stopped before the update finished.");
    else if (GetTickCount64() - vm->guest_update_started > GUEST_UPDATE_TIMEOUT_MS)
        finish(vm, HCS_GUEST_UPDATE_FAILED, "The guest didn't finish the update within 20 minutes.");
}

/* Splits "<id>:<text>" in place; returns the text, or NULL if the id isn't the target. */
static const char *for_target(VmInstance *vm, char *rest)
{
    char *colon = strchr(rest, ':');
    if (colon) *colon++ = '\0';
    if (!vm->guest_update_target[0] || strcmp(rest, vm->guest_update_target) != 0) return NULL;
    return colon ? colon : "";
}

BOOL guest_update_on_agent_message(VmInstance *vm, const char *line)
{
    char copy[256];
    const char *text;
    if (strncmp(line, "guest_", 6) != 0) return FALSE;
    strncpy_s(copy, sizeof(copy), line, _TRUNCATE);

    if (!strncmp(copy, "guest_package:", 14)) {
        strncpy_s(vm->guest_package, sizeof(vm->guest_package), copy + 14, _TRUNCATE);
        if (is_active(vm) && !strcmp(vm->guest_package, vm->guest_update_target))
            finish(vm, HCS_GUEST_UPDATE_SUCCEEDED, "");
        else
            asb_events_changed();
        return TRUE;
    }
    if (!strncmp(copy, "guest_update_progress:", 22)) {
        if (is_active(vm)) {
            if (!strcmp(copy + 22, "copying")) InterlockedExchange(&vm->guest_update_state, HCS_GUEST_UPDATE_COPYING);
            else if (!strcmp(copy + 22, "installing")) InterlockedExchange(&vm->guest_update_state, HCS_GUEST_UPDATE_INSTALLING);
            ui_log(L"Guest Add-on update for \"%s\": %S", vm->name, copy + 22);
            asb_events_changed();
        }
        return TRUE;
    }
    if (!strncmp(copy, "guest_update_failed:", 20)) {
        if ((text = for_target(vm, copy + 20)) != NULL && is_active(vm))
            finish(vm, HCS_GUEST_UPDATE_FAILED, text);
        return TRUE;
    }
    if (!strncmp(copy, "guest_update_result:", 20)) {
        /* "ok:<id>:<note>" or "error:<id>:<message>", once after the service restarts. */
        char *rest = copy + 20, *colon = strchr(rest, ':');
        BOOL ok = !strncmp(rest, "ok:", 3);
        if (!colon) return TRUE;
        text = for_target(vm, colon + 1);
        if (text && (is_active(vm) || InterlockedCompareExchange(&vm->guest_update_state, 0, 0) == HCS_GUEST_UPDATE_SUCCEEDED))
            finish(vm, ok ? HCS_GUEST_UPDATE_SUCCEEDED : HCS_GUEST_UPDATE_FAILED, text);
        return TRUE;
    }
    return FALSE;
}

/* ---- public API ---- */

ASB_API HRESULT asb_vm_guest_update(AsbVm vm, char package[40], BOOL *up_to_date)
{
    VmInstance *inst = asb_vm_instance(vm);
    char id[40], cmd[64], rsp[256] = "";

    if (up_to_date) *up_to_date = FALSE;
    if (package) package[0] = '\0';
    if (!inst || inst->is_template || _wcsicmp(inst->os_type, L"Windows"))
        return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
    if (!inst->running || !inst->agent_online || inst->shutdown_requested)
        return HRESULT_FROM_WIN32(ERROR_NOT_READY);
    if (!inst->guest_update_shared)
        return HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
    expire(inst);
    if (is_active(inst))
        return HRESULT_FROM_WIN32(ERROR_BUSY);
    if (!compute_package(id))
        return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
    if (package) strcpy_s(package, 40, id);

    strcpy_s(inst->guest_update_target, sizeof(inst->guest_update_target), id);
    if (!strcmp(inst->guest_package, id)) {
        if (up_to_date) *up_to_date = TRUE;
        finish(inst, HCS_GUEST_UPDATE_SUCCEEDED, "");
        return S_OK;
    }
    inst->guest_update_message[0] = '\0';
    inst->guest_update_started = GetTickCount64();
    InterlockedExchange(&inst->guest_update_state, HCS_GUEST_UPDATE_PENDING);
    asb_events_changed();
    ui_log(L"Updating the Guest Add-on in \"%s\" to package %S.", inst->name, id);

    sprintf_s(cmd, sizeof(cmd), "guest_update:%s", id);
    if (vm_agent_send(inst, cmd, rsp, sizeof(rsp), 15000)) return S_OK;
    if (!strcmp(rsp, "error:unknown")) {
        finish(inst, HCS_GUEST_UPDATE_FAILED,
               "This VM's Guest Add-on is too old to update itself. Update it by hand once (see VM-UPGRADE.md).");
        return HRESULT_FROM_WIN32(ERROR_REVISION_MISMATCH);
    }
    if (!strcmp(rsp, "error:busy")) {
        finish(inst, HCS_GUEST_UPDATE_FAILED, "The guest is already installing an update.");
        return HRESULT_FROM_WIN32(ERROR_BUSY);
    }
    finish(inst, HCS_GUEST_UPDATE_FAILED, rsp[0] ? rsp : "The guest agent didn't answer the update request.");
    return E_FAIL;
}

ASB_API BOOL asb_vm_guest_update_status(AsbVm vm, AsbGuestUpdateStatus *out)
{
    VmInstance *inst = asb_vm_instance(vm);
    memset(out, 0, sizeof(*out));
    if (!inst || inst->is_template || _wcsicmp(inst->os_type, L"Windows")) return FALSE;
    expire(inst);
    out->state = (int)InterlockedCompareExchange(&inst->guest_update_state, 0, 0);
    out->available = inst->running && inst->guest_update_shared;
    strcpy_s(out->installed, sizeof(out->installed), inst->guest_package);
    strcpy_s(out->target, sizeof(out->target), inst->guest_update_target);
    strcpy_s(out->message, sizeof(out->message), inst->guest_update_message);
    return TRUE;
}
