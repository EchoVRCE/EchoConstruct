#include <echo/foundation/file_open_log.hpp>

#include <windows.h>
#include <psapi.h>

#include <algorithm>
#include <iterator>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

namespace echo::file_open_log {
namespace {

using CreateFileWFn = HANDLE(WINAPI*)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);

CreateFileWFn                   g_real_create_file = nullptr;
HANDLE                          g_log = INVALID_HANDLE_VALUE;
std::mutex                      g_mutex;
std::unordered_set<std::wstring> g_seen;

void record(HANDLE opened) {
    wchar_t path[4096];
    const DWORD n = GetFinalPathNameByHandleW(opened, path, static_cast<DWORD>(std::size(path)), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (n == 0 || n >= std::size(path)) return;
    std::wstring_view text(path, n);
    if (text.starts_with(L"\\\\?\\UNC\\")) return;
    if (text.starts_with(L"\\\\?\\")) text.remove_prefix(4);
    std::lock_guard lock(g_mutex);
    if (!g_seen.emplace(text).second) return;
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    std::string line(static_cast<std::size_t>(bytes), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), line.data(), bytes, nullptr, nullptr);
    line += '\n';
    DWORD written = 0;
    WriteFile(g_log, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
}

HANDLE WINAPI logged_create_file(LPCWSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES security, DWORD disposition,
                                 DWORD flags, HANDLE template_file) {
    const HANDLE opened = g_real_create_file(name, access, share, security, disposition, flags, template_file);
    if (opened != INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        record(opened);
        SetLastError(error);
    }
    return opened;
}

void redirect_imports(HMODULE module, const void* kernel32_entry, const void* kernelbase_entry) {
    auto* base = reinterpret_cast<BYTE*>(module);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    const IMAGE_DATA_DIRECTORY& imports = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (imports.VirtualAddress == 0) return;
    for (auto* desc = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + imports.VirtualAddress); desc->Name != 0; ++desc) {
        for (auto* slot = reinterpret_cast<IMAGE_THUNK_DATA*>(base + desc->FirstThunk); slot->u1.Function != 0; ++slot) {
            const auto* target = reinterpret_cast<const void*>(slot->u1.Function);
            if (target != kernel32_entry && target != kernelbase_entry) continue;
            DWORD old = 0;
            if (!VirtualProtect(&slot->u1.Function, sizeof slot->u1.Function, PAGE_READWRITE, &old)) continue;
            slot->u1.Function = reinterpret_cast<ULONG_PTR>(&logged_create_file);
            VirtualProtect(&slot->u1.Function, sizeof slot->u1.Function, old, &old);
        }
    }
}

}  // namespace

bool start(const std::filesystem::path& log) {
    const HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
    const HMODULE kernelbase = GetModuleHandleW(L"kernelbase.dll");
    if (kernel32 == nullptr || kernelbase == nullptr) return false;
    const auto* kernel32_entry = reinterpret_cast<const void*>(GetProcAddress(kernel32, "CreateFileW"));
    g_real_create_file = reinterpret_cast<CreateFileWFn>(GetProcAddress(kernelbase, "CreateFileW"));
    if (g_real_create_file == nullptr) return false;
    g_log = g_real_create_file(log.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (g_log == INVALID_HANDLE_VALUE) return false;

    std::vector<HMODULE> modules(1024);
    DWORD needed = 0;
    if (!EnumProcessModules(GetCurrentProcess(), modules.data(), static_cast<DWORD>(modules.size() * sizeof(HMODULE)), &needed)) return false;
    modules.resize(std::min<std::size_t>(modules.size(), needed / sizeof(HMODULE)));
    for (const HMODULE module : modules)
        if (module != kernel32 && module != kernelbase) redirect_imports(module, kernel32_entry, reinterpret_cast<const void*>(g_real_create_file));
    return true;
}

void start_from_environment() {
    wchar_t path[MAX_PATH * 2];
    const DWORD n = GetEnvironmentVariableW(L"ECHO_FILE_OPEN_LOG", path, static_cast<DWORD>(std::size(path)));
    if (n > 0 && n < std::size(path)) start(std::filesystem::path(path));
}

}  // namespace echo::file_open_log
