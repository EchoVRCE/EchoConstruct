#include <ui/enum_names.hpp>
#include <ui/inspect.hpp>
#include <ui/inspect_setup.hpp>
#include <ui/mover_path.hpp>

#include <echo/foundation/primitives.hpp>
#include <echo/document-model/nested_access.hpp>
#include <echo/spec-registry/registry.hpp>

#include <algorithm>
#include <bit>
#include <cctype>
#include <deque>
#include <fstream>
#include <ostream>
#include <memory>
#include <unordered_map>
#include <unordered_set>

namespace echo::ui::inspect {

namespace {

constexpr CardGroup kCardGroups[] = {
    {"Physics", false},     {"Collision", false},           {"Interaction", false}, {"Volume", false}, {"Weapon", false},
    {"Team", false},        {"Tags & data", false},         {"Visibility & detail", true},  {"Advanced", true},
};
enum GroupIndex : int { kNoGroup = -1, kPhysics, kCollision, kInteraction, kVolume, kWeapon, kTeam, kTags, kDetail, kAdvanced };

struct CardGroupRow {
    std::string_view type_name;   // registry name without the Win10 suffix
    int              group;
    std::string_view title = {};  // replaces the card's title; empty: the editor's own
};

// UX-A 3.3 and the INS rows: one card per concept, raw engine plumbing folded under Advanced.
constexpr CardGroupRow kCardGroupRows[] = {
    {"CPhysicsCR", kPhysics},
    {"CR15NetPhysicsCR", kPhysics},
    {"CR15BounceCR", kPhysics},
    {"CR15DampenerCR", kPhysics},
    {"CR15CollisionCR", kCollision},
    {"CMaterialTypeCR", kCollision, "Surface type"},
    {"CR15TouchInteractCR", kInteraction},
    {"CR15NetTouchInteractCR", kInteraction},
    {"CR15SyncGrabCR", kInteraction},
    {"CR15ImpulseToHandTouchTypeCR", kInteraction},
    {"CR15ButtonInteractCR", kInteraction},
    {"CEventCR", kVolume},
    {"CCheckpointCR", kVolume},
    {"CR15KillVolCR", kVolume},
    {"CR15NetCaptureVolumeCR", kVolume},
    {"CR15NetGunCR", kWeapon},
    {"CR15NetBulletCR", kWeapon},
    {"CR15NetMagazineCR", kWeapon},
    {"CTeamCR", kTeam},
    {"CR15TeamCR", kTeam, "Team (networked)"},
    {"CTagCR", kTags},
    {"CR15TagCR", kTags, "Tags (networked)"},
    {"CListCR", kTags},
    {"CR15NetVarCR", kTags},
    {"CJsonConfigCR", kTags},
    {"CFrustumCullCR", kDetail},
    {"COcclusionCullCR", kDetail},
    {"CActorLODCR", kDetail},
    {"CActorRegionLODCR", kDetail},
    {"CStaticLODRegionTargetCR", kDetail},
    {"CDynamicLODRegionTargetCR", kDetail},
    {"CLODRegionCR", kDetail},
    {"CModelLODCR", kDetail},
    {"CComponentLODCR", kDetail},
    {"CComponentLODZoneCR", kDetail},
    {"CR15NetGhostLODCR", kDetail},
    {"CR15NetIdCR", kAdvanced},
    {"CR15NetActorCR", kAdvanced},
    {"CR15NetBitFieldCR", kAdvanced},
    {"CR15NetPooledActorCR", kAdvanced},
    {"CR15NetHoloBitCR", kAdvanced},
    {"CR15NetDebugDrawCR", kAdvanced},
    {"CInputCR", kAdvanced},
    {"CBlackboardCR", kAdvanced},
    {"CPositionSelectionCR", kAdvanced},
    {"CSVOPathPlannerCR", kAdvanced},
    {"CRxAICR", kAdvanced},
    {"CResourceLoaderCR", kAdvanced},
    {"CStaticRaycastCR", kAdvanced},
    {"CActorJugglerCR", kAdvanced},
    {"CPluginCR", kAdvanced},
    {"CTextureStreamingCR", kAdvanced},
    {"CLevelAABBCR", kAdvanced},
    {"CBoundingSphereCR", kAdvanced},
    {"CTransformCR", kAdvanced},   // the header's Position/Rotation/Scale is the transform
    {"CR15TriggerCR", kNoGroup, "Trigger (scripted)"},
    {"CR15PlatformCR", kNoGroup, "Moving platform (networked)"},
    {"CR15UIPage2CR", kNoGroup, "Screen page (layouts)"},
};

constexpr std::string_view kRuntimeOnlyNames[] = {"actorid", "numpooled", "lookup_flags", "component_flags"};
constexpr u32              kEditorOnlySeats = 16;   // FieldIds below this are the editor's own seats (registry.hpp)

struct Resolved {
    ComponentEditor                     editor;   // spans re-pointed at the vectors below
    CsNameHash                          system{};
    std::vector<FieldSpec>              fields;
    std::vector<std::vector<FieldSpec>> columns;   // one per list
    std::vector<ListSpec>               lists;
    std::vector<FieldId>                fixed_covered;   // sorted
    std::vector<model::NestedFieldRef>  column_refs;
};

struct Registry {
    std::vector<ComponentEditor>    editors;
    std::vector<ActorSection>       sections;
    std::vector<HandleOverlay>      overlays;
    std::vector<TransformDependent> dependents;
    bool                            guard = true;
    bool                            dirty = true;

    std::vector<std::unique_ptr<Resolved>>       resolved;
    std::unordered_map<u64, const Resolved*>     by_system;
    std::vector<ActorSection>                    sorted_sections;
    std::vector<std::string>                     diagnostics;
    std::unordered_map<u64, Editability>         editability_table;
    std::unordered_map<u64, std::string>         planned_packet;   // Friendly in the table, editor not registered yet
    std::unordered_set<u64>                      read_only_auto;
    u32                                          table_generation = 0;
    std::unordered_map<u64, std::vector<FieldId>> covered_cache;
    std::unordered_map<u64, const CardGroupRow*>  card_rows;
};

// Function-local: registrations run during static initialisation, in no defined order across files.
Registry& registry_state() {
    static Registry state;
    return state;
}

bool contains(std::span<const std::string_view> names, std::string_view name) {
    return std::find(names.begin(), names.end(), name) != names.end();
}

bool runtime_only_name(std::string_view name) { return contains(kRuntimeOnlyNames, name); }

// A Bool over one named bit of component_flags writes only that bit (EditContext::stage_bit); the word stays hidden.
bool named_flag_bit(const FieldSpec& spec) {
    return spec.field == "component_flags" && spec.widget == Widget::Bool && std::has_single_bit(spec.flag_bit);
}

const registry::CrLayout* layout_named(std::string_view type_name) {
    constexpr std::string_view kSuffix = "Win10";
    for (const registry::CrLayout& layout : registry::cr_layouts()) {
        if (layout.record == nullptr) continue;
        const std::string_view name = layout.type_name;
        if (name == type_name) return &layout;
        if (name.size() == type_name.size() + kSuffix.size() && name.starts_with(type_name) && name.ends_with(kSuffix)) {
            return &layout;
        }
    }
    return nullptr;
}

const registry::FieldSpec* record_field(const registry::CrLayout& layout, std::string_view name) {
    for (const registry::FieldSpec& field : layout.record->fields) {
        if (field.name == name) return &field;
    }
    return nullptr;
}

bool nests_table(const registry::CrLayout& layout, std::string_view table) {
    for (const registry::ChildTableSpec& child : layout.record->children) {
        if (child.name == table) return true;
    }
    return false;
}

void resolve_editor(Registry& r, const ComponentEditor& editor) {
    const std::string type(editor.type_name);
    const registry::CrLayout* layout = layout_named(editor.type_name);
    if (layout == nullptr) {
        r.diagnostics.push_back("INSPECT.UNKNOWN_TYPE " + type + ": no component type has that name; the editor '"
                                + std::string(editor.title) + "' is not used.");
        return;
    }
    const CsNameHash system = registry::system_key_of(*layout);
    if (r.by_system.contains(static_cast<u64>(system))) {
        r.diagnostics.push_back("INSPECT.DUPLICATE " + type + ": a second editor ('" + std::string(editor.title)
                                + "') registered for the type; the first is kept.");
        return;
    }
    auto resolved = std::make_unique<Resolved>();
    resolved->editor = editor;
    resolved->system = system;
    const auto hidden = [&](FieldId id, std::string_view name) {
        return static_cast<u32>(id) < kEditorOnlySeats || runtime_only_name(name) || contains(editor.hidden, name);
    };

    for (FieldSpec spec : editor.fields) {
        const std::string where = type + "." + std::string(spec.field);
        const registry::FieldSpec* field = record_field(*layout, spec.field);
        if (field == nullptr || !model::FieldAccess::resolve(system, spec.field).ok()) {
            r.diagnostics.push_back("INSPECT.UNKNOWN_FIELD " + where + ": the type has no such field; the row is dropped.");
            continue;
        }
        std::vector<FieldId> ids{field->id};
        for (std::string_view channel : spec.channel_fields) {
            if (channel.empty()) continue;
            const registry::FieldSpec* split = record_field(*layout, channel);
            if (split == nullptr) {
                r.diagnostics.push_back("INSPECT.UNKNOWN_FIELD " + type + "." + std::string(channel)
                                        + ": a colour channel of " + where + " is not a field; the row is dropped.");
                ids.clear();
                break;
            }
            ids.push_back(split->id);
        }
        if (ids.empty()) continue;
        if (r.guard && !spec.read_only && !named_flag_bit(spec)
            && std::any_of(ids.begin(), ids.end(), [&](FieldId id) {
                   const registry::FieldSpec* f = nullptr;
                   for (const registry::FieldSpec& candidate : layout->record->fields) {
                       if (candidate.id == id) f = &candidate;
                   }
                   return f != nullptr && hidden(id, f->name);
               })) {
            r.diagnostics.push_back("INSPECT.HIDDEN_EDITABLE " + where
                                    + ": the field is never editable; the row is shown read-only.");
            spec.read_only = true;
        }
        resolved->fields.push_back(spec);
        resolved->fixed_covered.insert(resolved->fixed_covered.end(), ids.begin(), ids.end());
    }

    for (const ListSpec& list : editor.lists) {
        const std::string table(list.table);
        if (!nests_table(*layout, list.table)) {
            r.diagnostics.push_back("INSPECT.UNKNOWN_FIELD " + type + "." + table
                                    + ": the type nests no such table; the list is dropped.");
            continue;
        }
        std::vector<FieldSpec> columns;
        for (FieldSpec column : list.columns) {
            const std::string where = type + "." + table + "." + std::string(column.field);
            Result<model::NestedFieldRef> ref = model::NestedAccess::resolve(system, list.table, column.field);
            if (!ref.has_value()) {
                r.diagnostics.push_back("INSPECT.UNKNOWN_FIELD " + where + ": the table's rows have no such leaf; the column is dropped.");
                continue;
            }
            if (r.guard && !column.read_only && contains(editor.hidden, column.field)) {
                r.diagnostics.push_back("INSPECT.HIDDEN_EDITABLE " + where
                                        + ": the leaf is never editable; the column is shown read-only.");
                column.read_only = true;
            }
            columns.push_back(column);
            resolved->column_refs.push_back(ref.value());
        }
        resolved->columns.push_back(std::move(columns));
        resolved->lists.push_back(list);
    }

    resolved->editor.fields = resolved->fields;
    for (std::size_t i = 0; i < resolved->lists.size(); ++i) resolved->lists[i].columns = resolved->columns[i];
    resolved->editor.lists = resolved->lists;
    std::sort(resolved->fixed_covered.begin(), resolved->fixed_covered.end());
    resolved->fixed_covered.erase(std::unique(resolved->fixed_covered.begin(), resolved->fixed_covered.end()),
                                  resolved->fixed_covered.end());
    r.by_system.emplace(static_cast<u64>(system), resolved.get());
    r.resolved.push_back(std::move(resolved));
}

// Specs resolve on first use, not in the registration constructors: the registry's own tables are static
// data too, and a registration may run before them.
Registry& resolved_state() {
    Registry& r = registry_state();
    if (!r.dirty) return r;
    r.dirty = false;
    r.resolved.clear();
    r.by_system.clear();
    r.diagnostics.clear();
    r.covered_cache.clear();
    for (const ComponentEditor& editor : r.editors) resolve_editor(r, editor);
    r.card_rows.clear();
    for (const CardGroupRow& row : kCardGroupRows) {
        const registry::CrLayout* layout = layout_named(row.type_name);
        if (layout == nullptr) {
            r.diagnostics.push_back("INSPECT.UNKNOWN_TYPE " + std::string(row.type_name) + ": no component type has that name; its card group row is dropped.");
            continue;
        }
        r.card_rows.emplace(static_cast<u64>(registry::system_key_of(*layout)), &row);
    }
    r.sorted_sections = r.sections;
    std::stable_sort(r.sorted_sections.begin(), r.sorted_sections.end(),
                     [](const ActorSection& a, const ActorSection& b) { return a.order < b.order; });
    return r;
}

const Resolved* resolved_for(CsNameHash system) {
    const Registry& r = resolved_state();
    const auto found = r.by_system.find(static_cast<u64>(system));
    return found == r.by_system.end() ? nullptr : found->second;
}

// Identical tails have identical row counts, and the counts are u32 words, so hashing the ids and u32 words
// of the tail with its length is an exact key for the row layout.
u64 tail_signature(const model::ComponentInstance& instance) {
    u64 hash = 1469598103934665603ull;
    const auto mix = [&hash](const void* data, std::size_t size) {
        const auto* bytes = static_cast<const unsigned char*>(data);
        for (std::size_t i = 0; i < size; ++i) {
            hash ^= bytes[i];
            hash *= 1099511628211ull;
        }
    };
    mix(&instance.system, sizeof instance.system);
    const std::size_t count = instance.fields.size();
    mix(&count, sizeof count);
    const u32 base = static_cast<u32>(registry::kFieldNestedBase);
    for (const auto& [id, value] : instance.fields) {
        if (static_cast<u32>(id) < base) continue;
        mix(&id, sizeof id);
        if (const u32* word = std::get_if<u32>(&value.v)) mix(word, sizeof *word);
    }
    return hash;
}

}  // namespace

ComponentEditorRegistration::ComponentEditorRegistration(const ComponentEditor& editor) {
    Registry& r = registry_state();
    r.editors.push_back(editor);
    r.dirty = true;
}

ActorSectionRegistration::ActorSectionRegistration(const ActorSection& section) {
    Registry& r = registry_state();
    r.sections.push_back(section);
    r.dirty = true;
}

HandleOverlayRegistration::HandleOverlayRegistration(const HandleOverlay& overlay) {
    registry_state().overlays.push_back(overlay);
}

TransformDependentRegistration::TransformDependentRegistration(TransformDependent hook) {
    register_transform_dependent(hook);
}

void register_transform_dependent(TransformDependent hook) {
    if (hook != nullptr) registry_state().dependents.push_back(hook);
}

const ComponentEditor* editor_for(CsNameHash system) {
    const Resolved* resolved = resolved_for(system);
    return resolved == nullptr ? nullptr : &resolved->editor;
}

std::span<const ActorSection> actor_sections() { return resolved_state().sorted_sections; }

std::span<const CardGroup> card_groups() { return kCardGroups; }

const CardGroup* card_group_of(CsNameHash system) {
    const Registry& r = resolved_state();
    const auto found = r.card_rows.find(static_cast<u64>(system));
    return found == r.card_rows.end() || found->second->group == kNoGroup ? nullptr : &kCardGroups[found->second->group];
}

std::optional<std::string_view> card_title_override(CsNameHash system) {
    const Registry& r = resolved_state();
    const auto found = r.card_rows.find(static_cast<u64>(system));
    if (found == r.card_rows.end() || found->second->title.empty()) return std::nullopt;
    return found->second->title;
}

// The span stays valid until the registrations change or the cache is trimmed by a later call.
std::span<const FieldId> covered_fields(const model::ComponentInstance& instance) {
    const Resolved* resolved = resolved_for(instance.system);
    if (resolved == nullptr) return {};
    if (resolved->column_refs.empty()) return resolved->fixed_covered;

    Registry& r = registry_state();
    if (r.covered_cache.size() > 4096) r.covered_cache.clear();
    auto [slot, fresh] = r.covered_cache.try_emplace(tail_signature(instance));
    if (fresh) {
        std::vector<FieldId>& ids = slot->second;
        ids = resolved->fixed_covered;
        std::unordered_map<const model::FieldValue*, FieldId> id_of;
        id_of.reserve(instance.fields.size());
        for (const auto& [id, value] : instance.fields) id_of.emplace(&value, id);
        for (const model::NestedFieldRef& ref : resolved->column_refs) {
            for (const model::FieldValue* value : model::NestedAccess::read(instance, ref)) ids.push_back(id_of.at(value));
        }
        std::sort(ids.begin(), ids.end());
        ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    }
    return slot->second;
}

bool is_runtime_only(CsNameHash system, std::string_view field) {
    if (runtime_only_name(field)) return true;
    const Resolved* resolved = resolved_for(system);
    return resolved != nullptr && contains(resolved->editor.hidden, field);
}

Editability editability(CsNameHash system) {
    if (resolved_for(system) != nullptr) return Editability::Friendly;
    const Registry& r = registry_state();
    const auto listed = r.editability_table.find(static_cast<u64>(system));
    return listed == r.editability_table.end() ? Editability::AdvancedOnly : listed->second;
}

std::span<const std::string> registration_diagnostics() { return resolved_state().diagnostics; }

std::span<const TransformDependent> transform_dependents() { return registry_state().dependents; }

void add_transform_dependents(const model::Document& doc, std::span<const ActorMove> moves, std::vector<persist::AuthoredCommand>& out) {
    // Field by field: a whole-row replace carries the object's image from before the move and would undo it.
    for (const ActorMove& move : moves) {
        if (const model::Actor* a = model::find_actor(doc, move.id))
            row_point_edits(*a, platform_rows_following(*a, move.before, move.after), "Move motion with its object", out);
    }
    for (const TransformDependent hook : transform_dependents()) hook(doc, moves, out);
}

std::span<const HandleOverlay> handle_overlays() { return registry_state().overlays; }

namespace {

std::vector<std::string_view> split_tabs(std::string_view line) {
    std::vector<std::string_view> cols;
    for (std::size_t start = 0;;) {
        const std::size_t tab = line.find('\t', start);
        cols.push_back(line.substr(start, tab == std::string_view::npos ? std::string_view::npos : tab - start));
        if (tab == std::string_view::npos) return cols;
        start = tab + 1;
    }
}

// A tab-separated table whose first non-comment line names the columns.
struct Tsv {
    std::vector<std::string>                 header;
    std::vector<std::pair<int, std::string>> lines;   // (line number, text)

    std::string_view get(const std::vector<std::string_view>& row, std::string_view column) const {
        const auto        at = std::find(header.begin(), header.end(), column);
        const std::size_t i = static_cast<std::size_t>(at - header.begin());
        return at == header.end() || i >= row.size() ? std::string_view{} : row[i];
    }
    bool has(std::string_view column) const { return std::find(header.begin(), header.end(), column) != header.end(); }
};

std::optional<Tsv> read_tsv(const std::filesystem::path& path) {
    std::ifstream in(path);
    if (!in) return std::nullopt;
    Tsv         tsv;
    std::string line;
    for (int number = 1; std::getline(in, line); ++number) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line.front() == '#') continue;
        if (tsv.header.empty()) {
            for (std::string_view name : split_tabs(line)) tsv.header.emplace_back(name);
        } else {
            tsv.lines.emplace_back(number, line);
        }
    }
    return tsv;
}

}  // namespace

Status load_editability_table(const std::filesystem::path& tsv) {
    Status                   status;
    const std::optional<Tsv> table = read_tsv(tsv);
    if (!table) {
        status.add({Severity::Blocking, "INSPECT.EDITABILITY.UNREADABLE", "The editability table cannot be read.",
                    echo::path_utf8(tsv), {}});
        return status;
    }
    if (!table->header.empty() && (!table->has("type") || !table->has("decision"))) {
        status.add({Severity::Blocking, "INSPECT.EDITABILITY.HEADER", "The editability table has no 'type' and 'decision' columns.",
                    echo::path_utf8(tsv), {}});
        return status;
    }
    std::unordered_map<u64, Editability> decisions;
    std::unordered_map<u64, std::string> planned;
    std::unordered_set<u64>              read_only;
    for (const auto& [number, line] : table->lines) {
        const std::vector<std::string_view> row = split_tabs(line);
        if (!table->get(row, "field").empty()) continue;   // field rows feed the friendly editors and the lint
        const std::string_view decision = table->get(row, "decision");
        const std::optional<Editability> parsed = decision == "Friendly"       ? std::optional(Editability::Friendly)
                                                : decision == "Auto"           ? std::optional(Editability::Auto)
                                                : decision == "AdvancedOnly"   ? std::optional(Editability::AdvancedOnly)
                                                                               : std::nullopt;
        const registry::CrLayout* layout = layout_named(table->get(row, "type"));
        if (!parsed || layout == nullptr) {
            status.add({Severity::Warning, "INSPECT.EDITABILITY.ROW",
                        "Line " + std::to_string(number) + " names no known type with Friendly, Auto or AdvancedOnly; it is skipped.",
                        echo::path_utf8(tsv), {}});
            continue;
        }
        const u64 key = static_cast<u64>(registry::system_key_of(*layout));
        // A Friendly type stays under Advanced until its packet registers the editor, which editability() prefers.
        decisions[key] = *parsed == Editability::Friendly ? Editability::AdvancedOnly : *parsed;
        if (*parsed == Editability::Friendly) planned[key] = std::string(table->get(row, "packet"));
        if (table->get(row, "widget") == "ReadOnly") read_only.insert(key);
    }
    Registry& r = registry_state();
    r.editability_table = std::move(decisions);
    r.planned_packet = std::move(planned);
    r.read_only_auto = std::move(read_only);
    ++r.table_generation;
    return status;
}

void set_hidden_field_guard(bool on) {
    Registry& r = registry_state();
    r.guard = on;
    r.dirty = true;
}

namespace {

std::string lower(std::string_view text) {
    std::string out(text);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

bool has_any(std::string_view text, std::span<const std::string_view> words) {
    return std::any_of(words.begin(), words.end(), [&](std::string_view w) { return text.find(w) != std::string_view::npos; });
}

// Ids, hashes, counts, flags, padding and unnamed slots stay under Advanced (s2.7 rule 6).
bool raw_field_name(std::string_view name) {
    constexpr std::string_view kRawStarts[] = {"unk", "pad", "reserved", "field", "_", "m_"};
    constexpr std::string_view kRawParts[] = {"0x", "flags", "hash", "index", "count", "capacity", "pool", "guid"};
    const std::string low = lower(name);
    if (std::any_of(std::begin(kRawStarts), std::end(kRawStarts), [&](std::string_view s) { return low.starts_with(s); })) {
        return true;
    }
    return has_any(low, kRawParts) || low.ends_with("id") || low.ends_with("ids");
}

// "enter_event" / "enterEvent" -> "Enter event".
std::string sentence_label(std::string_view name) {
    std::string out;
    for (std::size_t i = 0; i < name.size(); ++i) {
        const char c = name[i];
        if (c == '_' || c == '.') {
            if (!out.empty() && out.back() != ' ') out += ' ';
            continue;
        }
        const bool upper = std::isupper(static_cast<unsigned char>(c)) != 0;
        if (upper && i > 0 && std::islower(static_cast<unsigned char>(name[i - 1])) && out.back() != ' ') out += ' ';
        out += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    if (!out.empty()) out[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(out[0])));
    return out;
}

std::optional<Widget> auto_widget(registry::ValueKind kind) {
    using K = registry::ValueKind;
    switch (kind) {
        case K::F32: return Widget::Float;
        case K::U32:
        case K::I32: return Widget::Int;
        case K::U64:
        case K::Sym: return Widget::Symbol;
        case K::Vec3: return Widget::Vec3;
        case K::Quat: return Widget::Rotation;
        default: return std::nullopt;
    }
}

struct AutoSection {
    std::deque<std::string> names, labels;   // deques: the specs' string_views point into them
    std::vector<FieldSpec>  specs;
    std::vector<FieldId>    ids;   // sorted
    u32                     generation = 0;
    bool                    built = false;
};

constexpr std::string_view kAutoTooltip = "Engine setting from this component's record; no description is recorded yet.";

const AutoSection& auto_section(CsNameHash system) {
    static std::unordered_map<u64, AutoSection> cache;   // record layouts are compiled in: built once per type
    const Registry& r = registry_state();
    AutoSection&    section = cache[static_cast<u64>(system)];
    if (section.built && section.generation == r.table_generation) return section;
    section = AutoSection{};
    section.built = true;
    section.generation = r.table_generation;
    const bool read_only = r.read_only_auto.contains(static_cast<u64>(system));
    const registry::CrLayout* layout = registry::cr_layout_for_system(system);
    if (layout == nullptr || layout->record == nullptr) return section;
    for (const registry::FieldSpec& field : layout->record->fields) {
        if (static_cast<u32>(field.id) < kEditorOnlySeats || field.id >= registry::kFieldNestedBase) continue;
        if (field.name.empty() || runtime_only_name(field.name) || raw_field_name(field.name)) continue;
        const std::optional<Widget> widget = auto_widget(field.kind);
        if (!widget) continue;
        FieldSpec spec;
        spec.field = section.names.emplace_back(field.name);
        spec.label = section.labels.emplace_back(sentence_label(field.name));
        spec.tooltip = kAutoTooltip;
        spec.widget = *widget;
        spec.read_only = read_only;
        section.specs.push_back(spec);
        section.ids.push_back(field.id);
    }
    std::sort(section.ids.begin(), section.ids.end());
    return section;
}

std::string_view widget_name(Widget w) {
    switch (w) {
        case Widget::Position: return "Position";
        case Widget::Scale: return "Scale";
        case Widget::Slider: return "Slider";
        default: return "Float";
    }
}

}  // namespace

std::span<const FieldSpec> auto_fields(CsNameHash system) {
    if (editability(system) != Editability::Auto) return {};
    return auto_section(system).specs;
}

std::span<const FieldSpec> record_fields(CsNameHash system) {
    struct Table {
        std::deque<std::string> names;   // a deque: the specs' string_views point into it
        std::vector<FieldSpec>  specs;
    };
    static std::unordered_map<u64, Table> cache;   // record layouts are compiled in: built once per type
    const auto [slot, fresh] = cache.try_emplace(static_cast<u64>(system));
    Table& table = slot->second;
    if (!fresh) return table.specs;
    const registry::CrLayout* layout = registry::cr_layout_for_system(system);
    if (layout == nullptr || layout->record == nullptr) return table.specs;
    for (const registry::FieldSpec& field : layout->record->fields) {
        if (static_cast<u32>(field.id) < kEditorOnlySeats || field.id >= registry::kFieldNestedBase || field.name.empty()) continue;
        FieldSpec spec;
        spec.field   = table.names.emplace_back(field.name);
        spec.label   = spec.field;
        spec.tooltip = kAutoTooltip;
        spec.widget  = auto_widget(field.kind).value_or(field.kind == registry::ValueKind::Bytes ? Widget::Text : Widget::ResourceRef);
        table.specs.push_back(spec);
    }
    return table.specs;
}

bool is_covered(const model::ComponentInstance& instance, FieldId field) {
    const std::span<const FieldId> covered = covered_fields(instance);
    if (std::binary_search(covered.begin(), covered.end(), field)) return true;
    if (editability(instance.system) != Editability::Auto) return false;
    const std::vector<FieldId>& ids = auto_section(instance.system).ids;
    return std::binary_search(ids.begin(), ids.end(), field);
}

std::vector<std::string> lint_spec(std::string_view type_name, const FieldSpec& spec) {
    std::vector<std::string> problems;
    if (spec.widget == Widget::Hidden) return problems;
    const std::string where = std::string(type_name) + "." + std::string(spec.field) + ": ";
    if (spec.label.empty()) problems.push_back(where + "no label");
    if (spec.label.find('_') != std::string_view::npos || lower(spec.label).find("0x") != std::string::npos) {
        problems.push_back(where + "label '" + std::string(spec.label) + "' shows a raw name (no '_' or '0x' in labels)");
    }
    if (!spec.label.empty() && std::islower(static_cast<unsigned char>(spec.label.front())) != 0) {
        problems.push_back(where + "label '" + std::string(spec.label) + "' is not in sentence case");
    }
    if (spec.tooltip.empty()) problems.push_back(where + "no tooltip");
    // Length, angle and time fields, recognised by the record name: the registry carries no physical unit.
    constexpr std::string_view kPhysical[] = {"pos",   "offset", "size",  "radius",   "dist",     "extent",
                                              "bound", "height", "width", "length",   "depth",    "angle",
                                              "rot",   "yaw",    "pitch", "roll",     "fov",      "time",
                                              "delay", "duration", "cooldown", "interval", "seconds"};
    const bool float_like = spec.widget == Widget::Float || spec.widget == Widget::Slider || spec.widget == Widget::Auto;
    const bool needs_unit = spec.widget == Widget::Position || spec.widget == Widget::Scale
                         || (float_like && has_any(lower(spec.field), kPhysical));
    if (needs_unit && spec.unit.empty()) {
        problems.push_back(where + std::string(widget_name(spec.widget)) + " row of a length, angle or time has no unit");
    }
    return problems;
}

std::vector<std::string> lint_registered_editors() {
    std::vector<std::string> problems;
    const auto add = [&](std::string_view type, const FieldSpec& spec) {
        std::vector<std::string> found = lint_spec(type, spec);
        problems.insert(problems.end(), found.begin(), found.end());
    };
    for (const ComponentEditor& editor : registry_state().editors) {
        if (editor.title.empty()) problems.push_back(std::string(editor.type_name) + ": no title");
        for (const FieldSpec& spec : editor.fields) add(editor.type_name, spec);
        for (const ListSpec& list : editor.lists) {
            if (list.label.empty()) problems.push_back(std::string(editor.type_name) + "." + std::string(list.table) + ": list has no label");
            for (const FieldSpec& column : list.columns) add(editor.type_name, column);
        }
    }
    return problems;
}

namespace {

// Header fields and runtime ids never become friendly fields; reference names such as team_id may.
bool header_field_name(std::string_view name) {
    constexpr std::string_view kStarts[] = {"unk", "pad", "reserved", "_", "m_"};
    constexpr std::string_view kParts[] = {"0x", "hash", "index", "pool", "guid"};
    const std::string low = lower(name);
    return runtime_only_name(low) || has_any(low, kParts)
        || std::any_of(std::begin(kStarts), std::end(kStarts), [&](std::string_view s) { return low.starts_with(s); });
}

std::optional<Widget> table_widget(std::string_view name) {
    constexpr std::pair<std::string_view, Widget> kWidgets[] = {
        {"drag", Widget::Float},        {"slider", Widget::Slider},     {"vec3", Widget::Vec3},         {"box", Widget::Position},
        {"sphere", Widget::Position},   {"checkbox", Widget::Bool},     {"colour", Widget::ColourRgb},  {"flags", Widget::Flags},
        {"dropdown", Widget::Enum},     {"transform", Widget::Symbol},  {"texture", Widget::ResourceRef},
        {"resource", Widget::ResourceRef}, {"actor", Widget::ActorRef}, {"event", Widget::Event},       {"sound", Widget::SoundSymbol}};
    for (const auto& [text, widget] : kWidgets) {
        if (text == name) return widget;
    }
    return std::nullopt;
}

bool layout_has_field(const registry::CrLayout& layout, std::string_view name) {
    const auto& fields = layout.record->fields;
    return std::any_of(fields.begin(), fields.end(), [&](const registry::FieldSpec& f) { return f.name == name; });
}

}  // namespace

std::vector<std::string> lint_editability_table(const std::filesystem::path& table_path, const std::filesystem::path& census_path) {
    const std::optional<Tsv> table = read_tsv(table_path);
    const std::optional<Tsv> census = read_tsv(census_path);
    if (!table || !census) return {"the editability table or the census cannot be read"};
    std::vector<std::string> problems;
    constexpr std::string_view kColumns[] = {"type",  "rows",  "group", "decision", "packet",  "field", "label",
                                             "widget", "unit", "range", "tooltip",  "source", "reason"};
    for (std::string_view column : kColumns) {
        if (!table->has(column)) problems.push_back("the table has no '" + std::string(column) + "' column");
    }
    if (!problems.empty()) return problems;

    std::unordered_map<std::string, std::string> group_of;
    for (const auto& [number, line] : table->lines) {
        const std::vector<std::string_view> row = split_tabs(line);
        if (!table->get(row, "field").empty()) continue;
        const std::string      type(table->get(row, "type"));
        const std::string_view group = table->get(row, "group");
        const std::string_view decision = table->get(row, "decision");
        const std::string      where = "line " + std::to_string(number) + " " + type + ": ";
        if (!group_of.emplace(type, std::string(group)).second) problems.push_back(where + "a second type row");
        const bool consistent = (group == "a" && decision == "Friendly") || (group == "b" && decision == "Auto")
                             || (group == "c" && decision == "AdvancedOnly");
        if (!consistent) problems.push_back(where + "group '" + std::string(group) + "' does not match decision '" + std::string(decision) + "'");
        if (decision == "Friendly" && table->get(row, "packet").empty()) problems.push_back(where + "Friendly with no owning packet");
        if (table->get(row, "reason").empty()) problems.push_back(where + "no reason");
    }
    std::unordered_set<std::string> census_types;
    for (const auto& [number, line] : census->lines) {
        const std::string type(census->get(split_tabs(line), "type"));
        census_types.insert(type);
        if (!group_of.contains(type)) problems.push_back(type + ": census type has no row in the editability table");
    }
    for (const auto& [type, group] : group_of) {
        if (!census_types.contains(type)) problems.push_back(type + ": not a census type");
    }
    for (const auto& [number, line] : table->lines) {
        const std::vector<std::string_view> row = split_tabs(line);
        const std::string_view              field = table->get(row, "field");
        if (field.empty()) continue;
        const std::string type(table->get(row, "type"));
        const std::string where = "line " + std::to_string(number) + " " + type + "." + std::string(field) + ": ";
        const auto        group = group_of.find(type);
        if (group == group_of.end()) problems.push_back(where + "field of a type with no type row");
        else if (group->second == "c") problems.push_back(where + "editable field on an AdvancedOnly type");
        if (header_field_name(field)) problems.push_back(where + "runtime-only or header field marked editable");
        const std::string_view source = table->get(row, "source");
        if (source == "registry") {
            const registry::CrLayout* layout = layout_named(type);
            if (layout == nullptr || !layout_has_field(*layout, field)) problems.push_back(where + "source 'registry' but the layout has no such field");
        } else if (source != "decoder") {
            problems.push_back(where + "source must be 'registry' or 'decoder'");
        }
        const std::optional<Widget> widget = table_widget(table->get(row, "widget"));
        if (!widget) {
            problems.push_back(where + "unknown widget '" + std::string(table->get(row, "widget")) + "'");
            continue;
        }
        FieldSpec spec{field, table->get(row, "label"), table->get(row, "tooltip"), *widget};
        spec.unit = table->get(row, "unit");
        for (const std::string& p : lint_spec(type, spec)) problems.push_back("line " + std::to_string(number) + " " + p);
    }
    return problems;
}

Status write_inspect_coverage(const std::filesystem::path& census, std::ostream& out) {
    Status status;
    std::ifstream in(census);
    if (!in) {
        status.add({Severity::Blocking, "INSPECT.COVERAGE.CENSUS", "The component census cannot be read.", echo::path_utf8(census), {}});
        return status;
    }
    std::unordered_map<std::string_view, const registry::CrLayout*> by_name;
    for (const registry::CrLayout& layout : registry::cr_layouts()) by_name.emplace(layout.type_name, &layout);
    u64 types[4] = {}, rows[4] = {};
    constexpr std::string_view kNames[4] = {"Friendly", "Auto", "AdvancedOnly", "Unknown"};
    std::string line;
    std::getline(in, line);   // header
    out << "type\trows\teditability\tplanned\n";
    u64 planned_types = 0, planned_rows = 0;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        const std::size_t tab1 = line.find('\t');
        const std::size_t tab2 = line.find('\t', tab1 + 1);
        const std::size_t tab3 = line.find('\t', tab2 + 1);
        if (tab3 == std::string::npos) continue;
        const std::string type = line.substr(0, tab1);
        const u64 count = std::strtoull(line.c_str() + tab2 + 1, nullptr, 10);
        const auto layout = by_name.find(type);
        const int  slot = layout == by_name.end() ? 3 : static_cast<int>(editability(registry::system_key_of(*layout->second)));
        ++types[slot];
        rows[slot] += count;
        std::string_view planned;
        if (slot == static_cast<int>(Editability::AdvancedOnly)) {
            const auto found = registry_state().planned_packet.find(static_cast<u64>(registry::system_key_of(*layout->second)));
            if (found != registry_state().planned_packet.end()) {
                planned = found->second;
                ++planned_types;
                planned_rows += count;
            }
        }
        out << type << '\t' << count << '\t' << kNames[slot] << '\t' << planned << '\n';
    }
    for (int i = 0; i < 4; ++i) out << "total\t" << kNames[i] << '\t' << types[i] << " types\t" << rows[i] << " rows\n";
    out << "total\tFriendly planned (under Advanced until the packet lands)\t" << planned_types << " types\t" << planned_rows << " rows\n";
    return status;
}

}  // namespace echo::ui::inspect

namespace echo::ui {

std::span<const EnumValue> component_field_names(const EnumNames& table, CsNameHash system, std::string_view field) {
    // Drawn per visible Int row: the layout lookup is a scan, so each type's name is found once.
    static std::unordered_map<u64, std::string_view> type_names;
    auto [slot, fresh] = type_names.try_emplace(static_cast<u64>(system));
    if (fresh) {
        if (const registry::CrLayout* layout = registry::cr_layout_for_system(system)) {
            constexpr std::string_view kSuffix = "Win10";
            std::string_view           name = layout->type_name;
            if (name.ends_with(kSuffix)) name.remove_suffix(kSuffix.size());
            slot->second = name;
        }
    }
    return slot->second.empty() ? std::span<const EnumValue>{} : table.values(slot->second, field);
}

}  // namespace echo::ui
