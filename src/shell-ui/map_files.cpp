#include <ui/map_files.hpp>

#include <algorithm>
#include <chrono>
#include <cwctype>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <system_error>
#include <thread>

#include <echo/foundation/hex_key.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/persistence/level_data.hpp>
#include <echo/persistence/project.hpp>
#include <ui/project_parts.hpp>
#include <ui/project_sidecars.hpp>

#include "material_sidecar.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace echo::ui {
namespace fs = std::filesystem;
namespace {

constexpr std::wstring_view kStaged = L".saving";
constexpr std::wstring_view kReady = L".ready";      // <map>.saving.ready: all is written, the swap has begun
constexpr std::wstring_view kReplaced = L".old";     // <map>.saving.old.level_data: a folder on its way out
constexpr std::size_t       kLongestTail = std::string_view(".autosave.saving.agentkeys.json.tmp").size();
constexpr int               kTries = 40;             // about a second: scanners and cloud sync hold a new file for a moment
constexpr auto              kPause = std::chrono::milliseconds(25);

Status refused(std::string code, std::string message, const fs::path& file) {
    return Status(std::vector{Diagnostic{Severity::Blocking, std::move(code), std::move(message), path_utf8(file), {}}});
}

std::string reason(DWORD error) {
    std::string text = std::system_category().message(static_cast<int>(error));
    while (!text.empty() && (text.back() == '.' || text.back() == ' ' || text.back() == '\n' || text.back() == '\r')) text.pop_back();
    return text;
}

bool held_for_a_moment(DWORD error) {
    return error == ERROR_SHARING_VIOLATION || error == ERROR_LOCK_VIOLATION || error == ERROR_ACCESS_DENIED || error == ERROR_USER_MAPPED_FILE;
}

// ERROR_SUCCESS, or what still stood in the way after a second.
DWORD patiently(const std::function<BOOL()>& work) {
    for (int attempt = 1;; ++attempt) {
        if (work()) return ERROR_SUCCESS;
        const DWORD error = ::GetLastError();
        if (attempt == kTries || !held_for_a_moment(error)) return error;
        std::this_thread::sleep_for(kPause);
    }
}

DWORD put_in_place(const fs::path& from, const fs::path& to) {
    return patiently([&] { return ::MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH); });
}

DWORD remove_file(const fs::path& file) {
    const DWORD error = patiently([&] { return ::DeleteFileW(file.c_str()); });
    return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND ? ERROR_SUCCESS : error;
}

// A link inside or at the top is removed as a link; what it leads to is never touched.
DWORD remove_tree(const fs::path& path) {
    std::error_code ec;
    const bool      link = is_link(path);
    if (!link && !fs::is_directory(path, ec)) return remove_file(path);
    if (!link) {
        for (const fs::directory_entry& e : fs::directory_iterator(path, ec))
            if (const DWORD error = remove_tree(e.path()); error != ERROR_SUCCESS) return error;
    }
    return ::RemoveDirectoryW(path.c_str()) || ::DeleteFileW(path.c_str()) ? ERROR_SUCCESS : ::GetLastError();
}

struct Named {
    fs::path     path;
    std::wstring tail;   // what follows the base's name
};
// As Windows compares names: a map opened as "arena.emk2" may have files called "Arena.emk2.labels".
bool same_name(std::wstring_view a, std::wstring_view b) {
    return ::CompareStringOrdinal(a.data(), static_cast<int>(a.size()), b.data(), static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
}

// `ec`: the folder can't be listed, so files may be missing from the answer.
std::vector<Named> files_named_after(const fs::path& base, std::error_code& ec) {
    std::vector<Named> out;
    const std::wstring name = base.filename().wstring();
    for (fs::directory_iterator it(base.parent_path(), ec), end; !ec && it != end; it.increment(ec)) {
        const std::wstring file = it->path().filename().wstring();
        if (file.size() < name.size() || (file.size() > name.size() && file[name.size()] != L'.')) continue;
        if (same_name(std::wstring_view(file).substr(0, name.size()), name)) out.push_back({it->path(), file.substr(name.size())});
    }
    return out;
}
std::vector<Named> files_named_after(const fs::path& base) {
    std::error_code ignored;
    return files_named_after(base, ignored);
}

fs::path staged_base(const fs::path& project) { return fs::path(project) += kStaged; }

void remove_staged(const fs::path& base) {
    std::error_code ec;
    for (const Named& f : files_named_after(base, ec)) remove_tree(f.path);
    if (!ec) return;
    remove_file(base);
    for (const ProjectPart& part : project_parts())
        if (part.place == PartPlace::Beside) remove_tree(fs::path(base) += path_from_utf8(part.name));
}

// Written by the editor while it works, or made again: a save over another map leaves these alone.
bool stays_when_replaced(std::string_view part) {
    return part == ".autosave" || part == ".writing" || part == ".lock" || part == ".bake" || part == ".bake_times.tsv" || part == ".materials.d"
           || part == ".unnamed";
}

DWORD swap_in(const fs::path& project, const std::vector<std::string>& dropped, fs::path& stuck) {
    const fs::path     base = staged_base(project);
    std::error_code    ec;
    std::vector<Named> staged = files_named_after(base, ec);
    if (ec) {
        stuck = project;
        return static_cast<DWORD>(ec.value());
    }
    // The map file goes last: until then a reader still finds the map that was there.
    std::ranges::stable_partition(staged, [](const Named& f) { return !f.tail.empty(); });
    for (const Named& f : staged) {
        if (f.tail.starts_with(kReady) || f.tail.starts_with(kReplaced)) continue;
        const fs::path target = stuck = fs::path(project) += f.tail;
        if (fs::is_directory(f.path, ec) && fs::exists(fs::symlink_status(target, ec))) {
            const fs::path aside = fs::path(base) += std::wstring(kReplaced) + f.tail;
            if (const DWORD error = remove_tree(aside); error != ERROR_SUCCESS && fs::exists(aside, ec)) return error;
            if (const DWORD error = put_in_place(target, aside); error != ERROR_SUCCESS) return error;
        }
        if (const DWORD error = put_in_place(f.path, target); error != ERROR_SUCCESS) return error;
    }
    for (const std::string& part : dropped) {
        const fs::path gone = stuck = fs::path(project) += path_from_utf8(part);
        if (!fs::exists(fs::symlink_status(gone, ec))) continue;
        if (const DWORD error = remove_tree(gone); error != ERROR_SUCCESS) return error;
    }
    const DWORD done = remove_file(stuck = fs::path(base) += kReady);
    if (done == ERROR_SUCCESS)
        for (const Named& f : files_named_after(base)) remove_tree(f.path);
    return done;
}

std::wstring mark_key(const fs::path& project) {
    std::error_code ec;
    const fs::path  full = fs::weakly_canonical(project, ec);
    std::wstring    key = (ec ? fs::absolute(project, ec) : full).wstring();
    if (!key.empty()) ::CharLowerBuffW(key.data(), static_cast<DWORD>(key.size()));
    u64 hash = 0xcbf29ce484222325ull;
    for (const wchar_t ch : key) hash = (hash ^ static_cast<u64>(ch)) * 0x100000001b3ull;
    return L"Local\\EchoConstruct.map." + std::to_wstring(hash);
}

std::mutex g_marks_busy;
std::map<std::wstring, std::weak_ptr<const MapMark>>& marks() {
    static std::map<std::wstring, std::weak_ptr<const MapMark>> all;
    return all;
}

// The autosaves this editor wrote or opened, as it left them. Under g_marks_busy too.
std::map<std::wstring, std::optional<MapStamp>>& own_autosaves() {
    static std::map<std::wstring, std::optional<MapStamp>> all;
    return all;
}

bool is_own_autosave(const fs::path& autosave) {
    const std::wstring    key = mark_key(autosave);
    const std::lock_guard lock(g_marks_busy);
    const auto            own = own_autosaves().find(key);
    return own != own_autosaves().end() && own->second == map_stamp(autosave);
}

// "arena (unsaved changes).emk2" beside `project`: numbered when taken, the name cut when the path gets too long.
fs::path free_name_for_autosave(const fs::path& project) {
    std::wstring    stem = project.stem().wstring();
    std::error_code ec;
    for (int n = 1;; ++n) {
        const std::wstring tail = (n == 1 ? std::wstring(L" (unsaved changes)") : L" (unsaved changes " + std::to_wstring(n) + L")") + L".emk2";
        while (stem.size() > 1 && !map_path_refusal(project.parent_path() / (stem + tail)).empty()) stem.pop_back();
        const fs::path file = project.parent_path() / (stem + tail);
        if (!fs::exists(file, ec) && !fs::exists(persist::autosave_path_for(file), ec) && !save_cut_short(file)) return file;
    }
}

}  // namespace

bool is_link(const fs::path& path) {
    std::error_code     ec;
    const fs::file_type type = fs::symlink_status(path, ec).type();
    return type == fs::file_type::symlink || type == fs::file_type::junction;
}

bool is_map_file(const fs::path& file) { return ::_wcsicmp(file.extension().c_str(), L".emk2") == 0; }

bool another_map_beside(const fs::path& project) {
    std::error_code ec;
    for (fs::directory_iterator it(project.parent_path(), ec), end; !ec && it != end; it.increment(ec))
        if (is_map_file(it->path()) && ::_wcsicmp(it->path().filename().c_str(), project.filename().c_str()) != 0) return true;
    return static_cast<bool>(ec);   // a folder that can't be listed may hold one
}

std::string map_path_refusal(const fs::path& project) {
    const std::wstring stem = project.stem().wstring();
    if (::_wcsicmp(stem.c_str(), L"nul") == 0) return "Windows keeps the name \"nul\" for itself. Pick another name.";
    std::error_code ec;
    if (fs::absolute(project, ec).wstring().size() + kLongestTail >= MAX_PATH)
        return "The folder and the name are too long together for Windows to keep all files of the map. "
               "Pick a shorter name, or a folder nearer to the start of the drive.";
    return {};
}

fs::path free_file_for(const fs::path& wanted, std::span<const u8> bytes) {
    const auto usable = [&](const fs::path& file) {
        std::error_code ec;
        if (!fs::exists(fs::symlink_status(file, ec)) && (!ec || ec == std::errc::no_such_file_or_directory)) return true;
        const Result<std::vector<u8>> there = fs_bytes::read_all_bytes(file);
        return there.has_value() && std::ranges::equal(there.value(), bytes);
    };
    fs::path file = wanted;
    for (int n = 2; !usable(file); ++n)
        file = wanted.parent_path() / ((fs::path(wanted.stem()) += L"_" + std::to_wstring(n)) += wanted.extension());
    return file;
}

HeldMap::HeldMap(const fs::path& project) {
    std::vector<fs::path> files{project};
    for (const ProjectPart& part : project_parts()) {
        if (part.place != PartPlace::Beside || part.name == ".autosave" || part.name == ".writing" || part.name == ".lock" || part.name == ".unnamed") continue;
        files.push_back(fs::path(project) += path_from_utf8(part.name));
    }
    for (const fs::path& file : files) {
        const DWORD found = ::GetFileAttributesW(file.c_str());
        if (found == INVALID_FILE_ATTRIBUTES || (found & FILE_ATTRIBUTE_DIRECTORY) != 0) continue;
        HANDLE handle = INVALID_HANDLE_VALUE;
        // The sharing the readers ask for: what opens here opens for them.
        const DWORD error = patiently([&] {
            handle = ::CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            return handle != INVALID_HANDLE_VALUE;
        });
        if (error == ERROR_FILE_NOT_FOUND) continue;
        if (error != ERROR_SUCCESS) {
            unreadable_ = file;
            return;
        }
        handles_.push_back(handle);
    }
}

HeldMap::~HeldMap() {
    for (void* handle : handles_) ::CloseHandle(handle);
}

std::string unreadable_text(const fs::path& file) {
    return "The map was not opened: another program holds its file " + path_utf8(file.filename())
           + ", so a part of the map would be missing. Close that program or wait a moment, then open the map again. Nothing was changed.";
}

StagedSave::StagedSave(fs::path project) : project_(std::move(project)), base_(staged_base(project_)) {
    // Leftovers of a save that was cut short would count as parts of this one. The marker goes first.
    remove_file(fs::path(base_) += kReady);
    for (const Named& f : files_named_after(base_)) remove_tree(f.path);
}

StagedSave::~StagedSave() {
    if (save_cut_short(project_)) return;   // the swap has begun: finish_started_save needs them
    remove_staged(base_);
}

void StagedSave::replaces_whole_map() {
    for (const ProjectPart& part : project_parts())
        if (part.place == PartPlace::Beside && !stays_when_replaced(part.name)) owns(part.name);
}

Status StagedSave::commit() {
    std::error_code          ec;
    std::vector<fs::path>    touched;
    std::vector<std::string> dropped;
    for (const Named& f : files_named_after(base_, ec)) touched.push_back(fs::path(project_) += f.tail);
    if (ec)
        return refused("UI.SAVE.FOLDER_UNREADABLE", "The map is not saved: Windows can't list the files in its folder (" + reason(static_cast<DWORD>(ec.value()))
                                                        + "). Use File, Save as and pick another folder.", project_);
    for (const std::string& part : owned_) {
        if (fs::exists(fs::path(base_) += path_from_utf8(part), ec) || std::ranges::find(dropped, part) != dropped.end()) continue;
        dropped.push_back(part);
        touched.push_back(fs::path(project_) += path_from_utf8(part));
    }
    const auto not_saved = [&](const fs::path& file, DWORD error) {
        return refused("UI.SAVE.HELD", "The map is not saved: " + path_utf8(file.filename()) + " can't be replaced (" + reason(error)
                                           + "). Close the program that uses it, then save again. The last save is still there.", file);
    };
    for (const fs::path& file : touched) {
        const DWORD found = ::GetFileAttributesW(file.c_str());
        if (found == INVALID_FILE_ATTRIBUTES) continue;
        if ((found & FILE_ATTRIBUTE_READONLY) != 0 && (found & FILE_ATTRIBUTE_DIRECTORY) == 0) return not_saved(file, ERROR_WRITE_PROTECT);
        const DWORD error = patiently([&] {
            const HANDLE handle = ::CreateFileW(file.c_str(), DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                                FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            if (handle == INVALID_HANDLE_VALUE) return FALSE;
            ::CloseHandle(handle);
            return TRUE;
        });
        if (error != ERROR_SUCCESS) return not_saved(file, error);
    }

    const fs::path ready = fs::path(base_) += kReady, writing = fs::path(ready) += L".tmp";
    {
        std::ofstream out(writing, std::ios::binary | std::ios::trunc);
        for (const std::string& part : dropped) out << part << '\n';
        if (!out.flush()) return refused("UI.SAVE.WRITE", "The map is not saved: the drive is full or can't be written. The last save is still there.", project_);
    }
    if (const DWORD error = put_in_place(writing, ready); error != ERROR_SUCCESS) return not_saved(project_, error);
    fs::path stuck;
    if (const DWORD error = swap_in(project_, dropped, stuck); error != ERROR_SUCCESS)
        return refused("UI.SAVE.UNFINISHED", "The map is not completely saved: " + path_utf8(stuck.filename()) + " can't be replaced (" + reason(error)
                                                 + "). Close the program that uses it, then save again.", stuck);
    return {};
}

bool save_cut_short(const fs::path& project) {
    std::error_code ec;
    return fs::exists(staged_base(project) += kReady, ec);
}

Status finish_started_save(const fs::path& project) {
    if (!save_cut_short(project)) return {};
    const fs::path           ready = staged_base(project) += kReady;
    std::vector<std::string> dropped;
    std::ifstream            in(ready, std::ios::binary);
    for (std::string part; std::getline(in, part);)
        if (find_project_part(PartPlace::Beside, part) != nullptr) dropped.push_back(part);   // the file may come from a stranger
    in.close();
    fs::path stuck;
    if (const DWORD error = swap_in(project, dropped, stuck); error != ERROR_SUCCESS)
        return refused("UI.OPEN.HELD", "The last save of " + path_utf8(project.stem()) + " was cut short and can't be finished yet: "
                                           + path_utf8(stuck.filename()) + " can't be replaced (" + reason(error)
                                           + "). Close the program that uses it, then open the map again. Nothing is lost.", stuck);
    return {};
}

class MapMark {
public:
    explicit MapMark(HANDLE handle) : handle_(handle) {}
    ~MapMark() { ::CloseHandle(handle_); }
    MapMark(const MapMark&) = delete;
    MapMark& operator=(const MapMark&) = delete;

private:
    HANDLE handle_;
};

std::shared_ptr<const MapMark> mark_map_open(const fs::path& project) {
    const std::wstring    key = mark_key(project);
    const std::lock_guard lock(g_marks_busy);
    std::weak_ptr<const MapMark>& slot = marks()[key];
    if (std::shared_ptr<const MapMark> ours = slot.lock()) return ours;
    const HANDLE handle = ::CreateMutexW(nullptr, FALSE, key.c_str());
    if (handle == nullptr) return nullptr;
    if (::GetLastError() == ERROR_ALREADY_EXISTS) {
        ::CloseHandle(handle);
        return nullptr;
    }
    auto mark = std::make_shared<const MapMark>(handle);
    slot = mark;
    return mark;
}

bool map_open_elsewhere(const fs::path& project) {
    const std::wstring    key = mark_key(project);
    const std::lock_guard lock(g_marks_busy);
    if (const auto ours = marks().find(key); ours != marks().end() && !ours->second.expired()) return false;
    const HANDLE theirs = ::OpenMutexW(SYNCHRONIZE, FALSE, key.c_str());
    if (theirs != nullptr) ::CloseHandle(theirs);
    return theirs != nullptr;
}

std::optional<MapStamp> map_stamp(const fs::path& project) {
    std::error_code size_ec, time_ec;
    const MapStamp  stamp{fs::file_size(project, size_ec), fs::last_write_time(project, time_ec)};
    return size_ec || time_ec ? std::nullopt : std::optional(stamp);
}

fs::path free_autosave_base(const fs::path& folder, const std::string& name, std::shared_ptr<const MapMark>& mark) {
    for (int n = 1;; ++n) {
        const fs::path  base = folder / path_from_utf8(name + (n == 1 ? "" : "_" + std::to_string(n)) + ".emk2");
        std::error_code ec;
        if (fs::exists(base, ec) || fs::exists(persist::autosave_path_for(base), ec) || save_cut_short(persist::autosave_path_for(base))) continue;
        if ((mark = mark_map_open(base)) != nullptr || n >= 1000) return base;
    }
}

void remove_autosave(const fs::path& project) {
    if (project.empty()) return;
    std::error_code ec;
    for (const Named& f : files_named_after(persist::autosave_path_for(project)))
        if (fs::is_regular_file(f.path, ec)) fs::remove(f.path, ec);
}

fs::file_time_type last_saved(const fs::path& project) {
    std::error_code    ec;
    fs::file_time_type newest = fs::last_write_time(project, ec);
    for (const char* suffix : {".labels", ".level"}) {
        const fs::path sidecar = fs::path(project) += suffix;
        if (fs::exists(sidecar, ec)) newest = std::max(newest, fs::last_write_time(sidecar, ec));
    }
    return newest;
}

void note_own_autosave(const fs::path& autosave) {
    const std::wstring    key = mark_key(autosave);
    const std::lock_guard lock(g_marks_busy);
    own_autosaves()[key] = map_stamp(autosave);
}

bool undecided_autosave(const fs::path& project) {
    const fs::path autosave = persist::autosave_path_for(project);
    const bool     own = is_own_autosave(autosave);
    if (save_cut_short(autosave)) {
        if (!finish_started_save(autosave).ok()) return !own;
        if (own) note_own_autosave(autosave);
    }
    std::error_code ec;
    return !own && fs::exists(autosave, ec) && fs::last_write_time(autosave, ec) > last_saved(project);
}

Result<fs::path> keep_undecided_autosave(const fs::path& project) {
    if (!undecided_autosave(project)) return fs::path();
    const fs::path autosave = persist::autosave_path_for(project);
    const auto     failed = [&](const std::string& why) {
        return Result<fs::path>({Diagnostic{Severity::Blocking, "UI.AUTOSAVE.KEEP",
                                            path_utf8(project.stem()) + " has an autosave with changes that were never saved, and it could not be kept as a map of its own ("
                                                + why + "), so nothing was written over it. Free some space or close the program that uses it. You can also use File, Save as and pick another name.",
                                            path_utf8(autosave), {}}});
    };
    if (save_cut_short(autosave)) return failed("another program holds it");
    const std::vector<Named> parts = files_named_after(autosave);
    fs::path                 map = project;   // as its files spell it
    for (const Named& f : parts)
        if (f.tail.empty()) map = fs::path(f.path).replace_extension();

    const fs::path  kept = free_name_for_autosave(project);
    StagedSave      staged(kept);
    std::error_code ec, ignored;
    const auto      copy = [&](const fs::path& from, const std::wstring& tail) {
        if (!ec) fs::copy_file(from, fs::path(staged.base()) += tail, fs::copy_options::overwrite_existing, ec);
    };
    // What an autosave leaves to the saved map: its folders, rulers and level files, and an older one its game mode and materials.
    if (const Status carried = carry_other_files(staged.base(), map); !carried.diagnostics().empty()) return failed(carried.diagnostics().front().message);
    for (const wchar_t* tail : {L".mode", L".material_list"})
        if (const fs::path part = fs::path(project) += tail; fs::exists(part, ignored)) copy(part, tail);
    if (const fs::path level_data = persist::level_data_dir(project); fs::is_directory(level_data, ignored)) {
        const Result<persist::LevelDataCopy> copied = persist::copy_level_data(level_data, staged.base());
        if (!copied.has_value()) return failed(copied.diagnostics().front().message);
    }
    for (const Named& f : parts)
        if (fs::is_regular_file(f.path, ignored)) copy(f.path, f.tail);
    if (ec) return failed(ec.message());
    if (const Status placed = staged.commit(); !placed.ok()) return failed(placed.diagnostics().front().message);
    (void)mated::start_store_carry(project, kept);   // the materials are whole without it; only their layers would be missing
    remove_autosave(project);
    note_own_autosave(autosave);   // one that could not be removed is kept by now
    return kept;
}

std::string kept_autosave_text(const fs::path& kept) {
    return "The unsaved changes are kept as a map of their own, \"" + path_utf8(kept.filename()) + "\", in the same folder.";
}

Status make_room_for_autosave(const fs::path& project) {
    const Result<fs::path> kept = keep_undecided_autosave(project);
    if (!kept.has_value()) return Status(std::vector<Diagnostic>(kept.diagnostics().begin(), kept.diagnostics().end()));
    if (kept.value().empty()) return {};
    return Status(std::vector{Diagnostic{Severity::Info, "UI.AUTOSAVE.KEPT", kept_autosave_text(kept.value()), path_utf8(kept.value()), {}}});
}

Result<fs::path> keep_older_copy(const fs::path& project) {
    using Out = Result<fs::path>;
    const auto copy_name = [&](int n) {
        return project.parent_path() / ((project.stem() += n == 1 ? std::wstring(L" (older version)") : L" (older version " + std::to_wstring(n) + L")") += project.extension());
    };
    std::error_code ec;
    int             n = 1;
    for (; fs::exists(copy_name(n), ec); ++n) {
        const Result<std::vector<u8>> kept = fs_bytes::read_all_bytes(copy_name(n)), now = fs_bytes::read_all_bytes(project);
        if (kept.has_value() && now.has_value() && kept.value() == now.value()) return copy_name(n);
    }
    const fs::path     kept = copy_name(n), writing = fs::path(kept) += L".writing";
    std::vector<Named> parts = files_named_after(project);
    std::erase_if(parts, [&](const Named& f) {
        std::error_code type;
        return f.tail.empty() || f.tail.starts_with(L".autosave") || f.tail.starts_with(kStaged) || f.tail == L".unnamed" || !fs::is_regular_file(f.path, type);
    });
    // The map comes last and under another name first, so a copy cut short never looks like a kept one.
    for (const Named& f : parts)
        if (!ec) fs::copy_file(f.path, fs::path(kept) += f.tail, fs::copy_options::overwrite_existing, ec);
    if (!ec) fs::copy_file(project, writing, fs::copy_options::overwrite_existing, ec);
    if (!ec) fs::rename(writing, kept, ec);
    if (!ec) return kept;
    const std::string why = ec.message();
    fs::remove(writing, ec);
    for (const Named& f : parts) fs::remove(fs::path(kept) += f.tail, ec);
    return Out({Diagnostic{Severity::Blocking, "UI.SAVE.OLDER", "a copy of the older file could not be kept (" + why + ")", path_utf8(kept), {}}});
}

}  // namespace echo::ui
