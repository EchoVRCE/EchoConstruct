#pragma once
// E5: whole-file text edits of the level's CJsonResource files (the JSON its components name by hash,
// e.g. the rules files a CR15NetBalanceSettingsCR lists). They are saved beside the project as
// <project>.files and export ships each in place of the game's copy. The corpus is never written.
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <echo/codecs/json_resource.hpp>
#include <echo/document-model/game_rules.hpp>
#include <echo/foundation/primitives.hpp>
#include <ui/game_rules.hpp>

namespace echo::persist { struct AuthoredCommand; }

namespace echo::ui {

class EditorSession;

struct FileEdit {
    std::string source_path;   // the game file's header path, written back unchanged
    std::string body;
    bool operator==(const FileEdit&) const = default;
};
using FileEdits = std::map<u64, FileEdit>;   // CJsonResource name hash -> the text export ships

// Larger files are refused: a multi-megabyte text box is unusable and no level JSON comes near it.
inline constexpr std::size_t kFileEditMaxBytes = std::size_t{4} << 20;

// The game's copy of the CJsonResource `hash`, read from the corpus by `name` when known, else by its hash stem.
Result<codecs::JsonResource> read_stock_json(const std::filesystem::path& corpus, u64 hash, std::string_view name);

// Why `text` cannot be edited as text (too large, a zero byte, not UTF-8); nullopt when it can.
std::optional<std::string> unreadable_text(std::string_view text);

// Strict JSON (RFC 8259). On failure, `line` and `column` (1-based, bytes) are where reading stopped.
struct JsonCheck {
    bool        ok{true};
    int         line{};
    int         column{};
    std::string message;
};
JsonCheck check_json(std::string_view text);
// `text` re-indented with four spaces per level; keys, order, strings and number spellings are kept.
// Only for text check_json accepts.
std::string pretty_json(std::string_view text);

// A missing or unreadable sidecar is no edits. Writing no edits removes the sidecar.
FileEdits read_file_edits(const std::filesystem::path& sidecar);
bool      write_file_edits(const std::filesystem::path& sidecar, const FileEdits&);

// Puts the edited files into the rows export_rules built: a row that already ships a file (by name, the
// file it replaces or the key it answers for) takes the edited text, any other edited file ships as an
// OVERRIDE of its own name. A rules file keeps the Level & Rules values written over the text and must
// pass the rules checks, as export_rules requires of the stock text.
Status apply_file_edits(std::vector<RulesRow>& rows, const FileEdits&, const model::Document&, const std::filesystem::path& corpus,
                        std::string_view level);

// One Save or Revert of `hash` as a step on the main undo stack; an unset edit is the game's copy. The
// journal has no rebinder for this kind: a reopen keeps the saved text (<project>.files), not the step.
inline constexpr std::string_view kFileEditKind = "files.edit";
persist::AuthoredCommand file_edit_command(EditorSession&, u64 hash, std::optional<FileEdit> before, std::optional<FileEdit> after,
                                           std::string label);

// The "Edit file" buttons on component cards call request_file_edit; the File Editor panel installs the
// handler. Without one (a headless build) the request is dropped.
void request_file_edit(u64 hash);
void set_file_edit_handler(void (*handler)(u64 hash));

}  // namespace echo::ui
