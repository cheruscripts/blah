#include <ntdef.h>
#include <ntifs.h>
#include <ntddk.h>

// ── Device names ──────────────────────────────────────────────
#define DEVICE_NAME     L"\\Device\\MemReader"
#define SYMLINK_NAME    L"\\DosDevices\\MemReader"

// ── IOCTL code ────────────────────────────────────────────────
// CTL_CODE(DeviceType, Function, Method, Access)
#define IOCTL_READ_MEMORY  CTL_CODE(0x8000, 0x800, METHOD_BUFFERED, FILE_SPECIAL_ACCESS)

// ── Shared request structure (driver <-> usermode) ────────────
typedef struct _MEMORY_READ_REQUEST {
    ULONG   ProcessId;      // target PID
    PVOID   Address;        // virtual address in target process
    SIZE_T  Size;           // bytes to read
    PVOID   OutputBuffer;   // usermode buffer to receive data
} MEMORY_READ_REQUEST, *PMEMORY_READ_REQUEST;

// ── Undocumented but stable ntoskrnl export ───────────────────
NTSTATUS NTAPI MmCopyVirtualMemory(
    PEPROCESS  SourceProcess,
    PVOID      SourceAddress,
    PEPROCESS  TargetProcess,
    PVOID      TargetAddress,
    SIZE_T     BufferSize,
    KPROCESSOR_MODE PreviousMode,
    PSIZE_T    ReturnSize
);

// ── Forward declarations ──────────────────────────────────────
DRIVER_INITIALIZE DriverEntry;
DRIVER_UNLOAD     DriverUnload;

_Dispatch_type_(IRP_MJ_CREATE)
_Dispatch_type_(IRP_MJ_CLOSE)
DRIVER_DISPATCH   DispatchCreateClose;

_Dispatch_type_(IRP_MJ_DEVICE_CONTROL)
DRIVER_DISPATCH   DispatchDeviceControl;

#pragma alloc_text(INIT, DriverEntry)
#pragma alloc_text(PAGE, DriverUnload)
#pragma alloc_text(PAGE, DispatchCreateClose)
#pragma alloc_text(PAGE, DispatchDeviceControl)

// ── Globals ───────────────────────────────────────────────────
PDEVICE_OBJECT g_DeviceObject = NULL;

// ── Read memory from a target process ─────────────────────────
static NTSTATUS ReadProcessMemory(
    _In_  ULONG   ProcessId,
    _In_  PVOID   SourceAddress,
    _Out_ PVOID   TargetAddress,
    _In_  SIZE_T  Size)
{
    NTSTATUS  status;
    PEPROCESS process = NULL;
    SIZE_T    bytesRead = 0;

    // Look up the target process by PID.
    status = PsLookupProcessByProcessId((HANDLE)(ULONG_PTR)ProcessId, &process);
    if (!NT_SUCCESS(status)) {
        DbgPrint("[MemReader] PsLookupProcessByProcessId failed for PID %lu: 0x%08X\n",
                 ProcessId, status);
        return status;
    }

    // Copy from target process into our (kernel/calling) process.
    status = MmCopyVirtualMemory(
        process,                // source process
        SourceAddress,          // source address
        PsGetCurrentProcess(),  // target process (us)
        TargetAddress,          // target address  (our buffer)
        Size,
        KernelMode,
        &bytesRead
    );

    // ALWAYS dereference — even on failure above, the lookup succeeded.
    ObDereferenceObject(process);

    if (!NT_SUCCESS(status)) {
        DbgPrint("[MemReader] MmCopyVirtualMemory failed: 0x%08X\n", status);
    }

    return status;
}

// ── IRP_MJ_CREATE / IRP_MJ_CLOSE ─────────────────────────────
NTSTATUS DispatchCreateClose(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    PAGED_CODE();

    Irp->IoStatus.Status      = STATUS_SUCCESS;
    Irp->IoStatus.Information  = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

// ── IRP_MJ_DEVICE_CONTROL ─────────────────────────────────────
NTSTATUS DispatchDeviceControl(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    PAGED_CODE();

    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    PIO_STACK_LOCATION stack = IoGetCurrentIrpStackLocation(Irp);
    ULONG ioctl     = stack->Parameters.DeviceIoControl.IoControlCode;
    ULONG inLen     = stack->Parameters.DeviceIoControl.InputBufferLength;
    ULONG outLen    = stack->Parameters.DeviceIoControl.OutputBufferLength;
    ULONG_PTR info  = 0;

    switch (ioctl) {
    case IOCTL_READ_MEMORY: {
        // Validate input size.
        if (inLen < sizeof(MEMORY_READ_REQUEST)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }

        PMEMORY_READ_REQUEST req = (PMEMORY_READ_REQUEST)Irp->AssociatedIrp.SystemBuffer;

        // Sanity checks.
        if (req->Size == 0 || req->Address == NULL) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }

        // Cap read size to output buffer length.
        SIZE_T readSize = req->Size;
        if (outLen < readSize) {
            readSize = outLen;
        }

        if (readSize == 0) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }

        // METHOD_BUFFERED: SystemBuffer is both input and output.
        // We read directly into it; the I/O manager copies it back to usermode.
        status = ReadProcessMemory(
            req->ProcessId,
            req->Address,
            Irp->AssociatedIrp.SystemBuffer,  // output goes here
            readSize
        );

        if (NT_SUCCESS(status)) {
            info = readSize;
        }
        break;
    }
    default:
        status = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    Irp->IoStatus.Status      = status;
    Irp->IoStatus.Information  = info;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return status;
}

// ── Unload ────────────────────────────────────────────────────
VOID DriverUnload(PDRIVER_OBJECT DriverObject)
{
    UNREFERENCED_PARAMETER(DriverObject);
    PAGED_CODE();

    UNICODE_STRING symlink = RTL_CONSTANT_STRING(SYMLINK_NAME);
    IoDeleteSymbolicLink(&symlink);

    if (g_DeviceObject) {
        IoDeleteDevice(g_DeviceObject);
        g_DeviceObject = NULL;
    }

    DbgPrint("[MemReader] Driver unloaded.\n");
}

// ── Entry point ───────────────────────────────────────────────
NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    UNREFERENCED_PARAMETER(RegistryPath);

    NTSTATUS       status;
    UNICODE_STRING devName  = RTL_CONSTANT_STRING(DEVICE_NAME);
    UNICODE_STRING symlink  = RTL_CONSTANT_STRING(SYMLINK_NAME);

    // Create the device object.
    status = IoCreateDevice(
        DriverObject,
        0,                          // no device extension
        &devName,
        FILE_DEVICE_UNKNOWN,
        FILE_DEVICE_SECURE_OPEN,
        FALSE,                      // not exclusive
        &g_DeviceObject
    );
    if (!NT_SUCCESS(status)) {
        DbgPrint("[MemReader] IoCreateDevice failed: 0x%08X\n", status);
        return status;
    }

    // Create the symbolic link so usermode can open \\.\MemReader
    status = IoCreateSymbolicLink(&symlink, &devName);
    if (!NT_SUCCESS(status)) {
        DbgPrint("[MemReader] IoCreateSymbolicLink failed: 0x%08X\n", status);
        IoDeleteDevice(g_DeviceObject);
        g_DeviceObject = NULL;
        return status;
    }

    // Set up dispatch routines.
    DriverObject->MajorFunction[IRP_MJ_CREATE]         = DispatchCreateClose;
    DriverObject->MajorFunction[IRP_MJ_CLOSE]          = DispatchCreateClose;
    DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL] = DispatchDeviceControl;
    DriverObject->DriverUnload                         = DriverUnload;

    DbgPrint("[MemReader] Driver loaded. Device: \\\\.\\MemReader\n");
    return STATUS_SUCCESS;
}
