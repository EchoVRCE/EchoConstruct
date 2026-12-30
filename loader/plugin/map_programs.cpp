#include "map_programs.hpp"

#include <windows.h>

#include "../script-check/client_script.h"
#include "../script-host/host.hpp"
#include "../script-host/platform.hpp"

namespace echo::maploader {
namespace {

constexpr std::uint64_t kScriptMemory = 4u << 20;
constexpr std::uint64_t kMapMemory = 32u << 20;

struct CloseProgram {
    void operator()(const client_script_program* p) const { client_script_close(p); }
};

}  // namespace

MapPrograms::MapPrograms() = default;
MapPrograms::~MapPrograms() = default;

bool MapPrograms::prepare(std::size_t map, std::uint64_t script, std::span<const std::uint8_t> file, std::string& why) {
    std::lock_guard lock(mutex_);
    std::uint64_t&  used = memory_used_[map];

    client_script_limits limits{};
    limits.script_memory_max = kScriptMemory;
    limits.map_memory_left = kMapMemory - used;
    char refusal[512]{};
    const std::unique_ptr<const client_script_program, CloseProgram> checked(
        client_script_open(file.data(), file.size(), &limits, refusal, sizeof refusal));
    if (!checked) {
        why = refusal;
        return false;
    }
    std::unique_ptr<script_host::Program> program = script_host::build_program(*checked, why);
    if (!program) return false;
    used += checked->memory;
    ready_[{map, script}] = std::move(program);
    return true;
}

bool MapPrograms::serve(std::size_t map, std::uint64_t script) {
    std::lock_guard lock(mutex_);
    const auto      now = served_.find(script);
    if (now != served_.end() && now->second == map) return true;
    const auto ready = ready_.find({map, script});
    if (ready == ready_.end()) return false;
    if (now != served_.end()) {
        ready_[{now->second, script}] = script_host::take_back(script);
        served_.erase(now);
    }
    if (!script_host::offer(script, std::move(ready->second))) return false;
    ready_.erase(ready);
    served_[script] = map;
    return true;
}

std::optional<std::wstring> MapPrograms::module_path() {
    std::wstring path(32768, L'\0');
    const DWORD  length = GetModuleFileNameW(static_cast<HMODULE>(script_host::platform::own_module()), path.data(),
                                             static_cast<DWORD>(path.size()));
    if (length == 0 || length >= path.size()) return std::nullopt;
    path.resize(length);
    return path;
}

}  // namespace echo::maploader
