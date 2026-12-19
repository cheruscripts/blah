// Example usermode client — reads memory from a target process via the driver.
// Compile with: cl example_client.c /Fe:reader.exe

#include <stdio.h>
#include <windows.h>
#include "shared.h"

// Open a handle to the driver device.
static HANDLE OpenDriver(void) {
    HANDLE hDevice = CreateFileW(
        L"\\\\.\\MemReader",
        GENERIC_READ | GENERIC_WRITE,
        0, NULL,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        NULL
    );
    if (hDevice == INVALID_HANDLE_VALUE) {
        printf("Failed to open driver: %lu\n", GetLastError());
    }
    return hDevice;
}

// Read memory from a target process.
// Returns TRUE on success, FALSE on failure.
static BOOL ReadMemory(HANDLE hDevice, DWORD pid, void* address, void* buffer, size_t size) {
    MEMORY_READ_REQUEST req = {0};
    req.ProcessId   = pid;
    req.Address     = address;
    req.Size        = size;

    DWORD bytesReturned = 0;
    BOOL ok = DeviceIoControl(
        hDevice,
        IOCTL_READ_MEMORY,
        &req, sizeof(req),      // input
        buffer, (DWORD)size,    // output
        &bytesReturned,
        NULL
    );

    if (!ok) {
        printf("DeviceIoControl failed: %lu\n", GetLastError());
    }
    return ok;
}

int main(int argc, char* argv[]) {
    if (argc < 3) {
        printf("Usage: reader.exe <pid> <hex_address> [size]\n");
        printf("  Example: reader.exe 1234 0x7FF600000000 64\n");
        return 1;
    }

    DWORD pid          = (DWORD)atoi(argv[1]);
    void* address      = (void*)(ULONG_PTR)strtoull(argv[2], NULL, 16);
    size_t size        = (argc > 3) ? (size_t)atoi(argv[3]) : 64;

    HANDLE hDevice = OpenDriver();
    if (hDevice == INVALID_HANDLE_VALUE) return 1;

    unsigned char* buf = (unsigned char*)malloc(size);
    if (!buf) { CloseHandle(hDevice); return 1; }

    if (ReadMemory(hDevice, pid, address, buf, size)) {
        // Hex dump
        printf("Read %zu bytes from PID %lu @ %p:\n\n", size, pid, address);
        for (size_t i = 0; i < size; i++) {
            printf("%02X ", buf[i]);
            if ((i + 1) % 16 == 0) printf("\n");
        }
        if (size % 16 != 0) printf("\n");
    }

    free(buf);
    CloseHandle(hDevice);
    return 0;
}
