/*
 * KernelFlirt - TCP Relay Agent
 * main.c - Runs on the VM, proxies IOCTL calls from the network to the local driver.
 *
 * Architecture:
 *   The relay accepts TWO TCP connections from the UI:
 *     1. CMD channel  (first connection)  - normal IOCTLs (read memory, enum threads, etc.)
 *     2. DBG channel  (second connection) - debug event IOCTLs (WAIT_DEBUG_EVENT, CONTINUE)
 *
 *   The CMD channel dispatches every incoming request to a thread pool worker;
 *   the DBG channel is processed synchronously (see DbgChannelThread).
 *   CMD responses are written whole under a per-channel CRITICAL_SECTION, but
 *   workers may finish out of order — the protocol has no request id, so a
 *   client must keep at most one request in flight per channel (both C#
 *   clients do: SendIoctl* holds a lock across send + receive).
 *
 * Wire protocol (little-endian, same on both channels):
 *   Request:  [uint32 ioctl_code][uint32 input_size][byte[input_size] input_data]
 *   Response: [uint32 success(1/0)][uint32 win32_error][uint32 output_size][byte[output_size] output_data]
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>
#include <windows.h>
#include <tlhelp32.h>
#include <winioctl.h>
#include "../../include/kf_shared.h"

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "shlwapi.lib")

#define KF_RELAY_PORT       31337
#define KF_MAX_BUFFER       (4 * 1024 * 1024)  /* 4MB max IOCTL buffer */
#define KF_DEVICE_PATH      "\\\\.\\KernelFlirt"

/* Pseudo-IOCTL codes handled by relay (must match kf_shared.h) */
#define KF_PSEUDO_LIST_DRIVES     CTL_CODE(0x00008000, 0x900, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define KF_PSEUDO_LIST_DIRECTORY  CTL_CODE(0x00008000, 0x901, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define KF_PSEUDO_CREATE_PROCESS  CTL_CODE(0x00008000, 0x902, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define KF_PSEUDO_LOAD_DRIVER     CTL_CODE(0x00008000, 0x903, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define KF_PSEUDO_UNLOAD_DRIVER   CTL_CODE(0x00008000, 0x904, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define KF_PSEUDO_START_DRIVER    CTL_CODE(0x00008000, 0x905, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define KF_PSEUDO_READ_FILE       CTL_CODE(0x00008000, 0x906, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define KF_PSEUDO_WRITE_FILE      CTL_CODE(0x00008000, 0x907, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define KF_PSEUDO_DELETE_PATH     CTL_CODE(0x00008000, 0x908, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define KF_PSEUDO_CREATE_DIR      CTL_CODE(0x00008000, 0x909, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define KF_PSEUDO_RENAME_PATH     CTL_CODE(0x00008000, 0x90A, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define KF_PSEUDO_STOP_SERVICE    CTL_CODE(0x00008000, 0x90B, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define KF_PSEUDO_START_SERVICE   CTL_CODE(0x00008000, 0x90C, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define KF_PSEUDO_QUERY_SVC_PID   CTL_CODE(0x00008000, 0x90D, METHOD_BUFFERED, FILE_ANY_ACCESS)

static HANDLE g_hDeviceCmd = INVALID_HANDLE_VALUE;  /* CMD channel handle */
static HANDLE g_hDeviceDbg = INVALID_HANDLE_VALUE;  /* DBG channel handle */

/* Watches a created process and reports its exit code (param = process handle, owned by the watcher) */
static DWORD WINAPI ChildExitWatcher(LPVOID param);

static HANDLE OpenOneHandle(const char *label)
{
    HANDLE h = CreateFileA(
        KF_DEVICE_PATH,
        GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        NULL, OPEN_EXISTING, 0, NULL);

    if (h == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        printf("[!] Failed to open %s for %s: %lu\n", KF_DEVICE_PATH, label, err);
        if (err == ERROR_ACCESS_DENIED)
            printf("[!] The driver accepts only elevated (Administrator) clients - run KfRelay as Administrator\n");
    } else {
        printf("[+] Driver handle opened (%s)\n", label);
    }
    return h;
}

static BOOL OpenDriver(void)
{
    g_hDeviceCmd = OpenOneHandle("cmd");
    if (g_hDeviceCmd == INVALID_HANDLE_VALUE) return FALSE;

    g_hDeviceDbg = OpenOneHandle("dbg");
    if (g_hDeviceDbg == INVALID_HANDLE_VALUE) {
        CloseHandle(g_hDeviceCmd);
        g_hDeviceCmd = INVALID_HANDLE_VALUE;
        return FALSE;
    }
    return TRUE;
}

static void CloseDriver(void)
{
    if (g_hDeviceCmd != INVALID_HANDLE_VALUE) {
        CloseHandle(g_hDeviceCmd);
        g_hDeviceCmd = INVALID_HANDLE_VALUE;
    }
    if (g_hDeviceDbg != INVALID_HANDLE_VALUE) {
        CloseHandle(g_hDeviceDbg);
        g_hDeviceDbg = INVALID_HANDLE_VALUE;
    }
}

/* Send IOCTL_KF_RESET to driver — removes all BPs, hooks, unblocks threads */
static void ResetDriver(void)
{
    if (g_hDeviceCmd != INVALID_HANDLE_VALUE) {
        DWORD bytesReturned = 0;
        BOOL ok = DeviceIoControl(g_hDeviceCmd, IOCTL_KF_RESET,
                                   NULL, 0, NULL, 0, &bytesReturned, NULL);
        printf("[*] Driver reset: %s\n", ok ? "OK" : "FAILED");
    }
}

/* Read exactly n bytes from socket. Returns FALSE on error/disconnect. */
static BOOL RecvAll(SOCKET s, void *buf, int len)
{
    char *p = (char *)buf;
    int remaining = len;
    while (remaining > 0) {
        int n = recv(s, p, remaining, 0);
        if (n <= 0) return FALSE;
        p += n;
        remaining -= n;
    }
    return TRUE;
}

/* Send exactly n bytes. Returns FALSE on error. */
static BOOL SendAll(SOCKET s, const void *buf, int len)
{
    const char *p = (const char *)buf;
    int remaining = len;
    while (remaining > 0) {
        int n = send(s, p, remaining, 0);
        if (n <= 0) return FALSE;
        p += n;
        remaining -= n;
    }
    return TRUE;
}

/* ── Relay-handled pseudo-IOCTLs ── */

static BOOL HandleListDrives(BYTE **ppOut, DWORD *pOutSize)
{
    DWORD mask = GetLogicalDrives();
    if (!mask) return FALSE;

    int count = 0;
    for (int i = 0; i < 26; i++)
        if (mask & (1 << i)) count++;

    DWORD totalSize = (DWORD)(count * sizeof(KF_DRIVE_ENTRY));
    KF_DRIVE_ENTRY *entries = (KF_DRIVE_ENTRY *)calloc(count, sizeof(KF_DRIVE_ENTRY));
    if (!entries) return FALSE;

    int idx = 0;
    for (int i = 0; i < 26; i++) {
        if (!(mask & (1 << i))) continue;

        entries[idx].Letter = 'A' + (char)i;
        entries[idx].Padding[0] = 0;
        entries[idx].Padding[1] = 0;
        entries[idx].Padding[2] = 0;

        WCHAR root[4] = { L'A' + i, L':', L'\\', 0 };
        entries[idx].DriveType = GetDriveTypeW(root);

        WCHAR label[64] = {0};
        GetVolumeInformationW(root, label, 64, NULL, NULL, NULL, NULL, 0);
        wcsncpy(entries[idx].Label, label, 63);

        idx++;
    }

    *ppOut = (BYTE *)entries;
    *pOutSize = totalSize;
    return TRUE;
}

static BOOL HandleListDirectory(BYTE *inputBuf, DWORD inputSize, BYTE **ppOut, DWORD *pOutSize)
{
    if (!inputBuf || inputSize < 4) return FALSE;

    WCHAR *path = (WCHAR *)inputBuf;
    int maxChars = inputSize / sizeof(WCHAR);
    path[maxChars - 1] = L'\0';

    WCHAR searchPath[MAX_PATH + 4];
    wcsncpy(searchPath, path, MAX_PATH);
    searchPath[MAX_PATH - 1] = L'\0';
    size_t len = wcslen(searchPath);
    if (len > 0 && searchPath[len - 1] != L'\\')
        wcscat(searchPath, L"\\");
    wcscat(searchPath, L"*");

    WIN32_FIND_DATAW fd;
    HANDLE hFind = FindFirstFileW(searchPath, &fd);
    if (hFind == INVALID_HANDLE_VALUE) return FALSE;

    int count = 0;
    KF_DIR_ENTRY *entries = NULL;
    DWORD capacity = 256;
    entries = (KF_DIR_ENTRY *)calloc(capacity, sizeof(KF_DIR_ENTRY));
    if (!entries) { FindClose(hFind); return FALSE; }

    do {
        if (wcscmp(fd.cFileName, L".") == 0) continue;
        if (wcscmp(fd.cFileName, L"..") == 0) continue;

        if ((DWORD)count >= capacity) {
            capacity *= 2;
            KF_DIR_ENTRY *tmp = (KF_DIR_ENTRY *)realloc(entries, capacity * sizeof(KF_DIR_ENTRY));
            if (!tmp) { free(entries); FindClose(hFind); return FALSE; }
            entries = tmp;
        }

        memset(&entries[count], 0, sizeof(KF_DIR_ENTRY));
        entries[count].IsDirectory = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? 1 : 0;
        entries[count].Attributes = fd.dwFileAttributes;
        entries[count].FileSize = ((ULONGLONG)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
        entries[count].LastWriteTime = ((ULONGLONG)fd.ftLastWriteTime.dwHighDateTime << 32)
                                     | fd.ftLastWriteTime.dwLowDateTime;
        wcsncpy(entries[count].Name, fd.cFileName, 259);
        count++;
    } while (FindNextFileW(hFind, &fd));

    FindClose(hFind);

    if (count == 0) {
        free(entries);
        *ppOut = NULL;
        *pOutSize = 0;
        return TRUE;
    }

    *ppOut = (BYTE *)entries;
    *pOutSize = (DWORD)(count * sizeof(KF_DIR_ENTRY));
    return TRUE;
}

/* Background thread: waits for child process to exit and prints exit code */
static DWORD WINAPI ChildExitWatcher(LPVOID param)
{
    /* The handle is passed in and owned by this thread: a global handle would be
       closed/replaced by the next CREATE_PROCESS while we are still waiting on it. */
    HANDLE h = (HANDLE)param;
    if (!h) return 0;
    DWORD pid = GetProcessId(h);

    WaitForSingleObject(h, INFINITE);

    DWORD exitCode = 0;
    GetExitCodeProcess(h, &exitCode);
    printf("[dbg] Process %lu exited with code: %lu (0x%lX)\n", pid, exitCode, exitCode);
    CloseHandle(h);
    return 0;
}

static BOOL HandleCreateProcess(BYTE *inputBuf, DWORD inputSize, BYTE **ppOut, DWORD *pOutSize)
{
    if (!inputBuf || inputSize < 4) return FALSE;

    WCHAR *exePath = (WCHAR *)inputBuf;
    int maxChars = inputSize / sizeof(WCHAR);
    exePath[maxChars - 1] = L'\0';

    STARTUPINFOW si = {0};
    PROCESS_INFORMATION pi = {0};
    si.cb = sizeof(si);

    /* Disable Application Compatibility shims (aclayers.dll) for the child.
       aclayers hooks HeapAlloc/HeapSize/HeapReAlloc which breaks IAT resolution. */
    SetEnvironmentVariableW(L"__COMPAT_LAYER", L"");

    BOOL ok = CreateProcessW(
        exePath, NULL, NULL, NULL, FALSE,
        CREATE_SUSPENDED,
        NULL, NULL, &si, &pi);

    /* Restore: remove __COMPAT_LAYER from our own environment */
    SetEnvironmentVariableW(L"__COMPAT_LAYER", NULL);

    if (!ok) {
        printf("[relay] CreateProcess failed: %lu\n", GetLastError());
        return FALSE;
    }

    printf("[relay] Created PID=%lu TID=%lu (suspended)\n",
           pi.dwProcessId, pi.dwThreadId);

    /* Query ImageBase from PEB */
    ULONG64 imageBase = 0;
    {
        typedef LONG (NTAPI *NtQIP_t)(HANDLE, ULONG, PVOID, ULONG, PULONG);
        typedef struct {
            LONG Stat; LONG P0; PVOID Peb; ULONG_PTR Aff;
            LONG Prio; LONG P1; ULONG_PTR Pid; ULONG_PTR Inh;
        } PBI;
        NtQIP_t pNtQIP = (NtQIP_t)GetProcAddress(GetModuleHandleA("ntdll.dll"),
                                                    "NtQueryInformationProcess");
        if (pNtQIP) {
            PBI pbi = {0}; ULONG rl = 0;
            if (pNtQIP(pi.hProcess, 0, &pbi, sizeof(pbi), &rl) == 0) {
                SIZE_T br = 0;
                ReadProcessMemory(pi.hProcess, (BYTE *)pbi.Peb + 0x10,
                                  &imageBase, sizeof(imageBase), &br);
                printf("[relay] ImageBase = 0x%llX\n", imageBase);
            }
        }
    }

    /* Patch entry point with 0xCC (INT3) so the loader can fully finish
     * running (TLS callbacks, DllMain, import resolution) and only *then*
     * trip our debug hook on the first byte of the real entry. This is
     * substantially more reliable than patching EB FE in memory after
     * CreateProcessSuspended — ReadProcessMemory works here because we're
     * the parent that just created the process, and WPM on an image-mapped
     * page triggers a COW fault that the kernel resolves synchronously. */
    ULONG64 epAddr = 0;
    UCHAR   epOrigBytes[2] = {0, 0};
    UCHAR   epPatchBytes = 0;
    UCHAR   epIs32Bit = 0;
    if (imageBase) {
        SIZE_T br = 0;
        IMAGE_DOS_HEADER dos;
        if (ReadProcessMemory(pi.hProcess, (LPCVOID)imageBase, &dos, sizeof(dos), &br)
            && dos.e_magic == IMAGE_DOS_SIGNATURE) {
            IMAGE_NT_HEADERS64 nt;
            if (ReadProcessMemory(pi.hProcess,
                                  (LPCVOID)((BYTE*)imageBase + dos.e_lfanew),
                                  &nt, sizeof(nt), &br)
                && nt.Signature == IMAGE_NT_SIGNATURE)
            {
                DWORD entryRva = 0;
                if (nt.OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
                    entryRva = nt.OptionalHeader.AddressOfEntryPoint;
                } else {
                    epIs32Bit = 1;
                    IMAGE_NT_HEADERS32 nt32;
                    if (ReadProcessMemory(pi.hProcess,
                                          (LPCVOID)((BYTE*)imageBase + dos.e_lfanew),
                                          &nt32, sizeof(nt32), &br))
                        entryRva = nt32.OptionalHeader.AddressOfEntryPoint;
                }
                if (entryRva) {
                    epAddr = imageBase + entryRva;
                    /* Always use EB FE (2-byte spin loop) for both 32- and
                     * 64-bit targets. INT3 (0xCC) gets eaten by Windows 10's
                     * optimized exception dispatch before our kernel hook can
                     * see it, causing the target to terminate with
                     * STATUS_BREAKPOINT. Spinning is ugly but works everywhere:
                     * the UI polls the thread IP, suspends when it reaches
                     * entry, then restores the original 2 bytes. */
                    SIZE_T patchLen = 2u;
                    UCHAR orig[2] = {0, 0};
                    if (ReadProcessMemory(pi.hProcess, (LPCVOID)epAddr, orig, patchLen, &br)
                        && br == patchLen)
                    {
                        DWORD oldProt = 0;
                        if (VirtualProtectEx(pi.hProcess, (LPVOID)epAddr, patchLen,
                                             PAGE_EXECUTE_READWRITE, &oldProt))
                        {
                            UCHAR patch[2] = { 0xEB, 0xFE };
                            if (WriteProcessMemory(pi.hProcess, (LPVOID)epAddr,
                                                   patch, patchLen, &br) && br == patchLen)
                            {
                                epOrigBytes[0] = orig[0];
                                epOrigBytes[1] = orig[1];
                                epPatchBytes   = (UCHAR)patchLen;
                                FlushInstructionCache(pi.hProcess, (LPCVOID)epAddr, patchLen);
                                printf("[relay] Entry 0x%llX patched: %02X %02X -> EB FE (%s)\n",
                                       epAddr, orig[0], orig[1],
                                       epIs32Bit ? "32-bit" : "64-bit");
                            } else {
                                printf("[relay] WriteProcessMemory(entry) failed: %lu\n", GetLastError());
                            }
                            DWORD _tmp = 0;
                            VirtualProtectEx(pi.hProcess, (LPVOID)epAddr, patchLen, oldProt, &_tmp);
                        } else {
                            printf("[relay] VirtualProtectEx(entry) failed: %lu\n", GetLastError());
                        }
                    }
                }
            }
        }
    }

    CloseHandle(pi.hThread);

    /* Background thread to watch for process exit; it takes ownership of hProcess */
    {
        HANDLE hWatch = CreateThread(NULL, 0, ChildExitWatcher, pi.hProcess, 0, NULL);
        if (hWatch) CloseHandle(hWatch);
        else        CloseHandle(pi.hProcess);
    }

    KF_CREATE_PROCESS_OUT *out = (KF_CREATE_PROCESS_OUT *)calloc(1, sizeof(KF_CREATE_PROCESS_OUT));
    if (!out) return FALSE;
    out->ProcessId            = pi.dwProcessId;
    out->ThreadId             = pi.dwThreadId;
    out->ImageBase            = imageBase;
    out->EntryPointAddress    = epAddr;
    out->EntryOriginalBytes[0] = epOrigBytes[0];
    out->EntryOriginalBytes[1] = epOrigBytes[1];
    out->EntryPatchBytes      = epPatchBytes;
    out->EntryIs32Bit         = epIs32Bit;

    *ppOut = (BYTE *)out;
    *pOutSize = sizeof(KF_CREATE_PROCESS_OUT);
    return TRUE;
}

/* ── Driver load/unload via SCM ── */

/* Background thread: calls StartServiceA (may block if driver hits INT3) */
typedef struct _START_DRIVER_CTX {
    char serviceName[64];
} START_DRIVER_CTX;

static DWORD WINAPI StartDriverThread(LPVOID param)
{
    START_DRIVER_CTX *ctx = (START_DRIVER_CTX *)param;
    SC_HANDLE scm = OpenSCManagerA(NULL, NULL, SC_MANAGER_CONNECT);
    if (scm) {
        SC_HANDLE svc = OpenServiceA(scm, ctx->serviceName, SERVICE_START);
        if (svc) {
            if (!StartServiceA(svc, 0, NULL)) {
                DWORD err = GetLastError();
                if (err != ERROR_SERVICE_ALREADY_RUNNING)
                    printf("[relay] StartService('%s') failed: %lu\n", ctx->serviceName, err);
            } else {
                printf("[relay] Driver '%s' started (DriverEntry returned)\n", ctx->serviceName);
            }
            CloseServiceHandle(svc);
        } else {
            printf("[relay] OpenService('%s') failed: %lu\n", ctx->serviceName, GetLastError());
        }
        CloseServiceHandle(scm);
    }
    free(ctx);
    return 0;
}

/* ── Service start (background thread, same pattern as StartDriverThread) ── */

/* Forward declarations for deferred cleanup (defined below) */
typedef struct _PENDING_RESTORE {
    char filePath[MAX_PATH];       /* patched copy to delete */
    ULONG fileOffset;              /* 0 = delete file mode, nonzero = byte-patch mode */
    UCHAR originalByte;
    DWORD targetPid;
    BOOL active;
    /* Service ImagePath restore */
    char serviceName[64];
    char origImagePath[2048];
} PENDING_RESTORE;

static PENDING_RESTORE g_pendingRestore = {0};
static DWORD WINAPI DeferredRestoreThread(LPVOID param);

typedef struct _START_SERVICE_CTX {
    char serviceName[64];
} START_SERVICE_CTX;

static DWORD WINAPI StartServiceThread(LPVOID param)
{
    START_SERVICE_CTX *ctx = (START_SERVICE_CTX *)param;
    SC_HANDLE scm = OpenSCManagerA(NULL, NULL, SC_MANAGER_CONNECT);
    if (scm) {
        SC_HANDLE svc = OpenServiceA(scm, ctx->serviceName,
                                      SERVICE_START | SERVICE_QUERY_STATUS);
        if (svc) {
            if (!StartServiceA(svc, 0, NULL)) {
                DWORD err = GetLastError();
                if (err != ERROR_SERVICE_ALREADY_RUNNING)
                    printf("[relay] StartServiceA('%s') failed: %lu\n",
                           ctx->serviceName, err);
            } else {
                printf("[relay] Service '%s' started OK\n", ctx->serviceName);
            }

            /* If this is a prepared-service start, activate deferred cleanup.
               We know it's prepared if g_pendingRestore has a matching serviceName. */
            if (g_pendingRestore.serviceName[0] &&
                _stricmp(g_pendingRestore.serviceName, ctx->serviceName) == 0 &&
                !g_pendingRestore.active)
            {
                /* Query PID */
                SERVICE_STATUS_PROCESS ssp = {0};
                DWORD needed = 0;
                if (QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO,
                        (LPBYTE)&ssp, sizeof(ssp), &needed) && ssp.dwProcessId != 0) {
                    /* Hand a private snapshot to the cleanup thread: the global may be
                       overwritten by the next prepare while this process still runs. */
                    PENDING_RESTORE *snap = (PENDING_RESTORE *)malloc(sizeof(PENDING_RESTORE));
                    if (snap) {
                        *snap = g_pendingRestore;
                        snap->targetPid = ssp.dwProcessId;
                        snap->active = TRUE;
                        memset(&g_pendingRestore, 0, sizeof(g_pendingRestore));
                        printf("[relay] Service PID=%lu — deferred cleanup activated\n",
                               ssp.dwProcessId);
                        HANDLE hRestore = CreateThread(NULL, 0, DeferredRestoreThread, snap, 0, NULL);
                        if (hRestore) CloseHandle(hRestore);
                        else {
                            printf("[relay] WARNING: deferred cleanup thread failed: %lu\n",
                                   GetLastError());
                            free(snap);
                        }
                    }
                } else {
                    /* StartServiceA returned but no PID — restore ImagePath now */
                    printf("[relay] No PID after start — restoring ImagePath immediately\n");
                    SC_HANDLE scm2 = OpenSCManagerA(NULL, NULL, SC_MANAGER_CONNECT);
                    if (scm2) {
                        SC_HANDLE svc2 = OpenServiceA(scm2, ctx->serviceName,
                                                       SERVICE_CHANGE_CONFIG);
                        if (svc2) {
                            ChangeServiceConfigA(svc2, SERVICE_NO_CHANGE, SERVICE_NO_CHANGE,
                                SERVICE_NO_CHANGE, g_pendingRestore.origImagePath,
                                NULL, NULL, NULL, NULL, NULL, NULL);
                            CloseServiceHandle(svc2);
                        }
                        CloseServiceHandle(scm2);
                    }
                    DeleteFileA(g_pendingRestore.filePath);
                    memset(&g_pendingRestore, 0, sizeof(g_pendingRestore));
                }
            }

            CloseServiceHandle(svc);
        } else {
            printf("[relay] OpenService('%s') for start failed: %lu\n",
                   ctx->serviceName, GetLastError());
        }
        CloseServiceHandle(scm);
    }
    free(ctx);
    return 0;
}

/* Forward declaration (defined below PE helpers) */
static BOOL PatchFileByteAt(const char *filePath, ULONG fileOffset,
                             UCHAR newByte, UCHAR *pOrigByte);

/* ── Deferred cleanup (delete patched copy + restore ImagePath after process exits) ── */

static DWORD WINAPI DeferredRestoreThread(LPVOID param)
{
    /* param = private PENDING_RESTORE snapshot (malloc'd), freed here */
    PENDING_RESTORE *pr = (PENDING_RESTORE *)param;
    if (!pr) return 0;
    HANDLE hProc = OpenProcess(SYNCHRONIZE, FALSE, pr->targetPid);
    if (hProc) {
        WaitForSingleObject(hProc, INFINITE);
        CloseHandle(hProc);
    } else {
        Sleep(5000);
    }
    if (pr->active) {
        /* Restore service ImagePath if needed */
        if (pr->serviceName[0] && pr->origImagePath[0]) {
            SC_HANDLE scm2 = OpenSCManagerA(NULL, NULL, SC_MANAGER_CONNECT);
            if (scm2) {
                SC_HANDLE svc2 = OpenServiceA(scm2, pr->serviceName,
                                               SERVICE_CHANGE_CONFIG);
                if (svc2) {
                    ChangeServiceConfigA(svc2, SERVICE_NO_CHANGE, SERVICE_NO_CHANGE,
                        SERVICE_NO_CHANGE, pr->origImagePath,
                        NULL, NULL, NULL, NULL, NULL, NULL);
                    CloseServiceHandle(svc2);
                    printf("[relay] Deferred: restored ImagePath for %s\n",
                           pr->serviceName);
                }
                CloseServiceHandle(scm2);
            }
        }

        if (pr->fileOffset != 0) {
            PatchFileByteAt(pr->filePath, pr->fileOffset, pr->originalByte, NULL);
            printf("[relay] Deferred byte restore in %s\n", pr->filePath);
        } else if (pr->filePath[0]) {
            if (DeleteFileA(pr->filePath))
                printf("[relay] Cleaned up %s\n", pr->filePath);
            else
                printf("[relay] WARNING: failed to delete %s: %lu\n",
                       pr->filePath, GetLastError());
        }
    }
    free(pr);
    return 0;
}

/* Read PE AddressOfEntryPoint RVA from a file */
static ULONG ReadPeEntryRva(const char *filePath)
{
    HANDLE hFile = CreateFileA(filePath, GENERIC_READ, FILE_SHARE_READ,
                                NULL, OPEN_EXISTING, 0, NULL);
    if (hFile == INVALID_HANDLE_VALUE) return 0;

    DWORD br = 0;
    USHORT dosMagic = 0;
    ReadFile(hFile, &dosMagic, 2, &br, NULL);
    if (dosMagic != 0x5A4D) { CloseHandle(hFile); return 0; }

    SetFilePointer(hFile, 0x3C, NULL, FILE_BEGIN);
    ULONG peOffset = 0;
    ReadFile(hFile, &peOffset, 4, &br, NULL);

    SetFilePointer(hFile, peOffset, NULL, FILE_BEGIN);
    ULONG peSig = 0;
    ReadFile(hFile, &peSig, 4, &br, NULL);
    if (peSig != 0x00004550) { CloseHandle(hFile); return 0; }

    /* AddressOfEntryPoint at OptionalHeader+16 = peOffset+24+16 */
    SetFilePointer(hFile, peOffset + 24 + 16, NULL, FILE_BEGIN);
    ULONG entryRva = 0;
    ReadFile(hFile, &entryRva, 4, &br, NULL);

    CloseHandle(hFile);
    return entryRva;
}

/* Map RVA to file offset using section headers */
static ULONG RvaToFileOffset(const char *filePath, ULONG rva)
{
    HANDLE hFile = CreateFileA(filePath, GENERIC_READ, FILE_SHARE_READ,
                                NULL, OPEN_EXISTING, 0, NULL);
    if (hFile == INVALID_HANDLE_VALUE) return 0;

    DWORD br = 0;
    SetFilePointer(hFile, 0x3C, NULL, FILE_BEGIN);
    ULONG peOffset = 0;
    ReadFile(hFile, &peOffset, 4, &br, NULL);

    SetFilePointer(hFile, peOffset + 6, NULL, FILE_BEGIN);
    USHORT numSections = 0;
    ReadFile(hFile, &numSections, 2, &br, NULL);

    SetFilePointer(hFile, peOffset + 20, NULL, FILE_BEGIN);
    USHORT optHdrSize = 0;
    ReadFile(hFile, &optHdrSize, 2, &br, NULL);

    ULONG sectionStart = peOffset + 24 + optHdrSize;
    ULONG result = 0;

    for (USHORT i = 0; i < numSections; i++) {
        ULONG secOff = sectionStart + i * 40;
        ULONG secHdr[4] = {0, 0, 0, 0}; /* VirtualSize, VirtualAddress, SizeOfRawData, PointerToRawData */

        SetFilePointer(hFile, secOff + 8, NULL, FILE_BEGIN);
        if (!ReadFile(hFile, secHdr, sizeof(secHdr), &br, NULL) || br != sizeof(secHdr))
            break;
        ULONG secVirtSize = secHdr[0], secVA = secHdr[1];
        ULONG secRawSize  = secHdr[2], secRawPtr = secHdr[3];
        /* Some linkers leave VirtualSize = 0 — fall back to the raw size */
        if (secVirtSize == 0) secVirtSize = secRawSize;

        if (rva >= secVA && rva < secVA + secVirtSize) {
            result = secRawPtr + (rva - secVA);
            break;
        }
    }

    CloseHandle(hFile);
    return result;
}

/* Patch a single byte in a file at given offset */
static BOOL PatchFileByteAt(const char *filePath, ULONG fileOffset,
                             UCHAR newByte, UCHAR *pOrigByte)
{
    HANDLE hFile = CreateFileA(filePath, GENERIC_READ | GENERIC_WRITE,
                                0, NULL, OPEN_EXISTING, 0, NULL);
    if (hFile == INVALID_HANDLE_VALUE) return FALSE;

    DWORD br = 0;
    SetFilePointer(hFile, fileOffset, NULL, FILE_BEGIN);
    UCHAR orig = 0;
    if (!ReadFile(hFile, &orig, 1, &br, NULL) || br != 1) {
        /* Offset past EOF / read error: don't write, the "original" byte is unknown */
        CloseHandle(hFile);
        return FALSE;
    }

    SetFilePointer(hFile, fileOffset, NULL, FILE_BEGIN);
    BOOL ok = WriteFile(hFile, &newByte, 1, &br, NULL) && br == 1;
    FlushFileBuffers(hFile);
    CloseHandle(hFile);

    if (pOrigByte) *pOrigByte = orig;
    return ok;
}

/* Re-sign a driver file using PowerShell + self-signed test cert.
   Requires testsigning enabled on the VM. */
static BOOL TestSignDriver(const char *filePath)
{
    /* PowerShell one-liner:
       - Get or create a test cert named "KernelFlirt Test"
       - Sign the file with it */
    char cmd[1024];
    _snprintf(cmd, sizeof(cmd) - 1,
        "powershell -NoProfile -ExecutionPolicy Bypass -Command \""
        "$cert = Get-ChildItem Cert:\\CurrentUser\\My -CodeSigningCert | "
            "Where-Object { $_.Subject -eq 'CN=KernelFlirt Test' } | "
            "Select-Object -First 1; "
        "if (-not $cert) { "
            "$cert = New-SelfSignedCertificate -Type CodeSigningCert "
                "-Subject 'CN=KernelFlirt Test' "
                "-CertStoreLocation Cert:\\CurrentUser\\My "
                "-NotAfter (Get-Date).AddYears(10) "
        "}; "
        "Set-AuthenticodeSignature -FilePath '%s' -Certificate $cert"
        "\"", filePath);
    cmd[sizeof(cmd) - 1] = '\0';

    printf("[relay] Signing: %s\n", filePath);
    int rc = system(cmd);
    printf("[relay] Sign result: %d\n", rc);
    return (rc == 0);
}

static BOOL HandleLoadDriver(BYTE *inputBuf, DWORD inputSize, BYTE **ppOut, DWORD *pOutSize)
{
    if (!inputBuf || inputSize < 4) return FALSE;

    /* Input: wide path to .sys file on VM */
    WCHAR *sysPath = (WCHAR *)inputBuf;
    int maxChars = inputSize / sizeof(WCHAR);
    sysPath[maxChars - 1] = L'\0';

    printf("[relay] LoadDriver: %ls\n", sysPath);

    /* Extract service name from filename (strip path and .sys extension) */
    char serviceName[64] = {0};
    {
        WCHAR *lastSlash = wcsrchr(sysPath, L'\\');
        WCHAR *fname = lastSlash ? lastSlash + 1 : sysPath;
        char ansiName[128] = {0};
        WideCharToMultiByte(CP_ACP, 0, fname, -1, ansiName, sizeof(ansiName) - 1, NULL, NULL);
        char *dot = strrchr(ansiName, '.');
        if (dot) *dot = '\0';
        _snprintf(serviceName, sizeof(serviceName) - 1, "%s", ansiName);
    }

    if (serviceName[0] == '\0') {
        printf("[relay] Could not extract service name\n");
        return FALSE;
    }

    printf("[relay] Service name: %s\n", serviceName);

    /* Stop and delete any existing service with the same name BEFORE copying.
       The old driver may still be loaded, locking the .sys file in System32. */
    {
        SC_HANDLE scmPre = OpenSCManagerA(NULL, NULL, SC_MANAGER_CONNECT);
        if (scmPre) {
            SC_HANDLE svcPre = OpenServiceA(scmPre, serviceName, SERVICE_ALL_ACCESS);
            if (svcPre) {
                SERVICE_STATUS ss;
                printf("[relay] Stopping existing service '%s'...\n", serviceName);
                ControlService(svcPre, SERVICE_CONTROL_STOP, &ss);
                /* Wait for the driver to actually stop (file unlock) */
                for (int i = 0; i < 20; i++) {
                    Sleep(100);
                    if (QueryServiceStatus(svcPre, &ss) && ss.dwCurrentState == SERVICE_STOPPED)
                        break;
                }
                DeleteService(svcPre);
                CloseServiceHandle(svcPre);
                printf("[relay] Old service stopped and deleted\n");
                Sleep(200); /* extra delay for file release */
            }
            CloseServiceHandle(scmPre);
        }
    }

    /* Copy .sys to System32\drivers\ */
    char winDir[MAX_PATH];
    char destPath[MAX_PATH];
    GetWindowsDirectoryA(winDir, MAX_PATH);
    _snprintf(destPath, MAX_PATH, "%s\\System32\\drivers\\%s.sys", winDir, serviceName);
    destPath[MAX_PATH - 1] = '\0';

    /* Copy with the wide source path as received: a CP_ACP round-trip loses
       characters outside the ANSI code page (e.g. Cyrillic on an English VM). */
    WCHAR destPathW[MAX_PATH] = {0};
    MultiByteToWideChar(CP_ACP, 0, destPath, -1, destPathW, MAX_PATH - 1);

    if (!CopyFileW(sysPath, destPathW, FALSE)) {
        printf("[relay] CopyFile to %s failed: %lu\n", destPath, GetLastError());
        return FALSE;
    }
    printf("[relay] Copied to %s\n", destPath);

    /* Read PE entry point RVA and patch to INT3 */
    ULONG entryRva = ReadPeEntryRva(destPath);
    UCHAR originalByte = 0;

    if (entryRva != 0) {
        ULONG entryFileOffset = RvaToFileOffset(destPath, entryRva);
        if (entryFileOffset != 0 &&
            !PatchFileByteAt(destPath, entryFileOffset, 0xCC, &originalByte)) {
            printf("[relay] Failed to patch entry at fileOff=0x%lX\n", entryFileOffset);
            entryRva = 0; /* signal failure: nothing was patched */
        } else if (entryFileOffset != 0) {
            printf("[relay] Patched entry RVA=0x%lX fileOff=0x%lX: 0x%02X -> 0xCC\n",
                   entryRva, entryFileOffset, originalByte);

            /* Re-sign the patched driver with a test certificate */
            if (!TestSignDriver(destPath)) {
                printf("[relay] Warning: test signing failed, driver may not load\n");
            }
        } else {
            printf("[relay] Could not map entry RVA to file offset\n");
            entryRva = 0; /* signal failure */
        }
    } else {
        printf("[relay] PE entry point RVA is 0\n");
    }

    /* Create SCM service (stop+delete old one if exists) */
    SC_HANDLE scm = OpenSCManagerA(NULL, NULL, SC_MANAGER_CREATE_SERVICE);
    if (!scm) {
        printf("[relay] OpenSCManager failed: %lu\n", GetLastError());
        return FALSE;
    }

    SC_HANDLE svc = CreateServiceA(scm, serviceName, serviceName,
                                    SERVICE_ALL_ACCESS, SERVICE_KERNEL_DRIVER,
                                    SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL,
                                    destPath, NULL, NULL, NULL, NULL, NULL);
    if (!svc) {
        DWORD err = GetLastError();
        if (err == ERROR_SERVICE_EXISTS) {
            printf("[relay] Service exists, removing old...\n");
            svc = OpenServiceA(scm, serviceName, SERVICE_ALL_ACCESS);
            if (svc) {
                SERVICE_STATUS ss;
                ControlService(svc, SERVICE_CONTROL_STOP, &ss);
                Sleep(200);
                DeleteService(svc);
                CloseServiceHandle(svc);
            }
            svc = CreateServiceA(scm, serviceName, serviceName,
                                  SERVICE_ALL_ACCESS, SERVICE_KERNEL_DRIVER,
                                  SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL,
                                  destPath, NULL, NULL, NULL, NULL, NULL);
            if (!svc) {
                printf("[relay] CreateService retry failed: %lu\n", GetLastError());
                CloseServiceHandle(scm);
                return FALSE;
            }
        } else {
            printf("[relay] CreateService failed: %lu\n", err);
            CloseServiceHandle(scm);
            return FALSE;
        }
    }

    printf("[relay] Service created: %s\n", serviceName);
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);

    /* NOTE: Service is NOT started here. UI must call START_DRIVER after
       installing the debug hook, so INT3 at DriverEntry is caught. */

    /* Build output */
    KF_LOAD_DRIVER_OUT *out = (KF_LOAD_DRIVER_OUT *)calloc(1, sizeof(KF_LOAD_DRIVER_OUT));
    if (!out) return FALSE;

    strncpy(out->ServiceName, serviceName, KF_MAX_SERVICE_NAME - 1);
    out->EntryPointRva = entryRva;
    out->OriginalByte = originalByte;

    *ppOut = (BYTE *)out;
    *pOutSize = sizeof(KF_LOAD_DRIVER_OUT);
    return TRUE;
}

static BOOL HandleUnloadDriver(BYTE *inputBuf, DWORD inputSize, BYTE **ppOut, DWORD *pOutSize)
{
    if (!inputBuf || inputSize < 2) return FALSE;

    /* Input: null-terminated ANSI service name */
    char *serviceName = (char *)inputBuf;
    serviceName[inputSize - 1] = '\0';

    printf("[relay] UnloadDriver: %s\n", serviceName);

    SC_HANDLE scm = OpenSCManagerA(NULL, NULL, SC_MANAGER_CONNECT);
    if (!scm) {
        printf("[relay] OpenSCManager failed: %lu\n", GetLastError());
        return FALSE;
    }

    SC_HANDLE svc = OpenServiceA(scm, serviceName, SERVICE_ALL_ACCESS);
    if (!svc) {
        printf("[relay] OpenService('%s') failed: %lu\n", serviceName, GetLastError());
        CloseServiceHandle(scm);
        return FALSE;
    }

    /* Stop */
    SERVICE_STATUS ss;
    if (!ControlService(svc, SERVICE_CONTROL_STOP, &ss)) {
        DWORD err = GetLastError();
        if (err != ERROR_SERVICE_NOT_ACTIVE)
            printf("[relay] StopService failed: %lu\n", err);
    } else {
        printf("[relay] Driver stopped\n");
    }

    /* Delete */
    if (!DeleteService(svc)) {
        printf("[relay] DeleteService failed: %lu\n", GetLastError());
    } else {
        printf("[relay] Service deleted\n");
    }

    CloseServiceHandle(svc);
    CloseServiceHandle(scm);

    /* Remove .sys from System32\drivers\ */
    char winDir[MAX_PATH];
    char destPath[MAX_PATH];
    GetWindowsDirectoryA(winDir, MAX_PATH);
    _snprintf(destPath, MAX_PATH, "%s\\System32\\drivers\\%s.sys", winDir, serviceName);
    destPath[MAX_PATH - 1] = '\0';
    DeleteFileA(destPath);

    *ppOut = NULL;
    *pOutSize = 0;
    return TRUE;
}

static BOOL HandleStartDriver(BYTE *inputBuf, DWORD inputSize, BYTE **ppOut, DWORD *pOutSize)
{
    if (!inputBuf || inputSize < 2) return FALSE;

    /* Input: ASCII service name */
    char serviceName[64] = {0};
    int len = inputSize < 63 ? inputSize : 63;
    memcpy(serviceName, inputBuf, len);
    serviceName[len] = '\0';

    printf("[relay] StartDriver: %s\n", serviceName);

    /* A service prepared by START_SERVICE (ImagePath -> _kfdebug copy) must be
       started via StartServiceThread: it arms the deferred cleanup that restores
       the original ImagePath and deletes the patched copy.  Without it the service
       stays pointed at the EB FE copy and hangs at its entry on every later start. */
    BOOL prepared = g_pendingRestore.serviceName[0] && !g_pendingRestore.active &&
                    _stricmp(g_pendingRestore.serviceName, serviceName) == 0;

    /* Start in background thread (StartService blocks until DriverEntry returns) */
    void *ctx;
    HANDLE hThread;
    if (prepared) {
        START_SERVICE_CTX *sctx = (START_SERVICE_CTX *)calloc(1, sizeof(START_SERVICE_CTX));
        if (!sctx) return FALSE;
        strncpy(sctx->serviceName, serviceName, sizeof(sctx->serviceName) - 1);
        ctx = sctx;
        hThread = CreateThread(NULL, 0, StartServiceThread, sctx, 0, NULL);
    } else {
        START_DRIVER_CTX *dctx = (START_DRIVER_CTX *)calloc(1, sizeof(START_DRIVER_CTX));
        if (!dctx) return FALSE;
        strncpy(dctx->serviceName, serviceName, sizeof(dctx->serviceName) - 1);
        ctx = dctx;
        hThread = CreateThread(NULL, 0, StartDriverThread, dctx, 0, NULL);
    }
    if (hThread) {
        CloseHandle(hThread);
        printf("[relay] StartService dispatched in background\n");
    } else {
        free(ctx);
        return FALSE;
    }

    *ppOut = NULL;
    *pOutSize = 0;
    return TRUE;
}

/* ── File browser operations ── */

/*
 * READ_FILE: read a chunk from a remote file.
 * Input: [wchar_path\0][uint64 offset][uint32 length]
 * Output: raw file bytes
 */
static BOOL HandleReadFile(BYTE *inputBuf, DWORD inputSize, BYTE **ppOut, DWORD *pOutSize)
{
    if (!inputBuf || inputSize < 16) return FALSE;

    WCHAR *path = (WCHAR *)inputBuf;
    int maxChars = inputSize / sizeof(WCHAR);
    /* Find null terminator to locate the trailer (offset + length) */
    int pathLen = 0;
    while (pathLen < maxChars && path[pathLen] != L'\0') pathLen++;
    if (pathLen >= maxChars) return FALSE;

    /* Trailer starts after the null terminator */
    DWORD trailerOff = (DWORD)((pathLen + 1) * sizeof(WCHAR));
    if (trailerOff + 12 > inputSize) return FALSE; /* need 8 + 4 bytes */

    ULONGLONG offset;
    ULONG chunkLen;
    memcpy(&offset,   inputBuf + trailerOff, 8);
    memcpy(&chunkLen,  inputBuf + trailerOff + 8, 4);

    /* Clamp to 4MB */
    if (chunkLen > KF_MAX_BUFFER) chunkLen = KF_MAX_BUFFER;

    HANDLE hFile = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hFile == INVALID_HANDLE_VALUE) return FALSE;

    LARGE_INTEGER li;
    li.QuadPart = (LONGLONG)offset;
    if (!SetFilePointerEx(hFile, li, NULL, FILE_BEGIN)) {
        CloseHandle(hFile);
        return FALSE;
    }

    BYTE *buf = (BYTE *)malloc(chunkLen);
    if (!buf) { CloseHandle(hFile); return FALSE; }

    DWORD bytesRead = 0;
    if (!ReadFile(hFile, buf, chunkLen, &bytesRead, NULL)) {
        free(buf);
        CloseHandle(hFile);
        return FALSE;
    }
    CloseHandle(hFile);

    if (bytesRead == 0) {
        free(buf);
        *ppOut = NULL;
        *pOutSize = 0;
        return TRUE;
    }

    *ppOut = buf;
    *pOutSize = bytesRead;
    return TRUE;
}

/*
 * WRITE_FILE: write a chunk to a remote file.
 * Input: [wchar_path\0][uint32 flags][uint32 data_len][raw bytes]
 * flags: bit 0 = append(1) / create-or-truncate(0)
 * Output: [uint32 bytes_written]
 */
static BOOL HandleWriteFile(BYTE *inputBuf, DWORD inputSize, BYTE **ppOut, DWORD *pOutSize)
{
    if (!inputBuf || inputSize < 12) return FALSE;

    WCHAR *path = (WCHAR *)inputBuf;
    int maxChars = inputSize / sizeof(WCHAR);
    int pathLen = 0;
    while (pathLen < maxChars && path[pathLen] != L'\0') pathLen++;
    if (pathLen >= maxChars) return FALSE;

    DWORD trailerOff = (DWORD)((pathLen + 1) * sizeof(WCHAR));
    if (trailerOff + 8 > inputSize) return FALSE;

    ULONG flags, dataLen;
    memcpy(&flags,   inputBuf + trailerOff, 4);
    memcpy(&dataLen,  inputBuf + trailerOff + 4, 4);

    DWORD dataOff = trailerOff + 8;
    /* dataOff <= inputSize here; compare against the remainder so a huge dataLen
       from the client can't wrap the 32-bit sum and read past inputBuf */
    if (dataLen > inputSize - dataOff) return FALSE;

    BOOL append = (flags & 1) != 0;
    DWORD creationDisposition = append ? OPEN_ALWAYS : CREATE_ALWAYS;

    HANDLE hFile = CreateFileW(path, GENERIC_WRITE, 0,
                               NULL, creationDisposition, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hFile == INVALID_HANDLE_VALUE) return FALSE;

    if (append) {
        LARGE_INTEGER li;
        li.QuadPart = 0;
        SetFilePointerEx(hFile, li, NULL, FILE_END);
    }

    DWORD bytesWritten = 0;
    if (!WriteFile(hFile, inputBuf + dataOff, dataLen, &bytesWritten, NULL)) {
        CloseHandle(hFile);
        return FALSE;
    }
    CloseHandle(hFile);

    ULONG *result = (ULONG *)malloc(sizeof(ULONG));
    if (!result) return FALSE;
    *result = bytesWritten;

    *ppOut = (BYTE *)result;
    *pOutSize = sizeof(ULONG);
    return TRUE;
}

/*
 * DELETE_PATH: delete a file or empty directory.
 * Input: wchar null-terminated path
 * Output: none
 */
static BOOL HandleDeletePath(BYTE *inputBuf, DWORD inputSize, BYTE **ppOut, DWORD *pOutSize)
{
    if (!inputBuf || inputSize < 4) return FALSE;

    WCHAR *path = (WCHAR *)inputBuf;
    int maxChars = inputSize / sizeof(WCHAR);
    path[maxChars - 1] = L'\0';

    DWORD attrs = GetFileAttributesW(path);
    if (attrs == INVALID_FILE_ATTRIBUTES) return FALSE;

    BOOL ok;
    if (attrs & FILE_ATTRIBUTE_DIRECTORY)
        ok = RemoveDirectoryW(path);
    else
        ok = DeleteFileW(path);

    *ppOut = NULL;
    *pOutSize = 0;
    return ok;
}

/*
 * CREATE_DIR: create a new directory.
 * Input: wchar null-terminated path
 * Output: none
 */
static BOOL HandleCreateDir(BYTE *inputBuf, DWORD inputSize, BYTE **ppOut, DWORD *pOutSize)
{
    if (!inputBuf || inputSize < 4) return FALSE;

    WCHAR *path = (WCHAR *)inputBuf;
    int maxChars = inputSize / sizeof(WCHAR);
    path[maxChars - 1] = L'\0';

    BOOL ok = CreateDirectoryW(path, NULL);

    *ppOut = NULL;
    *pOutSize = 0;
    return ok;
}

/*
 * RENAME_PATH: rename/move a file or directory.
 * Input: [wchar oldPath\0][wchar newPath\0]
 * Output: none
 */
static BOOL HandleRenamePath(BYTE *inputBuf, DWORD inputSize, BYTE **ppOut, DWORD *pOutSize)
{
    if (!inputBuf || inputSize < 8) return FALSE;

    WCHAR *oldPath = (WCHAR *)inputBuf;
    int maxChars = inputSize / sizeof(WCHAR);

    /* Find end of first string */
    int oldLen = 0;
    while (oldLen < maxChars && oldPath[oldLen] != L'\0') oldLen++;
    if (oldLen >= maxChars) return FALSE;

    WCHAR *newPath = oldPath + oldLen + 1;
    int remaining = maxChars - (oldLen + 1);
    if (remaining <= 0) return FALSE;
    newPath[remaining - 1] = L'\0';

    BOOL ok = MoveFileW(oldPath, newPath);

    *ppOut = NULL;
    *pOutSize = 0;
    return ok;
}

/* ── Service control ── */

static BOOL HandleStopService(BYTE *inputBuf, DWORD inputSize, BYTE **ppOut, DWORD *pOutSize)
{
    if (!inputBuf || inputSize < 2) return FALSE;
    char *svcName = (char *)inputBuf;
    svcName[inputSize - 1] = '\0';

    SC_HANDLE scm = OpenSCManagerA(NULL, NULL, SC_MANAGER_CONNECT);
    if (!scm) {
        printf("[relay] OpenSCManager failed: %lu\n", GetLastError());
        return FALSE;
    }

    SC_HANDLE svc = OpenServiceA(scm, svcName, SERVICE_STOP | SERVICE_QUERY_STATUS);
    if (!svc) {
        printf("[relay] OpenService(%s) failed: %lu\n", svcName, GetLastError());
        CloseServiceHandle(scm);
        return FALSE;
    }

    SERVICE_STATUS ss = {0};
    BOOL ok = ControlService(svc, SERVICE_CONTROL_STOP, &ss);
    if (!ok) {
        DWORD err = GetLastError();
        if (err == ERROR_SERVICE_NOT_ACTIVE) {
            printf("[relay] Service %s already stopped\n", svcName);
            ok = TRUE;
        } else {
            printf("[relay] ControlService(STOP) failed: %lu\n", err);
        }
    } else {
        printf("[relay] Service %s stop requested, waiting...\n", svcName);
        /* Wait for service to fully stop (up to 20 seconds).  Must stay well under the
           clients' 30 s CMD read timeout: a reply that arrives after the client gave up
           shifts every following reply on the CMD stream by one. */
        for (int i = 0; i < 40; i++) {
            if (QueryServiceStatus(svc, &ss) && ss.dwCurrentState == SERVICE_STOPPED)
                break;
            Sleep(500);
        }
        printf("[relay] Service %s state=%lu\n", svcName, ss.dwCurrentState);
    }

    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    *ppOut = NULL;
    *pOutSize = 0;
    return ok;
}

static BOOL IsExistingFileA(const char *path)
{
    DWORD a = GetFileAttributesA(path);
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

/*
 * Split a service ImagePath into the executable path and the argument tail.
 * Handles quoted paths, unquoted paths containing spaces (resolved like SCM /
 * CreateProcess: each space is tried as the end of the file name, also with
 * ".exe" appended) and %VAR% references (ImagePath is REG_EXPAND_SZ).
 * Output is bounded by exeCap.  *pArgs points into imagePath ("" if none).
 */
static void SplitImagePath(const char *imagePath, char *exe, size_t exeCap, const char **pArgs)
{
    char raw[MAX_PATH] = {0};
    const char *p = imagePath;
    const char *args = "";
    BOOL addExe = FALSE;

    if (*p == '"') {
        p++;
        const char *q = strchr(p, '"');
        size_t n = q ? (size_t)(q - p) : strlen(p);
        if (n >= sizeof(raw)) n = sizeof(raw) - 1;
        memcpy(raw, p, n);
        raw[n] = '\0';
        args = q ? q + 1 : "";
    } else {
        const char *firstSp = strchr(p, ' ');
        const char *end = firstSp ? firstSp : p + strlen(p);  /* fallback: first token */
        const char *s = p;
        for (;;) {
            const char *sp = strchr(s, ' ');
            const char *candEnd = sp ? sp : p + strlen(p);
            size_t n = (size_t)(candEnd - p);
            if (n < sizeof(raw) - 4) {
                char cand[MAX_PATH], expanded[MAX_PATH];
                memcpy(cand, p, n);
                cand[n] = '\0';
                DWORD r = ExpandEnvironmentStringsA(cand, expanded, MAX_PATH);
                const char *test = (r && r <= MAX_PATH) ? expanded : cand;
                char withExe[MAX_PATH + 4];
                _snprintf(withExe, sizeof(withExe) - 1, "%s.exe", test);
                withExe[sizeof(withExe) - 1] = '\0';
                if (IsExistingFileA(test) || IsExistingFileA(withExe)) {
                    addExe = !IsExistingFileA(test);
                    end = candEnd;
                    break;
                }
            }
            if (!sp) break;
            s = sp + 1;
        }
        size_t n = (size_t)(end - p);
        if (n >= sizeof(raw)) n = sizeof(raw) - 1;
        memcpy(raw, p, n);
        raw[n] = '\0';
        if (addExe && n + 4 < sizeof(raw)) strcat(raw, ".exe");
        args = end;
    }

    DWORD r = ExpandEnvironmentStringsA(raw, exe, (DWORD)exeCap);
    if (r == 0 || r > exeCap) {
        strncpy(exe, raw, exeCap - 1);
        exe[exeCap - 1] = '\0';
    }
    if (pArgs) *pArgs = args;
}

static BOOL HandleStartService(BYTE *inputBuf, DWORD inputSize, BYTE **ppOut, DWORD *pOutSize)
{
    if (!inputBuf || inputSize < 2) return FALSE;
    char *svcName = (char *)inputBuf;
    svcName[inputSize - 1] = '\0';

    /*
     * PREPARE ONLY — does NOT start the service.
     *
     * 1. Copy the service binary to same dir with _kfdebug suffix
     * 2. Patch the copy's entry point to INT3 (0xCC)
     * 3. ChangeServiceConfig to point ImagePath to the patched copy
     * 4. Save state for deferred cleanup (restore ImagePath + delete copy)
     * 5. Return {entryRva, originalByte} — PID is 0 (not started yet)
     *
     * The UI must then:
     *   a. Install debug hook
     *   b. Call START_DRIVER (which does StartServiceA in background)
     *   c. WaitDebugEvent to catch the entry-point INT3
     *   d. The deferred thread restores ImagePath + deletes copy on exit
     */

    SC_HANDLE scm = OpenSCManagerA(NULL, NULL, SC_MANAGER_CONNECT);
    if (!scm) {
        printf("[relay] OpenSCManager failed: %lu\n", GetLastError());
        return FALSE;
    }

    SC_HANDLE svc = OpenServiceA(scm, svcName,
        SERVICE_QUERY_STATUS | SERVICE_QUERY_CONFIG | SERVICE_CHANGE_CONFIG);
    if (!svc) {
        printf("[relay] OpenService(%s) failed: %lu\n", svcName, GetLastError());
        CloseServiceHandle(scm);
        return FALSE;
    }

    /* ── Query binary path and full ImagePath string ── */
    char exePath[MAX_PATH] = {0};
    char origImagePath[2048] = {0};
    {
        BYTE cfgBuf[8192] = {0};
        DWORD cfgNeeded = 0;
        if (QueryServiceConfigA(svc, (LPQUERY_SERVICE_CONFIGA)cfgBuf,
                                sizeof(cfgBuf), &cfgNeeded)) {
            LPQUERY_SERVICE_CONFIGA cfg = (LPQUERY_SERVICE_CONFIGA)cfgBuf;
            if (cfg->lpBinaryPathName) {
                strncpy(origImagePath, cfg->lpBinaryPathName, sizeof(origImagePath) - 1);
                /* Bounded split: the old strncpy(exePath, p, q - p) overflowed exePath
                   for paths > MAX_PATH and cut unquoted "C:\Program Files\..." at the space */
                SplitImagePath(origImagePath, exePath, MAX_PATH, NULL);
            }
        }
    }

    if (exePath[0] == '\0') {
        printf("[relay] Could not resolve binary path for %s\n", svcName);
        CloseServiceHandle(svc); CloseServiceHandle(scm);
        return FALSE;
    }

    printf("[relay] Service binary: %s\n", exePath);

    /* ── Fix leftover state: if ImagePath already points to a _kfdebug copy
       from a previous failed run, restore the real path first. ── */
    {
        char *kfTag = strstr(exePath, "_kfdebug");
        if (kfTag) {
            printf("[relay] Detected leftover _kfdebug ImagePath — restoring original\n");
            /* Reconstruct real exe path: remove "_kfdebug" from the path */
            char realPath[MAX_PATH] = {0};
            size_t prefixLen = (size_t)(kfTag - exePath);
            strncpy(realPath, exePath, prefixLen);
            strncat(realPath, kfTag + 8, MAX_PATH - strlen(realPath) - 1); /* skip "_kfdebug" */

            /* Reconstruct real ImagePath (with args) */
            char realImagePath[2048] = {0};
            {
                char tmpExe[MAX_PATH];
                const char *argsStart = "";
                SplitImagePath(origImagePath, tmpExe, MAX_PATH, &argsStart);
                _snprintf(realImagePath, sizeof(realImagePath) - 1, "\"%s\"%s",
                          realPath, argsStart);
            }

            /* Restore ImagePath in SCM */
            ChangeServiceConfigA(svc, SERVICE_NO_CHANGE, SERVICE_NO_CHANGE,
                SERVICE_NO_CHANGE, realImagePath, NULL, NULL, NULL, NULL, NULL, NULL);
            printf("[relay] Restored ImagePath -> %s\n", realImagePath);

            /* Delete leftover _kfdebug copy */
            DeleteFileA(exePath);

            /* Use the real path from now on */
            strncpy(exePath, realPath, MAX_PATH - 1);
            strncpy(origImagePath, realImagePath, sizeof(origImagePath) - 1);
            printf("[relay] Using real binary: %s\n", exePath);
        }
    }

    /* ── Reject svchost-hosted services ── */
    {
        char lower[MAX_PATH] = {0};
        strncpy(lower, exePath, MAX_PATH - 1);
        for (char *c = lower; *c; c++) *c = (char)tolower((unsigned char)*c);
        if (strstr(lower, "svchost.exe")) {
            printf("[relay] svchost-hosted services not supported (use Attach instead)\n");
            CloseServiceHandle(svc); CloseServiceHandle(scm);
            return FALSE;
        }
    }

    /* ── Verify service is stopped ── */
    {
        SERVICE_STATUS_PROCESS ssp = {0};
        DWORD needed = 0;
        if (QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO,
                (LPBYTE)&ssp, sizeof(ssp), &needed)) {
            if (ssp.dwCurrentState != SERVICE_STOPPED) {
                printf("[relay] Service %s is not stopped (state=%lu). Stop it first.\n",
                       svcName, ssp.dwCurrentState);
                CloseServiceHandle(svc); CloseServiceHandle(scm);
                return FALSE;
            }
        }
    }

    /* ── Copy binary to same directory with _kfdebug suffix ── */
    char patchedPath[MAX_PATH] = {0};
    {
        strncpy(patchedPath, exePath, MAX_PATH - 1);
        char *dot = strrchr(patchedPath, '.');
        if (dot) {
            char ext[16] = {0};
            strncpy(ext, dot, sizeof(ext) - 1);
            *dot = '\0';
            strncat(patchedPath, "_kfdebug", MAX_PATH - strlen(patchedPath) - 1);
            strncat(patchedPath, ext, MAX_PATH - strlen(patchedPath) - 1);
        } else {
            strncat(patchedPath, "_kfdebug", MAX_PATH - strlen(patchedPath) - 1);
        }
    }

    if (!CopyFileA(exePath, patchedPath, FALSE)) {
        printf("[relay] CopyFile(%s -> %s) failed: %lu\n", exePath, patchedPath, GetLastError());
        CloseServiceHandle(svc); CloseServiceHandle(scm);
        return FALSE;
    }
    printf("[relay] Copied to %s\n", patchedPath);

    /* ── Read PE entry point and patch the COPY ── */
    ULONG entryRva = ReadPeEntryRva(patchedPath);
    if (entryRva == 0) {
        printf("[relay] Could not read PE entry point from %s\n", patchedPath);
        DeleteFileA(patchedPath);
        CloseServiceHandle(svc); CloseServiceHandle(scm);
        return FALSE;
    }

    ULONG epFileOffset = RvaToFileOffset(patchedPath, entryRva);
    if (epFileOffset == 0) {
        printf("[relay] Could not map entry RVA 0x%lX to file offset\n", entryRva);
        DeleteFileA(patchedPath);
        CloseServiceHandle(svc); CloseServiceHandle(scm);
        return FALSE;
    }

    /* Patch entry point to EB FE (JMP $, infinite loop).
       We use EB FE instead of INT3 because the debug hook isn't installed yet
       (we don't know the PID).  The process spins at EB FE, we get the PID
       from SCM, install the hook, then inject INT3 from the UI. */
    UCHAR originalBytes[2] = {0};
    {
        HANDLE hFile = CreateFileA(patchedPath, GENERIC_READ | GENERIC_WRITE,
                                    0, NULL, OPEN_EXISTING, 0, NULL);
        if (hFile == INVALID_HANDLE_VALUE) {
            printf("[relay] Failed to open copy for patching: %lu\n", GetLastError());
            DeleteFileA(patchedPath);
            CloseServiceHandle(svc); CloseServiceHandle(scm);
            return FALSE;
        }
        DWORD br = 0;
        SetFilePointer(hFile, epFileOffset, NULL, FILE_BEGIN);
        BOOL patched = ReadFile(hFile, originalBytes, 2, &br, NULL) && br == 2;
        if (patched) {
            BYTE spin[2] = {0xEB, 0xFE};
            SetFilePointer(hFile, epFileOffset, NULL, FILE_BEGIN);
            patched = WriteFile(hFile, spin, 2, &br, NULL) && br == 2;
            FlushFileBuffers(hFile);
        }
        CloseHandle(hFile);
        if (!patched) {
            /* Unknown original bytes would be "restored" as garbage by the UI */
            printf("[relay] Failed to patch entry in copy: %lu\n", GetLastError());
            DeleteFileA(patchedPath);
            CloseServiceHandle(svc); CloseServiceHandle(scm);
            return FALSE;
        }
    }

    printf("[relay] Entry RVA=0x%lX fileOff=0x%lX: %02X %02X -> EB FE\n",
           entryRva, epFileOffset, originalBytes[0], originalBytes[1]);

    /* ── Change service ImagePath to the patched copy ── */
    char newImagePath[2048] = {0};
    {
        char tmpExe[MAX_PATH];
        const char *argsStart = "";
        SplitImagePath(origImagePath, tmpExe, MAX_PATH, &argsStart);
        _snprintf(newImagePath, sizeof(newImagePath) - 1, "\"%s\"%s",
                  patchedPath, argsStart);
    }

    if (!ChangeServiceConfigA(svc, SERVICE_NO_CHANGE, SERVICE_NO_CHANGE,
            SERVICE_NO_CHANGE, newImagePath, NULL, NULL, NULL, NULL, NULL, NULL)) {
        printf("[relay] ChangeServiceConfig failed: %lu\n", GetLastError());
        DeleteFileA(patchedPath);
        CloseServiceHandle(svc); CloseServiceHandle(scm);
        return FALSE;
    }
    printf("[relay] ImagePath -> %s\n", newImagePath);

    /* ── Save state for deferred cleanup ── */
    strncpy(g_pendingRestore.filePath, patchedPath, MAX_PATH - 1);
    g_pendingRestore.fileOffset = 0;
    g_pendingRestore.originalByte = 0;
    g_pendingRestore.targetPid = 0;  /* will be set when PID is known */
    g_pendingRestore.active = FALSE; /* not active yet — UI will trigger start */
    strncpy(g_pendingRestore.serviceName, svcName, sizeof(g_pendingRestore.serviceName) - 1);
    strncpy(g_pendingRestore.origImagePath, origImagePath, sizeof(g_pendingRestore.origImagePath) - 1);

    CloseServiceHandle(svc);
    CloseServiceHandle(scm);

    printf("[relay] Service %s prepared for debug (NOT started yet)\n", svcName);

    /* ── Build output — PID=0 means "prepared, use START_DRIVER to launch" ── */
    KF_START_SERVICE_OUT *out = (KF_START_SERVICE_OUT *)calloc(1, sizeof(KF_START_SERVICE_OUT));
    if (out) {
        out->ProcessId = 0;       /* not started yet */
        out->ServiceState = 0;
        out->EntryPointRva = entryRva;
        out->OriginalBytes[0] = originalBytes[0];
        out->OriginalBytes[1] = originalBytes[1];
        *ppOut = (BYTE *)out;
        *pOutSize = sizeof(KF_START_SERVICE_OUT);
    } else {
        *ppOut = NULL;
        *pOutSize = 0;
    }
    return TRUE;
}

/* KF_SERVICE_PATH_OUT — returned by QUERY_SERVICE_PID when service is stopped (PID=0).
   Contains the binary path so the UI can launch it via CreateProcess suspended. */
#define KF_MAX_SERVICE_PATH 520

typedef struct _KF_SERVICE_INFO_OUT {
    ULONG   ProcessId;
    ULONG   ServiceState;
    WCHAR   BinaryPath[KF_MAX_SERVICE_PATH];
} KF_SERVICE_INFO_OUT;

/* Find PID by executable name (case-insensitive, uses toolhelp snapshot) */
static DWORD FindPidByName(const WCHAR *exeName)
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W pe = {0};
    pe.dwSize = sizeof(pe);
    DWORD pid = 0;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, exeName) == 0) {
                pid = pe.th32ProcessID;
                break;
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return pid;
}

static BOOL HandleQueryServicePid(BYTE *inputBuf, DWORD inputSize, BYTE **ppOut, DWORD *pOutSize)
{
    if (!inputBuf || inputSize < 2) return FALSE;
    char *svcName = (char *)inputBuf;
    svcName[inputSize - 1] = '\0';

    SC_HANDLE scm = OpenSCManagerA(NULL, NULL, SC_MANAGER_CONNECT);
    if (!scm) return FALSE;

    SC_HANDLE svc = OpenServiceA(scm, svcName, SERVICE_QUERY_STATUS);
    if (!svc) {
        CloseServiceHandle(scm);
        return FALSE;
    }

    SERVICE_STATUS_PROCESS ssp = {0};
    DWORD needed = 0;
    BOOL ok = QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO,
        (LPBYTE)&ssp, sizeof(ssp), &needed);

    if (!ok) {
        CloseServiceHandle(svc);
        CloseServiceHandle(scm);
        return FALSE;
    }

    /* Also query binary path via QueryServiceConfigW */
    WCHAR binaryPath[KF_MAX_SERVICE_PATH] = {0};
    {
        SC_HANDLE svc2 = OpenServiceA(scm, svcName, SERVICE_QUERY_CONFIG);
        if (svc2) {
            BYTE cfgBuf[8192] = {0};
            DWORD cfgNeeded = 0;
            if (QueryServiceConfigW(svc2, (LPQUERY_SERVICE_CONFIGW)cfgBuf, sizeof(cfgBuf), &cfgNeeded)) {
                LPQUERY_SERVICE_CONFIGW cfg = (LPQUERY_SERVICE_CONFIGW)cfgBuf;
                if (cfg->lpBinaryPathName) {
                    wcsncpy(binaryPath, cfg->lpBinaryPathName, KF_MAX_SERVICE_PATH - 1);
                }
            }
            CloseServiceHandle(svc2);
        }
    }

    CloseServiceHandle(svc);
    CloseServiceHandle(scm);

    KF_SERVICE_INFO_OUT *out = (KF_SERVICE_INFO_OUT *)calloc(1, sizeof(KF_SERVICE_INFO_OUT));
    if (!out) return FALSE;
    out->ProcessId = ssp.dwProcessId;
    out->ServiceState = ssp.dwCurrentState;
    wcsncpy(out->BinaryPath, binaryPath, KF_MAX_SERVICE_PATH - 1);

    /* Fallback: SCM doesn't report PID until StartServiceCtrlDispatcher is called.
       If we have a pending _kfdebug prepare, find PID by image name. */
    if (out->ProcessId == 0 && g_pendingRestore.filePath[0]) {
        char *fname = strrchr(g_pendingRestore.filePath, '\\');
        if (fname) fname++; else fname = g_pendingRestore.filePath;
        WCHAR wName[MAX_PATH] = {0};
        MultiByteToWideChar(CP_ACP, 0, fname, -1, wName, MAX_PATH - 1);
        DWORD pid = FindPidByName(wName);
        if (pid != 0) {
            out->ProcessId = pid;
            printf("[relay] PID=%lu found by image name: %s\n", pid, fname);
        }
    }

    printf("[relay] Service %s: PID=%lu state=%lu path=%ls\n",
           svcName, out->ProcessId, out->ServiceState, binaryPath);

    *ppOut = (BYTE *)out;
    *pOutSize = sizeof(KF_SERVICE_INFO_OUT);
    return TRUE;
}

/*
 * Check if this IOCTL is a relay pseudo-IOCTL.
 * If so, handle it locally and return TRUE; caller should send response.
 * On return: *ppOut (malloc'd, caller frees), *pOutSize, *pSuccess.
 */
static BOOL TryHandlePseudoIoctl(DWORD ioctlCode, BYTE *inputBuf, DWORD inputSize,
                                  BYTE **ppOut, DWORD *pOutSize, BOOL *pSuccess)
{
    switch (ioctlCode) {
    case KF_PSEUDO_LIST_DRIVES:
        *pSuccess = HandleListDrives(ppOut, pOutSize);
        return TRUE;
    case KF_PSEUDO_LIST_DIRECTORY:
        *pSuccess = HandleListDirectory(inputBuf, inputSize, ppOut, pOutSize);
        return TRUE;
    case KF_PSEUDO_CREATE_PROCESS:
        *pSuccess = HandleCreateProcess(inputBuf, inputSize, ppOut, pOutSize);
        return TRUE;
    case KF_PSEUDO_LOAD_DRIVER:
        *pSuccess = HandleLoadDriver(inputBuf, inputSize, ppOut, pOutSize);
        return TRUE;
    case KF_PSEUDO_UNLOAD_DRIVER:
        *pSuccess = HandleUnloadDriver(inputBuf, inputSize, ppOut, pOutSize);
        return TRUE;
    case KF_PSEUDO_START_DRIVER:
        *pSuccess = HandleStartDriver(inputBuf, inputSize, ppOut, pOutSize);
        return TRUE;
    case KF_PSEUDO_READ_FILE:
        *pSuccess = HandleReadFile(inputBuf, inputSize, ppOut, pOutSize);
        return TRUE;
    case KF_PSEUDO_WRITE_FILE:
        *pSuccess = HandleWriteFile(inputBuf, inputSize, ppOut, pOutSize);
        return TRUE;
    case KF_PSEUDO_DELETE_PATH:
        *pSuccess = HandleDeletePath(inputBuf, inputSize, ppOut, pOutSize);
        return TRUE;
    case KF_PSEUDO_CREATE_DIR:
        *pSuccess = HandleCreateDir(inputBuf, inputSize, ppOut, pOutSize);
        return TRUE;
    case KF_PSEUDO_RENAME_PATH:
        *pSuccess = HandleRenamePath(inputBuf, inputSize, ppOut, pOutSize);
        return TRUE;
    case KF_PSEUDO_STOP_SERVICE:
        *pSuccess = HandleStopService(inputBuf, inputSize, ppOut, pOutSize);
        return TRUE;
    case KF_PSEUDO_START_SERVICE:
        *pSuccess = HandleStartService(inputBuf, inputSize, ppOut, pOutSize);
        return TRUE;
    case KF_PSEUDO_QUERY_SVC_PID:
        *pSuccess = HandleQueryServicePid(inputBuf, inputSize, ppOut, pOutSize);
        return TRUE;
    default:
        break;
    }

    return FALSE;  /* Not a pseudo-IOCTL — forward to driver */
}

/* ── Per-request work item for thread pool ── */

/*
 * Per-channel state shared by ChannelLoop and its workers.  Lives on the heap
 * and is reference-counted: a worker stuck in a long IOCTL may outlive
 * ChannelLoop (it only waits 5 s), so the lock and flags must not be on
 * ChannelLoop's stack.  The last Release frees it.
 */
typedef struct _CHANNEL_CTX {
    SOCKET           client;
    CRITICAL_SECTION sendLock;
    volatile LONG    refs;      /* ChannelLoop + one per queued worker */
    volatile LONG    shutdown;  /* set under sendLock; workers then never touch the socket */
} CHANNEL_CTX;

static void ChannelRelease(CHANNEL_CTX *ch)
{
    if (InterlockedDecrement(&ch->refs) == 0) {
        DeleteCriticalSection(&ch->sendLock);
        free(ch);
    }
}

typedef struct _REQUEST_ITEM {
    CHANNEL_CTX *ch;
    HANDLE      hDevice;
    const char *tag;

    DWORD       ioctlCode;
    DWORD       inputSize;
    BYTE       *inputBuf;
} REQUEST_ITEM;

static DWORD WINAPI RequestWorker(LPVOID param)
{
    REQUEST_ITEM *req = (REQUEST_ITEM *)param;
    BYTE *outputBuf = NULL;
    DWORD outputSize = 0;
    DWORD bytesReturned = 0;
    BOOL  success;
    DWORD win32Error = 0;

    /* Check if this is a relay pseudo-IOCTL */
    BYTE *pseudoOut = NULL;
    DWORD pseudoOutSize = 0;
    BOOL pseudoSuccess = FALSE;

    if (TryHandlePseudoIoctl(req->ioctlCode, req->inputBuf, req->inputSize,
                              &pseudoOut, &pseudoOutSize, &pseudoSuccess))
    {
        success = pseudoSuccess;
        outputBuf = pseudoOut;
        bytesReturned = pseudoOutSize;
        if (!success)
            win32Error = GetLastError();
    }
    else
    {
        /* Forward to driver via DeviceIoControl */
        outputSize = KF_MAX_BUFFER;
        outputBuf = (BYTE *)malloc(outputSize);
        if (!outputBuf) {
            /* Still answer: a request without a reply hangs the client forever */
            success = FALSE;
            win32Error = ERROR_NOT_ENOUGH_MEMORY;
        } else {
            success = DeviceIoControl(
                req->hDevice,
                req->ioctlCode,
                req->inputBuf, req->inputSize,
                outputBuf, outputSize,
                &bytesReturned, NULL);

            if (!success)
                win32Error = GetLastError();
        }
    }

    /* Serialize the response on the socket — skip if channel is shutting down.
       The flag is checked under the lock: ChannelLoop sets it under the same lock
       before the socket is closed, so a late worker can never write into a closed
       (and possibly reused) socket handle. */
    EnterCriticalSection(&req->ch->sendLock);
    if (!req->ch->shutdown) {
        DWORD successFlag = success ? 1 : 0;
        DWORD outLen = success ? bytesReturned : 0;

        if (!SendAll(req->ch->client, &successFlag, 4) ||
            !SendAll(req->ch->client, &win32Error, 4) ||
            !SendAll(req->ch->client, &outLen, 4) ||
            (outLen > 0 && !SendAll(req->ch->client, outputBuf, outLen)))
        {
            /* A partial frame desyncs the stream: drop the connection so the
               reader loop ends and the client sees a clean disconnect. */
            req->ch->shutdown = 1;
            shutdown(req->ch->client, SD_BOTH);
        }
    }
    LeaveCriticalSection(&req->ch->sendLock);

    free(req->inputBuf);
    free(outputBuf);
    ChannelRelease(req->ch);
    free(req);
    return 0;
}

/*
 * Channel loop: reads requests sequentially (they arrive in order on TCP),
 * but dispatches each to a thread pool worker so blocking IOCTLs don't
 * stall the channel.  Responses are serialized via sendLock.
 */
static void ChannelLoop(SOCKET client, HANDLE hDevice, const char *tag)
{
    CHANNEL_CTX *ch = (CHANNEL_CTX *)calloc(1, sizeof(CHANNEL_CTX));
    if (!ch) return;
    ch->client = client;
    ch->refs = 1;   /* ChannelLoop's own reference */
    InitializeCriticalSection(&ch->sendLock);

    for (;;) {
        DWORD ioctlCode, inputSize;
        BYTE *inputBuf = NULL;
        REQUEST_ITEM *req;

        if (!RecvAll(client, &ioctlCode, 4)) break;
        if (!RecvAll(client, &inputSize, 4))  break;

        if (inputSize > KF_MAX_BUFFER) {
            printf("[%s] Input too large: %lu\n", tag, inputSize);
            break;
        }

        if (inputSize > 0) {
            inputBuf = (BYTE *)malloc(inputSize);
            if (!inputBuf) break;
            if (!RecvAll(client, inputBuf, inputSize)) {
                free(inputBuf);
                break;
            }
        }

        req = (REQUEST_ITEM *)malloc(sizeof(REQUEST_ITEM));
        if (!req) {
            free(inputBuf);
            break;
        }
        req->ch            = ch;
        req->hDevice       = hDevice;
        req->tag           = tag;
        req->ioctlCode     = ioctlCode;
        req->inputSize     = inputSize;
        req->inputBuf      = inputBuf;

        InterlockedIncrement(&ch->refs);
        if (!QueueUserWorkItem(RequestWorker, req, WT_EXECUTEDEFAULT)) {
            printf("[%s] QueueUserWorkItem failed: %lu\n", tag, GetLastError());
            InterlockedDecrement(&ch->refs);
            free(inputBuf);
            free(req);
            break;
        }
    }

    /* Signal workers to skip SendAll (socket is about to close).  Taken under the
       send lock so no worker is mid-frame and none will start one afterwards. */
    EnterCriticalSection(&ch->sendLock);
    ch->shutdown = 1;
    LeaveCriticalSection(&ch->sendLock);

    /* Unblock workers still waiting in DeviceIoControl on this channel's handle */
    if (hDevice != INVALID_HANDLE_VALUE)
        CancelIoEx(hDevice, NULL);

    /* Wait for all thread pool workers to finish (up to 5s) */
    for (int i = 0; i < 50 && ch->refs > 1; i++)
        Sleep(100);

    if (ch->refs > 1)
        printf("[%s] Warning: %ld worker(s) still active after 5s\n", tag, ch->refs - 1);

    /* Late workers keep their own references; the context is freed by the last one */
    ChannelRelease(ch);
}

/*
 * DBG channel: SYNCHRONOUS loop — one request at a time, no thread pool.
 * This prevents stale workers from holding pending IOCTLs or corrupting
 * the response stream.  WAIT_DEBUG_EVENT blocks here until the driver
 * completes the IRP (or cancels it), then the response goes back on TCP.
 */
static DWORD WINAPI DbgChannelThread(LPVOID param)
{
    SOCKET dbgSock = (SOCKET)(ULONG_PTR)param;
    printf("[dbg] Debug channel thread started (synchronous mode)\n");

    for (;;) {
        DWORD ioctlCode, inputSize;
        BYTE *inputBuf = NULL;

        if (!RecvAll(dbgSock, &ioctlCode, 4)) break;
        if (!RecvAll(dbgSock, &inputSize, 4)) break;

        if (inputSize > KF_MAX_BUFFER) {
            printf("[dbg] Input too large: %lu\n", inputSize);
            break;
        }

        if (inputSize > 0) {
            inputBuf = (BYTE *)malloc(inputSize);
            if (!inputBuf) break;
            if (!RecvAll(dbgSock, inputBuf, inputSize)) {
                free(inputBuf);
                break;
            }
        }

        /* Execute IOCTL synchronously — blocks for WAIT_DEBUG_EVENT */
        DWORD outputSize = KF_MAX_BUFFER;
        BYTE *outputBuf = (BYTE *)malloc(outputSize);
        if (!outputBuf) { free(inputBuf); break; }

        DWORD bytesReturned = 0;
        BOOL success = DeviceIoControl(
            g_hDeviceDbg,
            ioctlCode,
            inputBuf, inputSize,
            outputBuf, outputSize,
            &bytesReturned, NULL);

        DWORD win32Error = success ? 0 : GetLastError();

        /* Send response directly — no sendLock needed (single-threaded) */
        {
            DWORD successFlag = success ? 1 : 0;
            DWORD outLen = success ? bytesReturned : 0;

            if (!SendAll(dbgSock, &successFlag, 4) ||
                !SendAll(dbgSock, &win32Error, 4) ||
                !SendAll(dbgSock, &outLen, 4) ||
                (outLen > 0 && !SendAll(dbgSock, outputBuf, outLen)))
            {
                free(inputBuf);
                free(outputBuf);
                break;
            }
        }

        free(inputBuf);
        free(outputBuf);
    }

    printf("[dbg] Debug channel disconnected\n");
    closesocket(dbgSock);
    return 0;
}

static SOCKET AcceptOne(SOCKET listenSock, const char *label)
{
    struct sockaddr_in addr;
    int addrLen = sizeof(addr);
    char ipStr[INET_ADDRSTRLEN];

    SOCKET s = accept(listenSock, (struct sockaddr *)&addr, &addrLen);
    if (s == INVALID_SOCKET) {
        printf("[!] accept(%s) failed: %d\n", label, WSAGetLastError());
        return INVALID_SOCKET;
    }

    {
        BOOL opt = TRUE;
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (char *)&opt, sizeof(opt));
    }

    /* TCP keepalive: if the host vanishes without FIN/RST (VM network reset,
       host sleep, cable), the blocking recv() would wait forever and the relay
       would never accept the UI's reconnect (one session at a time).  Probe
       after 30 s idle, every 5 s — a dead peer is dropped in about a minute. */
    {
        struct tcp_keepalive ka;
        DWORD kaRet = 0;
        ka.onoff = 1;
        ka.keepalivetime = 30000;
        ka.keepaliveinterval = 5000;
        WSAIoctl(s, SIO_KEEPALIVE_VALS, &ka, sizeof(ka), NULL, 0, &kaRet, NULL, NULL);
    }

    inet_ntop(AF_INET, &addr.sin_addr, ipStr, sizeof(ipStr));
    printf("[+] %s channel connected: %s:%d\n", label, ipStr, ntohs(addr.sin_port));
    return s;
}

static LONG WINAPI CrashHandler(EXCEPTION_POINTERS *ep)
{
    printf("[!] CRASH: code=0x%08lX addr=%p\n",
           ep->ExceptionRecord->ExceptionCode,
           ep->ExceptionRecord->ExceptionAddress);
    printf("[!] Relay will NOT exit — restarting session loop\n");
    fflush(stdout);
    /* Return CONTINUE to let SEH in main loop handle it */
    return EXCEPTION_CONTINUE_SEARCH;
}

int main(int argc, char *argv[])
{
    WSADATA wsa;
    SOCKET listenSock;
    struct sockaddr_in serverAddr;
    USHORT port = KF_RELAY_PORT;
    const char *bindAddr = "0.0.0.0";

    SetUnhandledExceptionFilter(CrashHandler);
    printf("KernelFlirt TCP Relay v3.0 (kernel driver mode)\n");

    /* Parse args */
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            port = (USHORT)atoi(argv[++i]);
        } else if (strcmp(argv[i], "--bind") == 0 && i + 1 < argc) {
            bindAddr = argv[++i];
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            printf("Usage: KfRelay [--port <port>] [--bind <addr>]\n");
            printf("  Default port: %d\n", KF_RELAY_PORT);
            printf("  Default bind: 0.0.0.0\n");
            return 0;
        }
    }

    /* Init Winsock */
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        printf("[!] WSAStartup failed: %d\n", WSAGetLastError());
        return 1;
    }

    /* Try to open driver (non-fatal — will retry when client connects) */
    if (!OpenDriver()) {
        printf("[!] Driver not available yet — will retry on client connect\n");
    }

    /* Create listening socket */
    listenSock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listenSock == INVALID_SOCKET) {
        printf("[!] socket() failed: %d\n", WSAGetLastError());
        CloseDriver();
        WSACleanup();
        return 1;
    }

    {
        BOOL opt = TRUE;
        setsockopt(listenSock, SOL_SOCKET, SO_REUSEADDR, (char *)&opt, sizeof(opt));
    }

    memset(&serverAddr, 0, sizeof(serverAddr));
    serverAddr.sin_family = AF_INET;
    serverAddr.sin_port = htons(port);
    inet_pton(AF_INET, bindAddr, &serverAddr.sin_addr);

    if (bind(listenSock, (struct sockaddr *)&serverAddr, sizeof(serverAddr)) == SOCKET_ERROR) {
        printf("[!] bind() failed: %d\n", WSAGetLastError());
        closesocket(listenSock);
        CloseDriver();
        WSACleanup();
        return 1;
    }

    if (listen(listenSock, 2) == SOCKET_ERROR) {
        printf("[!] listen() failed: %d\n", WSAGetLastError());
        closesocket(listenSock);
        CloseDriver();
        WSACleanup();
        return 1;
    }

    printf("[+] Listening on %s:%d\n", bindAddr, port);

    /* Session loop — one pair of clients at a time */
    for (;;) {
        SOCKET cmdSock, dbgSock;
        HANDLE dbgThread;

        printf("[*] Waiting for CMD channel (connection 1/2)...\n");
        cmdSock = AcceptOne(listenSock, "cmd");
        if (cmdSock == INVALID_SOCKET) {
            /* If listen socket is broken, wait a bit and try to recover */
            Sleep(1000);
            continue;
        }

        printf("[*] Waiting for DBG channel (connection 2/2)...\n");
        dbgSock = AcceptOne(listenSock, "dbg");
        if (dbgSock == INVALID_SOCKET) {
            closesocket(cmdSock);
            continue;
        }

        /* (Re-)open driver handles if needed — covers both initial failure
           and driver-reloaded-between-sessions scenarios */
        if (g_hDeviceCmd == INVALID_HANDLE_VALUE ||
            g_hDeviceDbg == INVALID_HANDLE_VALUE) {
            CloseDriver();
            if (!OpenDriver()) {
                printf("[!] Driver not available, closing session\n");
                closesocket(cmdSock);
                closesocket(dbgSock);
                continue;
            }
        }

        printf("[+] Both channels connected — session active\n");

        __try {

        dbgThread = CreateThread(NULL, 0, DbgChannelThread, (LPVOID)(ULONG_PTR)dbgSock, 0, NULL);
        if (!dbgThread) {
            printf("[!] CreateThread failed: %lu\n", GetLastError());
            closesocket(cmdSock);
            closesocket(dbgSock);
            continue;
        }

        /* CMD channel runs on main thread */
        ChannelLoop(cmdSock, g_hDeviceCmd, "cmd");

        printf("[-] CMD channel disconnected\n");
        closesocket(cmdSock);

        /* Wake the DBG thread if it is blocked in recv(): CancelSynchronousIo does
           not cancel Winsock waits (sockets are overlapped handles), so without this
           a still-open DBG connection keeps the thread alive past the 10 s wait and
           it gets leaked while g_hDeviceDbg is closed/reopened under it.  The DBG
           thread still owns and closes dbgSock; if it already did, this is a no-op
           (no other socket can be created in between — accept is on this thread). */
        shutdown(dbgSock, SD_BOTH);

        /* Cancel any blocking IOCTL (e.g. WAIT_DEBUG_EVENT) on the DBG channel.
           CancelIoEx cancels all pending I/O on the device handle (covers thread pool workers).
           CancelSynchronousIo cancels blocking I/O on the DBG thread itself. */
        if (g_hDeviceDbg != INVALID_HANDLE_VALUE)
            CancelIoEx(g_hDeviceDbg, NULL);
        CancelSynchronousIo(dbgThread);

        /* Wait longer — TerminateThread is unsafe (corrupts heap/locks, causes crashes).
           If the thread is still stuck after 10s, just leak it and move on. */
        if (WaitForSingleObject(dbgThread, 10000) == WAIT_TIMEOUT) {
            printf("[!] DBG thread did not exit in 10s — leaking thread handle\n");
        } else {
            CloseHandle(dbgThread);
        }

        /* Reset driver state: remove all BPs, hooks, unblock threads */
        ResetDriver();

        /* Re-open driver handles — the driver may have been reloaded
           between sessions, making old handles stale. */
        CloseDriver();
        if (!OpenDriver()) {
            printf("[!] Driver not available after session end. "
                   "Will retry on next connection.\n");
        }

        printf("[-] Session ended (driver reset)\n");

        } __except(EXCEPTION_EXECUTE_HANDLER) {
            printf("[!] Session crashed (exception 0x%08lX) — recovering\n",
                   GetExceptionCode());
            /* Best-effort cleanup */
            CloseDriver();
            if (!OpenDriver())
                printf("[!] Driver unavailable after crash — will retry\n");
        }
    }

    closesocket(listenSock);
    CloseDriver();
    WSACleanup();
    return 0;
}
