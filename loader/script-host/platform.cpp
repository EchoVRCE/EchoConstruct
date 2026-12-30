#include "platform.hpp"

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#include <sys/uio.h>
#include <unistd.h>
#endif

namespace script_host::platform {

#ifdef _WIN32

bool read_memory(const void* from, void* to, std::size_t size) {
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), from, to, size, &got) && got == size;
}

void* own_module() {
    HMODULE module = nullptr;
    const DWORD by_address = GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT;
    GetModuleHandleExW(by_address, reinterpret_cast<LPCWSTR>(&own_module), &module);
    return module;
}

#else

bool read_memory(const void* from, void* to, std::size_t size) {
    const iovec source{const_cast<void*>(from), size}, target{to, size};
    return process_vm_readv(getpid(), &target, 1, &source, 1, 0) == static_cast<ssize_t>(size);
}

void* own_module() {
    // What dlopen returns, not the base address: the game keeps that. It stays the same while the library is loaded.
    static void* const handle = []() -> void* {
        Dl_info module{};
        if (dladdr(reinterpret_cast<void*>(&own_module), &module) == 0) return nullptr;
        void* const opened = dlopen(module.dli_fname, RTLD_NOW | RTLD_NOLOAD);
        if (opened) dlclose(opened);
        return opened;
    }();
    return handle;
}

#endif

}  // namespace script_host::platform
