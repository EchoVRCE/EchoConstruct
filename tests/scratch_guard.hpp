#pragma once

// The only way a test or tool may clear a scratch or output folder it was handed. Without it
// `script_graph_tests --corpus <corpus>` wiped the game files: the positional exe took "--corpus" as the corpus
// and the real corpus as its scratch. A folder is now cleared only when it is empty or
// carries the marker a test wrote when it made the folder, and never when it is, holds, or sits inside
// an input (the corpus, ECHO_CORPUS, ECHO_DATA_ROOT).

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

#include "scratch_dir.hpp"

namespace echo::test {

inline constexpr const char* kScratchMarkerName = ".echo_test_scratch";

inline bool is_test_scratch(const std::filesystem::path& dir) {
    std::error_code ec;
    return std::filesystem::is_regular_file(dir / kScratchMarkerName, ec);
}

namespace scratch_detail {

inline std::wstring comparable(const std::filesystem::path& p) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path full = fs::weakly_canonical(fs::absolute(p, ec), ec);
    if (ec) full = fs::absolute(p, ec);
    std::wstring s = full.lexically_normal().make_preferred().native();
    if (s.starts_with(L"\\\\?\\") && !s.starts_with(L"\\\\?\\UNC\\")) s.erase(0, 4);
    for (wchar_t& c : s) c = static_cast<wchar_t>(std::towlower(c));
    while (s.size() > 3 && s.back() == L'\\') s.pop_back();
    return s;
}

inline bool same_or_inside(const std::wstring& inner, const std::wstring& outer) {
    if (!inner.starts_with(outer)) return false;
    return inner.size() == outer.size() || outer.back() == L'\\' || inner[outer.size()] == L'\\';
}

// Folder names under which extracted game files are kept, wherever they lie. tools\scratch_guard.ps1 has the same list.
inline constexpr std::wstring_view kGameFileFolders[] = {L"types", L"echo-game-files", L"echovr_clean_extract", L"evr_android_extract"};

inline std::string env(const char* name) {
    char* value = nullptr;
    size_t length = 0;
    std::string out;
    if (_dupenv_s(&value, &length, name) == 0 && value) out = value;
    std::free(value);
    return out;
}

}  // namespace scratch_detail

// Why `scratch` can never be a scratch folder, or "": the game's extracted files, a game install and the user's own
// folders. They are known by name, not read from the environment: tests and runners redirect LOCALAPPDATA and ECHO_CORPUS.
inline std::string kept_folder_conflict(const std::filesystem::path& scratch) {
    namespace fs = std::filesystem;
    using namespace scratch_detail;
    std::error_code ec;
    static_cast<void>(fs::weakly_canonical(fs::absolute(scratch, ec), ec));
    if (ec) return "cannot be resolved (" + ec.message() + ")";   // a link that leads nowhere or to itself
    const fs::path mine = comparable(scratch);
    const fs::path below_root = mine.relative_path();
    constexpr std::size_t kMostParts = 64;
    std::vector<fs::path> parts;
    for (const fs::path& part : below_root) {
        if (parts.size() == kMostParts) return "is nested too deep";
        parts.push_back(part);
    }
    if (parts.empty()) return "is a drive root";
    if (parts.size() < 3) return "is too close to the drive root (a scratch folder sits at least three folders deep)";
    for (const fs::path& part : parts) {
        if (part.native().starts_with(L"ready-at-dawn-")) return "is or lies inside a game's install folder";
        for (const std::wstring_view kept : kGameFileFolders)
            if (part.native() == kept) return "is or lies inside a folder of extracted game files";
    }
    if (parts[0] == L"program files" || parts[0] == L"program files (x86)") return "lies inside " + parts[0].string();
    if (parts[0] == L"users") {
        const fs::path home = mine.root_path() / parts[0] / parts[1];
        for (const wchar_t* name : {L"documents", L"onedrive\\documents", L"appdata\\local\\echoconstruct"}) {
            const fs::path folder = home / name;
            if (same_or_inside(mine.native(), folder.native()) || same_or_inside(folder.native(), mine.native())) return "is, holds or lies inside the user's folder " + folder.string();
        }
    }
    return {};
}

// Why `scratch` may not be used next to these inputs, or "" when it may.
inline std::string scratch_conflict(const std::filesystem::path& scratch, std::initializer_list<std::filesystem::path> inputs) {
    namespace fs = std::filesystem;
    using namespace scratch_detail;
    if (scratch.empty()) return "no folder given";
    if (std::string why = kept_folder_conflict(scratch); !why.empty()) return why;
    const std::wstring mine = comparable(scratch);
    std::vector<fs::path> guarded(inputs);
    for (const char* name : {"ECHO_CORPUS", "ECHO_DATA_ROOT"}) guarded.emplace_back(env(name));
#ifdef ECHO_DATA_ROOT
    guarded.emplace_back(ECHO_DATA_ROOT);
#endif
    for (const fs::path& input : guarded) {
        if (input.empty()) continue;
        const std::wstring theirs = comparable(input);
        if (same_or_inside(mine, theirs)) return "is or lies inside the input " + input.string();
        if (same_or_inside(theirs, mine)) return "holds the input " + input.string();
    }
    return {};
}

// Makes `scratch` this test's own empty folder: an absent or empty folder gets the marker; a marked one is
// emptied. A folder holding anything without the marker, or one that clashes with an input, is refused with
// nothing deleted; the caller then exits nonzero.
inline bool claim_scratch(const std::filesystem::path& scratch, std::initializer_list<std::filesystem::path> inputs = {}) {
    namespace fs = std::filesystem;
    std::string why = scratch_conflict(scratch, inputs);
    std::error_code ec;
    if (why.empty()) {
        const fs::file_type type = fs::symlink_status(scratch, ec).type();
        if (type == fs::file_type::not_found) {
            fs::create_directories(scratch, ec);
            if (ec) why = "cannot be created (" + ec.message() + ")";
        } else if (type != fs::file_type::directory) {
            why = "is not a plain folder (a file, link or junction)";
        } else if (is_test_scratch(scratch)) {
            for (fs::directory_iterator it(scratch, ec), end; !ec && it != end; it.increment(ec))
                if (it->path().filename() != kScratchMarkerName) remove_tree(it->path());
            for (fs::directory_iterator it(scratch, ec), end; !ec && it != end; it.increment(ec))
                if (it->path().filename() != kScratchMarkerName) { why = "cannot be emptied (a file in it cannot be deleted)"; break; }
        } else if (!fs::is_empty(scratch, ec) || ec) {
            why = std::string("already holds files no test marked as its own (no ") + kScratchMarkerName + ")";
        }
    }
    if (why.empty() && !is_test_scratch(scratch)) {
        std::ofstream(scratch / kScratchMarkerName) << "test scratch: a test may empty this folder\n";
        if (!is_test_scratch(scratch)) why = "cannot hold the scratch marker";
    }
    if (why.empty()) return true;
    std::printf("REFUSED scratch folder %s: %s. Nothing was deleted.\n", scratch.string().c_str(), why.c_str());
    return false;
}

// Deletes a folder claim_scratch made. An unmarked folder is left whole and reported.
inline bool release_scratch(const std::filesystem::path& scratch) {
    std::error_code ec;
    if (!std::filesystem::exists(std::filesystem::symlink_status(scratch, ec))) return true;
    if (!is_test_scratch(scratch)) {
        std::printf("REFUSED to delete %s: it carries no %s marker\n", scratch.string().c_str(), kScratchMarkerName);
        return false;
    }
    remove_tree(scratch);
    return true;
}

// For mains that take positional paths: argv[first .. first+count) must be present and none may start
// with '-' (a flag handed to a positional exe shifts every later path one slot).
inline bool positional_paths_ok(int argc, char** argv, int first, int count, const char* usage) {
    bool ok = argc >= first + count;
    for (int i = first; ok && i < first + count; ++i) {
        if (argv[i][0] == '-' || argv[i][0] == '\0') {
            std::printf("REFUSED argument %d is \"%s\", a flag or nothing where a path belongs\n", i, argv[i]);
            ok = false;
        }
    }
    if (!ok && usage && *usage) std::printf("%s\n", usage);
    return ok;
}

inline bool input_exists(const std::filesystem::path& input, const char* usage) {
    std::error_code ec;
    if (std::filesystem::exists(input, ec)) return true;
    std::printf("REFUSED no such input: %s\n%s\n", input.string().c_str(), usage);
    return false;
}

}  // namespace echo::test
