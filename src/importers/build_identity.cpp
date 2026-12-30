#include <echo/importers/palette_index.hpp>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <filesystem>
#include <string>
#include <system_error>

namespace echo::importers {

const std::string& running_build_identity() {
    static const std::string identity = [] {
        std::wstring module(32768, L'\0');
        module.resize(GetModuleFileNameW(nullptr, module.data(), static_cast<DWORD>(module.size())));
        const std::filesystem::path exe(module);
        std::error_code ec;
        const auto size = std::filesystem::file_size(exe, ec);
        const auto stamp = std::filesystem::last_write_time(exe, ec).time_since_epoch().count();
        const std::u8string path = exe.generic_u8string();
        return std::string(reinterpret_cast<const char*>(path.data()), path.size()) + "|" + std::to_string(size) + "|" +
               std::to_string(stamp);
    }();
    return identity;
}

}  // namespace echo::importers
