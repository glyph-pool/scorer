#pragma once

// Minimal NO_UEFI platform shim for the vendored qubic/core scoring headers.
// Implemented in src/core/core_platform.cpp.

void setMem(void* buffer, unsigned long long size, unsigned char value);
void copyMem(void* destination, const void* source, unsigned long long length);
