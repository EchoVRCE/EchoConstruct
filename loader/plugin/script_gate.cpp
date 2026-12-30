#include "script_gate.hpp"

#include <algorithm>
#include <utility>

#include "long_path.hpp"
#include "sha256.hpp"
#include "stock_levels.hpp"

namespace echo::maploader {
namespace {

constexpr std::uint64_t kMaxScriptBytes = 1u << 31;   // no program file is larger
constexpr DWORD         kShareAll = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;

std::wstring dll_name(std::uint64_t asset) {
    const std::string hex = hash16(asset);
    return std::wstring(hex.begin(), hex.end()) + L".dll";
}

bool is_stock_level_name(std::string_view name) {
    return std::any_of(kStockLevels.begin(), kStockLevels.end(), [&](const StockLevel& s) { return s.name == name; });
}

// What is wrong with a "game" row as such, or nothing.
std::string game_row_fault(std::span<const kfclvl::GameScript> game_scripts, const ScriptInfo& s) {
    const kfclvl::GameScript* source = kfclvl::find_game_script(game_scripts, s.source);
    if (source == nullptr) return "names " + hash16(s.source) + ", which is not a script of the game";
    if (s.asset == s.source) {
        return s.level_from.empty() && s.sha256 == source->sha256 ? std::string() : "changes the game's own script " + hash16(s.source);
    }
    if (kfclvl::find_game_script(game_scripts, s.asset) != nullptr) return "puts a script in the place of the game's " + hash16(s.asset);
    for (std::size_t i = 0; i < s.level_from.size(); ++i) {
        const kfclvl::LevelRename& r = s.level_from[i];
        if (!is_stock_level_name(r.from)) return "renames \"" + r.from + "\", which is not a level of the game";
        if (!kfclvl::is_valid_map_name(r.to)) return "renames a level to \"" + r.to + "\", which is not a map name";
        for (std::size_t k = 0; k < i; ++k) {
            if (s.level_from[k].from == r.from) return "renames \"" + r.from + "\" twice";
        }
    }
    return {};
}

// Where the open file or folder really lies, after links; "" when Windows can't say. Every volume has the NT form.
std::wstring real_path(HANDLE file) {
    std::wstring path(512, L'\0');
    DWORD        n = GetFinalPathNameByHandleW(file, path.data(), static_cast<DWORD>(path.size()), VOLUME_NAME_NT);
    if (n > path.size()) {
        path.resize(n);
        n = GetFinalPathNameByHandleW(file, path.data(), n, VOLUME_NAME_NT);
    }
    path.resize(n < path.size() ? n : 0);
    return path;
}

std::wstring real_folder(const std::wstring& folder) {
    HANDLE h = CreateFileW(long_path(folder).c_str(), 0, kShareAll, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    std::wstring path = real_path(h);
    CloseHandle(h);
    return path;
}

}  // namespace

ScriptGate::~ScriptGate() {
    for (const auto& [path, held] : held_) CloseHandle(held.file);
}

void ScriptGate::configure(ScriptGateOptions options) { options_ = std::move(options); }

bool ScriptGate::is_reviewed(std::string_view sha256) const {
#ifdef EMK2_MUTANT_NO_SCRIPT_GATE
    (void)sha256;
    return true;
#else
    return std::any_of(options_.reviewed.begin(), options_.reviewed.end(), [&](const ReviewedDll& r) { return r.sha256 == sha256; });
#endif
}

std::optional<std::string> ScriptGate::refusal(std::string_view file_name, const MapManifest& m) const {
    const std::string map(file_name);
    const auto        names_row = [&](std::string_view path) {
        return std::any_of(m.scripts.begin(), m.scripts.end(), [&](const ScriptInfo& s) {
            return (s.kind == ScriptKind::Dll && path == std::string(kfclvl::kOverlayScriptsDir) + hash16(s.asset) + ".dll") ||
                   (s.kind == ScriptKind::Program && path == program_member(s.asset));
        });
    };
    bool holds_program = std::any_of(m.members.begin(), m.members.end(), [&](const MemberInfo& member) {
        return member.path.starts_with(kfclvl::kOverlayScriptsDir) && !names_row(member.path);
    });
    for (const ScriptInfo& s : m.scripts) {
        if (s.kind == ScriptKind::Program) continue;   // checked when the map mounts
        if (s.kind == ScriptKind::Dll) {
            holds_program = holds_program || !is_reviewed(s.sha256);
            continue;
        }
        if (const std::string fault = game_row_fault(options_.game_scripts, s); !fault.empty()) {
            return map + " is damaged: its script " + hash16(s.asset) + " " + fault + ". The map is not loaded.";
        }
    }
    if (holds_program) {
        return map + " was made with an older EchoConstruct and brings its own programs, which are no longer run. The map is not "
                     "loaded. Ask its maker for a new version.";
    }
    return std::nullopt;
}

ScriptGate::Opened ScriptGate::open_and_hash(const std::wstring& path, DWORD share) {
    Opened out;
    HANDLE file = CreateFileW(long_path(path).c_str(), GENERIC_READ, share, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) return out;
    LARGE_INTEGER size{};
    bool          ok = GetFileSizeEx(file, &size) && static_cast<std::uint64_t>(size.QuadPart) <= kMaxScriptBytes;
    if (ok) {
        out.bytes.resize(static_cast<std::size_t>(size.QuadPart));
        DWORD got = 0;
        ok = ReadFile(file, out.bytes.data(), static_cast<DWORD>(out.bytes.size()), &got, nullptr) && got == out.bytes.size();
    }
    if (!ok) {
        CloseHandle(file);
        return {};
    }
    Sha256 sha;
    sha.update(out.bytes.data(), out.bytes.size());
    out.sha256 = sha.hex_digest();
    out.file = file;
    return out;
}

bool ScriptGate::hold(const std::wstring& path, std::string_view sha256) {
    std::lock_guard lock(mutex_);
    if (const auto it = held_.find(path); it != held_.end()) return it->second.sha256 == sha256;
    Opened opened = open_and_hash(path, FILE_SHARE_READ);
    if (opened.file == INVALID_HANDLE_VALUE) return false;
    if (opened.sha256 != sha256) {
        CloseHandle(opened.file);
        return false;
    }
    held_.emplace(path, Held{opened.file, std::move(opened.sha256)});
    return true;
}

bool ScriptGate::in_a_map_folder(HANDLE file) const {
    const std::wstring at = real_path(file);
    if (at.empty()) return true;
    return std::any_of(options_.map_folders.begin(), options_.map_folders.end(), [&](const std::wstring& map_folder) {
        const std::wstring folder = real_folder(map_folder);
        const std::size_t  n = folder.size();
        return n != 0 && at.size() > n && at[n] == L'\\' &&
               CompareStringOrdinal(at.c_str(), static_cast<int>(n), folder.c_str(), static_cast<int>(n), TRUE) == CSTR_EQUAL;
    });
}

bool ScriptGate::write_new(const std::wstring& path, std::span<const std::uint8_t> bytes) {
    for (std::size_t at = path.find(L'\\', 3); at != std::wstring::npos; at = path.find(L'\\', at + 1)) {
        CreateDirectoryW(long_path(path.substr(0, at)).c_str(), nullptr);
    }
    const std::wstring temp = long_path(path + L"." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(GetCurrentThreadId()) + L".tmp");
    HANDLE file = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    DWORD      done = 0;
    const bool written = WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &done, nullptr) && done == bytes.size();
    CloseHandle(file);
    if (written && MoveFileExW(temp.c_str(), long_path(path).c_str(), MOVEFILE_REPLACE_EXISTING)) return true;
    DeleteFileW(temp.c_str());
    return false;
}

std::optional<ScriptGate::GameFile> ScriptGate::map_script(const ScriptInfo& s, std::string& why) {
    const std::string         name = hash16(s.source);
    const kfclvl::GameScript* original = kfclvl::find_game_script(options_.game_scripts, s.source);
    if (original == nullptr) {
        why = name + " is not a script of the game";
        return std::nullopt;
    }
    std::wstring own_path = options_.game_folder + L"\\" + dll_name(s.source);
    Opened       own = open_and_hash(own_path, kShareAll);
    if (own.file == INVALID_HANDLE_VALUE) {
        why = "the game's file " + name + ".dll is missing or can't be read";
        return std::nullopt;
    }
    const bool from_a_map = in_a_map_folder(own.file);
    CloseHandle(own.file);
    if (from_a_map) {
        why = "the file " + name + ".dll lies in a folder of the map loader, not in the game's own";
        return std::nullopt;
    }
    const bool changed = own.sha256 != original->sha256;
    if (s.is_the_games_file()) return GameFile{std::move(own_path), changed};

    if (const char* fault = s.level_from.empty() ? nullptr : kfclvl::rename_levels(own.bytes, s.level_from)) {
        why = "the game's script " + name + (changed ? ", which was changed on this PC," : "") + " can't get the map's level name: " + fault;
        return std::nullopt;
    }
    Sha256 sha;
    sha.update(own.bytes.data(), own.bytes.size());
    const std::string copy_sha = sha.hex_digest();
    if (!changed && copy_sha != s.sha256) {
        why = "the game's script " + name + " under the new name is not what the map expects";
        return std::nullopt;
    }
    // A part of the hash keeps the path short; hold() compares all of it.
    std::wstring path = options_.copies_folder + L"\\" + std::wstring(copy_sha.begin(), copy_sha.begin() + 16) + L"\\" + dll_name(s.asset);
    // Writing fails when this or another game process already holds the copy open: then that file must pass by itself.
    (void)write_new(path, own.bytes);
    if (!hold(path, copy_sha)) {
        why = "the copy could not be written";
        return std::nullopt;
    }
    return GameFile{std::move(path), changed};
}

std::optional<std::wstring> ScriptGate::reviewed_dll(const std::wstring& path, std::string& why) {
    std::lock_guard lock(mutex_);
    if (const auto it = held_.find(path); it != held_.end()) return path;
    Opened opened = open_and_hash(path, FILE_SHARE_READ);
    if (opened.file == INVALID_HANDLE_VALUE) {
        why = "the unpacked file can't be read";
        return std::nullopt;
    }
    if (!is_reviewed(opened.sha256)) {
        CloseHandle(opened.file);
        why = "it is a program that is not on the reviewed list";
        return std::nullopt;
    }
    held_.emplace(path, Held{opened.file, std::move(opened.sha256)});
    return path;
}

bool ScriptGate::other_dll_may_load(const std::wstring& path, std::string& why) {
    HANDLE file = CreateFileW(long_path(path).c_str(), 0, kShareAll, nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) return true;
    const bool from_a_map = in_a_map_folder(file);
    CloseHandle(file);
    return !from_a_map || reviewed_dll(path, why).has_value();
}

}  // namespace echo::maploader
