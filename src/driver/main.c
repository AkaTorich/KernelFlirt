/*
 * KernelFlirt - Kernel Driver
 * main.c - DriverEntry, DriverUnload, dispatch table
 */

#include <ntddk.h>
#include "../../include/kf_shared.h"
#include "debughook.h"
#include "ntqsi_hook.h"

/* Forward declarations */
DRIVER_INITIALIZE DriverEntry;
DRIVER_UNLOAD     KfUnload;

_Dispatch_type_(IRP_MJ_CREATE)
_Dispatch_type_(IRP_MJ_CLOSE)
DRIVER_DISPATCH   KfCreateClose;

_Dispatch_type_(IRP_MJ_DEVICE_CONTROL)
DRIVER_DISPATCH   KfDeviceControl;

_Dispatch_type_(IRP_MJ_POWER)
DRIVER_DISPATCH   KfPower;

_Dispatch_type_(IRP_MJ_SYSTEM_CONTROL)
DRIVER_DISPATCH   KfSystemControl;

/* Defined in ioctl.c */
extern NTSTATUS KfDispatchIoctl(PDEVICE_OBJECT DeviceObject, PIRP Irp);

/* Defined in breakpoint.c */
extern void KfRemoveAllBreakpoints(void);

/* Globals */
PDEVICE_OBJECT g_DeviceObject = NULL;

/* ntifs.h: TRUE, если в маркере включена группа «Администраторы»
 * (процесс запущен с повышенными правами или от SYSTEM). */
NTKERNELAPI BOOLEAN SeTokenIsAdmin(_In_ PACCESS_TOKEN Token);

NTSTATUS
DriverEntry(
    _In_ PDRIVER_OBJECT  DriverObject,
    _In_ PUNICODE_STRING RegistryPath
)
{
    NTSTATUS        status;
    UNICODE_STRING  deviceName;
    UNICODE_STRING  symlinkName;

    UNREFERENCED_PARAMETER(RegistryPath);

    DbgPrint("[KernelFlirt] DriverEntry: loading driver v%X\n", KF_VERSION);

    /* Create device object */
    RtlInitUnicodeString(&deviceName, KF_DEVICE_NAME);

    status = IoCreateDevice(
        DriverObject,
        0,                          /* DeviceExtensionSize */
        &deviceName,
        FILE_DEVICE_UNKNOWN,
        FILE_DEVICE_SECURE_OPEN,
        FALSE,                      /* Exclusive */
        &g_DeviceObject
    );

    if (!NT_SUCCESS(status)) {
        DbgPrint("[KernelFlirt] IoCreateDevice failed: 0x%08X\n", status);
        return status;
    }

    /* Create symbolic link for usermode access */
    RtlInitUnicodeString(&symlinkName, KF_SYMLINK_NAME);

    status = IoCreateSymbolicLink(&symlinkName, &deviceName);

    if (!NT_SUCCESS(status)) {
        DbgPrint("[KernelFlirt] IoCreateSymbolicLink failed: 0x%08X\n", status);
        IoDeleteDevice(g_DeviceObject);
        g_DeviceObject = NULL;
        return status;
    }

    /* Set dispatch routines */
    DriverObject->MajorFunction[IRP_MJ_CREATE]         = KfCreateClose;
    DriverObject->MajorFunction[IRP_MJ_CLOSE]          = KfCreateClose;
    DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL] = KfDeviceControl;
    DriverObject->MajorFunction[IRP_MJ_POWER]          = KfPower;
    DriverObject->MajorFunction[IRP_MJ_SYSTEM_CONTROL] = KfSystemControl;
    DriverObject->DriverUnload                          = KfUnload;

    /* Use direct I/O for better performance with large buffers */
    g_DeviceObject->Flags |= DO_DIRECT_IO;
    g_DeviceObject->Flags &= ~DO_DEVICE_INITIALIZING;

    /* Initialize debug hook subsystem */
    KfDebugHookInit();

    DbgPrint("[KernelFlirt] Driver loaded successfully\n");
    return STATUS_SUCCESS;
}

/* Power IRP handler — pass down or complete.
 * Without this, DRIVER_POWER_STATE_FAILURE BSOD occurs
 * when the system enters sleep/hibernate. */
NTSTATUS
KfPower(
    _In_ PDEVICE_OBJECT DeviceObject,
    _Inout_ PIRP        Irp
)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    PoStartNextPowerIrp(Irp);
    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

/* WMI/System Control handler — complete with success. */
NTSTATUS
KfSystemControl(
    _In_ PDEVICE_OBJECT DeviceObject,
    _Inout_ PIRP        Irp
)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

VOID
KfUnload(
    _In_ PDRIVER_OBJECT DriverObject
)
{
    UNICODE_STRING symlinkName;

    UNREFERENCED_PARAMETER(DriverObject);

    DbgPrint("[KernelFlirt] Unloading driver\n");

    /* Снять все точки останова, пока обработчик ещё жив: оставленный INT3
     * в коде ядра после выгрузки = необработанное исключение = синий экран,
     * в процессе — его падение. */
    KfRemoveAllBreakpoints();

    /* Remove hooks before destroying device */
    KfNtQsiCleanup();
    KfDebugHookCleanup();

    RtlInitUnicodeString(&symlinkName, KF_SYMLINK_NAME);
    IoDeleteSymbolicLink(&symlinkName);

    if (g_DeviceObject) {
        IoDeleteDevice(g_DeviceObject);
        g_DeviceObject = NULL;
    }

    DbgPrint("[KernelFlirt] Driver unloaded\n");
}

NTSTATUS
KfCreateClose(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PIRP           Irp
)
{
    PIO_STACK_LOCATION st = IoGetCurrentIrpStackLocation(Irp);
    NTSTATUS status = STATUS_SUCCESS;

    UNREFERENCED_PARAMETER(DeviceObject);

    /*
     * Открывать устройство — только администратору или SYSTEM.
     * IoCreateDevice даёт устройству права по умолчанию, а все IOCTL
     * объявлены с FILE_ANY_ACCESS: без этой проверки любой пользователь
     * без прав администратора мог читать и писать память ядра.
     * (KfRelay и KfLoader и так работают только с правами администратора.)
     */
    if (st->MajorFunction == IRP_MJ_CREATE && Irp->RequestorMode == UserMode) {
        BOOLEAN allowed = FALSE;
        PIO_SECURITY_CONTEXT sc = st->Parameters.Create.SecurityContext;
        if (sc != NULL && sc->AccessState != NULL) {
            PSECURITY_SUBJECT_CONTEXT subj = &sc->AccessState->SubjectSecurityContext;
            PACCESS_TOKEN token = subj->ClientToken ? subj->ClientToken : subj->PrimaryToken;
            if (token != NULL && SeTokenIsAdmin(token))
                allowed = TRUE;
        }
        if (!allowed)
            status = STATUS_ACCESS_DENIED;
    }

    Irp->IoStatus.Status      = status;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);

    return status;
}

NTSTATUS
KfDeviceControl(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PIRP           Irp
)
{
    return KfDispatchIoctl(DeviceObject, Irp);
}
