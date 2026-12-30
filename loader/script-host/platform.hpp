// All the host needs from the system.
#pragma once

#include <cstddef>

namespace script_host::platform {

// False when any of the bytes can't be read.
bool read_memory(const void* from, void* to, std::size_t size);

// The module this code is part of.
void* own_module();

}  // namespace script_host::platform
