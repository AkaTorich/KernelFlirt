/*
 * KfTestDriver - простой драйвер для проверки отладчика KernelFlirt.
 * Раз в секунду поток вызывает KfTestWork, которая считает сумму 1..1000
 * и прибавляет её к счётчику. Больше ничего не делает.
 */

#include <ntddk.h>

DRIVER_INITIALIZE   DriverEntry;
DRIVER_UNLOAD       KfTestUnload;
KSTART_ROUTINE      KfTestThread;

static KEVENT           g_Stop;
static PVOID            g_Thread = NULL;
volatile ULONG64        g_Counter = 0;

__declspec(noinline)
void KfTestWork(void)
{
    ULONG64 sum = 0;
    ULONG i;

    for (i = 1; i <= 1000; i++)
        sum += i;

    g_Counter += sum;
}

_Use_decl_annotations_
void KfTestThread(PVOID context)
{
    LARGE_INTEGER interval;

    UNREFERENCED_PARAMETER(context);
    interval.QuadPart = -10000000LL;    /* 1 секунда */

    while (KeWaitForSingleObject(&g_Stop, Executive, KernelMode, FALSE, &interval) == STATUS_TIMEOUT)
        KfTestWork();

    PsTerminateSystemThread(STATUS_SUCCESS);
}

_Use_decl_annotations_
void KfTestUnload(PDRIVER_OBJECT driverObject)
{
    UNREFERENCED_PARAMETER(driverObject);

    KeSetEvent(&g_Stop, IO_NO_INCREMENT, FALSE);
    KeWaitForSingleObject(g_Thread, Executive, KernelMode, FALSE, NULL);
    ObDereferenceObject(g_Thread);
}

_Use_decl_annotations_
NTSTATUS DriverEntry(PDRIVER_OBJECT driverObject, PUNICODE_STRING registryPath)
{
    HANDLE handle;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(registryPath);

    KeInitializeEvent(&g_Stop, NotificationEvent, FALSE);

    status = PsCreateSystemThread(&handle, THREAD_ALL_ACCESS, NULL, NULL, NULL, KfTestThread, NULL);
    if (!NT_SUCCESS(status))
        return status;

    status = ObReferenceObjectByHandle(handle, SYNCHRONIZE, *PsThreadType, KernelMode, &g_Thread, NULL);
    ZwClose(handle);
    if (!NT_SUCCESS(status)) {
        /* Без ссылки на поток выгрузку не дождаться — останавливаем поток
         * и ждём, пока он выйдет из цикла (ожидание прерывается сразу). */
        LARGE_INTEGER wait;
        KeSetEvent(&g_Stop, IO_NO_INCREMENT, FALSE);
        wait.QuadPart = -10000LL * 200;
        KeDelayExecutionThread(KernelMode, FALSE, &wait);
        return status;
    }

    driverObject->DriverUnload = KfTestUnload;
    return STATUS_SUCCESS;
}
