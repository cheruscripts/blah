#pragma once

// ── Shared definitions: include in both driver and usermode code ──

#include <winioctl.h>

#define IOCTL_READ_MEMORY  CTL_CODE(0x8000, 0x800, METHOD_BUFFERED, FILE_SPECIAL_ACCESS)

typedef struct _MEMORY_READ_REQUEST {
    unsigned long  ProcessId;      // target PID
    void*          Address;        // virtual address in target process
    size_t         Size;           // bytes to read
    void*          OutputBuffer;   // (unused by driver, kept for compat)
} MEMORY_READ_REQUEST, *PMEMORY_READ_REQUEST;
