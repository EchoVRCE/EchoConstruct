#include <echo/codecs/emitters.hpp>

#include <echo/codecs/cr_table.hpp>
#include <echo/foundation/work_counters.hpp>
#include <codec_bytes/rad_table.hpp>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace echo::codecs {
namespace {

struct Built {
    std::vector<CrEmitter> cr;
    ResourceEmitter        actor_table;
    ResourceEmitter        component_space;
    ResourceEmitter        level_info;
    ResourceEmitter        post_process;
};

// A name this build's roster does not carry yields `kNoSpec`, never row 0. See the declaration:
// row 0 is a real type, so falling back to it renames the artifact instead of failing.
SpecId spec_or_none(std::string_view name) {
    const auto id = registry::spec_by_name(name);
    return id.has_value() ? *id : kNoSpec;
}

ResourceEmitter resource_emitter(std::string_view type_name) {
    ResourceEmitter out;
    out.type_name = type_name;
    out.type = registry::type_key_of_name(type_name);
    std::string upper = "SR-FMT-";
    for (char c : type_name) upper += static_cast<char>(c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c);
    out.layout = spec_or_none(upper);
    return out;
}

// ★ THE ONE TYPE WHOSE SPEC ID IS NOT ITS UPPERCASED NAME. The resource-kind table declares
//   SR-FMT-POSTPROCESS; uppercasing would give SR-FMT-CGFSEFFECTSRESOURCEWIN10, which is not a
//   roster row, so the layout would silently be kNoSpec and the artifact unemittable.
ResourceEmitter resource_emitter(std::string_view type_name, std::string_view spec_name) {
    ResourceEmitter out;
    out.type_name = type_name;
    out.type = registry::type_key_of_name(type_name);
    out.layout = spec_or_none(spec_name);
    return out;
}

const Built& built() {
    static const Built table = [] {
        Built out;
        for (const registry::CrLayout& layout : registry::cr_layouts()) {
            out.cr.push_back({layout.type_name, registry::type_key_of(layout),
                              registry::system_key_of(layout), spec_or_none(layout.spec_name)});
        }
        out.actor_table = resource_emitter(registry::kActorDataType);
        out.component_space = resource_emitter(registry::kComponentSpaceType);
        out.level_info = resource_emitter(registry::kLevelInfoType);
        out.post_process =
            resource_emitter(registry::kPostProcessType, registry::kPostProcessSpec);
        return out;
    }();
    return table;
}

const registry::CrLayout* layout_of(const CrEmitter& emitter) {
    return registry::cr_layout_for_type(emitter.type);
}

Diagnostic no_layout(const CrEmitter& emitter) {
    return {Severity::Blocking, "FMT.EMITTER.NOLAYOUT",
            "this emitter names no registered layout", std::string(emitter.type_name), {}};
}

}  // namespace

std::optional<u64> law_entry_size(const DescriptorFacts& facts) noexcept {
    codec_bytes::RadTableDesc d;
    d.size = facts.size;
    d.capacity = facts.capacity;
    d.count = facts.count;
    d.alignment = facts.alignment;
    u64 entry = 0;
    if (!codec_bytes::entry_size_of(d, entry)) return std::nullopt;
    return entry;
}

std::size_t law_payload_align(const DescriptorFacts& facts, u32 elem_align) noexcept {
    codec_bytes::RadTableDesc d;
    d.count = facts.count;
    d.alignment = facts.alignment;
    return codec_bytes::payload_align(d, elem_align);
}

std::size_t law_align_up(std::size_t cursor, std::size_t alignment) noexcept {
    return codec_bytes::align_up(cursor, alignment);
}

std::span<const CrEmitter> cr_emitters() noexcept { return built().cr; }

const CrEmitter* cr_emitter_for_system(CsNameHash system) noexcept {
    for (const CrEmitter& emitter : built().cr) {
        if (emitter.system == system) return &emitter;
    }
    return nullptr;
}

const CrEmitter* cr_emitter_for_type(ResourceTypeHash type) noexcept {
    for (const CrEmitter& emitter : built().cr) {
        if (emitter.type == type) return &emitter;
    }
    return nullptr;
}

const ResourceEmitter& actor_table_emitter() noexcept { return built().actor_table; }
const ResourceEmitter& component_space_emitter() noexcept { return built().component_space; }
const ResourceEmitter& level_info_emitter() noexcept { return built().level_info; }
const ResourceEmitter& post_process_emitter() noexcept { return built().post_process; }

bool spec_is_locked(SpecId id) noexcept {
    return registry::state(id) == registry::SpecState::Locked;
}

std::string_view spec_display_name(SpecId id) noexcept { return registry::spec_name(id); }

std::optional<SpecId> spec_id_of_name(std::string_view name) noexcept {
    return registry::spec_by_name(name);
}

Status validate_layouts() { return registry::validate_layouts(); }

FieldId slot_field() noexcept { return registry::kFieldSlot; }
FieldId bitmap_bit_field() noexcept { return registry::kFieldBitmapBit; }
FieldId copied_from_field() noexcept { return registry::kFieldCopiedFrom; }
FieldId parked_grab_field() noexcept { return registry::kFieldParkedGrab; }
FieldId parked_script_field() noexcept { return registry::kFieldParkedScript; }
FieldId cosmetic_slots_field() noexcept { return registry::kFieldCosmeticSlots; }
FieldId customization_edits_field() noexcept { return registry::kFieldCustomizationEdits; }

CsNameHash system_of_type(std::string_view type_name) noexcept {
    for (const CrEmitter& e : cr_emitters())
        if (e.type_name == type_name) return e.system;
    return CsNameHash{};
}

bool surface_filled_at_runtime(const model::Actor& actor) noexcept {
    static const CsNameHash runtime_surfaces[] = {system_of_type("CCanvasUICRWin10"),
                                                  system_of_type("CSharedCanvasUICRWin10"),
                                                  system_of_type("CTextureOverrideCRWin10")};
    for (const model::ComponentInstance& c : actor.components)
        if (std::find(std::begin(runtime_surfaces), std::end(runtime_surfaces), c.system) != std::end(runtime_surfaces))
            return true;
    return false;
}

bool instance_model_shown_unscripted(const model::Actor& actor, u64 asset) noexcept {
    constexpr u64 kShown[] = {0x475C92374039B44Bull, 0x5A44593FAD8D64FFull, 0x105F5B953948C44Full};
    if (std::find(std::begin(kShown), std::end(kShown), asset) != std::end(kShown)) return true;
    if (surface_filled_at_runtime(actor)) return false;

    static const CsNameHash region_lod = system_of_type("CActorRegionLODCRWin10");
    for (const model::ComponentInstance& c : actor.components)
        if (static_cast<u64>(region_lod) != 0 && c.system == region_lod) return true;
    return false;
}

CsNameHash static_instance_system() noexcept {
    static const CsNameHash system = [] {
        for (const CrEmitter& e : cr_emitters()) {
            if (e.type_name == "CStaticInstanceModelCRWin10") return e.system;
        }
        return CsNameHash{};
    }();
    return system;
}

namespace {
constexpr std::string_view kCheckpointType = "CCheckpointCRWin10";
constexpr u32              kPrimaryCheckpoint = 0x400;   // component_flags bit of the one row `primarycheckpoint` names
}  // namespace

std::optional<u32> stock_component_flags(std::string_view type_name) noexcept {
    // SEventCD volumes: stock sets component_flags 0x10 on 389 of 390 CEventCR rows (27 levels) and on all 30
    // CR15KillVolCR rows; an editor-made trigger without it never fired in game. All 6 stock checkpoint tables hold it too.
    constexpr std::pair<std::string_view, u32> kStockComponentFlags[] = {
        {"CEventCRWin10", 0x10}, {"CR15KillVolCRWin10", 0x10}, {kCheckpointType, 0x10}};
    for (const auto& [type, flags] : kStockComponentFlags)
        if (type == type_name) return flags;
    return std::nullopt;
}

namespace {

// CR15NetIdCR lookup_flags is bit0 IsDependency. Stock (11 files, 1139 rows): 1 on all 889 rows whose actor has no
// CR15TrackPointCR, 0 on all 250 whose actor has one (mpl_combat_fission and _gauss); every stock mover holds 1.
constexpr std::string_view kNetIdType = "CR15NetIdCRWin10";
std::atomic<bool> g_net_id_dependency{true};

// A field whose zero is not a usable state starts at the value stock rows hold. A zero quaternion or scale
// collapses the component's transform: a sound added that way posts and plays at no audible position, with no
// error (CSoundCR, 32 levels: 1841 of 1874 rows hold an identity orientation, scale 1 and no named transform;
// actorid and numpooled are 0xFFFF on 97 % and 94 % of all CR rows).
std::optional<model::FieldValue> nonzero_default(std::string_view type_name, const registry::ElementSpec& record,
                                                 const registry::FieldSpec& field) {
    using VK = registry::ValueKind;
    if ((field.name == "actorid" || field.name == "numpooled") && field.kind == VK::U32) return model::FieldValue{VK::U32, u32{0xFFFF}};
    const auto transform_leaf = [&](std::string_view leaf) {
        if (!field.name.ends_with(leaf)) return false;
        const std::string_view prefix = field.name.substr(0, field.name.size() - leaf.size());
        if (!prefix.empty() && !prefix.ends_with('.')) return false;
        const std::string w = std::string(prefix) + "orientation.w";
        return std::ranges::any_of(record.fields, [&](const registry::FieldSpec& f) { return f.name == w && f.kind == VK::F32; });
    };
    if (field.kind == VK::F32 && (transform_leaf("orientation.w") || transform_leaf("scale"))) return model::FieldValue{VK::F32, f32{1.f}};
    if (field.kind == VK::Sym && (transform_leaf("transform") || is_transform_reference(type_name, field.name))) return model::FieldValue{VK::Sym, static_cast<Symbol64>(~u64{0})};
    if (g_net_id_dependency && type_name == kNetIdType && field.name == "lookup_flags") return model::FieldValue{VK::U32, u32{1}};
    // A swapper's detail-set references: stock stores an unset one as ~0 (the lobby's swappers), which is
    // what the card's None writes (core_editors kSwapperFields, none_all_ones).
    constexpr std::pair<std::string_view, std::string_view> kUnsetAllOnes[] = {
        {"CModelSwapperCRWin10", "complod"},
        {"CModelSwapperCRWin10", "modellod"},
        {"CR15NetPlayerModelSwapperCRWin10", "complod"},
        {"CR15NetPlayerModelSwapperCRWin10", "modellod"}};
    if (field.kind == VK::Sym && !perf::mutant("swapper-zero-lod") && std::ranges::any_of(kUnsetAllOnes, [&](const auto& r) { return r.first == type_name && r.second == field.name; }))
        return model::FieldValue{VK::Sym, static_cast<Symbol64>(~u64{0})};
    // Every stock checkpoint row holds ~0 in both.
    if (type_name == kCheckpointType && (field.name == "enterevent" || field.name == "exitevent"))
        return model::FieldValue{VK::Sym, static_cast<Symbol64>(~u64{0})};
    if (field.name == "component_flags" && field.kind == VK::U32 && !perf::mutant("event-volume-zero-flags")) {
        if (const std::optional<u32> flags = stock_component_flags(type_name)) return model::FieldValue{VK::U32, *flags};
    }
    return std::nullopt;
}

}  // namespace

bool is_transform_reference(std::string_view type_name, std::string_view field) noexcept {
    // Stock census (32 levels, 3913 rows of these five fields): every unset reference is ~0, none is 0.
    constexpr std::pair<std::string_view, std::string_view> kReferences[] = {
        {"CSoundCRWin10", "transform"},       {"CParticleEffectCRWin10", "attachment"}, {"CBillboardCRWin10", "transform"},
        {"CBillboardCRWin10", "targettransform"}, {"CDecalCRWin10", "transform"}};
    return std::ranges::any_of(kReferences, [&](const auto& r) { return r.first == type_name && r.second == field; });
}

std::vector<std::string_view> zero_transform_references(const CrEmitter& emitter, const RowFields& row) {
    std::vector<std::string_view> zero;
    const registry::CrLayout* layout = layout_of(emitter);
    if (layout == nullptr || layout->record == nullptr) return zero;
    for (const registry::FieldSpec& field : layout->record->fields) {
        if (field.kind != registry::ValueKind::Sym || !is_transform_reference(emitter.type_name, field.name)) continue;
        for (const auto& [id, value] : row) {
            const Symbol64* name = std::get_if<Symbol64>(&value.v);
            if (id == field.id && name != nullptr && static_cast<u64>(*name) == 0) zero.push_back(field.name);
        }
    }
    return zero;
}

namespace {
std::atomic<bool> g_repair_zero_references{true};
}

void set_transform_reference_repair(bool on) noexcept { g_repair_zero_references = on; }

bool reads_as_none_reference(const CrEmitter& emitter, FieldId id, const model::FieldValue& value) {
    const Symbol64* name = std::get_if<Symbol64>(&value.v);
    if (name == nullptr || static_cast<u64>(*name) != 0 || !g_repair_zero_references) return false;
    const registry::CrLayout* layout = layout_of(emitter);
    if (layout == nullptr || layout->record == nullptr) return false;
    return std::ranges::any_of(layout->record->fields, [&](const registry::FieldSpec& field) {
        return field.id == id && field.kind == registry::ValueKind::Sym && is_transform_reference(emitter.type_name, field.name);
    });
}

std::size_t repair_zero_transform_references(const CrEmitter& emitter, RowFields& row) {
    if (!g_repair_zero_references) return 0;
    std::size_t repaired = 0;
    const registry::CrLayout* layout = layout_of(emitter);
    if (layout == nullptr || layout->record == nullptr) return 0;
    for (const registry::FieldSpec& field : layout->record->fields) {
        if (field.kind != registry::ValueKind::Sym || !is_transform_reference(emitter.type_name, field.name)) continue;
        for (auto& [id, value] : row) {
            Symbol64* name = std::get_if<Symbol64>(&value.v);
            if (id != field.id || name == nullptr || static_cast<u64>(*name) != 0) continue;
            *name = static_cast<Symbol64>(~u64{0});
            ++repaired;
        }
    }
    return repaired;
}

std::size_t repair_zero_transform_references(model::Document& doc) {
    std::size_t repaired = 0;
    for (model::Actor& actor : doc.actors) {
        for (model::ComponentInstance& comp : actor.components) {
            if (const CrEmitter* emitter = cr_emitter_for_system(comp.system)) repaired += repair_zero_transform_references(*emitter, comp.fields);
        }
    }
    return repaired;
}

std::vector<std::pair<FieldId, model::FieldValue>> default_record_fields(const CrEmitter& emitter) {
    std::vector<std::pair<FieldId, model::FieldValue>> out;
    const registry::CrLayout* layout = layout_of(emitter);
    if (layout == nullptr || layout->record == nullptr) return out;
    for (const registry::FieldSpec& field : layout->record->fields) {
        if (field.id == registry::kFieldInstanceName || field.id == registry::kFieldActorNodeId) {
            continue;   // these two are the ECS binding, not fields
        }
        if (std::optional<model::FieldValue> seated = nonzero_default(emitter.type_name, *layout->record, field)) {
            out.emplace_back(field.id, std::move(*seated));
            continue;
        }
        model::FieldValue value;
        value.kind = field.kind;
        switch (field.kind) {
            case registry::ValueKind::Sym: value.v = Symbol64{}; break;
            case registry::ValueKind::U64: value.v = u64{0}; break;
            case registry::ValueKind::I32: value.v = i32{0}; break;
            case registry::ValueKind::F32: value.v = f32{0}; break;
            case registry::ValueKind::Vec3: value.v = Vec3{}; break;
            case registry::ValueKind::Quat: value.v = Quat{}; break;
            default: value.v = u32{0}; break;
        }
        out.emplace_back(field.id, std::move(value));
    }
    for (u32 b = 1; b < registry::kMaxBitmaps; ++b) {
        bool present = false;
        for (const registry::SlotSpec& slot : layout->slots) {
            present = present
                      || (slot.role == registry::SlotRole::Bitmap && slot.bitmap_index == b);
        }
        if (!present) continue;
        model::FieldValue value;
        value.kind = registry::ValueKind::U32;
        value.v = u32{0};
        out.emplace_back(FieldId{static_cast<u32>(registry::kFieldBitmapBit2) + b - 1},
                         std::move(value));
    }
    append_empty_tail(*layout, out);
    return out;
}

void set_net_id_dependency_rule(bool on) noexcept { g_net_id_dependency = on; }

std::size_t repair_net_id_dependency(model::Document& doc) {
    if (!g_net_id_dependency) return 0;
    static const CsNameHash net_id = system_of_type(kNetIdType);
    static const CsNameHash track_point = system_of_type("CR15TrackPointCRWin10");
    const CrEmitter* emitter = cr_emitter_for_system(net_id);
    const registry::CrLayout* layout = emitter != nullptr ? layout_of(*emitter) : nullptr;
    if (layout == nullptr || layout->record == nullptr) return 0;
    const auto lookup_flags = std::ranges::find(layout->record->fields, std::string_view{"lookup_flags"}, &registry::FieldSpec::name);
    if (lookup_flags == layout->record->fields.end()) return 0;
    std::size_t repaired = 0;
    for (model::Actor& actor : doc.actors) {
        if (std::ranges::any_of(actor.components, [](const model::ComponentInstance& c) { return c.system == track_point; })) continue;
        for (model::ComponentInstance& comp : actor.components) {
            if (comp.system != net_id) continue;
            for (auto& [id, value] : comp.fields) {
                u32* flags = std::get_if<u32>(&value.v);
                if (id != lookup_flags->id || flags == nullptr || (*flags & 1u) != 0) continue;
                *flags |= 1u;
                ++repaired;
            }
        }
    }
    return repaired;
}

bool record_has_opaque_leaf(const CrEmitter& emitter) noexcept {
    const registry::CrLayout* layout = layout_of(emitter);
    return layout != nullptr && layout->record != nullptr && !layout->record->blocks.empty();
}

Result<CrTable> decode_cr_table(const CrEmitter& emitter, std::span<const u8> bytes) {
    const registry::CrLayout* layout = layout_of(emitter);
    if (layout == nullptr) return Result<CrTable>(std::vector<Diagnostic>{no_layout(emitter)});
    return decode_cr_table(*layout, bytes);
}

Result<CrTable> empty_cr_table(const CrEmitter& emitter) {
    const registry::CrLayout* layout = layout_of(emitter);
    if (layout == nullptr) return Result<CrTable>(std::vector<Diagnostic>{no_layout(emitter)});
    CrTable table;
    table.slots.resize(layout->slots.size());
    table.scalars.resize(layout->scalars.size());
    return Result<CrTable>(std::move(table));
}

void settle_primary_checkpoint(const CrEmitter& emitter, CrTable& table) {
    if (emitter.type_name != kCheckpointType || table.scalars.size() != 1 || table.records.empty()) return;
    u64& primary = table.scalars.front();
    const registry::CrLayout* layout = layout_of(emitter);
    const auto spec = std::ranges::find(layout->record->fields, std::string_view{"component_flags"}, &registry::FieldSpec::name);
    if (spec == layout->record->fields.end()) return;
    const auto flags_of = [&](ComponentRecord& r) -> u32* {
        const auto field = std::ranges::find(r.fields, spec->id, &std::pair<FieldId, model::FieldValue>::first);
        return field == r.fields.end() ? nullptr : std::get_if<u32>(&field->second.v);
    };
    // A copy keeps its source's flag and takes a later slot, so the original wins.
    const auto rank = [&](ComponentRecord& r) {
        const u32* flags = flags_of(r);
        return std::tuple{flags == nullptr || (*flags & kPrimaryCheckpoint) == 0, static_cast<u64>(r.instance_name) != primary, r.slot};
    };
    ComponentRecord& chosen = *std::ranges::min_element(table.records, {}, rank);
    for (ComponentRecord& r : table.records) {
        if (u32* flags = flags_of(r)) *flags = &r == &chosen ? *flags | kPrimaryCheckpoint : *flags & ~kPrimaryCheckpoint;
    }
    primary = static_cast<u64>(chosen.instance_name);
}

Result<std::vector<u8>> author_cr_table(const CrEmitter& emitter, const CrTable& table) {
    const registry::CrLayout* layout = layout_of(emitter);
    if (layout == nullptr) {
        return Result<std::vector<u8>>(std::vector<Diagnostic>{no_layout(emitter)});
    }
    return author_cr_table(*layout, table);
}

Result<CrTable> table_meta_from_body(const CrEmitter& emitter, const model::OpaqueBody& body) {
    const registry::CrLayout* layout = layout_of(emitter);
    if (layout == nullptr) return Result<CrTable>(std::vector<Diagnostic>{no_layout(emitter)});
    return table_meta_from_body(*layout, body);
}

model::OpaqueBody table_meta_to_body(const CrEmitter& emitter, const CrTable& table) {
    const registry::CrLayout* layout = layout_of(emitter);
    if (layout == nullptr) return {};
    return table_meta_to_body(*layout, table, emitter.layout);
}

namespace {

struct PooledIndexName {
    std::string_view type;
    std::string_view slot;
    std::string_view index;
    std::string_view key[2];
    bool             unset_allowed;
};

constexpr u32 kPoolIndexUnset = 0xFFFF;

constexpr PooledIndexName kPooledIndexNames[] = {
    {"CInstanceModelCRWin10", "instancenames", "instanceindices.value", {"asset", {}}, false},
    {"CStaticInstanceModelCRWin10", "modelassets", "assetindex", {"asset", {}}, false},
    {"CStaticInstanceModelCRWin10", "hlodparents", "hlodparentindex", {"hlodparent.actor", "hlodparent.name"}, true},
};

std::optional<FieldId> record_field(const registry::CrLayout& layout, std::string_view name) {
    for (const registry::FieldSpec& f : layout.record->fields) {
        if (f.name == name) return f.id;
    }
    return std::nullopt;
}

model::FieldValue* row_field(RowFields& row, FieldId id) {
    const auto it = std::ranges::find(row, id, &std::pair<FieldId, model::FieldValue>::first);
    return it == row.end() ? nullptr : &it->second;
}

Diagnostic pool_refusal(const CrEmitter& emitter, std::string message) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = "E1.TABLE.POOL";
    d.message = std::move(message);
    d.subject = std::string(emitter.type_name);
    return d;
}

}  // namespace

std::vector<PooledIndex> pooled_indices(const CrEmitter& emitter) {
    std::vector<PooledIndex> out;
    const registry::CrLayout* layout = layout_of(emitter);
    if (layout == nullptr || layout->record == nullptr) return out;
    for (const PooledIndexName& named : kPooledIndexNames) {
        if (named.type != emitter.type_name) continue;
        PooledIndex p;
        bool found = false;
        for (const registry::SlotSpec& slot : layout->slots) {
            if (slot.role != registry::SlotRole::Independent) continue;
            if (slot.name == named.slot) {
                found = true;
                break;
            }
            ++p.pool;
        }
        const std::optional<FieldId> index = record_field(*layout, named.index);
        if (!found || !index) continue;
        p.index = *index;
        for (const std::string_view key : named.key) {
            if (key.empty()) continue;
            if (const std::optional<FieldId> id = record_field(*layout, key)) p.key.push_back(*id);
        }
        if (named.unset_allowed) p.unset = kPoolIndexUnset;
        out.push_back(std::move(p));
    }
    return out;
}

bool pool_less(const PoolEntry& a, const PoolEntry& b) noexcept {
    return std::ranges::lexicographical_compare(a, b, [](u64 x, u64 y) { return signed64_less(x, y); });
}

Result<std::vector<std::vector<PoolEntry>>> pool_entries(const CrEmitter& emitter, const CrTable& table) {
    using Out = std::vector<std::vector<PoolEntry>>;
    const registry::CrLayout* layout = layout_of(emitter);
    if (layout == nullptr) return Result<Out>(std::vector<Diagnostic>{no_layout(emitter)});
    Result<std::vector<IndependentRows>> slots = independent_rows(*layout, table);
    if (!slots.has_value()) return Result<Out>(std::vector<Diagnostic>(slots.diagnostics().begin(), slots.diagnostics().end()));
    Out out;
    for (const PooledIndex& p : pooled_indices(emitter)) {
        std::vector<PoolEntry>& pool = out.emplace_back();
        for (const std::vector<model::FieldValue>& row : slots.value().at(p.pool)) {
            PoolEntry& entry = pool.emplace_back();
            for (const model::FieldValue& v : row) {
                const auto* sym = std::get_if<Symbol64>(&v.v);
                entry.push_back(sym != nullptr ? static_cast<u64>(*sym) : 0);
            }
        }
    }
    return Result<Out>(std::move(out));
}

Result<model::OpaqueBody> repool(const CrEmitter& emitter, const model::OpaqueBody& state, std::span<RowFields* const> rows) {
    using Out = model::OpaqueBody;
    const auto refuse = [&](std::string message) {
        return Result<Out>(std::vector<Diagnostic>{pool_refusal(emitter, std::move(message))});
    };
    const std::vector<PooledIndex> pooled = pooled_indices(emitter);
    if (pooled.empty()) return Result<Out>(state);
    const registry::CrLayout* layout = layout_of(emitter);
    Result<CrTable> table = table_meta_from_body(*layout, state);
    if (!table.has_value()) return Result<Out>(std::vector<Diagnostic>(table.diagnostics().begin(), table.diagnostics().end()));
    Result<std::vector<IndependentRows>> slots = independent_rows(*layout, table.value());
    if (!slots.has_value()) return Result<Out>(std::vector<Diagnostic>(slots.diagnostics().begin(), slots.diagnostics().end()));

    for (const PooledIndex& p : pooled) {
        std::vector<std::optional<PoolEntry>> keys;
        std::vector<PoolEntry>                pool;
        for (RowFields* row : rows) {
            const model::FieldValue* index = row_field(*row, p.index);
            const u32* at = index != nullptr ? std::get_if<u32>(&index->v) : nullptr;
            if (at == nullptr) return refuse("a row has no pooled index to rewrite");
            if (p.unset && *at == *p.unset) {
                keys.emplace_back();
                continue;
            }
            PoolEntry entry;
            for (const FieldId id : p.key) {
                const model::FieldValue* v = row_field(*row, id);
                const auto* sym = v != nullptr ? std::get_if<Symbol64>(&v->v) : nullptr;
                if (sym == nullptr) return refuse("a row lacks the value its pooled index names");
                entry.push_back(static_cast<u64>(*sym));
            }
            pool.push_back(entry);
            keys.emplace_back(std::move(entry));
        }
        std::ranges::sort(pool, pool_less);
        pool.erase(std::unique(pool.begin(), pool.end()), pool.end());
        if (pool.size() >= kPoolIndexUnset) return refuse("the pool outgrows its u16 index");
        for (std::size_t r = 0; r < rows.size(); ++r) {
            if (!keys[r]) continue;
            const auto it = std::ranges::lower_bound(pool, *keys[r], pool_less);
            row_field(*rows[r], p.index)->v = static_cast<u32>(it - pool.begin());
        }
        IndependentRows& slot = slots.value().at(p.pool);
        slot.clear();
        for (const PoolEntry& entry : pool) {
            std::vector<model::FieldValue>& values = slot.emplace_back();
            for (const u64 v : entry) values.push_back(model::FieldValue{registry::ValueKind::Sym, static_cast<Symbol64>(v)});
        }
    }
    Result<CrTable> pooled_table = with_independent_rows(*layout, std::move(table.value()), slots.value());
    if (!pooled_table.has_value()) {
        return Result<Out>(std::vector<Diagnostic>(pooled_table.diagnostics().begin(), pooled_table.diagnostics().end()));
    }
    return Result<Out>(table_meta_to_body(*layout, pooled_table.value(), emitter.layout));
}

Result<std::vector<MisplacedIndex>> misplaced_pooled_indices(const CrEmitter& emitter, const CrTable& table) {
    using Out = std::vector<MisplacedIndex>;
    Result<std::vector<std::vector<PoolEntry>>> pools = pool_entries(emitter, table);
    if (!pools.has_value()) return Result<Out>(std::vector<Diagnostic>(pools.diagnostics().begin(), pools.diagnostics().end()));
    const auto value_of = [](const RowFields& row, FieldId id) -> const model::FieldValue* {
        const auto it = std::ranges::find(row, id, &std::pair<FieldId, model::FieldValue>::first);
        return it == row.end() ? nullptr : &it->second;
    };
    const std::vector<PooledIndex> pooled = pooled_indices(emitter);
    Out out;
    for (std::size_t i = 0; i < pooled.size(); ++i) {
        const PooledIndex&            p = pooled[i];
        const std::vector<PoolEntry>& pool = pools.value()[i];
        for (std::size_t r = 0; r < table.records.size(); ++r) {
            const RowFields&         row = table.records[r].fields;
            const model::FieldValue* index = value_of(row, p.index);
            const u32*               at = index != nullptr ? std::get_if<u32>(&index->v) : nullptr;
            if (at != nullptr && p.unset && *at == *p.unset) continue;
            PoolEntry own;
            for (const FieldId id : p.key) {
                const model::FieldValue* v = value_of(row, id);
                const auto*              sym = v != nullptr ? std::get_if<Symbol64>(&v->v) : nullptr;
                own.push_back(sym != nullptr ? static_cast<u64>(*sym) : 0);
            }
            const bool in_pool = at != nullptr && *at < pool.size();
            if (in_pool && pool[*at] == own) continue;
            out.push_back({r, table.records[r].owner, at != nullptr ? *at : kPoolIndexUnset, pool.size(), std::move(own),
                           in_pool ? pool[*at] : PoolEntry{}});
        }
    }
    return Result<Out>(std::move(out));
}

namespace {

ResourceNameHash state_name(const CrEmitter& emitter) {
    return static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(emitter.type_name)));
}

u64 word_at(const model::OpaqueBody& body, std::size_t index) {
    u64 value = 0;
    std::memcpy(&value, body.fields[index].bytes.data(), 8);
    return value;
}

model::FieldSplice word_splice(u32 field_id, u64 before, u64 after) {
    model::FieldSplice splice;
    splice.field_id = field_id;
    splice.erased.resize(8);
    splice.inserted.resize(8);
    std::memcpy(splice.erased.data(), &before, 8);
    std::memcpy(splice.inserted.data(), &after, 8);
    return splice;
}

ProducerResult fall_back(std::string reason) {
    ProducerResult out;
    out.fallback = std::move(reason);
    return out;
}

const model::FieldValue* row_value(const RowFields& row, FieldId id) {
    const auto it = std::ranges::find(row, id, &std::pair<FieldId, model::FieldValue>::first);
    return it == row.end() ? nullptr : &it->second;
}

}  // namespace

ProducerResult capacity_edits(const CrEmitter& emitter, const model::OpaqueBody* state, u64 rows_now, u64 rows_after,
                              bool repool_follows) {
    if (state == nullptr || rows_after <= rows_now) return {};
    const registry::CrLayout* layout = layout_of(emitter);
    if (layout == nullptr) return fall_back("capacity_no_layout");
    const std::size_t slot_words = layout->slots.size() * 4;
    if (state->fields.size() < slot_words) return fall_back("capacity_state_noncanonical");
    for (std::size_t i = 0; i < slot_words; ++i) {
        if (static_cast<u32>(state->fields[i].id) != i || state->fields[i].bytes.size() != 8) {
            return fall_back("capacity_state_noncanonical");
        }
    }
    const bool skip_independent = repool_follows && !pooled_indices(emitter).empty();
    const auto words = [](u64 rows) { return (rows + 63) / 64; };
    model::BodyPatch patch;
    for (std::size_t s = 0; s < layout->slots.size(); ++s) {
        if (skip_independent && layout->slots[s].role == registry::SlotRole::Independent) continue;
        const u32 id = static_cast<u32>(s * 4);
        const u64 capacity = word_at(*state, id);
        u64 grown = capacity;
        if (capacity >= rows_now && capacity < rows_after) {
            grown = rows_after;
        } else if (!perf::mutant("cr_capacity_skip_bitmap") && capacity >= words(rows_now) && capacity < words(rows_after)) {
            grown = words(rows_after);
        }
        if (grown == capacity) continue;
        patch.field_splices.push_back(word_splice(id, capacity, grown));
        patch.sizes_before.push_back({id, 8});
    }
    if (patch.field_splices.empty()) return {};
    // the legacy producer re-encodes the whole body; editing words in place equals that only on its own form
    if (!is_canonical_table_state(*layout, *state, emitter.layout)) return fall_back("capacity_state_noncanonical");
    patch.kind = model::ResourceKind::Opaque;
    patch.name = state_name(emitter);
    patch.native = true;
    ProducerResult out;
    out.patches.push_back(std::move(patch));
    return out;
}

ProducerResult repool_fast(const CrEmitter& emitter, const model::OpaqueBody* state, std::span<RowFields* const> entering,
                           std::span<const RowFields* const> leaving, const PoolRefs& refs) {
    const std::vector<PooledIndex> pooled = pooled_indices(emitter);
    if (pooled.empty()) return {};
    if (state == nullptr) return fall_back("repool_no_state");
    const registry::CrLayout* layout = layout_of(emitter);
    if (!is_canonical_table_state(*layout, *state, emitter.layout)) return fall_back("repool_state_noncanonical");
    const std::optional<std::vector<IndependentSpan>> spans = independent_spans(*layout, *state);
    if (!spans) return fall_back("repool_state_tail");
    // the legacy repool writes every Independent slot dense, in the header and in its descriptor; stock
    // tables reserve spare capacity, so the first repool after a load shrinks those two words
    model::BodyPatch densify;
    const auto make_dense = [&](std::size_t word, u64 rows) {
        const u64 capacity = word_at(*state, word);
        if (capacity == rows) return;
        densify.field_splices.push_back(word_splice(static_cast<u32>(word), capacity, rows));
        densify.sizes_before.push_back({static_cast<u32>(word), 8});
    };
    // two passes keep the splices in field order: every slot word precedes every descriptor
    for (const IndependentSpan& span : *spans) make_dense(span.slot * 4, span.rows);
    for (const IndependentSpan& span : *spans) make_dense(span.header + 1, span.rows);

    std::vector<std::pair<model::FieldValue*, u32>> rewrites;
    for (const PooledIndex& p : pooled) {
        if (p.pool >= spans->size()) return fall_back("repool_pool_shape");
        const IndependentSpan&       span = (*spans)[p.pool];
        const std::size_t            width = span.fields_per_row;
        const registry::ElementSpec& element = layout->elements[layout->slots[span.slot].element];
        if (width == 0 || p.key.size() != width) return fall_back("repool_pool_shape");
        for (const registry::FieldSpec& f : element.fields) {
            if (f.kind != registry::ValueKind::Sym) return fall_back("repool_pool_shape");
        }
        if (span.rows >= kPoolIndexUnset) return fall_back("repool_pool_full");
        const auto leaf = [&](u64 row, std::size_t k) { return word_at(*state, span.first_row + row * width + k); };
        // -1, 0, 1: pool row against `key`, field by field as signed 64-bit values (pool_less)
        const auto compare = [&](u64 row, const PoolEntry& key) {
            for (std::size_t k = 0; k < width; ++k) {
                const u64 have = leaf(row, k);
                if (have != key[k]) return signed64_less(have, key[k]) ? -1 : 1;
            }
            return 0;
        };
        for (u64 row = 1; row < span.rows; ++row) {
            std::size_t k = 0;
            while (k < width && leaf(row - 1, k) == leaf(row, k)) ++k;
            if (k == width || !signed64_less(leaf(row - 1, k), leaf(row, k))) return fall_back("repool_pool_unsorted");
        }
        const auto place = [&](const PoolEntry& key) -> std::optional<u32> {
            u64 lo = 0, hi = span.rows;
            while (lo < hi) {
                const u64 mid = lo + (hi - lo) / 2;
                if (compare(mid, key) < 0) lo = mid + 1;
                else hi = mid;
            }
            if (lo == span.rows || compare(lo, key) != 0) return std::nullopt;
            return static_cast<u32>(lo);
        };
        // The row's entry as codecs::repool reads it; `unset` for an index the pool does not hold.
        const auto key_of = [&](const RowFields& row, bool& unset) -> std::optional<PoolEntry> {
            unset = false;
            const model::FieldValue* index = row_value(row, p.index);
            const u32* at = index != nullptr ? std::get_if<u32>(&index->v) : nullptr;
            if (at == nullptr) return std::nullopt;
            if (p.unset && *at == *p.unset) {
                unset = true;
                return std::nullopt;
            }
            PoolEntry key;
            for (const FieldId id : p.key) {
                const model::FieldValue* v = row_value(row, id);
                const auto* sym = v != nullptr ? std::get_if<Symbol64>(&v->v) : nullptr;
                if (sym == nullptr) return std::nullopt;
                key.push_back(static_cast<u64>(*sym));
            }
            return key;
        };

        std::map<PoolEntry, i64> net;
        for (RowFields* row : entering) {
            bool unset = false;
            const std::optional<PoolEntry> key = key_of(*row, unset);
            if (unset) continue;
            if (!key) return fall_back("repool_row_unpooled");
            const std::optional<u32> at = place(*key);
            if (!at) return fall_back("repool_key_set_changed");
            // a pooled entry no row holds: the pools and the rows disagree, which only the legacy repool repairs
            if (refs(p.pool, *key) == 0) return fall_back("repool_refs_out_of_step");
            ++net[*key];
            const auto index = std::ranges::find(*row, p.index, &std::pair<FieldId, model::FieldValue>::first);
            rewrites.emplace_back(&index->second, *at);
        }
        if (perf::mutant("repool_ignore_leaving")) continue;
        for (const RowFields* row : leaving) {
            bool unset = false;
            if (const std::optional<PoolEntry> key = key_of(*row, unset)) --net[*key];
        }
        for (const auto& [key, delta] : net) {
            if (delta >= 0) continue;
            const i64 left = static_cast<i64>(refs(p.pool, key)) + delta;
            if (left < 0 || !place(key)) return fall_back("repool_refs_out_of_step");
            if (left == 0) return fall_back("repool_key_set_changed");
        }
    }
    for (const auto& [value, at] : rewrites) value->v = at;
    if (densify.field_splices.empty()) return {};
    densify.kind = model::ResourceKind::Opaque;
    densify.name = state_name(emitter);
    densify.native = true;
    ProducerResult out;
    out.patches.push_back(std::move(densify));
    return out;
}

}  // namespace echo::codecs
