/*
 * KernelFlirt - Driver Loader
 * main.c - CLI entry point for load/unload/status
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <locale.h>
#include <windows.h>
#include <shellapi.h>

#pragma comment(lib, "shell32.lib")

/* Defined in service.c */
int KfLoadDriver(const wchar_t *driverPath, const char *serviceName);
int KfUnloadDriver(const char *serviceName);
int KfQueryStatus(const char *serviceName);

/* Defined in vmdetect.c */
void KfDetectVM(void);
int  KfCheckTestSigning(void);

static void PrintUsage(void)
{
    printf("KernelFlirt Driver Loader v1.0\n");
    printf("Usage:\n");
    printf("  KfLoader load   [--path <driver.sys>] [--name <ServiceName>]\n");
    printf("  KfLoader unload [--name <ServiceName>]\n");
    printf("  KfLoader status [--name <ServiceName>]\n");
    printf("  KfLoader info\n");
    printf("\nDefaults:\n");
    printf("  path: KernelFlirt.sys (same directory as loader)\n");
    printf("  name: KernelFlirt\n");
}

/* Wide on purpose: the A-version turns characters outside the ANSI code page
   (Cyrillic folder on an English VM) into '?', and the default path then fails. */
static void GetDefaultDriverPath(wchar_t *buffer, size_t bufferCount)
{
    wchar_t modulePath[MAX_PATH];
    wchar_t *lastSlash;

    GetModuleFileNameW(NULL, modulePath, MAX_PATH);
    modulePath[MAX_PATH - 1] = L'\0';
    lastSlash = wcsrchr(modulePath, L'\\');
    if (lastSlash) {
        *(lastSlash + 1) = L'\0';
    }
    _snwprintf(buffer, bufferCount - 1, L"%lsKernelFlirt.sys", modulePath);
    buffer[bufferCount - 1] = L'\0';
}

int main(int argc, char *argv[])
{
    const char    *command     = NULL;
    const char    *driverPath  = NULL;
    const wchar_t *driverPathW = NULL;
    const char    *serviceName = "KernelFlirt";
    wchar_t        defaultPath[MAX_PATH];
    wchar_t        convPath[MAX_PATH];
    wchar_t      **wargv;
    int            wargc = 0;
    int            i;

    /* Wide strings (%ls) are converted to the console's OEM code page */
    setlocale(LC_CTYPE, ".OCP");

    /* Same command line, lossless: used for --path */
    wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);

    /* With no arguments, default to "load" — the common case.
     * Explicit commands (unload/status/info) still work. */
    if (argc < 2) {
        command = "load";
    } else {
        command = argv[1];
    }

    /* Parse optional arguments */
    for (i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--path") == 0 && i + 1 < argc) {
            driverPath = argv[++i];
            if (wargv && wargc == argc) {
                driverPathW = wargv[i];
            } else {
                MultiByteToWideChar(CP_ACP, 0, driverPath, -1, convPath, MAX_PATH);
                convPath[MAX_PATH - 1] = L'\0';
                driverPathW = convPath;
            }
        } else if (strcmp(argv[i], "--name") == 0 && i + 1 < argc) {
            serviceName = argv[++i];
        }
    }

    if (_stricmp(command, "load") == 0) {
        if (!driverPathW) {
            GetDefaultDriverPath(defaultPath, MAX_PATH);
            driverPathW = defaultPath;
        }

        printf("[*] Loading driver: %ls\n", driverPathW);
        printf("[*] Service name:   %s\n", serviceName);

        /* Check environment */
        KfDetectVM();
        if (!KfCheckTestSigning()) {
            printf("[!] WARNING: Test signing may not be enabled.\n");
            printf("[!] Run: bcdedit /set testsigning on\n");
        }

        return KfLoadDriver(driverPathW, serviceName);

    } else if (_stricmp(command, "unload") == 0) {
        printf("[*] Unloading driver: %s\n", serviceName);
        return KfUnloadDriver(serviceName);

    } else if (_stricmp(command, "status") == 0) {
        return KfQueryStatus(serviceName);

    } else if (_stricmp(command, "info") == 0) {
        KfDetectVM();
        KfCheckTestSigning();
        return 0;

    } else {
        printf("[!] Unknown command: %s\n", command);
        PrintUsage();
        return 1;
    }
}
