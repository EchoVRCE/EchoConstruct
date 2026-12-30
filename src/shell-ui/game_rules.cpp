#include <ui/game_rules.hpp>
#include <ui/map_templates.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cctype>
#include <map>
#include <mutex>
#include <set>

#include <echo/document-model/kit.hpp>
#include <echo/document-model/nested_access.hpp>
#include <echo/foundation/data_overlay.hpp>
#include <echo/foundation/hex_key.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/foundation/planted_text.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/persistence/blob_ref.hpp>
#include <echo/persistence/project.hpp>
#include <echo/codecs/level_table_patches.hpp>
#include <echo/spec-registry/registry.hpp>

#include <ui/controller.hpp>
#include <ui/map_builder.hpp>
#include <ui/script_instances.hpp>
#include <ui/views.hpp>

namespace echo::ui {
namespace {

namespace rules = model::rules;

Diagnostic refusal(std::string code, std::string message, std::string subject = {}) {
    return {Severity::Blocking, std::move(code), std::move(message), std::move(subject), {}};
}

template <class T>
std::vector<Diagnostic> diagnostics_of(const T& result) {
    return {result.diagnostics().begin(), result.diagnostics().end()};
}

// A refusal about one object or rules file: the id stays in the subject, its name is the subject's text (2.2).
Diagnostic refusal_about(std::string code, std::string message, u64 id, foundation::IdKind kind) {
    Diagnostic d = refusal(std::move(code), std::move(message), foundation::id_name(id, kind));
    d.subject_id = id, d.subject_kind = kind;
    return d;
}

std::string rules_file_name(u64 hash) { return foundation::id_name(hash, foundation::IdKind::Rule); }

u64 hash_of(std::string_view name) { return static_cast<u64>(rad_hash(name)); }

// The corpus names a CJsonResource by its readable name when it is known, else by its hash. A missing
// game-global file (mp_arena_rules) is nothing to edit: the game supplies it. A missing copy of the
// level's own "<level>_map_settings" refuses: every stock extract holds it, so its absence means the
// level came from a map file and an export would ship without its rules.
Result<std::optional<StockRulesFile>> read_stock(const std::filesystem::path& corpus, rules::File file, std::string name) {
    const u64 hash = hash_of(name);
    const std::filesystem::path path = data_file(corpus, codecs::kJsonResourceType, name, hash);
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        if (file == rules::File::ArenaRules) return std::optional<StockRulesFile>();
        return std::vector{refusal("RULES.STOCK.MISSING",
                                   "This map's own rules file '" + name + "' is listed by the level but is not in the level "
                                       "files, so an export would lose its rules. Start the map again from its stock level, which holds it.",
                                   name)};
    }
    Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(path);
    if (!bytes.has_value()) {
        return std::vector{refusal("RULES.STOCK.MISSING",
                                   "The level lists its rules file '" + name + "', but the game's copy could not be read at " +
                                       echo::path_utf8(path) + ". Check that the game's extracted files are complete, then reopen the level.",
                                   name)};
    }
    Result<codecs::JsonResource> decoded = codecs::decode_json_resource(bytes.value());
    if (!decoded.has_value()) return diagnostics_of(decoded);
    return std::optional<StockRulesFile>(StockRulesFile{file, std::move(name), hash, std::move(decoded.value())});
}

Result<std::vector<u8>> encode(std::string source_path, std::string body) {
    return codecs::encode_json_resource({std::move(source_path), std::move(body)});
}

// `path` with its file stem replaced: "a\b\mp_arena_rules.json" -> "a\b\<stem>.json".
std::string with_stem(std::string_view path, std::string_view stem) {
    const std::size_t slash = path.find_last_of("\\/");
    const std::size_t dir_end = slash == std::string_view::npos ? 0 : slash + 1;
    const std::size_t dot = path.find_last_of('.');
    std::string out(path.substr(0, dir_end));
    out += stem;
    if (dot != std::string_view::npos && dot >= dir_end) out += path.substr(dot);
    return out;
}

constexpr std::string_view kGlobalMpLevel = "r14_glb_global_mp";

struct BalanceNames {
    CsNameHash            system{};
    model::NestedFieldRef names;
};

const BalanceNames& balance_names() {
    static const BalanceNames resolved = [] {
        BalanceNames out;
        const registry::CrLayout* layout = registry::cr_layout_for_type(registry::type_key_of_name(kBalanceListType));
        if (layout == nullptr) return out;
        out.system = registry::system_key_of(*layout);
        if (Result<model::NestedFieldRef> ref = model::NestedAccess::resolve(out.system, "names", "name"); ref.has_value()) {
            out.names = ref.value();
        }
        return out;
    }();
    return resolved;
}

u64 listed_name(const model::FieldValue& value) {
    const Symbol64* name = std::get_if<Symbol64>(&value.v);
    return name != nullptr ? static_cast<u64>(*name) : 0;
}

std::size_t count_of(std::span<const u64> listed, u64 name) { return static_cast<std::size_t>(std::ranges::count(listed, name)); }

}  // namespace

Result<keys::LevelDerivedKey> arena_rules_key(std::string_view map_name) {
    if (map_name.empty()) return std::vector{refusal("RULES.ARENA.NAME", "A map's own arena rules need the map's name.")};
    return keys::arena_rules(map_name);
}

std::size_t hash_occurrences(std::span<const u8> list, u64 hash) {
    std::size_t count = 0;
    for (std::size_t at = 0; at + sizeof hash <= list.size(); ++at) {
        if (std::memcmp(list.data() + at, &hash, sizeof hash) == 0) ++count;
    }
    return count;
}

std::vector<u64> read_balance_list(const model::Document& doc) {
    const BalanceNames& balance = balance_names();
    std::vector<u64> listed;
    for (const model::Actor& actor : doc.actors) {
        for (const model::ComponentInstance& c : actor.components) {
            if (c.system != balance.system) continue;
            for (const model::FieldValue* name : model::NestedAccess::read(c, balance.names)) listed.push_back(listed_name(*name));
        }
    }
    return listed;
}

namespace {

bool g_shared_owner_hex = false;

// The subject of a sentence naming the object as the Hierarchy does. The id stays in the refusal's subject only.
std::string object_words(const model::Actor& actor, const NameTable& names) {
    if (g_shared_owner_hex) return "The object " + foundation::planted_text("shared-owner-hex", {.value = static_cast<u64>(actor.nodeid)});
    const ActorLabel label = actor_label_of(actor, names);
    switch (label.source) {
        case LabelSource::Hash: return "One object";
        case LabelSource::Prefab: return "An object made from '" + label.text.substr(0, label.text.find("  ")) + "'";
        default: return "The object '" + label.text + "'";
    }
}

}  // namespace

std::vector<Diagnostic> shared_balance_owners(const model::Document& doc, const NameTable& names) {
    const CsNameHash system = balance_names().system;
    std::vector<Diagnostic> refused;
    for (const model::Actor& actor : doc.actors) {
        const auto rows = std::ranges::count(actor.components, system, &model::ComponentInstance::system);
        if (rows < 2) continue;
        refused.push_back(refusal_about("RULES.EXPORT.SHARED_OWNER",
                                        object_words(actor, names) + " holds " + std::to_string(rows) +
                                            " lists of rules files, and the game reads one per object, so the second list would be "
                                            "ignored. Undo the piece that added the second list, or remove one list in Details.",
                                        static_cast<u64>(actor.nodeid), foundation::IdKind::Actor));
    }
    return refused;
}

Status relist_settings_file(model::Document& doc, u64 listed, u64 replacement) {
    const BalanceNames& balance = balance_names();
    std::vector<model::FieldValue*> found;
    for (model::Actor& actor : doc.actors) {
        for (model::ComponentInstance& c : actor.components) {
            if (c.system != balance.system) continue;
            for (const model::FieldValue* name : model::NestedAccess::read(c, balance.names)) {
                if (listed_name(*name) != listed) continue;
                // read() hands out the instance's own values; find the one to write through.
                for (auto& field : c.fields) {
                    if (&field.second == name) found.push_back(&field.second);
                }
            }
        }
    }
    if (found.size() != 1) {
        return Status(std::vector{refusal_about("RULES.EXPORT.LIST_FORMAT",
                                                "The level's balance list does not name its settings file exactly once, so the "
                                                "map's own settings file cannot take its place.",
                                                listed, foundation::IdKind::Rule)});
    }
    found.front()->v = Symbol64{replacement};
    return Status{};
}

std::optional<std::vector<u64>> balance_list_names(std::span<const u8> list) {
    // A CTable of 88-byte rows after a 56-byte header, each row holding a nested table of names
    // whose u64 entries follow the rows in row order.
    constexpr std::size_t kHeader = 0x38, kRow = 0x58, kRowCount = 0x28, kNamesInRow = 0x48;
    const auto read = [&](std::size_t at) {
        u64 v = 0;
        std::memcpy(&v, list.data() + at, sizeof v);
        return v;
    };
    if (list.size() < kHeader) return std::nullopt;
    const u64 rows = read(kRowCount);
    if (rows > (list.size() - kHeader) / kRow) return std::nullopt;
    const std::size_t names_at = kHeader + rows * kRow;
    const u64 capacity = (list.size() - names_at) / sizeof(u64);
    u64       count = 0;
    for (u64 r = 0; r < rows; ++r) {
        const u64 in_row = read(kHeader + r * kRow + kNamesInRow);
        if (in_row > capacity - count) return std::nullopt;
        count += in_row;
    }
    if (names_at + count * sizeof(u64) != list.size()) return std::nullopt;
    std::vector<u64> names;
    for (u64 i = 0; i < count; ++i) names.push_back(read(names_at + i * sizeof(u64)));
    return names;
}

Result<std::vector<u64>> stock_json_configs(const std::filesystem::path& corpus, std::string_view parent) {
    std::vector<u64> names;
    std::vector<std::string> levels{"r14_glb_global_root", "r14_glb_global_mp"};
    if (!parent.empty()) levels.emplace_back(parent);
    for (const std::string& level : levels) {
        const std::filesystem::path path = corpus / codecs::kJsonConfigType / (level + ".bin");
        std::error_code ec;
        if (!std::filesystem::exists(path, ec)) continue;
        Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(path);
        if (!bytes.has_value()) return diagnostics_of(bytes);
        Result<std::vector<u64>> assets = codecs::json_config_assets(bytes.value());
        if (!assets.has_value()) return diagnostics_of(assets);
        names.insert(names.end(), assets.value().begin(), assets.value().end());
    }
    return names;
}

std::vector<Diagnostic> unregistered_rules_files(std::span<const u64> listed, std::span<const u64> registered) {
    std::vector<Diagnostic> refused;
    for (const u64 name : listed) {
        if (std::ranges::find(registered, name) != registered.end()) continue;
        refused.push_back(refusal_about("RULES.EXPORT.UNREGISTERED",
                                        "The level's rules list names the settings file " + rules_file_name(name) +
                                            ", which neither this map nor the game registers. The game would fail to load the map.",
                                        name, foundation::IdKind::Rule));
    }
    return refused;
}

namespace {
bool g_refuse_registrable = false;
bool g_refuse_unlisted = false;
}  // namespace

std::vector<u64> registrable_rules_files(std::span<const u64> listed, std::span<const u64> registered,
                                         const std::filesystem::path& corpus) {
    std::vector<u64> found;
    if (g_refuse_registrable) return found;
    std::error_code ec;
    for (const u64 name : listed) {
        if (std::ranges::find(registered, name) != registered.end() || std::ranges::find(found, name) != found.end()) continue;
        if (std::filesystem::exists(data_file(corpus, codecs::kJsonResourceType, {}, name), ec)) found.push_back(name);
    }
    return found;
}

std::vector<Diagnostic> missing_level_settings(std::span<const u64> listed, std::span<const std::string_view> sources,
                                               std::string_view map_name, bool map_is_stock, std::span<const RulesRow> rows,
                                               std::span<const u64> map_registered) {
    if (listed.empty() || map_is_stock) return {};
    Result<keys::LevelDerivedKey> own = keys::map_settings(map_name);
    if (!own.has_value()) return diagnostics_of(own);
    const u64 own_hash = static_cast<u64>(own.value().hash);
    const auto lists = [&](u64 name) { return std::ranges::find(listed, name) != listed.end(); };
    bool combat = lists(own_hash);
    for (std::string_view source : sources) {
        if (source.empty()) continue;
        Result<keys::LevelDerivedKey> settings = keys::map_settings(source);
        combat = combat || (settings.has_value() && lists(static_cast<u64>(settings.value().hash)));
    }
    if (!combat) return {};

    const u64 json_type = hash_of(codecs::kJsonResourceType);
    const bool shipped = std::ranges::any_of(rows, [&](const RulesRow& r) {
        return r.type == json_type && r.name == own_hash && r.role == dist::RowRole::Add;
    });
    const bool registered = std::ranges::find(map_registered, own_hash) != map_registered.end();
    std::string missing;
    if (!lists(own_hash)) missing = "its rules list does not name it";
    else if (!shipped) missing = "the map does not ship it";
    else if (!registered) missing = "the map does not register it";
    if (missing.empty()) return {};
    return {refusal_about("RULES.EXPORT.LEVEL_SETTINGS",
                          "The combat round script reads its round timers from '" + own.value().name +
                              "', the settings file named after the level, but " + missing +
                              ". Every round would end as soon as it starts.",
                          own_hash, foundation::IdKind::Rule)};
}

namespace {

// The one "<source>_map_settings" file the list names when it does not name the level's own: a kit's
// rules source (FROMSCRATCH K5), told apart by the file's own source path. Listed names the corpus
// lacks are left to the registration check.
Result<std::optional<std::string>> listed_rules_source(std::span<const u64> listed, const std::filesystem::path& corpus) {
    constexpr std::string_view kSuffix = "_map_settings";
    std::optional<std::string> found;
    std::error_code ec;
    for (const u64 hash : listed) {
        const std::filesystem::path path = data_file(corpus, codecs::kJsonResourceType, {}, hash);
        if (!std::filesystem::exists(path, ec)) continue;
        Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(path);
        if (!bytes.has_value()) continue;
        Result<codecs::JsonResource> decoded = codecs::decode_json_resource(bytes.value());
        if (!decoded.has_value()) continue;
        const std::string stem = echo::path_utf8(echo::path_from_utf8(decoded.value().source_path).stem());
        if (!stem.ends_with(kSuffix) || hash_of(stem) != hash) continue;
        if (found && *found != stem) {
            return std::vector{refusal("RULES.EXPORT.TWO_MAP_SETTINGS",
                                       "The level's rules list names two map settings files, '" + *found + "' and '" + stem +
                                           "'; the game reads one. Delete the object that lists the one to drop (it came with a piece).",
                                       stem)};
        }
        found = stem;
    }
    return found;
}

}  // namespace

Result<StockRules> stock_rules(std::span<const u64> listed, const std::filesystem::path& corpus, std::string_view level) {
    StockRules out;
    Result<keys::LevelDerivedKey> settings = keys::map_settings(level);
    if (settings.has_value() && count_of(listed, static_cast<u64>(settings.value().hash)) == 1) {
        Result<std::optional<StockRulesFile>> file = read_stock(corpus, rules::File::MapSettings, settings.value().name);
        if (!file.has_value()) return diagnostics_of(file);
        out.map_settings = std::move(file.value());
    } else {
        Result<std::optional<std::string>> source = listed_rules_source(listed, corpus);
        if (!source.has_value()) return diagnostics_of(source);
        if (source.value()) {
            Result<std::optional<StockRulesFile>> file = read_stock(corpus, rules::File::MapSettings, *source.value());
            if (!file.has_value()) return diagnostics_of(file);
            out.map_settings = std::move(file.value());
        }
    }
    if (count_of(listed, hash_of(rules::kArenaRulesName)) == 1) {
        if (Result<keys::LevelDerivedKey> own = arena_rules_key(level); own.has_value()) {
            Result<std::optional<StockRulesFile>> file = read_stock(corpus, rules::File::ArenaRules, own.value().name);
            if (!file.has_value()) return diagnostics_of(file);
            out.arena = std::move(file.value());
        }
        if (!out.arena) {
            Result<std::optional<StockRulesFile>> file = read_stock(corpus, rules::File::ArenaRules, std::string(rules::kArenaRulesName));
            if (!file.has_value()) return diagnostics_of(file);
            out.arena = std::move(file.value());
        }
    }
    return out;
}

Result<std::string> effective_body(const StockRulesFile& stock, const rules::Edits& edits) {
    return rules::apply_edits(stock.resource.body, stock.file, edits);
}

Result<std::vector<RulesRow>> export_rules(const model::Document& doc, const rules::Edits& edits,
                                           const std::filesystem::path& corpus, std::string_view level,
                                           std::string_view map_name, bool level_is_stock, const NameTable& names,
                                           std::span<const EditedRulesText> edited_texts, std::vector<Diagnostic>* skipped) {
    if (std::vector<Diagnostic> shared = shared_balance_owners(doc, names); !shared.empty()) return shared;
    const auto edited_text = [&](const StockRulesFile& source) -> const EditedRulesText* {
        const u64              listed_arena = hash_of(rules::kArenaRulesName);
        const EditedRulesText* by_listed_name = nullptr;
        for (const EditedRulesText& text : edited_texts) {
            if (text.hash == source.hash) return &text;
            if (source.file == rules::File::ArenaRules && text.hash == listed_arena) by_listed_name = &text;
        }
        return by_listed_name;
    };
    const std::vector<u64> listed = read_balance_list(doc);
    std::vector<RulesRow> rows;
    if (listed.empty()) {
        if (edits.empty()) return rows;
        return std::vector{refusal("RULES.EXPORT.NO_LIST",
                                   "This level has no list of rules files, so its edited rules cannot reach the game. Reset them "
                                   "in Level.")};
    }
    Result<StockRules> stock = stock_rules(listed, corpus, level);
    if (!stock.has_value()) return diagnostics_of(stock);

    std::vector<Diagnostic> refused;
    std::optional<std::string> bodies[2];
    for (rules::File file : {rules::File::MapSettings, rules::File::ArenaRules}) {
        const StockRulesFile* source = stock.value().file(file);
        if (source == nullptr) {
            const auto in_file = std::ranges::count_if(edits, [file](const auto& edit) { return edit.first.first == file; });
            if (in_file > 0 && skipped != nullptr && !g_refuse_unlisted) {
                skipped->push_back({Severity::Warning, "RULES.EXPORT.UNLISTED_SKIPPED",
                                    std::to_string(in_file) + " rule value(s) edited in this map's " + std::string(rules::file_key(file)) +
                                        " file were left out of the export: the level does not load that file, or the game's copy "
                                        "of it is not in the level files, so the game keeps its own values. Reset them in Level & "
                                        "Rules to clear this note.",
                                    std::string(rules::file_key(file)), std::nullopt});
            } else if (in_file > 0) {
                refused.push_back(refusal("RULES.EXPORT.UNLISTED",
                                          "Rules were edited in this map's " + std::string(rules::file_key(file)) +
                                              " file, but the level does not load that file or the game's copy of it is "
                                              "not in the level files. Reset them in Level.",
                                          std::string(rules::file_key(file))));
            }
            continue;
        }
        const EditedRulesText* edited = edited_text(*source);
        const std::string      origin = edited != nullptr ? "The edited text of '" + source->name + "': " : "Level: ";
        Result<std::string>    body = edited != nullptr ? rules::apply_edits(edited->body, file, edits) : effective_body(*source, edits);
        if (!body.has_value()) {
            for (Diagnostic d : diagnostics_of(body)) {
                if (edited != nullptr) d.message = origin + d.message;
                refused.push_back(std::move(d));
            }
            continue;
        }
        for (Diagnostic& d : rules::validate(file, body.value())) {
            d.message = origin + d.message;
            refused.push_back(std::move(d));
        }
        bodies[static_cast<int>(file)] = std::move(body.value());
    }
    if (!refused.empty()) return refused;

    const u64 json_type = hash_of(codecs::kJsonResourceType);
    if (const StockRulesFile* combat = stock.value().file(rules::File::MapSettings)) {
        const std::string& body = *bodies[static_cast<int>(rules::File::MapSettings)];
        // The round script reads its timers from the file named after the match level, so a map
        // under a new name, or one whose rules came from another level's file, ships that file even
        // when its rules are the stock ones.
        Result<keys::LevelDerivedKey> key = keys::map_settings(map_name);
        if (!key.has_value()) return diagnostics_of(key);
        const u64 new_hash = static_cast<u64>(key.value().hash);
        if (new_hash != combat->hash) {
            Result<std::vector<u8>> file = encode("rad15\\json\\balance\\" + key.value().name + ".json", body);
            if (!file.has_value()) return diagnostics_of(file);
            rows.push_back({json_type, new_hash, std::move(file.value()), dist::RowRole::Add, combat->hash, 0, true});
        } else if (!level_is_stock || body != combat->resource.body) {
            Result<std::vector<u8>> file = encode(combat->resource.source_path, body);
            if (!file.has_value()) return diagnostics_of(file);
            rows.push_back({json_type, combat->hash, std::move(file.value()), level_is_stock ? dist::RowRole::Override : dist::RowRole::Add});
        }
    }
    if (const StockRulesFile* arena = stock.value().file(rules::File::ArenaRules)) {
        const std::string& body = *bodies[static_cast<int>(rules::File::ArenaRules)];
        const u64          shared = hash_of(rules::kArenaRulesName);
        // A reopened map's own file ships again even unedited, as a combat map's own settings do.
        const bool own = arena->hash != shared;
        if (own || body != arena->resource.body) {
            if (level_is_stock && map_name == level && level == kGlobalMpLevel) {
                // global_mp is loaded for the whole process, so its replacement's rules are too.
                Result<std::vector<u8>> file = encode(arena->resource.source_path, body);
                if (!file.has_value()) return diagnostics_of(file);
                rows.push_back({json_type, shared, std::move(file.value()), dist::RowRole::Override});
            } else {
                Result<keys::LevelDerivedKey> key = arena_rules_key(map_name);
                if (!key.has_value()) return diagnostics_of(key);
                const u64 alias = static_cast<u64>(key.value().hash);
                Result<std::vector<u8>> file = encode(with_stem(arena->resource.source_path, key.value().name), body);
                if (!file.has_value()) return diagnostics_of(file);
                rows.push_back({json_type, alias, std::move(file.value()), dist::RowRole::Add,
                                own && arena->hash != alias ? arena->hash : 0, shared});
            }
        }
    }
    return rows;
}

namespace {

bool g_skip_relist = false;
bool g_keep_star_filter = false;
bool g_source_not_saved = false;

Status refused(std::string code, std::string message, std::string subject = {}) {
    return Status(std::vector{refusal(std::move(code), std::move(message), std::move(subject))});
}

// The balance-settings entry that names `listed`, authored as an edit to `replacement`.
Result<persist::AuthoredCommand> author_relist(const model::Document& doc, u64 listed, u64 replacement, std::string label) {
    const BalanceNames& balance = balance_names();
    std::vector<persist::AuthoredCommand> found;
    for (const model::Actor& actor : doc.actors) {
        for (const model::ComponentInstance& c : actor.components) {
            if (c.system != balance.system) continue;
            for (const model::FieldValue* name : model::NestedAccess::read(c, balance.names)) {
                if (listed_name(*name) != listed) continue;
                for (const auto& field : c.fields) {
                    if (&field.second != name) continue;
                    model::FieldValue next = field.second;
                    next.v = Symbol64{replacement};
                    Result<persist::AuthoredCommand> made =
                        persist::author_set_field(actor.id, actor.nodeid, c.system, c.instance_name, field.first, next, field.second, label);
                    if (!made.has_value()) return diagnostics_of(made);
                    found.push_back(std::move(made.value()));
                }
            }
        }
    }
    if (found.size() != 1) {
        return std::vector{refusal_about("RULES.EXPORT.LIST_FORMAT",
                                         "The level's balance list does not name its settings file exactly once, so another "
                                         "settings file cannot take its place.",
                                         listed, foundation::IdKind::Rule)};
    }
    return std::move(found.front());
}

const StockRulesFile* listed_settings(const Result<StockRules>& stock) {
    return stock.has_value() ? stock.value().file(rules::File::MapSettings) : nullptr;
}

struct FittingEdits {
    rules::Edits             kept;
    std::vector<std::string> lost;   // paths the new settings file doesn't hold
};

FittingEdits edits_for(const rules::Edits& edits, std::span<const rules::Scalar> scalars) {
    std::set<std::string, std::less<>> held;
    for (const rules::Scalar& s : scalars) {
        if (s.kind == rules::ScalarKind::Number || s.kind == rules::ScalarKind::Bool) held.insert(s.path);
    }
    FittingEdits out;
    for (const auto& [key, literal] : edits) {
        if (key.first == rules::File::MapSettings && !held.contains(key.second)) {
            out.lost.push_back(key.second);
        } else {
            out.kept.emplace(key, literal);
        }
    }
    return out;
}

bool has_section(std::string_view body, std::string_view section) {
    const Result<std::vector<rules::Scalar>> scalars = rules::scan_json(body);
    return scalars.has_value() && std::ranges::any_of(scalars.value(), [&](const rules::Scalar& s) {
        return s.path.size() > section.size() && s.path.starts_with(section) && s.path[section.size()] == '|';
    });
}

}  // namespace

const std::vector<RulesSource>& rules_sources(const std::filesystem::path& corpus) {
    static std::mutex                                          lock;
    static std::map<std::string, std::vector<RulesSource>>     by_corpus;
    constexpr std::string_view                                 kSuffix = "_map_settings";
    const std::lock_guard<std::mutex>                          held(lock);
    const auto [at, fresh] = by_corpus.try_emplace(echo::path_utf8(corpus));
    if (!fresh) return at->second;
    std::vector<RulesSource>& out = at->second;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(corpus / codecs::kJsonResourceType, ec), end; !ec && it != end; it.increment(ec)) {
        Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(it->path());
        if (!bytes.has_value()) continue;
        Result<codecs::JsonResource> decoded = codecs::decode_json_resource(bytes.value());
        if (!decoded.has_value()) continue;
        const std::string stem = echo::path_utf8(echo::path_from_utf8(decoded.value().source_path).stem());
        const std::string file = echo::path_utf8(it->path().stem());
        if (!stem.ends_with(kSuffix) || stem.size() == kSuffix.size()) continue;
        // A listed source is found by its hash (listed_rules_source), so only a file stored under it can be picked.
        if (!foundation::HexKey(hash_of(stem), foundation::k0xHex16Up).spells(file)) continue;
        out.push_back({stem.substr(0, stem.size() - kSuffix.size()), stem, hash_of(stem)});
    }
    std::ranges::sort(out, {}, &RulesSource::level);
    const auto repeats = std::ranges::unique(out, {}, &RulesSource::hash);
    out.erase(repeats.begin(), repeats.end());
    return out;
}

Status set_rules_source(EditorController& c, std::string_view source_level, bool drop_lost) {
    if (!c.session().is_open()) return refused("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    const std::string_view family = c.play_preset().key;
    if (family != "combat") {
        return refused("MODE.RULES_SOURCE.FAMILY",
                       "Only a combat map picks the level its rules come from; this " + std::string(family) +
                           " map reads the game's own rules file. Its values are edited in place.",
                       std::string(family));
    }
    const std::filesystem::path&    corpus = c.session().corpus();
    const std::vector<RulesSource>& sources = rules_sources(corpus);
    const auto source = std::ranges::find(sources, source_level, &RulesSource::level);
    if (source == sources.end()) {
        return refused("MODE.RULES_SOURCE.UNKNOWN",
                       "'" + std::string(source_level) + "' has no map settings file in the level files, so its rules cannot be "
                           "used. The gamemode read lists the sources (rules_file.sources).",
                       std::string(source_level));
    }
    const model::Document& doc = c.document();
    if (std::vector<Diagnostic> shared = shared_balance_owners(doc, c.session().names()); !shared.empty()) return Status(std::move(shared));
    const Result<StockRules> stock = stock_rules(read_balance_list(doc), corpus, c.session().settings().level_name);
    if (!stock.has_value()) return Status(diagnostics_of(stock));
    const StockRulesFile* current = listed_settings(stock);
    if (current == nullptr) {
        return refused("MODE.RULES_SOURCE.UNKNOWN",
                       "This level lists no map settings file, so there is no rules source to change; the combat rules "
                       "scripts use their defaults.");
    }
    if (current->hash == source->hash) return {};

    if (!doc.level.kits.empty()) {
        for (Result<kits::Kit>& kit : kits::read_kits(EditorController::kits_directory())) {
            if (!kit.has_value() || !kit.value().rules_source) continue;
            const bool placed = std::ranges::any_of(doc.level.kits, [&](const model::KitInstance& k) { return k.key == kit.value().key; });
            Result<keys::LevelDerivedKey> file = keys::map_settings(*kit.value().rules_source);
            if (placed && file.has_value() && static_cast<u64>(file.value().hash) == current->hash) {
                return refused("MODE.RULES_SOURCE.KIT",
                               "The rules come with the " + kit.value().key + " kit, whose balance owner lists '" + current->name +
                                   "'. Remove the piece to pick another source.",
                               kit.value().key);
            }
        }
    }

    Result<std::optional<StockRulesFile>> next = read_stock(corpus, rules::File::MapSettings, source->name);
    if (!next.has_value()) return Status(diagnostics_of(next));
    Result<std::vector<rules::Scalar>> scalars = rules::scan_json(next.value()->resource.body);
    if (!scalars.has_value()) return Status(diagnostics_of(scalars));
    auto [kept, lost] = edits_for(c.session().rule_edits(), scalars.value());
    if (!lost.empty() && !drop_lost) {
        std::string names;
        for (const std::string& path : lost) names += (names.empty() ? "" : ", ") + path;
        return refused("MODE.RULES_SOURCE.EDIT_LOST",
                       std::to_string(lost.size()) + " rule edit" + (lost.size() == 1 ? " has" : "s have") + " no place in '" +
                           source->name + "': " + names + ". Pick it again with the lost edits dropped (drop_lost), or keep this source.",
                       source->level);
    }
    std::string label = "Rules from " + source->level;
    if (g_skip_relist) return c.set_mode(c.session().mode_spec(), std::move(kept), label);
    Result<persist::AuthoredCommand> relist = author_relist(doc, current->hash, source->hash, label);
    if (!relist.has_value()) return Status(diagnostics_of(relist));
    return c.submit_with_mode(std::move(relist.value()), c.session().mode_spec(), std::move(label), std::move(kept));
}

namespace {
// The objective's kit in this map, among all of them; null: the map has none.
const kits::Kit* objective_kit(const model::Document& doc, std::span<const kits::Kit> all) {
    const std::string_view objective = combat_submode(doc);
    const auto kit = std::ranges::find_if(all, [&](const kits::Kit& k) {
        return !objective.empty() && submode_of_kit(k.key) == objective && std::ranges::find(doc.level.kits, k.key, &model::KitInstance::key) != doc.level.kits.end();
    });
    return kit == all.end() ? nullptr : &*kit;
}

bool holds(const kits::Kit& kit, u64 nodeid) { return std::ranges::find(kit.members, nodeid, &kits::Member::nodeid) != kit.members.end(); }

// The match's own scripts name the objects they wait for, and the kit they came with names a capture point's. In the game's
// level of this objective the same scripts name the objective's, so those that still name the match kit's own take these.
Status listen_to_objective(EditorController& c, const std::string& label, CommandId join) {
    std::vector<kits::Kit> all;
    for (Result<kits::Kit>& kit : kits::read_kits(EditorController::kits_directory()))
        if (kit.has_value()) all.push_back(std::move(kit.value()));
    const model::Document& doc = c.document();
    const kits::Kit*       own = objective_kit(doc, all);
    const model::Document* donor = own != nullptr ? c.donor_level(own->source) : nullptr;
    if (donor == nullptr) return {};
    const auto stand_in = [&](u64 nodeid) {
        return std::ranges::any_of(all, [&](const kits::Kit& k) { return std::ranges::find(own->requires_kits, k.key) != own->requires_kits.end() && holds(k, nodeid); });
    };

    struct Change {
        script::HostedScript  at;
        script::ParamKey      key;
        script::ActorRefValue to;
    };
    std::vector<Change> changes;
    for (const model::Actor& host : donor->actors) {
        if (script::script_count_on(host) == 0) continue;
        for (const script::ScriptInstanceView& theirs : script::script_instances(*donor, host.id)) {
            const std::optional<script::HostedScript> ours = script::first_script_of(doc, theirs.asset);
            if (!ours) continue;
            const std::vector<script::ScriptInstanceView> here = script::script_instances(doc, ours->host);
            const auto instance = std::ranges::find(here, ours->instance, &script::ScriptInstanceView::instance);
            if (instance == here.end()) continue;
            for (const script::ScriptParam& p : theirs.params) {
                const auto* wanted = std::get_if<script::ActorRefValue>(&p.value);
                if (wanted == nullptr || p.source != script::ScriptParam::Source::Row || !holds(*own, wanted->actor_name)) continue;
                if (model::find_actor_by_nodeid(doc, static_cast<ActorNameHash>(wanted->actor_name)) == nullptr) continue;
                const auto held = std::ranges::find(instance->params, script::key_of(p), [](const script::ScriptParam& q) { return script::key_of(q); });
                const auto* now = held == instance->params.end() ? nullptr : std::get_if<script::ActorRefValue>(&held->value);
                if (now != nullptr && now->actor_name != wanted->actor_name && stand_in(now->actor_name)) changes.push_back({*ours, script::key_of(*held), *wanted});
            }
        }
    }
    for (const Change& change : changes) {
        Result<persist::AuthoredCommand> set = script::author_set_param(c.document(), change.at.host, change.at.instance, change.key, change.to);
        if (!set.has_value()) return Status(diagnostics_of(set));
        if (const Status done = c.submit_with_mode(std::move(set.value()), c.session().mode_spec(), label, std::nullopt, join); !done.ok()) return done;
    }
    if (changes.empty()) return {};
    std::string played(combat_submode(c.document()));
    std::ranges::replace(played, '_', ' ');
    Status done;
    done.add({Severity::Info, "MODE.OBJECTIVE.HEARD", "The match waited for the objects of another kind of match, so nothing that happened to this map's " + played +
              " counted for its clock. It waits for this map's own now. Export the map again.", own->source, {}});
    return done;
}

Status take_objective_values(EditorController& c, const std::string& label, CommandId join) {
    const model::Document& doc = c.document();
    const std::string_view objective = combat_submode(doc);
    if (objective.empty()) return {};
    model::mode::ModeSpec mode = c.session().mode_spec();
    rules::Edits          own = c.session().rule_edits();
    if (take_back_editor_limit(mode, own, c.session().settings().level_name)) {
        if (const Status back = c.set_mode(std::move(mode), std::move(own), label); !back.ok()) return back;
    }
    const std::filesystem::path& corpus = c.session().corpus();
    const Result<StockRules>     stock = stock_rules(read_balance_list(doc), corpus, c.session().settings().level_name);
    const StockRulesFile*        current = listed_settings(stock);
    if (current == nullptr || has_section(current->resource.body, objective)) return {};

    std::string donor;
    for (const Result<kits::Kit>& kit : kits::read_kits(EditorController::kits_directory())) {
        if (!kit.has_value() || submode_of_kit(kit.value().key) != objective) continue;
        if (std::ranges::find(doc.level.kits, kit.value().key, &model::KitInstance::key) != doc.level.kits.end()) donor = kit.value().source;
    }
    const std::vector<RulesSource>& sources = rules_sources(corpus);
    const auto                      source = std::ranges::find(sources, donor, &RulesSource::level);
    if (source == sources.end()) return {};
    const Result<std::optional<StockRulesFile>> next = read_stock(corpus, rules::File::MapSettings, source->name);
    if (!next.has_value()) return Status(diagnostics_of(next));
    if (!next.value() || !has_section(next.value()->resource.body, objective)) return {};
    const Result<std::vector<rules::Scalar>> scalars = rules::scan_json(next.value()->resource.body);
    if (!scalars.has_value()) return Status(diagnostics_of(scalars));

    auto [kept, lost] = edits_for(c.session().rule_edits(), scalars.value());
    Result<persist::AuthoredCommand> relist = author_relist(doc, current->hash, source->hash, label);
    if (!relist.has_value()) return Status(diagnostics_of(relist));
    Status done = c.submit_with_mode(std::move(relist.value()), c.session().mode_spec(), label, std::move(kept), join);
    if (!done.ok()) return done;
    std::string played(objective);
    std::ranges::replace(played, '_', ' ');
    std::string text = "This map plays " + played + ", but its match values were made for another kind of match, so its clock was wrong. "
                       "It now has the values of the game's level that the " + played + " piece comes from.";
    if (!lost.empty()) {
        text += " Not kept, because " + played + " has no such value: ";
        for (const std::string& path : lost) text += (&path == &lost.front() ? "" : ", ") + path;
        text += ".";
    }
    done.add({Severity::Info, "MODE.RULES_SOURCE.OBJECTIVE", std::move(text), source->level, {}});
    return done;
}
}  // namespace

Status take_objective_rules(EditorController& c, const std::string& label, CommandId join) {
    Status done = take_objective_values(c, label, join);
    if (!done.ok()) return done;
    for (const Diagnostic& d : listen_to_objective(c, label, join).diagnostics()) done.add(d);
    return done;
}

Result<std::vector<RuleRow>> rule_rows(const StockRulesFile& stock, const rules::Edits& edits) {
    Result<std::string> body = effective_body(stock, edits);
    if (!body.has_value()) return diagnostics_of(body);
    Result<std::vector<rules::Value>> values = rules::known_values(stock.file, body.value());
    if (!values.has_value()) return diagnostics_of(values);
    Result<std::vector<rules::Value>> stock_values = rules::known_values(stock.file, stock.resource.body);
    if (!stock_values.has_value()) return diagnostics_of(stock_values);
    std::map<std::string_view, double, std::less<>> stock_number;
    for (const rules::Value& v : stock_values.value()) stock_number.emplace(v.path, v.number);
    std::vector<RuleRow> rows;
    for (const rules::Field& field : rules::fields()) {
        if (field.file != stock.file) continue;
        const bool wildcard = field.path.find('*') != std::string_view::npos;
        if (wildcard && g_keep_star_filter) continue;
        for (const rules::Value& v : values.value()) {
            if (v.field != &field) continue;
            RuleRow row{&field, v.path, std::string(field.label), v.number, std::nullopt, edits.contains({stock.file, v.path})};
            if (wildcard) row.label = rules::spawn_timer_label(std::string_view(v.path).substr(v.path.find('|') + 1));
            if (const auto s = stock_number.find(v.path); s != stock_number.end()) row.stock = s->second;
            rows.push_back(std::move(row));
        }
    }
    return rows;
}

std::string flow_sentence(rules::File file, std::span<const RuleRow> rows, bool clock_decides) {
    const auto value = [&](std::string_view path) -> std::optional<double> {
        for (const RuleRow& r : rows) {
            if (r.path == path) return r.number;
        }
        return std::nullopt;
    };
    const auto number = [](double n) {
        char text[32];
        std::snprintf(text, sizeof text, "%g", n);
        return std::string(text);
    };
    std::vector<std::string> clauses;
    if (file == rules::File::MapSettings) {
        if (const std::optional<double> length = value("round_timers|start")) {
            const rules::Field* start = rules::field_for(file, "round_timers|start");
            const bool  off = start != nullptr && start->untimed != 0 && *length == start->untimed;
            std::string clause = !off            ? "rounds of " + number(*length) + " s"
                                 : clock_decides ? "rounds of " + number(std::round(*length / 60)) + " minutes, because only the clock ends them"
                                                 : "rounds with no time limit";
            if (const std::optional<double> wait = value("round_timers|pre_launch"); wait && *wait > 0) clause += " after a " + number(*wait) + " s wait";
            if (const std::optional<double> overtime = value("round_timers|overtime"); overtime && *overtime > 0) {
                clause += ", then up to " + number(*overtime) + " s of overtime";
            }
            clauses.push_back(std::move(clause));
        }
        if (const std::optional<double> points = value("capture_point|points_to_win")) clauses.push_back("first to " + number(*points) + " points wins");
        std::optional<double> low, high;
        for (const RuleRow& r : rows) {
            if (r.field->path.find('*') == std::string_view::npos) continue;
            low = low ? std::min(*low, r.number) : r.number;
            high = high ? std::max(*high, r.number) : r.number;
        }
        if (low) clauses.push_back("respawn takes " + (*low == *high ? number(*low) : number(*low) + " to " + number(*high)) + " s");
    } else {
        const std::optional<double> count = value("round_rules|round_count");
        if (const std::optional<double> length = value("round_rules|round_time"); count && length) {
            const rules::Field* time = rules::field_for(file, "round_rules|round_time");
            const bool          off = time != nullptr && *length == time->untimed;
            clauses.push_back(number(*count) + (*count == 1 ? " round" : " rounds") + (off ? " with no time limit" : " of " + number(*length) + " s"));
            if (const std::optional<double> half_wins = value("round_rules|rounds_played"); half_wins && *count > 1) {
                clauses.push_back(*half_wins != 0 ? "over once a team has won " + number(std::ceil(*count / 2)) : "every round is played");
            }
        }
        if (const std::optional<double> sudden = value("round_rules|enable_sudden_death"); sudden && *sudden != 0) {
            const std::optional<double> extra = value("round_rules|sudden_death_round_time");
            clauses.push_back("a tie goes to sudden death" + (extra ? " (" + number(*extra) + " s)" : std::string()));
        }
        if (const std::optional<double> mercy = value("mercy_win_point_spread"); mercy && *mercy > 0 && *mercy != rules::field_for(file, "mercy_win_point_spread")->untimed) {
            clauses.push_back("a " + number(*mercy) + "-point lead ends it");
        }
    }
    std::string out;
    for (const std::string& clause : clauses) out += (out.empty() ? "" : "; ") + clause;
    if (out.empty()) return out;
    out.front() = static_cast<char>(std::toupper(static_cast<unsigned char>(out.front())));
    return out + '.';
}

namespace detail {
void plant_skip_relist_for_test(bool on) { g_skip_relist = on; }
void plant_refuse_registrable_for_test(bool on) { g_refuse_registrable = on; }
void plant_refuse_unlisted_for_test(bool on) { g_refuse_unlisted = on; }
void plant_shared_owner_hex_for_test(bool on) { g_shared_owner_hex = on; }
void plant_keep_star_filter_for_test(bool on) { g_keep_star_filter = on; }
void plant_source_not_saved_for_test(bool on) { g_source_not_saved = on; }

// The plant's effect on a just-opened project: the level's own settings file listed again, as if the pick were never saved.
void forget_rules_source_for_test(EditorController& c) {
    if (!g_source_not_saved) return;
    const model::Document& doc = c.document();
    const Result<StockRules> stock = stock_rules(read_balance_list(doc), c.session().corpus(), c.session().settings().level_name);
    const StockRulesFile*    current = listed_settings(stock);
    Result<keys::LevelDerivedKey> own = keys::map_settings(c.session().settings().level_name);
    if (current == nullptr || !own.has_value() || static_cast<u64>(own.value().hash) == current->hash) return;
    Result<persist::AuthoredCommand> relist = author_relist(doc, current->hash, static_cast<u64>(own.value().hash), "Plant");
    if (relist.has_value()) (void)c.submit_command(std::move(relist.value()), "Plant");
}
}  // namespace detail

}  // namespace echo::ui
