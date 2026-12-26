#pragma once
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace fc {

// Reads/writes through the kernel so a stale pointer fails instead of crashing.
inline bool safeCopy(void *to, const void *from, std::size_t size, bool write) {
    if (!to || !from) return false;
    struct iovec local { write ? const_cast<void *>(from) : to, size };
    struct iovec remote { write ? to : const_cast<void *>(from), size };
    const long n = syscall(write ? SYS_process_vm_writev : SYS_process_vm_readv, getpid(), &local, 1UL, &remote, 1UL, 0UL);
    if (n == static_cast<long>(size)) return true;
    if (n >= 0 || errno == EFAULT) return false;
    if (errno != ENOSYS && errno != EPERM) return false;
    const auto value = reinterpret_cast<std::uintptr_t>(write ? to : from);
    if (value < 0x10000 || (value & 0x3) != 0) return false;
    std::memcpy(to, from, size);
    return true;
}
inline bool safeRead(const void *address, void *out, std::size_t size) { return safeCopy(out, address, size, false); }
inline bool safeWrite(void *address, const void *in, std::size_t size) { return safeCopy(address, in, size, true); }

template <typename T>
T readAt(const void *base, std::size_t offset) {
    T value{};
    if (base) safeRead(static_cast<const char *>(base) + offset, &value, sizeof(T));
    return value;
}

}  // namespace fc
