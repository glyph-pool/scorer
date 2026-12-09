#include <cstring>

// NO_UEFI platform shims used by the vendored qubic/core scoring headers.
// These are the only symbols the core headers need from the platform layer.

void setMem(void* buffer, unsigned long long size, unsigned char value) {
    std::memset(buffer, value, static_cast<size_t>(size));
}

void copyMem(void* destination, const void* source, unsigned long long length) {
    std::memcpy(destination, source, static_cast<size_t>(length));
}
