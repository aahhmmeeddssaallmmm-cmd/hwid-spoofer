#include <ntddk.h>
#include <wdm.h>
#include <ntddstor.h>
#include <mountmgr.h>

#define DEVICE_NAME  L"\\Device\\HWIDSpoof"
#define DEVICE_LINK  L"\\DosDevices\\HWIDSpoof"
#define POOL_TAG     'DWSH'

#define IOCTL_SET_DISK_SERIAL   CTL_CODE(FILE_DEVICE_UNKNOWN,0x801,METHOD_BUFFERED,FILE_ANY_ACCESS)
#define IOCTL_SET_VOLUME_SERIAL CTL_CODE(FILE_DEVICE_UNKNOWN,0x802,METHOD_BUFFERED,FILE_ANY_ACCESS)

typedef struct { WCHAR Serial[64]; } SET_SERIAL_REQ;

static PDRIVER_DISPATCH g_OriginalDiskDispatch   = NULL;
static PDRIVER_DISPATCH g_OriginalVolumeDispatch = NULL;
static PDRIVER_OBJECT   g_DiskDriverObj          = NULL;
static PDRIVER_OBJECT   g_VolumeDriverObj        = NULL;

static WCHAR g_FakeDiskSerial[64]  = L"FAKESRL1234567890";
static WCHAR g_FakeVolumeSerial[9] = L"DEADBEEF";

static void OverwriteAscii(char* dst, const WCHAR* src, ULONG maxLen) {
    ULONG i = 0;
    while (src[i] && i < maxLen - 1) { dst[i] = (char)src[i]; i++; }
    while (i < maxLen - 1) { dst[i++] = ' '; }
    dst[maxLen - 1] = '\0';
}

static NTSTATUS DiskIrpCompletion(PDEVICE_OBJECT DevObj, PIRP Irp, PVOID Context) {
    UNREFERENCED_PARAMETER(DevObj);
    UNREFERENCED_PARAMETER(Context);
    if (NT_SUCCESS(Irp->IoStatus.Status)) {
        PSTORAGE_DEVICE_DESCRIPTOR desc =
            (PSTORAGE_DEVICE_DESCRIPTOR)Irp->AssociatedIrp.SystemBuffer;
        if (desc &&
            Irp->IoStatus.Information >= sizeof(STORAGE_DEVICE_DESCRIPTOR) &&
            desc->SerialNumberOffset != 0 &&
            desc->SerialNumberOffset < Irp->IoStatus.Information) {
            char* serial = (char*)desc + desc->SerialNumberOffset;
            ULONG space  = (ULONG)(Irp->IoStatus.Information - desc->SerialNumberOffset);
            if (space > 0)
                OverwriteAscii(serial, g_FakeDiskSerial, min(space, 32));
        }
    }
    if (Irp->PendingReturned) IoMarkIrpPending(Irp);
    return STATUS_CONTINUE_COMPLETION;
}

static NTSTATUS HookedDiskDispatch(PDEVICE_OBJECT DevObj, PIRP Irp) {
    PIO_STACK_LOCATION stack = IoGetCurrentIrpStackLocation(Irp);
    if (stack->MajorFunction == IRP_MJ_DEVICE_CONTROL &&
        stack->Parameters.DeviceIoControl.IoControlCode == IOCTL_STORAGE_QUERY_PROPERTY) {
        PSTORAGE_PROPERTY_QUERY query =
            (PSTORAGE_PROPERTY_QUERY)Irp->AssociatedIrp.SystemBuffer;
        if (query && query->PropertyId == StorageDeviceProperty) {
            IoCopyCurrentIrpStackLocationToNext(Irp);
            IoSetCompletionRoutine(Irp, DiskIrpCompletion, NULL, TRUE, TRUE, TRUE);
            return IoCallDriver(DevObj, Irp);
        }
    }
    IoSkipCurrentIrpStackLocation(Irp);
    return g_OriginalDiskDispatch(DevObj, Irp);
}

static NTSTATUS VolumeIrpCompletion(PDEVICE_OBJECT DevObj, PIRP Irp, PVOID Context) {
    UNREFERENCED_PARAMETER(DevObj);
    UNREFERENCED_PARAMETER(Context);
    if (NT_SUCCESS(Irp->IoStatus.Status)) {
        PULONGLONG pSerial = (PULONGLONG)Irp->AssociatedIrp.SystemBuffer;
        if (pSerial && Irp->IoStatus.Information >= sizeof(ULONGLONG)) {
            ULONG fakeSerial = 0xDEADBEEF;
            *pSerial = (*pSerial & 0xFFFFFFFF00000000ULL) | fakeSerial;
        }
    }
    if (Irp->PendingReturned) IoMarkIrpPending(Irp);
    return STATUS_CONTINUE_COMPLETION;
}

static NTSTATUS HookedVolumeDispatch(PDEVICE_OBJECT DevObj, PIRP Irp) {
    PIO_STACK_LOCATION stack = IoGetCurrentIrpStackLocation(Irp);
    if (stack->MajorFunction == IRP_MJ_FILE_SYSTEM_CONTROL) {
        ULONG code = stack->Parameters.FileSystemControl.FsControlCode;
        if (code == 0x00090064 || code == 0x000900A8) {
            IoCopyCurrentIrpStackLocationToNext(Irp);
            IoSetCompletionRoutine(Irp, VolumeIrpCompletion, NULL, TRUE, TRUE, TRUE);
            return IoCallDriver(DevObj, Irp);
        }
    }
    IoSkipCurrentIrpStackLocation(Irp);
    return g_OriginalVolumeDispatch(DevObj, Irp);
}

static NTSTATUS HookDiskDriver(void) {
    UNICODE_STRING diskName;
    RtlInitUnicodeString(&diskName, L"\\Driver\\disk");
    NTSTATUS status = ObReferenceObjectByName(&diskName, OBJ_CASE_INSENSITIVE,
        NULL, 0, *IoDriverObjectType, KernelMode, NULL, (PVOID*)&g_DiskDriverObj);
    if (!NT_SUCCESS(status)) return status;
    g_OriginalDiskDispatch = g_DiskDriverObj->MajorFunction[IRP_MJ_DEVICE_CONTROL];
    InterlockedExchangePointer(
        (PVOID*)&g_DiskDriverObj->MajorFunction[IRP_MJ_DEVICE_CONTROL],
        HookedDiskDispatch);
    return STATUS_SUCCESS;
}

static NTSTATUS HookVolumeDriver(void) {
    UNICODE_STRING ntfsName;
    RtlInitUnicodeString(&ntfsName, L"\\FileSystem\\Ntfs");
    NTSTATUS status = ObReferenceObjectByName(&ntfsName, OBJ_CASE_INSENSITIVE,
        NULL, 0, *IoDriverObjectType, KernelMode, NULL, (PVOID*)&g_VolumeDriverObj);
    if (!NT_SUCCESS(status)) return status;
    g_OriginalVolumeDispatch = g_VolumeDriverObj->MajorFunction[IRP_MJ_FILE_SYSTEM_CONTROL];
    InterlockedExchangePointer(
        (PVOID*)&g_VolumeDriverObj->MajorFunction[IRP_MJ_FILE_SYSTEM_CONTROL],
        HookedVolumeDispatch);
    return STATUS_SUCCESS;
}

static NTSTATUS DispatchControl(PDEVICE_OBJECT DevObj, PIRP Irp) {
    UNREFERENCED_PARAMETER(DevObj);
    PIO_STACK_LOCATION stack = IoGetCurrentIrpStackLocation(Irp);
    NTSTATUS status = STATUS_SUCCESS;
    ULONG code = stack->Parameters.DeviceIoControl.IoControlCode;
    SET_SERIAL_REQ* req = (SET_SERIAL_REQ*)Irp->AssociatedIrp.SystemBuffer;
    if (req && stack->Parameters.DeviceIoControl.InputBufferLength >= sizeof(SET_SERIAL_REQ)) {
        if (code == IOCTL_SET_DISK_SERIAL)
            RtlCopyMemory(g_FakeDiskSerial, req->Serial, sizeof(g_FakeDiskSerial));
        else if (code == IOCTL_SET_VOLUME_SERIAL)
            RtlCopyMemory(g_FakeVolumeSerial, req->Serial, sizeof(g_FakeVolumeSerial));
        else
            status = STATUS_INVALID_DEVICE_REQUEST;
    } else {
        status = STATUS_BUFFER_TOO_SMALL;
    }
    Irp->IoStatus.Status = status;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return status;
}

static NTSTATUS DispatchCreateClose(PDEVICE_OBJECT DevObj, PIRP Irp) {
    UNREFERENCED_PARAMETER(DevObj);
    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

VOID DriverUnload(PDRIVER_OBJECT DriverObject) {
    if (g_DiskDriverObj && g_OriginalDiskDispatch) {
        InterlockedExchangePointer(
            (PVOID*)&g_DiskDriverObj->MajorFunction[IRP_MJ_DEVICE_CONTROL],
            g_OriginalDiskDispatch);
        ObDereferenceObject(g_DiskDriverObj);
    }
    if (g_VolumeDriverObj && g_OriginalVolumeDispatch) {
        InterlockedExchangePointer(
            (PVOID*)&g_VolumeDriverObj->MajorFunction[IRP_MJ_FILE_SYSTEM_CONTROL],
            g_OriginalVolumeDispatch);
        ObDereferenceObject(g_VolumeDriverObj);
    }
    UNICODE_STRING link;
    RtlInitUnicodeString(&link, DEVICE_LINK);
    IoDeleteSymbolicLink(&link);
    IoDeleteDevice(DriverObject->DeviceObject);
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath) {
    UNREFERENCED_PARAMETER(RegistryPath);
    UNICODE_STRING devName, linkName;
    RtlInitUnicodeString(&devName,  DEVICE_NAME);
    RtlInitUnicodeString(&linkName, DEVICE_LINK);
    PDEVICE_OBJECT devObj;
    NTSTATUS status = IoCreateDevice(DriverObject, 0, &devName,
                                     FILE_DEVICE_UNKNOWN, 0, FALSE, &devObj);
    if (!NT_SUCCESS(status)) return status;
    IoCreateSymbolicLink(&linkName, &devName);
    DriverObject->MajorFunction[IRP_MJ_CREATE]         = DispatchCreateClose;
    DriverObject->MajorFunction[IRP_MJ_CLOSE]          = DispatchCreateClose;
    DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL] = DispatchControl;
    DriverObject->DriverUnload                          = DriverUnload;
    devObj->Flags &= ~DO_DEVICE_INITIALIZING;
    HookDiskDriver();
    HookVolumeDriver();
    return STATUS_SUCCESS;
}
