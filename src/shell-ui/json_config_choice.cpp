#include <ui/json_config_choice.hpp>
#include <echo/foundation/planted_text.hpp>

#include <ui/controller.hpp>
#include <ui/file_edits.hpp>
#include <ui/names.hpp>

#include <echo/codecs/emitters.hpp>
#include <echo/codecs/json_resource.hpp>
#include <echo/codecs/level_table_patches.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/document-model/document.hpp>
#include <echo/document-model/duplicate_resource.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/persistence/blob_ref.hpp>
#include <echo/persistence/derived_marks.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <echo/persistence/project.hpp>
#include <echo/spec-registry/registry.hpp>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <map>
#include <optional>
#include <unordered_set>

namespace echo::ui {

namespace {

std::string g_mutant;

constexpr std::string_view kLoadedLevels[] = {"r14_glb_global_root", "r14_glb_global_mp"};

const codecs::CrEmitter* json_config_emitter() {
    return codecs::cr_emitter_for_type(static_cast<ResourceTypeHash>(static_cast<u64>(rad_hash(codecs::kJsonConfigType))));
}

std::optional<FieldId> asset_field(const codecs::CrEmitter* emitter) {
    return emitter != nullptr ? codecs::record_field_id(emitter->system, "asset") : std::nullopt;
}

u64 symbol_of(const model::FieldValue& value) {
    if (const auto* s = std::get_if<Symbol64>(&value.v)) return static_cast<u64>(*s);
    if (const auto* v = std::get_if<u64>(&value.v)) return *v;
    return 0;
}

bool names_a_file(u64 resource) { return resource != 0 && resource != ~u64{0}; }

Status refuse(std::string code, std::string message, std::string subject = {}) {
    return Status(std::vector<Diagnostic>{{Severity::Blocking, std::move(code), std::move(message), std::move(subject), {}}});
}

Status notice(std::string code, std::string message, std::string subject) {
    return Status(std::vector<Diagnostic>{{Severity::Info, std::move(code), std::move(message), std::move(subject), {}}});
}

Status status_of(std::span<const Diagnostic> diagnostics) { return Status(std::vector<Diagnostic>(diagnostics.begin(), diagnostics.end())); }

u64 json_resource_type() { return static_cast<u64>(rad_hash(codecs::kJsonResourceType)); }

std::string copy_label(std::string_view source) { return std::string(source) + " (my copy)"; }

struct StockLevelFiles {
    std::string      level;
    std::vector<u64> files;
};

// Every stock level's CJsonConfigCR registrations, read once per corpus. A file that does not decode is skipped:
// its level then offers nothing, which hides no choice the game would accept.
const std::vector<StockLevelFiles>& stock_files(const std::filesystem::path& corpus) {
    static std::optional<std::filesystem::path> cached_corpus;
    static std::vector<StockLevelFiles>         cached;
    if (cached_corpus == corpus) return cached;
    cached_corpus = corpus;
    cached.clear();
    std::error_code ec;
    for (std::filesystem::directory_iterator it(corpus / codecs::kJsonConfigType, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->path().extension() != ".bin") continue;
        Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(it->path());
        if (!bytes.has_value()) continue;
        Result<std::vector<u64>> assets = codecs::json_config_assets(bytes.value());
        if (!assets.has_value()) continue;
        StockLevelFiles level{echo::path_utf8(it->path().stem()), {}};
        for (const u64 asset : assets.value()) {
            if (names_a_file(asset)) level.files.push_back(asset);
        }
        if (!level.files.empty()) cached.push_back(std::move(level));
    }
    std::ranges::sort(cached, {}, &StockLevelFiles::level);
    return cached;
}

}  // namespace

std::vector<JsonConfigOption> json_config_options(const EditorController& controller, std::span<const ActorId> actors) {
    const EditorSession&     session = controller.session();
    const model::Document&   doc = controller.document();
    const codecs::CrEmitter* emitter = json_config_emitter();
    const std::optional<FieldId> asset = asset_field(emitter);
    if (!asset) return {};

    std::vector<u64> current;
    for (const ActorId id : actors) {
        const model::Actor* actor = model::find_actor(doc, id);
        if (actor == nullptr) continue;
        for (const model::ComponentInstance& comp : actor->components) {
            if (comp.system != emitter->system) continue;
            for (const auto& [field, value] : comp.fields) {
                if (field == *asset && names_a_file(symbol_of(value)) && std::ranges::find(current, symbol_of(value)) == current.end())
                    current.push_back(symbol_of(value));
            }
        }
    }

    const std::string parent = session.settings().parent_level_name.value_or("");
    const std::vector<StockLevelFiles>& stock = stock_files(session.corpus());
    std::unordered_set<u64> stock_registered;
    for (const StockLevelFiles& level : stock) stock_registered.insert(level.files.begin(), level.files.end());

    std::vector<JsonConfigOption> options;
    std::unordered_set<u64>       listed;
    std::map<std::string, int>    unnamed_per_source;
    const auto add = [&](u64 resource, std::string from, std::string unavailable) {
        if (!listed.insert(resource).second) return;
        JsonConfigOption option;
        option.resource = resource;
        option.from = std::move(from);
        option.project_copy = !stock_registered.contains(resource);
        option.unavailable = std::move(unavailable);
        const std::string_view name = session.names().lookup(resource);
        const model::DerivedMark* copied_from = json_copy_mark(doc, resource);
        if (g_mutant == "id-labels") {
            option.label = foundation::planted_text("id-labels", {.value = resource});
        } else if (!name.empty()) {
            option.label = std::string(name);
        } else if (copied_from != nullptr) {
            const std::string_view source = session.names().lookup(copied_from->stock_name);
            option.label = copy_label(source.empty() ? std::string_view("Unnamed settings file") : source);
        } else {
            const int n = ++unnamed_per_source[option.from];
            option.label = "Unnamed settings file" + (n > 1 ? " " + std::to_string(n) : std::string()) + " (" + option.from + ")";
        }
        options.push_back(std::move(option));
    };

    const auto is_loaded = [&](std::string_view level) {
        return std::ranges::find(kLoadedLevels, level) != std::end(kLoadedLevels) || (!parent.empty() && level == parent);
    };
    const auto source_of = [&](u64 resource) -> std::string {
        for (const StockLevelFiles& level : stock) {
            if (is_loaded(level.level) && std::ranges::find(level.files, resource) != level.files.end()) return "From " + level.level;
        }
        return "This map";
    };

    for (const u64 resource : current) add(resource, source_of(resource), {});
    for (JsonConfigOption& option : options) option.current = true;

    for (const u64 resource : codecs::json_config_assets(doc)) {
        if (names_a_file(resource)) add(resource, source_of(resource), {});
    }
    for (const model::DerivedMark& mark : doc.derived_marks) {
        if (json_copy_mark(doc, static_cast<u64>(mark.name)) != nullptr) add(static_cast<u64>(mark.name), "This map", {});
    }
    const auto add_level = [&](const StockLevelFiles& level, bool loaded) {
        for (const u64 resource : level.files) {
            add(resource, "From " + level.level,
                loaded ? std::string() : "Not loaded with this map: only " + level.level + " registers it.");
        }
    };
    for (const std::string_view wanted : kLoadedLevels) {
        for (const StockLevelFiles& level : stock) {
            if (level.level == wanted) add_level(level, true);
        }
    }
    for (const StockLevelFiles& level : stock) {
        if (!parent.empty() && level.level == parent) add_level(level, true);
    }
    for (const StockLevelFiles& level : stock) {
        if (!is_loaded(level.level)) add_level(level, false);
    }
    return options;
}

Status set_json_config(EditorController& controller, std::span<const ActorId> actors, u64 resource) {
    const codecs::CrEmitter*     emitter = json_config_emitter();
    const std::optional<FieldId> asset = asset_field(emitter);
    if (!asset) return refuse("JSON.SET.NO_LAYOUT", "This build cannot edit JSON settings: it has no layout for CJsonConfigCRWin10.");
    if (!names_a_file(resource)) return refuse("JSON.SET.NO_FILE", "Pick a settings file first.");
    for (const JsonConfigOption& option : json_config_options(controller, actors)) {
        if (option.resource == resource && !option.unavailable.empty())
            return refuse("JSON.SET.NOT_LOADED", option.label + " cannot be used here. " + option.unavailable);
    }

    std::vector<FieldWrite> writes;
    for (const ActorId id : actors) {
        const model::Actor* actor = model::find_actor(controller.document(), id);
        if (actor == nullptr) continue;
        for (std::size_t i = 0; i < actor->components.size(); ++i) {
            if (actor->components[i].system != emitter->system) continue;
            writes.push_back({id, static_cast<int>(i), *asset, model::FieldValue{registry::ValueKind::Sym, Symbol64{resource}}});
        }
    }
    if (writes.empty()) return refuse("JSON.SET.NO_ROW", "None of the selected objects loads a settings file.");
    return controller.commit_component_fields(writes, "Change settings file");
}

const model::DerivedMark* json_copy_mark(const model::Document& doc, u64 resource) {
    const model::DerivedMark* mark = model::find_derived_mark(doc, model::ResourceKind::Opaque, ResourceNameHash{resource});
    return mark != nullptr && mark->stock_type == json_resource_type() ? mark : nullptr;
}

std::string json_copy_unavailable(const std::vector<JsonConfigOption>& options) {
    const auto current = std::ranges::count_if(options, &JsonConfigOption::current);
    if (current == 0) return "None of the selected objects loads a settings file.";
    if (current > 1) return "The selected objects load different settings files; select the objects of one file.";
    const JsonConfigOption& loaded = *std::ranges::find_if(options, &JsonConfigOption::current);
    if (loaded.project_copy) return loaded.label + " is already this map's own file: edit it with Edit file.";
    return {};
}

Status make_json_config_copy(EditorController& controller, std::span<const ActorId> actors) {
    if (g_mutant == "copy-not-built") {
        return refuse("JSON.COPY.NOT_BUILT", "Not available yet: the editor cannot copy settings files. Pick one of the files listed instead.");
    }
    const codecs::CrEmitter*     emitter = json_config_emitter();
    const std::optional<FieldId> asset = asset_field(emitter);
    if (!asset) return refuse("JSON.SET.NO_LAYOUT", "This build cannot edit JSON settings: it has no layout for CJsonConfigCRWin10.");

    const std::vector<JsonConfigOption>  options = json_config_options(controller, actors);
    std::vector<const JsonConfigOption*> loaded;
    for (const JsonConfigOption& option : options) {
        if (option.current) loaded.push_back(&option);
    }
    if (loaded.empty()) return refuse("JSON.COPY.NO_ROW", "None of the selected objects loads a settings file, so there is nothing to copy.");
    if (loaded.size() > 1) {
        std::string names;
        for (const JsonConfigOption* option : loaded) names += (names.empty() ? "" : ", ") + option->label;
        return refuse("JSON.COPY.SEVERAL",
                      "The selected objects load different settings files (" + names + "). Select the objects of one file, then Make my copy.");
    }
    const JsonConfigOption& source = *loaded.front();
    EditorSession&          session = controller.session();
    const model::Document&  doc = controller.document();
    if (source.project_copy) {
        return notice("JSON.COPY.ALREADY_OWN", source.label + " is already this map's own file, so nothing was copied: edit it with Edit file.",
                      source.label);
    }

    const Result<keys::MapScopedKey> alias = keys::override_alias(session.export_map_name(), source.resource);
    if (!alias.has_value()) return status_of(alias.diagnostics());
    const u64         copy = static_cast<u64>(alias.value().hash);
    const std::string made = copy_label(source.label);
    if (json_copy_mark(doc, copy) != nullptr && session.file_edits().contains(copy)) {
        Status reused = set_json_config(controller, actors, copy);
        if (reused.ok()) reused.add({Severity::Info, "JSON.COPY.REUSED", made + " was made before: the selected objects load it again.", made, {}});
        return reused;
    }
    if (read_stock_json(session.corpus(), copy, {}).has_value()) {
        return refuse("JSON.COPY.NAME_TAKEN", "The game already ships a file under the name " + made + " would take; rename the map, then Make my copy.",
                      source.label);
    }

    const std::string_view       stock_name = session.names().lookup(source.resource);
    Result<codecs::JsonResource> stock = read_stock_json(session.corpus(), source.resource, stock_name);
    if (!stock.has_value()) {
        const std::string why = stock.diagnostics().empty() ? std::string("it is not in the game files") : stock.diagnostics().front().message;
        return refuse("JSON.COPY.NO_STOCK", source.label + " could not be read from the game files, so it was not copied: " + why, source.label);
    }
    const Result<std::vector<u8>> stock_bytes = codecs::encode_json_resource(stock.value());
    if (!stock_bytes.has_value()) return status_of(stock_bytes.diagnostics());
    const Result<model::Sha256> stock_sha = persist::sha256(stock_bytes.value());
    if (!stock_sha.has_value()) return status_of(stock_sha.diagnostics());

    // The copy starts from what the user sees now: their saved edit of the game's file, else the game's text.
    FileEdit text{stock.value().source_path, stock.value().body};
    if (const auto edited = session.file_edits().find(source.resource); edited != session.file_edits().end()) text = edited->second;
    std::optional<FileEdit> before;
    if (const auto held = session.file_edits().find(copy); held != session.file_edits().end()) before = held->second;

    const std::string                     label = "Make my copy of " + source.label;
    std::vector<persist::AuthoredCommand> parts;
    parts.push_back(file_edit_command(session, copy, std::move(before), std::move(text), label));
    for (const ActorId id : actors) {
        const model::Actor* actor = model::find_actor(doc, id);
        if (actor == nullptr) continue;
        for (const model::ComponentInstance& comp : actor->components) {
            if (comp.system != emitter->system) continue;
            for (const auto& [field, value] : comp.fields) {
                if (field != *asset || symbol_of(value) != source.resource) continue;
                Result<persist::AuthoredCommand> write =
                    persist::author_set_field(actor->id, actor->nodeid, comp.system, comp.instance_name, *asset,
                                              model::FieldValue{registry::ValueKind::Sym, Symbol64{copy}}, value, label);
                if (!write.has_value()) return status_of(write.diagnostics());
                parts.push_back(std::move(write.value()));
            }
        }
    }
    if (g_mutant != "copy-bytes") {
        model::DerivedMark mark;
        mark.kind = model::ResourceKind::Opaque;
        mark.name = ResourceNameHash{copy};
        mark.stock_type = json_resource_type();
        mark.stock_name = source.resource;
        mark.stock_sha256 = stock_sha.value();
        parts.push_back(persist::author_derived_marks(doc, std::span<const model::DerivedMark>(&mark, 1), label));
    }
    if (!session.apply(persist::author_compound(std::move(parts), label))) {
        return refuse("JSON.COPY.NOT_APPLIED", "The copy of " + source.label + " was not made; see the messages.", source.label);
    }
    return notice("JSON.COPY.MADE",
                  "Made " + made + ": the selected objects load it now. Edit it with Edit file; export ships it as a copy of the game's file, "
                  "never the game's bytes.",
                  made);
}

void set_json_mutant(std::string_view mutant) { g_mutant = std::string(mutant); }

}  // namespace echo::ui
