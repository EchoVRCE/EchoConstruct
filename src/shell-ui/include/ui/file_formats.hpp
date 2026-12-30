#pragma once
// F3 (FW-FILES, design 2.3): one format registry for the files a level references. JSON files get a form of
// labelled fields over their text; the binary tables that have no card of their own open in read-only viewers.
// Every edit, from the panel's Form and Text views and from the agent, goes through check_file_text and set_field.
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo/document-model/carried.hpp>
#include <echo/foundation/primitives.hpp>

namespace echo::ui {
class EditorSession;
}

namespace echo::ui::files {

enum class Access : u8 { Editable, ReadOnly };

struct FieldRow {
    std::string path;                // "weapons/0/damage"
    std::string label;               // schema row, else the key path in words
    std::string unit, tooltip;
    enum class Kind : u8 { Int, Real, Bool, Text, Symbol } kind{};
    double min{}, max{};             // meaningful only where min_known / max_known
    std::string value;
    bool from_schema{};
    bool read_only{};                // a duplicated key, a null, or any row of a viewer
    std::string note;                // why a row is read-only
    bool min_known{}, max_known{};   // a sourced bound; a half-filled range knows one side only
    u64 symbol{};                    // Kind::Symbol: the id; a viewer row leaves `value` empty, a JSON row keeps its text
};

struct FormatAdapter {
    std::string_view id;             // "json", "reward_items", "heraldry", "skeleton", "font"
    std::string_view title;
    Access access{Access::ReadOnly};
    bool (*claims)(u64 resource_type) = nullptr;
    // For "json" `bytes` is the file's text; for a viewer, the resource's bytes as the corpus holds them.
    Result<std::vector<FieldRow>> (*rows)(std::span<const u8> bytes, std::string_view file_name) = nullptr;
    // `literal` is the JSON literal written in place of the scalar at `path` (1.5, true, "text").
    Result<std::string> (*set)(std::string_view body, std::string_view path, std::string_view literal) = nullptr;
};

// A read-only adapter with a `set`, an editable one without, a missing hook or a repeated id is refused at
// startup and listed by format_registration_refusals.
struct FormatRegistration { explicit FormatRegistration(const FormatAdapter&); };
const FormatAdapter* format_for(u64 resource_type);
std::vector<std::string> format_registration_refusals();

Status check_file_text(std::string_view body, std::string_view file_name);   // FILE.JSON.SYNTAX with line and column
// data_dir/files/json_fields.tsv, then every data_dir/files/json_fields.d/*.tsv. Status, as Result<void> is ill-formed
// (echo_contracts.hpp); amendment recorded in FW-FILES.md for 2.3's Result<void>.
Status load_json_schema(const std::filesystem::path& data_dir);

// The one spelling of a number for the Form and the agent: the shortest text that reads back as exactly `v`.
std::string number_text(double v);
// "from 60 to 3600 s", "at least 0", "at most 10"; empty when the row knows no bound.
std::string range_text(const FieldRow& row);

// The JSON resource type, rad_hash("CJsonResourceWin10").
u64 json_resource_type() noexcept;

// The form of one JSON file: every scalar in document order, labelled from the schema where it has a row. A number's
// kind is the field table's or model::rules', else its spelling in `stock_body` (the game's copy), else its own.
Result<std::vector<FieldRow>> json_rows(std::string_view body, std::string_view file_name, std::string_view stock_body = {});

// The one write path of a form edit (panel Form view and file.set_value): `value` is checked against the row's
// kind and the schema's range, then only that scalar's bytes are replaced. A Text row takes `value` unquoted. A
// number is written by number_text, and a Real one keeps a decimal point ("300" is written 300.0).
Result<std::string> set_field(std::string_view body, std::string_view file_name, std::string_view path, std::string_view value,
                              std::string_view stock_body = {});

// A read-only file of the open level that a viewer adapter claims.
struct ViewerFile {
    u64                  resource{};   // the name the file ships under (the level's name hash for a level-named table)
    std::string          name;
    const FormatAdapter* format{};
    std::string          locator;      // corpus-relative
};
std::vector<ViewerFile> viewer_files(const model::CarriedSet&, u64 level_symbol);   // `name` left empty
std::vector<ViewerFile> viewer_files(const EditorSession&);
Result<std::vector<FieldRow>> viewer_rows(const std::filesystem::path& corpus, const ViewerFile&);

// Whether `resource` is a file the level references: one of `json_files` (loaded or edited), or a viewer table.
bool references_file(std::span<const u64> json_files, const model::CarriedSet&, u64 level_symbol, u64 resource);
bool level_references(const EditorSession&, u64 resource);
// The JSON files the level loads (its rules list and its JsonConfig rows) and every edited file, sorted, unique.
std::vector<u64> level_json_files(const EditorSession&);
u64 level_symbol(const EditorSession&);
// A JSON file's real name: the recovered name, else its game path's file name, never its hash.
std::string json_file_title(const EditorSession&, u64 hash);

// Must-fail arms for fw_files_tests: "invalid-saved", "span-rewrite", "minmax-accepted", "viewer-writes",
// "open-unreferenced". Empty turns them off.
void set_files_mutant_for_test(std::string_view mutant);

namespace detail {
struct SchemaRow {
    std::string    label, unit, tooltip;
    FieldRow::Kind        kind{};
    std::optional<double> min, max;   // an empty column is an unknown bound
};
const SchemaRow* schema_row(std::string_view file_name, std::string_view path);
bool             files_mutant(std::string_view mutant);
// Defined in file_viewers.cpp: keeps that self-registering object in the link from a static library.
void             link_viewers();
}  // namespace detail

}  // namespace echo::ui::files
