// AIP-E2: the File Editor's whole-file JSON edits for the assistant. ec_read {k:"file"} lists and reads the level's
// JSON files (the edited text, else the game's copy); file.set saves new text, exact replacements or a revert as one
// main-stack step, as the panel's Save and Revert do. The corpus is never written: edits live in <project>.files.
#include <charconv>
#include <ui/names.hpp>
#include <optional>
#include <set>
#include <string>
#include <echo/codecs/json_resource.hpp>
#include <ui/controller.hpp>
#include <ui/file_edits.hpp>
#include <ui/file_formats.hpp>
#include <ui/game_rules.hpp>
#include <ui/session.hpp>
#include "json_util.hpp"
#include "op_registry.hpp"

namespace echo::agent {
namespace {

constexpr std::size_t kFileReadMaxBytes = 64 * 1024;   // ~16k tokens; larger files are edited by `edits`

std::optional<u64> parse_hash(const Json& v) {
    if (!v.is_string()) return std::nullopt;
    std::string_view s = v.as_string();
    if (std::optional<u64> unnamed = ui::resolve_unnamed(s)) return unnamed;
    if (s.starts_with("0x") || s.starts_with("0X")) s.remove_prefix(2);
    u64 out = 0;
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), out, 16);
    if (s.empty() || ec != std::errc{} || end != s.data() + s.size() || out == 0) return std::nullopt;
    return out;
}

struct FileState {
    std::string                 name;
    std::string                 title;     // the real name for user text: recovered name, else the game path's file name
    std::optional<ui::FileEdit> edited;
    std::optional<ui::FileEdit> stock;
    std::string                 missing;   // why the game's copy could not be read
    const ui::FileEdit* current() const { return edited ? &*edited : stock ? &*stock : nullptr; }
};

std::string_view stock_body(const FileState& st) { return st.stock ? std::string_view(st.stock->body) : std::string_view(); }

Json rows_json(const ui::EditorSession& s, const std::vector<ui::files::FieldRow>& rows) {
    Json out = Json::array();
    for (const ui::files::FieldRow& r : rows) {
        Json row = Json::object();
        row.set("path", r.path);
        row.set("label", r.label);
        if (!r.unit.empty()) row.set("unit", r.unit);
        if (!r.tooltip.empty()) row.set("tooltip", r.tooltip);
        static constexpr const char* kKinds[] = {"int", "real", "bool", "text", "symbol"};
        row.set("kind", kKinds[static_cast<int>(r.kind)]);
        if (r.min_known) row.set("min", r.min);
        if (r.max_known) row.set("max", r.max);
        if (r.kind == ui::files::FieldRow::Kind::Symbol) {
            set_id(row, "value", HexKey(r.symbol, foundation::k0xHex16Up), IdKind::Field);
            const std::string_view named = s.names().lookup(r.symbol);
            if (!named.empty()) row.set("name", std::string(named));
        } else {
            row.set("value", r.value);
        }
        row.set("from_schema", r.from_schema);
        if (r.read_only) row.set("read_only", r.note);
        out.push(std::move(row));
    }
    return out;
}

FileState file_state(const ui::EditorSession& s, u64 hash) {
    FileState st;
    st.title = ui::files::json_file_title(s, hash);
    st.name = std::string(s.names().lookup(hash));
    if (const auto e = s.file_edits().find(hash); e != s.file_edits().end()) st.edited = e->second;
    Result<codecs::JsonResource> stock = ui::read_stock_json(s.corpus(), hash, st.name);
    if (stock.has_value()) st.stock = ui::FileEdit{stock.value().source_path, stock.value().body};
    else if (!stock.diagnostics().empty()) st.missing = stock.diagnostics().front().message;
    return st;
}

Result<std::string> read_file(const ReadContext& rc, const Json& args) {
    if (rc.shell == nullptr || !rc.shell->session().is_open()) return Result<std::string>(std::vector<Diagnostic>{agent_error("E_UNAVAILABLE", "file: no level is open")});
    const ui::EditorSession& s = rc.shell->session();
    Json out = Json::object();
    if (args["hash"].is_null()) {
        std::set<u64> hashes;
        for (u64 h : ui::read_balance_list(s.document())) hashes.insert(h);
        for (const auto& [h, edit] : s.file_edits()) hashes.insert(h);
        Json files = Json::array();
        for (u64 h : hashes) {
            Json f = Json::object();
            set_id(f, "hash", HexKey(h), IdKind::Asset);
            f.set("name", std::string(s.names().lookup(h)));
            f.set("edited", s.file_edits().contains(h));
            files.push(std::move(f));
        }
        out.set("files", std::move(files));
        Json tables = Json::array();
        for (const ui::files::ViewerFile& v : ui::files::viewer_files(s)) {
            Json t = Json::object();
            t.set("hash", id_json(HexKey(v.resource)));
            t.set("name", v.name);
            t.set("format", std::string(v.format->title));
            t.set("read_only", true);
            tables.push(std::move(t));
        }
        out.set("tables", std::move(tables));
        out.set("note", "the level's rules list and every edited file; any JSON file a card names by hash reads the same way. "
                        "`form:true` with a hash lists a JSON file's fields for file.set_value; a table reads as fields only");
        return out.dump();
    }
    const std::optional<u64> hash = parse_hash(args["hash"]);
    if (!hash) return Result<std::string>(std::vector<Diagnostic>{agent_error("E_ARGS", "file: `hash` is the file's name hash (\"0x...\")")});
    for (const ui::files::ViewerFile& v : ui::files::viewer_files(s)) {
        if (v.resource != *hash) continue;
        Result<std::vector<ui::files::FieldRow>> rows = ui::files::viewer_rows(s.corpus(), v);
        if (!rows.has_value()) return Result<std::string>(std::vector<Diagnostic>{agent_error("E_UNAVAILABLE", "file: " + rows.diagnostics().front().message)});
        set_id(out, "hash", HexKey(*hash), IdKind::Asset);
        out.set("name", v.name);
        out.set("format", std::string(v.format->title));
        out.set("read_only", true);
        out.set("fields", rows_json(s, rows.value()));
        return out.dump();
    }
    const FileState st = file_state(s, *hash);
    const ui::FileEdit* current = st.current();
    if (args["form"].as_bool() && current != nullptr) {
        Result<std::vector<ui::files::FieldRow>> rows = ui::files::json_rows(current->body, st.title, stock_body(st));
        if (!rows.has_value()) return Result<std::string>(std::vector<Diagnostic>{agent_error("E_JSON", "file: " + rows.diagnostics().front().message)});
        set_id(out, "hash", HexKey(*hash), IdKind::Asset);
        out.set("name", st.title);
        out.set("edited", st.edited.has_value());
        out.set("fields", rows_json(s, rows.value()));
        return out.dump();
    }
    if (current == nullptr) {
        return Result<std::string>(std::vector<Diagnostic>{agent_error("E_TARGET_UNKNOWN", "file: " + foundation::id_name(*hash, IdKind::Asset) + " is not a JSON file the level files hold " + st.missing)});
    }
    set_id(out, "hash", HexKey(*hash), IdKind::Asset);
    out.set("name", st.name);
    out.set("source_path", current->source_path);
    out.set("edited", st.edited.has_value());
    out.set("bytes", static_cast<u64>(current->body.size()));
    if (current->body.size() > kFileReadMaxBytes) {
        out.set("text_omitted", "over " + std::to_string(kFileReadMaxBytes / 1024) + " KiB; change it with file.set {edits:[{old,new}]}");
    } else {
        out.set("text", current->body);
    }
    return out.dump();
}

// Text sent with LF line ends takes the file's CRLF ends when the file has them, as the panel saves.
std::string with_file_line_ends(std::string text, const std::string& like) {
    if (like.find("\r\n") == std::string::npos || text.find('\r') != std::string::npos) return text;
    std::string out;
    out.reserve(text.size() + text.size() / 32);
    for (char ch : text) {
        if (ch == '\n') out += '\r';
        out += ch;
    }
    return out;
}

Result<OpResult> submit_file(OpContext& ctx, u64 hash, const FileState& st, std::optional<ui::FileEdit> after, const std::string& label) {
    OpResult result;
    if (st.edited == after) return settle({}, std::move(result));
    result.changed.push_back(KeyText("file:", HexKey(hash), IdKind::Asset));
    return settle(ctx.shell.submit_command(ui::file_edit_command(ctx.shell.session(), hash, st.edited, std::move(after), label), label), std::move(result));
}

Result<OpResult> run_file_set(OpContext& ctx, const Json& args) {
    const std::optional<u64> hash = parse_hash(args["hash"]);
    if (!hash) return failed("E_ARGS", "file.set: `hash` is the file's name hash (\"0x...\"), as ec_read {k:\"file\"} lists it");
    ui::EditorSession& s = ctx.shell.session();
    const FileState st = file_state(s, *hash);
    const ui::FileEdit* current = st.current();
    if (current == nullptr) return failed("E_TARGET_UNKNOWN", "file.set: " + foundation::id_name(*hash, IdKind::Asset) + " is not a JSON file the level files hold " + st.missing);

    std::optional<ui::FileEdit> after;
    if (args["revert"].as_bool()) {
        if (!st.stock) return failed("E_UNAVAILABLE", "file.set: the game's copy of " + foundation::id_name(*hash, IdKind::Asset) + " cannot be read, so there is nothing to revert to");
    } else {
        std::string text;
        if (args["text"].is_string()) {
            text = with_file_line_ends(args["text"].as_string(), current->body);
        } else if (args["edits"].is_array() && args["edits"].size() > 0) {
            text = current->body;
            for (const Json& e : args["edits"].items()) {
                if (!e["old"].is_string() || !e["new"].is_string() || e["old"].as_string().empty()) return failed("E_ARGS", "file.set: each edit is {old, new}");
                const std::string old_text = with_file_line_ends(e["old"].as_string(), current->body);
                const std::size_t at = text.find(old_text);
                if (at == std::string::npos || text.find(old_text, at + 1) != std::string::npos) {
                    return failed("E_EDIT_MATCH", "file.set: `old` must occur exactly once in the file (" + std::string(at == std::string::npos ? "not found" : "found more than once") +
                                                      "): " + old_text.substr(0, 80));
                }
                text.replace(at, old_text.size(), with_file_line_ends(e["new"].as_string(), current->body));
            }
        } else {
            return failed("E_ARGS", "file.set: pass `text` (the whole file), `edits` [{old,new}] or `revert`:true");
        }
        // The panel's Save runs the same check, so the agent and the GUI refuse the same text.
        if (const Status checked = ui::files::check_file_text(text, st.title); !checked.ok()) {
            const Diagnostic& d = checked.diagnostics().front();
            return failed(d.code == "FILE.JSON.SYNTAX" ? "E_JSON" : "E_FILE_TEXT", "file.set: " + d.message);
        }
        if (!st.stock || text != st.stock->body) after = ui::FileEdit{current->source_path, std::move(text)};
    }
    const std::string label = (after ? "Edit file " : "Revert file ") + st.title;
    return submit_file(ctx, *hash, st, std::move(after), label);
}

std::optional<std::string> value_literal(const Json& v) {
    if (v.is_string()) {
        const std::string quoted = Json(v.as_string()).dump();
        return quoted.substr(1, quoted.size() - 2);
    }
    // The Form's own spelling: Json::dump writes 0.8 as 0.80000000000000004.
    if (v.is_number()) return ui::files::number_text(v.as_number());
    std::string text = v.dump();
    if (text.empty() || text.front() == '{' || text.front() == '[' || text == "null") return std::nullopt;
    return text;
}

Result<OpResult> run_file_set_value(OpContext& ctx, const Json& args) {
    const std::optional<u64> hash = parse_hash(args["hash"]);
    if (!hash || !args["path"].is_string()) return failed("E_ARGS", "file.set_value: pass `hash` (\"0x...\"), `path` (as ec_read {k:\"file\",form:true} lists it) and `value`");
    const std::optional<std::string> value = value_literal(args["value"]);
    if (!value) return failed("E_ARGS", "file.set_value: `value` is a number, true/false or text");
    ui::EditorSession& s = ctx.shell.session();
    const FileState    st = file_state(s, *hash);
    const ui::FileEdit* current = st.current();
    if (current == nullptr) return failed("E_TARGET_UNKNOWN", "file.set_value: " + foundation::id_name(*hash, IdKind::Asset) + " is not a JSON file the level files hold " + st.missing);
    // The one form write path, shared with the panel's Form view: kind and range checked, only the scalar's bytes replaced.
    Result<std::string> edited = ui::files::set_field(current->body, st.title, args["path"].as_string(), *value, stock_body(st));
    if (!edited.has_value()) {
        const Diagnostic& d = edited.diagnostics().front();
        return failed(d.code == "FILE.FIELD.UNKNOWN" ? "E_TARGET_UNKNOWN" : "E_ARGS", "file.set_value: " + d.message);
    }
    std::optional<ui::FileEdit> after;
    if (!st.stock || edited.value() != st.stock->body) after = ui::FileEdit{current->source_path, std::move(edited.value())};
    return submit_file(ctx, *hash, st, std::move(after), "Set " + args["path"].as_string() + " in " + st.title);
}

const bool registered = [] {
    ReadKindDef file;
    file.kind        = "file";
    file.signature   = "file {hash?, form?}";
    file.summary     = "The level's JSON files and read-only tables: without `hash` the lists; with it one file's text (the edited text, else the game's copy), "
                       "or with `form`:true its labelled fields as the File Editor's Form shows them. A table reads as fields.";
    file.examples    = {R"({"k":"file"})", R"({"k":"file","hash":"0x5f0c3e2a91d4b7c8"})", R"({"k":"file","hash":"0x5f0c3e2a91d4b7c8","form":true})"};
    file.main_thread = true;
    file.run         = read_file;
    register_read_kind(std::move(file));

    OpDef set;
    set.name      = "file.set";
    set.signature = "file.set {hash, text}|{hash, edits:[{old,new}]}|{hash, revert:true}";
    set.summary   = "Saves a level JSON file as the File Editor does: whole text or exact replacements (each `old` once), strict JSON; revert puts the game's copy back.";
    set.examples  = {R"({"op":"file.set","hash":"0x5f0c3e2a91d4b7c8","edits":[{"old":"\"max_players\": 8","new":"\"max_players\": 10"}]})"};
    set.run       = run_file_set;
    register_op(std::move(set));

    OpDef set_value;
    set_value.name      = "file.set_value";
    set_value.signature = "file.set_value {hash, path, value}";
    set_value.summary   = "Sets one field of a level JSON file as the File Editor's Form does: `path` as ec_read {k:\"file\",form:true} lists it, "
                          "`value` a number, true/false or text, checked against the field's kind and range; only that value's bytes change.";
    set_value.examples  = {R"({"op":"file.set_value","hash":"0x5f0c3e2a91d4b7c8","path":"weapon_properties/assault/projectile_damage","value":10})"};
    set_value.run       = run_file_set_value;
    register_op(std::move(set_value));
    return true;
}();

}  // namespace
}  // namespace echo::agent
