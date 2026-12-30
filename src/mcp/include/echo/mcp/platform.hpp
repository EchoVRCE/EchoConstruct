#pragma once

// The platform half of the client side: a loopback HTTP transport, the owner-only runtime file and a process check.
// platform_win32.cpp implements these on Windows; a Quest build supplies its own and keeps every caller unchanged.

#include <filesystem>
#include <memory>
#include <string>

#include <echo/mcp/client.hpp>

namespace echo::mcp {

std::unique_ptr<Transport> make_http_transport(u16 port, std::string token);

// Writes `bytes` to `path` readable and writable by the current user only, replacing any old file in one step, so
// a reader never sees half a file or a looser ACL.
bool write_private_file(const std::filesystem::path& path, std::string_view bytes, std::string& error);

bool process_alive(u32 pid);
u32  current_process_id();

}  // namespace echo::mcp
