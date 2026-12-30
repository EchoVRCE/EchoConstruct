#include "vtable_slot.hpp"

#include <windows.h>

#include <cstdio>
#include <string>

namespace echo::maploader {

bool slot_holds(void* const* slot, std::uintptr_t stock, const char* what, const LogSink& log) {
    std::uintptr_t held = 0;
    SIZE_T         copied = 0;
    char           line[192];
    if (!ReadProcessMemory(GetCurrentProcess(), slot, &held, sizeof held, &copied) || copied != sizeof held) {
        std::snprintf(line, sizeof line, "loader.slot.refused the %s slot is not readable", what);
        log(line);
        return false;
    }
    if (held == stock) return true;
    std::snprintf(line, sizeof line, "loader.slot.refused the %s slot holds 0x%llX, not 0x%llX; another module owns it", what,
                  static_cast<unsigned long long>(held), static_cast<unsigned long long>(stock));
    log(line);
    return false;
}

bool store_slot(void** slot, void* function, const char* what, const LogSink& log) {
    DWORD old = 0;
    if (!VirtualProtect(slot, sizeof *slot, PAGE_READWRITE, &old)) {
        log(std::string("loader.slot.refused VirtualProtect on the ") + what + " slot failed (error " +
            std::to_string(GetLastError()) + ")");
        return false;
    }
    *slot = function;
    VirtualProtect(slot, sizeof *slot, old, &old);
    return true;
}

}  // namespace echo::maploader
