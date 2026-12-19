#include <ntdef.h>
#include <ntifs.h>
#include <ntddk.h>

// ── Device names ──────────────────────────────────────────────
#define DEVICE_NAME     L"\\Device\\MemReader"
#define SYMLINK_NAME    L"\\DosDevices\\MemReader"

// ── IOCTL code ────────────────────────────────────────────────
#define IOCTL_READ_MEMORY  CTL_CODE(0x8000, 0x800, METHOD_BUFFERED, FILE_SPECIAL_ACCESS)

// ── Shared request structure (driver <-> usermode) ────────────
typedef struct _MEMORY_READ_REQUEST {
    ULONG   ProcessId;
    PVOID   Address;
    SIZE_T  Size;
    PVOID   OutputBuffer;
} MEMORY_READ_REQUEST, *PMEMORY_READ_REQUEST;

// ── Dynamically resolved function types ───────────────────────
typedef NTSTATUS (NTAPI *fn_MmCopyVirtualMemory)(
    PEPROCESS, PVOID, PEPROCESS, PVOID, SIZE_T, KPROCESSOR_MODE, PSIZE_T);
typedef NTSTATUS (NTAPI *fn_PsLookupProcessByProcessId)(HANDLE, PEPROCESS*);
typedef PEPROCESS (NTAPI *fn_PsGetCurrentProcess)(VOID);
typedef VOID (NTAPI *fn_ObDereferenceObject)(PVOID);
typedef NTSTATUS (NTAPI *fn_IoCreateDevice)(
    PDRIVER_OBJECT, ULONG, PUNICODE_STRING, DEVICE_TYPE, ULONG, BOOLEAN, PDEVICE_OBJECT*);
typedef VOID (NTAPI *fn_IoDeleteDevice)(PDEVICE_OBJECT);
typedef NTSTATUS (NTAPI *fn_IoCreateSymbolicLink)(PUNICODE_STRING, PUNICODE_STRING);
typedef NTSTATUS (NTAPI *fn_IoDeleteSymbolicLink)(PUNICODE_STRING);
typedef VOID (NTAPI *fn_IoCompleteRequest)(PIRP, CCHAR);
typedef PIO_STACK_LOCATION (NTAPI *fn_IoGetCurrentIrpStackLocation)(PIRP);
typedef NTSTATUS (NTAPI *fn_DbgPrint)(PCSTR, ...);

// ── Resolved function pointers (global) ───────────────────────
static fn_MmCopyVirtualMemory        pMmCopyVirtualMemory;
static fn_PsLookupProcessByProcessId pPsLookupProcessByProcessId;
static fn_PsGetCurrentProcess        pPsGetCurrentProcess;
static fn_ObDereferenceObject        pObDereferenceObject;
static fn_IoCreateDevice             pIoCreateDevice;
static fn_IoDeleteDevice             pIoDeleteDevice;
static fn_IoCreateSymbolicLink       pIoCreateSymbolicLink;
static fn_IoDeleteSymbolicLink       pIoDeleteSymbolicLink;
static fn_IoCompleteRequest          pIoCompleteRequest;
static fn_DbgPrint                   pDbgPrint;

// ── Globals ───────────────────────────────────────────────────
static PDEVICE_OBJECT g_DeviceObject = NULL;

// ── Resolve a kernel export by name ───────────────────────────
static PVOID Resolve(const wchar_t *name)
{
    UNICODE_STRING uname;
    RtlInitUnicodeString(&uname, name);
    return MmGetSystemRoutineAddress(&uname);
}

// ── Resolve all needed functions ──────────────────────────────
static BOOLEAN ResolveImports(void)
{
    pMmCopyVirtualMemory        = (fn_MmCopyVirtualMemory)       Resolve(L"MmCopyVirtualMemory");
    pPsLookupProcessByProcessId = (fn_PsLookupProcessByProcessId)Resolve(L"PsLookupProcessByProcessId");
    pPsGetCurrentProcess        = (fn_PsGetCurrentProcess)       Resolve(L"PsGetCurrentProcess");
    pObDereferenceObject        = (fn_ObDereferenceObject)       Resolve(L"ObfDereferenceObject");
    pIoCreateDevice             = (fn_IoCreateDevice)            Resolve(L"IoCreateDevice");
    pIoDeleteDevice             = (fn_IoDeleteDevice)            Resolve(L"IoDeleteDevice");
    pIoCreateSymbolicLink       = (fn_IoCreateSymbolicLink)      Resolve(L"IoCreateSymbolicLink");
    pIoDeleteSymbolicLink       = (fn_IoDeleteSymbolicLink)      Resolve(L"IoDeleteSymbolicLink");
    pIoCompleteRequest          = (fn_IoCompleteRequest)         Resolve(L"IoCompleteRequest");
    pDbgPrint                   = (fn_DbgPrint)                  Resolve(L"DbgPrint");

    // These are critical — can't run without them
    if (!pMmCopyVirtualMemory || !pPsLookupProcessByProcessId ||
        !pPsGetCurrentProcess || !pObDereferenceObject ||
        !pIoCreateDevice || !pIoDeleteDevice ||
        !pIoCreateSymbolicLink || !pIoDeleteSymbolicLink ||
        !pIoCompleteRequest) {
        return FALSE;
    }
    return TRUE;
}

// ── Read memory from a target process ─────────────────────────
static NTSTATUS ReadProcessMemory(
    ULONG   ProcessId,
    PVOID   SourceAddress,
    PVOID   TargetAddress,
    SIZE_T  Size)
{
    NTSTATUS  status;
    PEPROCESS process = NULL;
    SIZE_T    bytesRead = 0;

    status = pPsLookupProcessByProcessId((HANDLE)(ULONG_PTR)ProcessId, &process);
    if (!NT_SUCCESS(status)) {
        if (pDbgPrint) pDbgPrint("[MemReader] PsLookupProcessByProcessId failed: 0x%08X\n", status);
        return status;
    }

    status = pMmCopyVirtualMemory(
        process,
        SourceAddress,
        pPsGetCurrentProcess(),
        TargetAddress,
        Size,
        KernelMode,
        &bytesRead
    );

    pObDereferenceObject(process);

    if (!NT_SUCCESS(status)) {
        if (pDbgPrint) pDbgPrint("[MemReader] MmCopyVirtualMemory failed: 0x%08X\n", status);
    }

    return status;
}

// ── IRP_MJ_CREATE / IRP_MJ_CLOSE ─────────────────────────────
static NTSTATUS DispatchCreateClose(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    UNREFERENCED_PARAMETER(DeviceObject);

    Irp->IoStatus.Status      = STATUS_SUCCESS;
    Irp->IoStatus.Information  = 0;
    pIoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

// ── IRP_MJ_DEVICE_CONTROL ─────────────────────────────────────
static NTSTATUS DispatchDeviceControl(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    UNREFERENCED_PARAMETER(DeviceObject);

    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    PIO_STACK_LOCATION stack = IoGetCurrentIrpStackLocation(Irp);
    ULONG ioctl     = stack->Parameters.DeviceIoControl.IoControlCode;
    ULONG inLen     = stack->Parameters.DeviceIoControl.InputBufferLength;
    ULONG outLen    = stack->Parameters.DeviceIoControl.OutputBufferLength;
    ULONG_PTR info  = 0;

    switch (ioctl) {
    case IOCTL_READ_MEMORY: {
        if (inLen < sizeof(MEMORY_READ_REQUEST)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }

        PMEMORY_READ_REQUEST req = (PMEMORY_READ_REQUEST)Irp->AssociatedIrp.SystemBuffer;

        if (req->Size == 0 || req->Address == NULL) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }

        SIZE_T readSize = req->Size;
        if (outLen < readSize) {
            readSize = outLen;
        }

        if (readSize == 0) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }

        status = ReadProcessMemory(
            req->ProcessId,
            req->Address,
            Irp->AssociatedIrp.SystemBuffer,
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
    pIoCompleteRequest(Irp, IO_NO_INCREMENT);
    return status;
}

// ── Entry point (kdmapper compatible) ─────────────────────────
NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    UNREFERENCED_PARAMETER(RegistryPath);

    NTSTATUS status;

    // Step 1: resolve all kernel imports dynamically
    if (!ResolveImports()) {
        return STATUS_PROCEDURE_NOT_FOUND;
    }

    if (pDbgPrint) pDbgPrint("[MemReader] Imports resolved, setting up device...\n");

    // Step 2: create device and symlink
    UNICODE_STRING devName;
    UNICODE_STRING symlink;
    RtlInitUnicodeString(&devName, DEVICE_NAME);
    RtlInitUnicodeString(&symlink, SYMLINK_NAME);

    status = pIoCreateDevice(
        DriverObject,
        0,
        &devName,
        FILE_DEVICE_UNKNOWN,
        FILE_DEVICE_SECURE_OPEN,
        FALSE,
        &g_DeviceObject
    );
    if (!NT_SUCCESS(status)) {
        if (pDbgPrint) pDbgPrint("[MemReader] IoCreateDevice failed: 0x%08X\n", status);
        return status;
    }

    status = pIoCreateSymbolicLink(&symlink, &devName);
    if (!NT_SUCCESS(status)) {
        if (pDbgPrint) pDbgPrint("[MemReader] IoCreateSymbolicLink failed: 0x%08X\n", status);
        pIoDeleteDevice(g_DeviceObject);
        g_DeviceObject = NULL;
        return status;
    }

    // Step 3: set dispatch table
    DriverObject->MajorFunction[IRP_MJ_CREATE]         = DispatchCreateClose;
    DriverObject->MajorFunction[IRP_MJ_CLOSE]          = DispatchCreateClose;
    DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL] = DispatchDeviceControl;
    DriverObject->DriverUnload                         = NULL;  // no unload for mapped drivers

    if (pDbgPrint) pDbgPrint("[MemReader] Driver loaded (kdmapper). Device: \\\\.\\MemReader\n");
    return STATUS_SUCCESS;
}
