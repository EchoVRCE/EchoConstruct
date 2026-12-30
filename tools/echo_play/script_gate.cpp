#include "batch.hpp"

#include <windows.h>

#include <algorithm>
#include <fstream>
#include <sstream>

#include <echo/distribution/play.hpp>

namespace echo_play {
namespace {

namespace fs = std::filesystem;

fs::path beside_this_exe(const wchar_t* name) {
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    return fs::path(self).parent_path() / name;
}

std::wstring quoted(const fs::path& p) { return L"\"" + p.wstring() + L"\""; }

// Runs `command_line` with no window, its output in `log`; the exit code, or nullopt if it did not
// start or outlived the timeout.
std::optional<DWORD> run_hidden(std::wstring command_line, const fs::path& log) {
    SECURITY_ATTRIBUTES inherit{sizeof inherit, nullptr, TRUE};
    const HANDLE out = CreateFileW(log.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &inherit, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (out == INVALID_HANDLE_VALUE) return std::nullopt;
    STARTUPINFOW startup{};
    startup.cb = sizeof startup;
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdOutput = out;
    startup.hStdError = out;
    startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    PROCESS_INFORMATION info{};
    const BOOL started = CreateProcessW(nullptr, command_line.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &info);
    CloseHandle(out);
    if (!started) return std::nullopt;
    std::optional<DWORD> code;
    if (WaitForSingleObject(info.hProcess, 60'000) == WAIT_OBJECT_0) {
        DWORD exit = 0;
        if (GetExitCodeProcess(info.hProcess, &exit)) code = exit;
    } else {
        TerminateProcess(info.hProcess, 1);
        WaitForSingleObject(info.hProcess, 5'000);
    }
    CloseHandle(info.hThread);
    CloseHandle(info.hProcess);
    return code;
}

// The harness's verdict line, and on a failure the checks that failed.
std::string host_load_detail(const fs::path& log) {
    std::ifstream in(log);
    std::string   line, verdict, failed;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.starts_with("HOST-LOAD ")) verdict = line;
        const std::size_t mark = line.find("**FAIL**");
        if (mark != std::string::npos) {
            std::string label = line.substr(0, mark);
            label.erase(label.find_last_not_of(' ') + 1);
            failed += (failed.empty() ? "" : "; ") + label;
        }
    }
    if (verdict.empty()) verdict = "no HOST-LOAD verdict";
    return failed.empty() ? verdict : verdict + " -- " + failed;
}

}  // namespace

std::vector<ScriptGateRow> host_load_map_scripts(const fs::path& map, const std::vector<std::string>& node_classes,
                                                 const std::vector<std::string>& carried, const fs::path& work_dir,
                                                 const std::vector<std::string>& carried_nodes,
                                                 const std::map<std::string, std::vector<std::string>>& dll_nodes) {
    const echo::Result<std::map<std::string, std::vector<echo::u8>>> scripts = echo::dist::read_map_scripts(map);
    if (!scripts.has_value()) return {{map.filename().string(), false, scripts.diagnostics().front().message}};
    std::vector<ScriptGateRow> rows;
    const fs::path mod_load = beside_this_exe(L"mod_load.exe");
    const fs::path catalog = fs::path(ECHO_SOURCE_DIR) / "tools" / "script-harness" / "catalog";
    for (const auto& [member, bytes] : scripts.value()) {
        const std::string dll = fs::path(member).filename().string();
        const std::string stem = fs::path(member).stem().string();
        const auto        own = dll_nodes.find(stem);
        if (node_classes.empty() && own == dll_nodes.end()) {
            rows.push_back({dll, false, "the map carries a graph DLL: name its node classes in flags as nodes=<Class>+<Class>"});
            continue;
        }
        if (!fs::is_regular_file(mod_load)) {
            rows.push_back({dll, false, "mod_load.exe is not beside echo_play.exe; build the mod_load target"});
            continue;
        }
        std::error_code ec;
        fs::create_directories(work_dir, ec);
        const fs::path file = work_dir / dll;
        {
            std::ofstream out(file, std::ios::binary);
            out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
            if (!out) {
                rows.push_back({dll, false, "cannot write " + file.string()});
                continue;
            }
        }
        std::wstring command = quoted(mod_load) + L" --host-load " + quoted(catalog) + L" " + quoted(file);
        const bool is_carried = std::ranges::find(carried, stem) != carried.end();
        if (is_carried) command += L" --carried";
        const std::vector<std::string>& classes = own != dll_nodes.end()                ? own->second
                                                  : is_carried && !carried_nodes.empty() ? carried_nodes
                                                                                         : node_classes;
        for (const std::string& node : classes) command += L" " + std::wstring(node.begin(), node.end());
        const fs::path             log = fs::path(file).replace_extension(".host_load.txt");
        const std::optional<DWORD> code = run_hidden(command, log);
        if (!code) {
            rows.push_back({dll, false, "mod_load did not start or did not finish within 60 s"});
            continue;
        }
        rows.push_back({dll, *code == 0, host_load_detail(log) + " (exit " + std::to_string(*code) + ", " + log.filename().string() + ")"});
    }
    return rows;
}

}  // namespace echo_play
