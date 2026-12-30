#pragma once

// The one place that says which script file a map may bring into the game: the script of that name in the player's own
// game folder, a copy of it that names other levels, or a DLL on the reviewed list (docs/formats/map_scripts.md). A
// failure is a refusal; there is no other way to a file. The player's own scripts are used as they lie there, changed
// or not.
//
// Every copy and reviewed DLL is read through a handle that stays open for the life of the process and shares reading
// only, so the bytes that were hashed are the bytes the game then maps.

#include <windows.h>

#include <cstdint>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include <echo/distribution/game_script.hpp>

#include "map_manifest.hpp"
#include "reviewed_dlls.hpp"

namespace echo::maploader {

struct ScriptGateOptions {
    std::wstring                         game_folder;    // <exe dir>\scripts
    std::wstring                         copies_folder;  // no map's files are ever unpacked here
    std::vector<std::wstring>            map_folders;    // what lies in these is never the player's own game script
    std::span<const kfclvl::GameScript>  game_scripts = kfclvl::kGameScripts;
    std::span<const ReviewedDll>         reviewed = kReviewedDlls;
};

class ScriptGate {
public:
    struct GameFile {
        std::wstring path;
        bool         changed;   // the player's script differs from the game's original
    };

    ScriptGate() = default;
    ~ScriptGate();
    ScriptGate(const ScriptGate&) = delete;
    ScriptGate& operator=(const ScriptGate&) = delete;

    void configure(ScriptGateOptions options);

    // Why no script of this map may run, as a sentence for the player; nothing when all may.
    std::optional<std::string> refusal(std::string_view file_name, const MapManifest&) const;

    // Each returns the path to load. Without one, `why` says what is wrong.
    std::optional<GameFile>     map_script(const ScriptInfo&, std::string& why);   // a "game" row
    std::optional<std::wstring> reviewed_dll(const std::wstring& path, std::string& why);

    // For a script DLL no map of ours answers for: false when it really lies in a map folder and isn't on the reviewed
    // list. The game's own, Echo Combat's in EVR-Runtime's release and other mods' are not our business.
    bool other_dll_may_load(const std::wstring& path, std::string& why);

private:
    struct Held {
        HANDLE      file;
        std::string sha256;
    };
    // The open file with its bytes and their hash. No `file` when it can't be read.
    struct Opened {
        HANDLE                    file = INVALID_HANDLE_VALUE;
        std::vector<std::uint8_t> bytes;
        std::string               sha256;
    };
    static Opened open_and_hash(const std::wstring& path, DWORD share);
    static bool   write_new(const std::wstring& path, std::span<const std::uint8_t> bytes);
    bool          is_reviewed(std::string_view sha256) const;
    bool          in_a_map_folder(HANDLE file) const;
    // Opens, hashes and keeps the file; true when its SHA-256 is `sha256`.
    bool          hold(const std::wstring& path, std::string_view sha256);

    ScriptGateOptions                     options_;
    std::mutex                            mutex_;
    std::unordered_map<std::wstring, Held> held_;
};

}  // namespace echo::maploader
