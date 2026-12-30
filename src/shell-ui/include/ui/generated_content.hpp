#pragma once
// Kits and map templates hold values read from the stock levels (anchors, placements, room boxes, lighting), so
// the release ships only their recipes and the generators (make_kits.exe, make_templates.exe) and makes them on
// the user's PC from the user's own game files. The result is cached under <app data>/generated/<key>, where
// the key hashes the generator version and binaries, the shipped recipes and every stock level file read.
// A build tree that already holds data/kits (a dev build; the tests) uses those and generates nothing.
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include <echo/foundation/primitives.hpp>

namespace echo::ui {

struct GeneratedContentInputs {
    std::filesystem::path corpus;
    std::filesystem::path roster;        // level_roster.tsv
    std::filesystem::path symbol_pool;   // symbol_pool.txt
    std::filesystem::path level_names;   // level_names.json
    std::filesystem::path app_dir;       // holds the generators, data/kits and data/modes; empty = the executable's folder
    std::filesystem::path cache_root;    // empty = <app data>/generated

    bool operator==(const GeneratedContentInputs&) const = default;
};

enum class GeneratedState { NotStarted, Working, Ready, Failed };

struct GeneratedContentStatus {
    GeneratedState        state{GeneratedState::NotStarted};
    std::string           message;   // what the editor shows while kits and templates are unavailable
    std::filesystem::path kits;      // set when Ready
    std::filesystem::path templates;
    std::vector<std::string> notes;   // own kits that are damaged or could not be copied, each with its file
    float                 share{-1.f};   // of the work that is done while Working, 0 to 1; below 0: not known yet
};

// Bumped whenever the generated files would change for the same inputs.
inline constexpr int kGeneratedContentVersion = 1;
namespace detail {
// ER-10's must-fail arm (generated_content_tests --inject trust-damaged-cache): a completed cache is used even when
// one of its kits no longer reads.
inline bool g_trust_damaged_cache = false;
}  // namespace detail

// Starts making kits and templates in the background unless they are already available for these inputs.
// Returns at once; a call with other inputs (a new corpus) starts over once the running pass ends.
void request_generated_content(const GeneratedContentInputs&);
GeneratedContentStatus generated_content_status();
// For the end of the program: ends a running pass and its generators. The next start makes what is missing.
void stop_generated_content();

// Runs one pass on the calling thread: what a background pass does. Tests call it directly.
GeneratedContentStatus generate_content(const GeneratedContentInputs&);

// The cache key of these inputs (64 hex, the folder name is its first 32); empty with `error` set when an
// input cannot be read.
std::string generated_content_key(const GeneratedContentInputs&, std::string& error);

// data/kits under `app_dir` when it holds every recipe's kit (a build tree), else empty.
std::filesystem::path shipped_kits_dir(const std::filesystem::path& app_dir);

// Where the editor reads kits and templates now: ECHO_KITS_DIR (kits only), the generated cache once Ready, a
// build tree's own copies; empty while they are unavailable (generated_content_status() says why).
std::filesystem::path available_kits_dir();
std::filesystem::path available_templates_dir();

// Where a kit the user saves or is sent is written: available_kits_dir(), or <app data>/kits while that is empty.
// Every pass copies own kits to <app data>/kits, so an update of the editor or the game never loses them.
std::filesystem::path kits_save_dir();
Status                delete_own_kit(std::string_view key);

}  // namespace echo::ui
