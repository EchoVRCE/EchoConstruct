#include <echo/codecs/placement_model.hpp>
#include <echo/foundation/work_counters.hpp>

#include <echo/codecs/emitters.hpp>
#include <echo/codecs/splice_builder.hpp>
#include <echo/codecs/static_instance_resource.hpp>
#include <echo/document-model/document.hpp>
#include <echo/document-model/nested_access.hpp>
#include <echo/document-model/nested_edit.hpp>
#include <echo/spec-registry/registry.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <variant>
#include <unordered_set>

namespace echo::codecs {
namespace {

constexpr FieldId kRemainderField{1};
constexpr FieldId kPropOwnersField{2};
constexpr FieldId kLightOwnersField{3};
constexpr FieldId kImportPosesField{4};
constexpr FieldId kChartDensityField{5};
constexpr FieldId kDonorChartsField{6};
constexpr FieldId kImportTableOrderField{7};
constexpr FieldId kVolumeSourceField{8};
constexpr FieldId kRowModelsField{9};      // on the static-instance body
constexpr FieldId kImportFingerprintsField{10};
constexpr FieldId kImportDrawFingerprintsField{13};   // 11 and 12 held them while a script's stored values still counted
constexpr FieldId kImportScriptValuesField{14};

ResourceEmitter emitter_of(std::string_view type_name, std::string_view spec_name) {
    ResourceEmitter out;
    out.type_name = type_name;
    out.type = registry::type_key_of_name(type_name);
    const std::optional<SpecId> spec = registry::spec_by_name(spec_name);
    out.layout = spec.has_value() ? *spec : kNoSpec;
    return out;
}

class Writer {
public:
    template <class T>
    void put(const T& value) {
        const auto* p = reinterpret_cast<const u8*>(&value);
        bytes.insert(bytes.end(), p, p + sizeof(T));
    }
    std::vector<u8> bytes;
};

class Reader {
public:
    explicit Reader(std::span<const u8> bytes) : bytes_(bytes) {}
    template <class T>
    bool get(T& out) {
        if (bytes_.size() - cursor_ < sizeof(T)) return false;
        std::memcpy(&out, bytes_.data() + cursor_, sizeof(T));
        cursor_ += sizeof(T);
        return true;
    }
    std::size_t remaining() const { return bytes_.size() - cursor_; }

private:
    std::span<const u8> bytes_;
    std::size_t         cursor_{0};
};

std::vector<u8> encode_owners(const RowOwners& owners) {
    Writer w;
    w.put(static_cast<u32>(owners.size()));
    for (const std::vector<u64>& row : owners) {
        w.put(static_cast<u32>(row.size()));
        for (u64 nodeid : row) w.put(nodeid);
    }
    perf::counters().bytes_encoded += w.bytes.size();
    return std::move(w.bytes);
}

bool decode_owners(std::span<const u8> bytes, RowOwners& out) {
    Reader r(bytes);
    u32 rows = 0;
    if (!r.get(rows) || rows > r.remaining() / sizeof(u32)) return false;
    out.resize(rows);
    for (std::vector<u64>& row : out) {
        u32 count = 0;
        if (!r.get(count) || count > r.remaining() / sizeof(u64)) return false;
        row.resize(count);
        for (u64& nodeid : row) r.get(nodeid);
    }
    return r.remaining() == 0;
}

const model::OpaqueRawField* field_of(const model::OpaqueBody& body, FieldId id) {
    for (const model::OpaqueRawField& field : body.fields) {
        if (field.id == id) return &field;
    }
    return nullptr;
}

Diagnostic malformed(std::string_view type_name, std::string what) {
    return {Severity::Blocking, "FMT.PLACEMENT.BODY",
            "the project's " + std::string(type_name) + " model is malformed (" + what
                + "); re-import the level",
            std::string(type_name), {}};
}

}  // namespace

const ResourceEmitter& scene_emitter() noexcept {
    static const ResourceEmitter e = emitter_of("CGSceneResourceWin10", "SR-FMT-CGSCENERESOURCEWIN10");
    return e;
}

const ResourceEmitter& static_instance_emitter() noexcept {
    static const ResourceEmitter e =
        emitter_of("CGStaticInstanceResourceWin10", "SR-FMT-CGSTATICINSTANCERESOURCEWIN10");
    return e;
}

namespace {

bool decode_table_order(const std::vector<u8>& bytes, std::vector<u64>& out) {
    Reader r(bytes);
    u32 count = 0;
    if (!r.get(count) || r.remaining() != std::size_t{count} * sizeof(u64)) return false;
    out.resize(count);
    for (u64& nodeid : out) r.get(nodeid);
    return true;
}

std::vector<u8> encode_fingerprints(const std::vector<std::pair<u64, u64>>& fingerprints) {
    Writer w;
    w.put(static_cast<u32>(fingerprints.size()));
    for (const auto& [nodeid, hash] : fingerprints) {
        w.put(nodeid);
        w.put(hash);
    }
    perf::counters().bytes_encoded += w.bytes.size();
    return std::move(w.bytes);
}

bool decode_fingerprints(const std::vector<u8>& bytes, std::vector<std::pair<u64, u64>>& out) {
    Reader r(bytes);
    u32 count = 0;
    if (!r.get(count) || r.remaining() != std::size_t{count} * 2 * sizeof(u64)) return false;
    out.resize(count);
    for (auto& [nodeid, hash] : out) {
        r.get(nodeid);
        r.get(hash);
    }
    return true;
}

bool decode_import_poses(const std::vector<u8>& bytes, ImportPoses& out) {
    Reader r(bytes);
    u32 count = 0;
    constexpr std::size_t kPoseRow = sizeof(u64) + sizeof(Trs);
    if (!r.get(count) || count != r.remaining() / kPoseRow || r.remaining() % kPoseRow != 0) return false;
    out.resize(count);
    for (auto& [nodeid, pose] : out) {
        r.get(nodeid);
        r.get(pose);
    }
    return true;
}

}  // namespace

model::OpaqueBody scene_model_to_body(const ScenePlacementModel& model) {
    Writer poses;
    poses.put(static_cast<u32>(model.import_poses.size()));
    for (const auto& [nodeid, pose] : model.import_poses) {
        poses.put(nodeid);
        poses.put(pose);
    }
    model::OpaqueBody body;
    body.layout = scene_emitter().layout;
    body.fields.push_back({kRemainderField, registry::ValueKind::Bytes, model.remainder});
    body.fields.push_back({kPropOwnersField, registry::ValueKind::Bytes, encode_owners(model.prop_owners)});
    body.fields.push_back({kLightOwnersField, registry::ValueKind::Bytes, encode_owners(model.light_owners)});
    body.fields.push_back({kImportPosesField, registry::ValueKind::Bytes, std::move(poses.bytes)});
    if (!model.import_table_order.empty()) {
        Writer order;
        order.put(static_cast<u32>(model.import_table_order.size()));
        for (u64 nodeid : model.import_table_order) order.put(nodeid);
        body.fields.push_back({kImportTableOrderField, registry::ValueKind::Bytes, std::move(order.bytes)});
    }
    if (model.volume_source) {
        Writer source;
        source.put(static_cast<u32>(model.volume_source->size()));
        for (u32 row : *model.volume_source) source.put(row);
        body.fields.push_back({kVolumeSourceField, registry::ValueKind::Bytes, std::move(source.bytes)});
    }
    if (!model.import_fingerprints.empty()) {
        body.fields.push_back({kImportFingerprintsField, registry::ValueKind::Bytes, encode_fingerprints(model.import_fingerprints)});
    }
    if (!model.import_draw_fingerprints.empty()) {
        body.fields.push_back({kImportDrawFingerprintsField, registry::ValueKind::Bytes, encode_fingerprints(model.import_draw_fingerprints)});
    }
    if (model.import_script_values) {
        body.fields.push_back({kImportScriptValuesField, registry::ValueKind::Bytes, encode_fingerprints(*model.import_script_values)});
    }
    return body;
}

Result<ScenePlacementModel> scene_model_from_body(const model::OpaqueBody& body) {
    const std::string_view type_name = scene_emitter().type_name;
    const model::OpaqueRawField* remainder = field_of(body, kRemainderField);
    const model::OpaqueRawField* props = field_of(body, kPropOwnersField);
    const model::OpaqueRawField* lights = field_of(body, kLightOwnersField);
    const model::OpaqueRawField* poses = field_of(body, kImportPosesField);
    if (remainder == nullptr || props == nullptr || lights == nullptr || poses == nullptr) {
        return Result<ScenePlacementModel>({malformed(type_name, "a field is missing")});
    }
    ScenePlacementModel model;
    if (!decode_owners(props->bytes, model.prop_owners)
        || !decode_owners(lights->bytes, model.light_owners)) {
        return Result<ScenePlacementModel>({malformed(type_name, "an owner table is truncated")});
    }
    if (!decode_import_poses(poses->bytes, model.import_poses)) {
        return Result<ScenePlacementModel>({malformed(type_name, "the import pose table is truncated")});
    }
    if (const model::OpaqueRawField* order = field_of(body, kImportTableOrderField)) {
        if (!decode_table_order(order->bytes, model.import_table_order)) {
            return Result<ScenePlacementModel>({malformed(type_name, "the import table order is truncated")});
        }
    }
    if (const model::OpaqueRawField* source = field_of(body, kVolumeSourceField)) {
        Reader r(source->bytes);
        u32 count = 0;
        if (!r.get(count) || r.remaining() != std::size_t{count} * sizeof(u32)) {
            return Result<ScenePlacementModel>({malformed(type_name, "the volumetric light sources are truncated")});
        }
        model.volume_source.emplace(count);
        for (u32& row : *model.volume_source) r.get(row);
    }
    if (const model::OpaqueRawField* fingerprints = field_of(body, kImportFingerprintsField)) {
        if (!decode_fingerprints(fingerprints->bytes, model.import_fingerprints)) {
            return Result<ScenePlacementModel>({malformed(type_name, "the import fingerprints are truncated")});
        }
    }
    if (const model::OpaqueRawField* fingerprints = field_of(body, kImportDrawFingerprintsField)) {
        if (!decode_fingerprints(fingerprints->bytes, model.import_draw_fingerprints)) {
            return Result<ScenePlacementModel>({malformed(type_name, "the import draw fingerprints are truncated")});
        }
    }
    if (const model::OpaqueRawField* values = field_of(body, kImportScriptValuesField)) {
        if (!decode_fingerprints(values->bytes, model.import_script_values.emplace())) {
            return Result<ScenePlacementModel>({malformed(type_name, "the import script values are truncated")});
        }
    }
    model.remainder = remainder->bytes;
    return model;
}

Result<ImportPoses> scene_import_poses_from_body(const model::OpaqueBody& body) {
    const std::string_view type_name = scene_emitter().type_name;
    const model::OpaqueRawField* poses = field_of(body, kImportPosesField);
    ImportPoses out;
    if (poses == nullptr || !decode_import_poses(poses->bytes, out)) {
        return Result<ImportPoses>({malformed(type_name, "the import pose table is missing or truncated")});
    }
    return out;
}

std::optional<std::unordered_map<u64, Trs>> import_pose_map(const model::Document& doc) {
    const auto name = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(scene_emitter().type_name)));
    for (const model::Resource& res : doc.resources) {
        if (res.kind != model::ResourceKind::Opaque || res.name != name) continue;
        const auto* body = std::get_if<model::OpaqueBody>(&res.body);
        if (body == nullptr) return std::nullopt;
        Result<ImportPoses> poses = scene_import_poses_from_body(*body);
        if (!poses.has_value()) return std::nullopt;
        std::unordered_map<u64, Trs> out;
        out.reserve(poses.value().size());
        for (const auto& [nodeid, pose] : poses.value()) out.emplace(nodeid, pose);
        return out;
    }
    return std::nullopt;
}

namespace {

class Fingerprint {
public:
    template <class T>
        requires std::is_trivially_copyable_v<T>
    void add(const T& value) { add_bytes(&value, sizeof value); }
    void add(const std::vector<u8>& bytes) {
        add(static_cast<u64>(bytes.size()));
        add_bytes(bytes.data(), bytes.size());
    }
    template <class T>
    void add(const std::optional<T>& value) {
        add(value.has_value());
        if (value) add(*value);
    }
    // Finalized, so that sums of fingerprints (orderless sets) stay well spread.
    u64 value() const noexcept {
        u64 z = hash_;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    }

private:
    void add_bytes(const void* data, std::size_t size) {
        const auto* p = static_cast<const u8*>(data);
        for (std::size_t i = 0; i < size; ++i) hash_ = (hash_ ^ p[i]) * 0x100000001B3ull;
    }
    u64 hash_{0xCBF29CE484222325ull};
};

// Hashed by object bytes: none of these has padding.
static_assert(sizeof(Trs) == 10 * sizeof(f32) && sizeof(Vec3) == 3 * sizeof(f32) && sizeof(Quat) == 4 * sizeof(f32));

u64 field_fingerprint(FieldId id, const model::FieldValue& value) {
    Fingerprint f;
    f.add(id);
    f.add(value.kind);
    f.add(static_cast<u64>(value.v.index()));
    std::visit([&f](const auto& v) { f.add(v); }, value.v);
    return f.value();
}

// The script tables a draw fingerprint leaves out. Actor, connection, asset and symbol rows still count: they can point
// a script at another object.
constexpr std::array<std::string_view, 8> kPlainScriptTables{"realdata", "real2data", "real3data",  "real4data",
                                                             "intdata",  "flagdata",  "stringdata", "soundsymdata"};

CsNameHash script_system() {
    static const CsNameHash system = system_of_type("CScriptCRWin10");
    return system;
}

// `label` as NestedAccess::labels gives it: "realdata count", "realdata[0].id".
bool in_plain_script_table(std::string_view label) {
    return std::ranges::find(kPlainScriptTables, label.substr(0, label.find_first_of(" ["))) != kPlainScriptTables.end();
}

// Orderless over the rows: a row taken away and put back stands last.
u64 script_values_fingerprint(const model::ComponentInstance& comp) {
    u64 rows = 0;
    for (const std::string_view name : kPlainScriptTables) {
        const Result<model::NestedTable> table = model::read_nested(comp, name);
        if (!table.has_value()) continue;
        for (const model::NestedRow& row : table.value().rows) {
            Fingerprint f;
            f.add(comp.instance_name);
            f.add(static_cast<u64>(rad_hash(name)));
            for (u32 i = 0; i < row.leaves.size(); ++i) f.add(field_fingerprint(FieldId{i}, row.leaves[i].second));
            rows += f.value();
        }
    }
    return rows;
}

// Where a row stands in its table, and where its model stands in the level's model list: an import puts its own rows and
// model among the others, so these move on objects nobody touched. The model itself has a field of its own.
bool is_table_place(CsNameHash system, FieldId id) {
    static const std::vector<PooledIndex> model_lists = [] {
        const CrEmitter* emitter = cr_emitter_for_system(static_instance_system());
        return emitter == nullptr ? std::vector<PooledIndex>{} : pooled_indices(*emitter);
    }();
    return id == slot_field() || (system == static_instance_system() && std::ranges::find(model_lists, id, &PooledIndex::index) != model_lists.end());
}

u64 component_fingerprint(const model::ComponentInstance& comp, bool draw_only) {
    // Empty when the tables can't be told apart; then every value counts.
    const std::vector<std::string> labels = draw_only && comp.system == script_system() ? model::NestedAccess::labels(comp) : std::vector<std::string>{};
    static const model::FieldValue kNoneReference{registry::ValueKind::Sym, static_cast<Symbol64>(~u64{0})};
    const CrEmitter* emitter = nullptr;
    bool             emitter_looked_up = false;
    u64              fields = 0;
    for (const auto& [id, value] : comp.fields) {
        if (draw_only && is_table_place(comp.system, id)) continue;
        const u32 nested = static_cast<u32>(id) - static_cast<u32>(registry::kFieldNestedBase);
        const std::string* label = id >= registry::kFieldNestedBase && nested < labels.size() ? &labels[nested] : nullptr;
        if (label != nullptr && in_plain_script_table(*label)) continue;
        const Symbol64* name = std::get_if<Symbol64>(&value.v);
        if (name != nullptr && static_cast<u64>(*name) == 0 && !emitter_looked_up) {
            emitter = cr_emitter_for_system(comp.system);
            emitter_looked_up = true;
        }
        const bool none = emitter != nullptr && reads_as_none_reference(*emitter, id, value);
        const model::FieldValue& counted = none ? kNoneReference : value;
        if (label == nullptr) {
            fields += field_fingerprint(id, counted);
            continue;
        }
        // A nested value's id moves when a table before it gains a row; its label doesn't.
        Fingerprint nested_field;
        nested_field.add(static_cast<u64>(rad_hash(*label)));
        nested_field.add(field_fingerprint(FieldId{}, counted));
        fields += nested_field.value();
    }
    Fingerprint f;
    f.add(comp.system);
    f.add(comp.instance_name);
    f.add(fields);
    return f.value();
}

u64 actor_fingerprint(const model::Actor& actor, u64 parent_nodeid, bool draw_only) {
    Fingerprint f;
    f.add(actor.visible);
    f.add(actor.parent.has_value());
    f.add(parent_nodeid);
    u64 components = 0;
    for (const model::ComponentInstance& comp : actor.components) components += component_fingerprint(comp, draw_only);
    f.add(components);
    f.add(static_cast<u64>(actor.scene_rows.size()));
    for (const model::ScenePropRow& row : actor.scene_rows) {
        f.add(row.table);
        f.add(row.bytes);
        f.add(row.owner_offset);
        f.add(row.pose_offset);
    }
    f.add(actor.scene_node.has_value());
    if (const std::optional<model::SceneNode>& node = actor.scene_node) {
        f.add(node->names);
        f.add(node->w0);
        f.add(node->w8);
        f.add(node->w52);
        f.add(node->has_w48);
        f.add(node->w48_stock);
        f.add(node->ref_pose);
        f.add(node->owned_shapes);
        f.add(static_cast<u64>(node->shapes.size()));
        for (const model::SceneShape& shape : node->shapes) {
            f.add(shape.key);
            f.add(shape.map1_key);
            f.add(shape.node_type);
            f.add(shape.names);
            f.add(shape.geometry);
            f.add(shape.shape_list_entry);
            f.add(shape.map1_position);
        }
    }
    return f.value();
}

const model::OpaqueBody* scene_body(const model::Document& doc) {
    const auto name = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(scene_emitter().type_name)));
    for (const model::Resource& res : doc.resources) {
        if (res.kind == model::ResourceKind::Opaque && res.name == name) return std::get_if<model::OpaqueBody>(&res.body);
    }
    return nullptr;
}

}  // namespace

namespace {

std::unordered_map<u64, u64> fingerprints_of(const model::Document& doc, bool draw_only) {
    std::unordered_map<u32, u64> nodeid_of;
    nodeid_of.reserve(doc.actors.size());
    for (const model::Actor& actor : doc.actors) nodeid_of.emplace(static_cast<u32>(actor.id), static_cast<u64>(actor.nodeid));
    std::unordered_map<u64, u64> out;
    out.reserve(doc.actors.size());
    for (const model::Actor& actor : doc.actors) {
        u64 parent = 0;
        if (actor.parent) {
            const auto it = nodeid_of.find(static_cast<u32>(*actor.parent));
            parent = it == nodeid_of.end() ? ~u64{0} : it->second;
        }
        out.emplace(static_cast<u64>(actor.nodeid), actor_fingerprint(actor, parent, draw_only));
    }
    return out;
}

std::vector<std::pair<u64, u64>> sorted_pairs(const std::unordered_map<u64, u64>& map) {
    std::vector<std::pair<u64, u64>> sorted(map.begin(), map.end());
    std::sort(sorted.begin(), sorted.end());
    return sorted;
}

std::optional<std::unordered_map<u64, u64>> recorded_map(const model::Document& doc, FieldId id) {
    const model::OpaqueBody* body = scene_body(doc);
    const model::OpaqueRawField* field = body == nullptr ? nullptr : field_of(*body, id);
    std::vector<std::pair<u64, u64>> recorded;
    if (field == nullptr || !decode_fingerprints(field->bytes, recorded)) return std::nullopt;
    return std::unordered_map<u64, u64>(recorded.begin(), recorded.end());
}

}  // namespace

std::unordered_map<u64, u64> actor_fingerprints(const model::Document& doc) { return fingerprints_of(doc, false); }
std::unordered_map<u64, u64> actor_draw_fingerprints(const model::Document& doc) { return fingerprints_of(doc, true); }

std::unordered_map<u64, u64> actor_script_values(const model::Document& doc) {
    std::unordered_map<u64, u64> out;
    for (const model::Actor& actor : doc.actors) {
        u64 values = 0;
        for (const model::ComponentInstance& comp : actor.components)
            if (comp.system == script_system()) values += script_values_fingerprint(comp);
        if (values != 0) out.emplace(static_cast<u64>(actor.nodeid), values);
    }
    return out;
}

namespace {

bool store_import_fingerprints(model::Document& doc, const std::unordered_map<u64, u64>& full, const std::unordered_map<u64, u64>& draw,
                               const std::unordered_map<u64, u64>& script_values) {
    const auto name = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(scene_emitter().type_name)));
    model::OpaqueBody* body = nullptr;
    for (model::Resource& res : doc.resources) {
        if (res.kind == model::ResourceKind::Opaque && res.name == name) body = std::get_if<model::OpaqueBody>(&res.body);
    }
    if (body == nullptr) return false;
    std::erase_if(body->fields, [](const model::OpaqueRawField& f) {
        return f.id == kImportFingerprintsField || f.id == kImportDrawFingerprintsField || f.id == kImportScriptValuesField;
    });
    body->fields.push_back({kImportFingerprintsField, registry::ValueKind::Bytes, encode_fingerprints(sorted_pairs(full))});
    body->fields.push_back({kImportDrawFingerprintsField, registry::ValueKind::Bytes, encode_fingerprints(sorted_pairs(draw))});
    body->fields.push_back({kImportScriptValuesField, registry::ValueKind::Bytes, encode_fingerprints(sorted_pairs(script_values))});
    return true;
}

}  // namespace

bool record_import_fingerprints(model::Document& doc) {
    return store_import_fingerprints(doc, actor_fingerprints(doc), actor_draw_fingerprints(doc), actor_script_values(doc));
}

std::optional<u64> script_asset_of(const model::ComponentInstance& comp) {
    static const std::optional<FieldId> asset = record_field_id(script_system(), "scriptasset");
    if (comp.system != script_system() || !asset) return std::nullopt;
    for (const auto& [field, value] : comp.fields) {
        if (field != *asset) continue;
        if (const auto* symbol = std::get_if<Symbol64>(&value.v)) return static_cast<u64>(*symbol);
        if (const auto* number = std::get_if<u64>(&value.v)) return *number;
    }
    return std::nullopt;
}

model::Document actors_without_scripts(const model::Document& doc, const std::unordered_set<u64>& assets) {
    model::Document out;
    out.actors = doc.actors;
    for (model::Actor& actor : out.actors) {
        std::erase_if(actor.components, [&](const model::ComponentInstance& comp) {
            const std::optional<u64> asset = script_asset_of(comp);
            return asset && assets.contains(*asset);
        });
    }
    return out;
}

bool follow_import_fingerprints(model::Document& exported, const model::Document& source, const std::unordered_set<u64>& left_out) {
    if (!left_out.empty()) {
        // Compared without those rows, and recorded without them, which is how the visibility build compares again.
        model::Document plain = actors_without_scripts(source, left_out), written = actors_without_scripts(exported, left_out);
        plain.resources = source.resources;
        written.resources = std::move(exported.resources);
        const bool followed = follow_import_fingerprints(written, plain);
        exported.resources = std::move(written.resources);
        return followed;
    }
    using Map = std::unordered_map<u64, u64>;
    const std::optional<Map> full = import_fingerprint_map(source), draw = import_draw_fingerprint_map(source), values = import_script_value_map(source);
    if (!full || !draw || !values) return false;
    const auto followed = [](Map record, const Map& before, const Map& after) {
        const auto same = [](const Map& a, const Map& b, u64 id) {
            const auto in_a = a.find(id), in_b = b.find(id);
            return (in_a != a.end()) == (in_b != b.end()) && (in_a == a.end() || in_a->second == in_b->second);
        };
        const Map imported = record;
        for (const auto& [id, hash] : after)
            if (same(imported, before, id)) record.insert_or_assign(id, hash);
        for (const auto& [id, hash] : before)
            if (!after.contains(id) && same(imported, before, id)) record.erase(id);
        return record;
    };
    return store_import_fingerprints(exported, followed(*full, actor_fingerprints(source), actor_fingerprints(exported)),
                                     followed(*draw, actor_draw_fingerprints(source), actor_draw_fingerprints(exported)),
                                     followed(*values, actor_script_values(source), actor_script_values(exported)));
}

std::optional<std::unordered_map<u64, u64>> import_fingerprint_map(const model::Document& doc) {
    return recorded_map(doc, kImportFingerprintsField);
}

std::optional<std::unordered_map<u64, u64>> import_draw_fingerprint_map(const model::Document& doc) {
    return recorded_map(doc, kImportDrawFingerprintsField);
}

std::optional<std::unordered_map<u64, u64>> import_script_value_map(const model::Document& doc) {
    return recorded_map(doc, kImportScriptValuesField);
}

void take_import_draw_fingerprints(model::Document& doc, model::Document as_imported, const std::unordered_set<CsNameHash>& carried_systems) {
    if (!carried_systems.empty()) {
        for (model::Actor& actor : as_imported.actors)
            std::erase_if(actor.components, [&](const model::ComponentInstance& comp) { return carried_systems.contains(comp.system); });
        record_import_fingerprints(as_imported);
    }
    const auto name = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(scene_emitter().type_name)));
    const std::optional<std::unordered_map<u64, u64>> recorded = import_fingerprint_map(doc), full = import_fingerprint_map(as_imported),
                                                      draw = import_draw_fingerprint_map(as_imported), values = import_script_value_map(as_imported);
    if (!recorded || !full || !draw || !values) return;
    std::unordered_map<u64, u64> taken, taken_values;
    for (const auto& [nodeid, fingerprint] : *recorded) {
        const auto was = full->find(nodeid);
        const auto drawn = draw->find(nodeid);
        constexpr u64 kUnknown = 0;   // matches no object, so this one still counts as edited
        const bool known = was != full->end() && drawn != draw->end() && was->second == fingerprint;
        taken.emplace(nodeid, known ? drawn->second : kUnknown);
        if (const auto held = values->find(nodeid); known && held != values->end()) taken_values.insert(*held);
    }
    for (model::Resource& res : doc.resources) {
        auto* body = res.kind == model::ResourceKind::Opaque && res.name == name ? std::get_if<model::OpaqueBody>(&res.body) : nullptr;
        if (body == nullptr) continue;
        std::erase_if(body->fields, [](const model::OpaqueRawField& f) { return f.id == kImportDrawFingerprintsField || f.id == kImportScriptValuesField; });
        body->fields.push_back({kImportDrawFingerprintsField, registry::ValueKind::Bytes, encode_fingerprints(sorted_pairs(taken))});
        body->fields.push_back({kImportScriptValuesField, registry::ValueKind::Bytes, encode_fingerprints(sorted_pairs(taken_values))});
    }
}

std::unordered_map<u64, u32> import_actor_slots(const model::Document& doc) {
    std::unordered_map<u64, u32> out;
    const auto name = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(scene_emitter().type_name)));
    for (const model::Resource& res : doc.resources) {
        if (res.kind != model::ResourceKind::Opaque || res.name != name) continue;
        const auto* body = std::get_if<model::OpaqueBody>(&res.body);
        const model::OpaqueRawField* field = body == nullptr ? nullptr : field_of(*body, kImportTableOrderField);
        std::vector<u64> order;
        if (field == nullptr || !decode_table_order(field->bytes, order)) return out;
        out.reserve(order.size());
        for (u32 slot = 0; slot < order.size(); ++slot) out.emplace(order[slot], slot);
        return out;
    }
    return out;
}

const ResourceEmitter& lightmap_uv_emitter() noexcept {
    static const ResourceEmitter e = [] {
        ResourceEmitter out = emitter_of("0xDD3FF9850E4EED35", "SR-FMT-0XDD3FF9850E4EED35");
        out.type = ResourceTypeHash{0xDD3FF9850E4EED35ull};
        return out;
    }();
    return e;
}

model::OpaqueBody lightmap_uv_model_to_body(std::vector<u8> pool) {
    model::OpaqueBody body;
    body.layout = lightmap_uv_emitter().layout;
    body.fields.push_back({kRemainderField, registry::ValueKind::Bytes, std::move(pool)});
    return body;
}

Result<std::vector<u8>> lightmap_uv_model_from_body(const model::OpaqueBody& body) {
    const model::OpaqueRawField* bytes = field_of(body, kRemainderField);
    if (bytes == nullptr || bytes->bytes.size() % kLightmapUvBytes != 0) {
        return Result<std::vector<u8>>({malformed(lightmap_uv_emitter().type_name, "the pool bytes are missing or torn")});
    }
    return bytes->bytes;
}

model::OpaqueBody lightmap_uv_body_with_pool(model::OpaqueBody body, std::vector<u8> pool) {
    for (model::OpaqueRawField& field : body.fields) {
        if (field.id == kRemainderField) {
            field.bytes = std::move(pool);
            return body;
        }
    }
    body.fields.push_back({kRemainderField, registry::ValueKind::Bytes, std::move(pool)});
    return body;
}

Result<std::optional<ChartDensity>> recorded_chart_density(const model::OpaqueBody& body) {
    using R = Result<std::optional<ChartDensity>>;
    const model::OpaqueRawField* field = field_of(body, kChartDensityField);
    if (field == nullptr) return std::optional<ChartDensity>{};
    ChartDensity d;
    if (field->bytes.size() != sizeof d.texels_per_metre + sizeof d.pad_texels) {
        return R({malformed(lightmap_uv_emitter().type_name, "the chart density is torn")});
    }
    std::memcpy(&d.texels_per_metre, field->bytes.data(), sizeof d.texels_per_metre);
    std::memcpy(&d.pad_texels, field->bytes.data() + sizeof d.texels_per_metre, sizeof d.pad_texels);
    if (!(d.texels_per_metre > 0.f) || !std::isfinite(d.texels_per_metre)) {
        return R({malformed(lightmap_uv_emitter().type_name, "the chart density is not positive")});
    }
    return std::optional<ChartDensity>(d);
}

Status record_chart_density(model::Document& doc, ChartDensity d) {
    const auto name = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(lightmap_uv_emitter().type_name)));
    for (model::Resource& res : doc.resources) {
        auto* body = res.kind == model::ResourceKind::Opaque && res.name == name ? std::get_if<model::OpaqueBody>(&res.body) : nullptr;
        if (body == nullptr) continue;
        std::vector<u8> bytes(sizeof d.texels_per_metre + sizeof d.pad_texels);
        std::memcpy(bytes.data(), &d.texels_per_metre, sizeof d.texels_per_metre);
        std::memcpy(bytes.data() + sizeof d.texels_per_metre, &d.pad_texels, sizeof d.pad_texels);
        std::erase_if(body->fields, [](const model::OpaqueRawField& f) { return f.id == kChartDensityField; });
        body->fields.push_back({kChartDensityField, registry::ValueKind::Bytes, std::move(bytes)});
        return Status{};
    }
    return Status({{Severity::Blocking, "BAKE.CHART.NO_POOL", "The level has no lightmap UV pool to record its chart density beside.",
                    std::string(lightmap_uv_emitter().type_name), {}}});
}

Result<DonorCharts> recorded_donor_charts(const model::OpaqueBody& body) {
    const model::OpaqueRawField* field = field_of(body, kDonorChartsField);
    if (field == nullptr) return DonorCharts{};
    Reader r(field->bytes);
    u32 count = 0;
    DonorCharts charts;
    bool ok = r.get(count) && count <= r.remaining() / (sizeof(u64) + sizeof(u32));
    for (u32 i = 0; ok && i < count; ++i) {
        u64 key = 0;
        u32 uvs = 0;
        ok = r.get(key) && r.get(uvs) && uvs <= r.remaining() / sizeof(u32);
        if (!ok) break;
        std::vector<u32>& chart = charts[key];
        chart.resize(uvs);
        for (u32& uv : chart) r.get(uv);
    }
    if (!ok || r.remaining() != 0 || charts.size() != count) {
        return Result<DonorCharts>({malformed(lightmap_uv_emitter().type_name, "the donor charts are torn")});
    }
    return charts;
}

model::OpaqueBody lightmap_uv_body_with_donor_charts(model::OpaqueBody body, const DonorCharts& charts) {
    std::erase_if(body.fields, [](const model::OpaqueRawField& f) { return f.id == kDonorChartsField; });
    if (charts.empty()) return body;
    std::vector<u64> keys;
    keys.reserve(charts.size());
    for (const auto& entry : charts) keys.push_back(entry.first);
    std::sort(keys.begin(), keys.end());   // the body's bytes do not depend on the map's order
    Writer w;
    w.put(static_cast<u32>(keys.size()));
    for (const u64 key : keys) {
        const std::vector<u32>& chart = charts.at(key);
        w.put(key);
        w.put(static_cast<u32>(chart.size()));
        for (const u32 uv : chart) w.put(uv);
    }
    body.fields.push_back({kDonorChartsField, registry::ValueKind::Bytes, std::move(w.bytes)});
    return body;
}

Result<std::vector<u32>> lightmap_uvs_from_body(const model::OpaqueBody& body) {
    Result<std::vector<u8>> bytes = lightmap_uv_model_from_body(body);
    if (!bytes.has_value()) return Result<std::vector<u32>>(std::vector<Diagnostic>(bytes.diagnostics().begin(), bytes.diagnostics().end()));
    std::vector<u32> uvs(bytes.value().size() / kLightmapUvBytes);
    if (!uvs.empty()) std::memcpy(uvs.data(), bytes.value().data(), bytes.value().size());
    return uvs;
}

std::vector<u8> encode_lightmap_uv_pool(std::span<const u32> uvs) {
    std::vector<u8> bytes(uvs.size() * kLightmapUvBytes);
    if (!uvs.empty()) std::memcpy(bytes.data(), uvs.data(), bytes.size());
    perf::counters().bytes_encoded += bytes.size();
    return bytes;
}

model::OpaqueBody static_instance_model_to_body(std::vector<u8> stock_bytes) {
    model::OpaqueBody body;
    body.layout = static_instance_emitter().layout;
    body.fields.push_back({kRemainderField, registry::ValueKind::Bytes, std::move(stock_bytes)});
    return body;
}

Result<std::vector<u8>> static_instance_model_from_body(const model::OpaqueBody& body) {
    const model::OpaqueRawField* bytes = field_of(body, kRemainderField);
    if (bytes == nullptr) {
        return Result<std::vector<u8>>(
            {malformed(static_instance_emitter().type_name, "the file bytes are missing")});
    }
    return bytes->bytes;
}

void grow_capacity_to_rows(const CrEmitter& emitter, CrTable& table) {
    const registry::CrLayout* layout = registry::cr_layout_for_type(emitter.type);
    if (layout == nullptr || layout->slots.size() != table.slots.size()) return;
    const u64 rows = table.records.size();
    for (std::size_t s = 0; s < layout->slots.size(); ++s) {
        const registry::SlotRole role = layout->slots[s].role;
        if (role == registry::SlotRole::Independent) continue;
        const u64 needed = role == registry::SlotRole::Bitmap ? (rows + 63) / 64 : rows;
        table.slots[s].capacity = std::max(table.slots[s].capacity, needed);
    }
}

std::optional<FieldId> record_field_id(CsNameHash system, std::string_view field_name) noexcept {
    const registry::CrLayout* layout = registry::cr_layout_for_system(system);
    if (layout == nullptr || layout->record == nullptr) return std::nullopt;
    for (const registry::FieldSpec& field : layout->record->fields) {
        if (field.name == field_name) return field.id;
    }
    return std::nullopt;
}

namespace {

// Uncut ModelEdits by key -> their root: they keep every row and vertex count, so the root's rows fit them.
std::unordered_map<u64, u64> uncut_roots(const model::Document& doc) {
    std::unordered_map<u64, u64> roots;
    for (const model::Resource& r : doc.resources) {
        if (r.kind != model::ResourceKind::ModelEdit) continue;
        const auto* edit = std::get_if<model::ModelEditBody>(&r.body);
        if (edit != nullptr && edit->kept.empty() && edit->lod_bands.empty()) roots.emplace(static_cast<u64>(r.name), static_cast<u64>(edit->base));
    }
    return roots;
}

u64 canonical(const std::unordered_map<u64, u64>& roots, u64 model) {
    const auto root = roots.find(model);
    return root != roots.end() ? root->second : model;
}

}  // namespace

u64 lightmap_model(const model::Document& doc, u64 model) { return canonical(uncut_roots(doc), model); }

namespace {

const model::OpaqueBody* static_instance_body(const model::Document& doc) {
    for (const model::Resource& r : doc.resources) {
        const auto* body = r.kind == model::ResourceKind::Opaque ? std::get_if<model::OpaqueBody>(&r.body) : nullptr;
        if (body != nullptr && body->layout == static_instance_emitter().layout) return body;
    }
    return nullptr;
}

}  // namespace

Result<RowModels> recorded_row_models(const model::OpaqueBody& body) {
    const model::OpaqueRawField* field = field_of(body, kRowModelsField);
    if (field == nullptr) return RowModels{};
    Reader r(field->bytes);
    u32 count = 0;
    bool ok = r.get(count) && count <= r.remaining() / (2 * sizeof(u64));
    RowModels models;
    for (u32 i = 0; ok && i < count; ++i) {
        u64 actor = 0, model = 0;
        ok = r.get(actor) && r.get(model) && models.emplace(actor, model).second;
    }
    if (!ok || r.remaining() != 0) {
        return Result<RowModels>({malformed(static_instance_emitter().type_name, "the recorded row models are torn")});
    }
    return models;
}

RowModels recorded_row_models(const model::Document& doc) {
    const model::OpaqueBody* body = static_instance_body(doc);
    if (body == nullptr) return {};
    Result<RowModels> models = recorded_row_models(*body);
    // Only static_instance_body_with_row_model writes it, and it refuses a torn one, so reading torn as empty
    // cannot hide a swap an edit made.
    return models.has_value() ? std::move(models.value()) : RowModels{};
}

std::vector<u64> model_swapped_actors(const model::Document& doc) {
    std::vector<u64> swapped;
    const RowModels built_for = recorded_row_models(doc);
    const std::optional<FieldId> asset_field = record_field_id(static_instance_system(), "asset");
    if (built_for.empty() || !asset_field) return swapped;
    const std::unordered_map<u64, u64> roots = uncut_roots(doc);
    for (const model::Actor& actor : doc.actors) {
        const auto built = built_for.find(static_cast<u64>(actor.nodeid));
        if (built == built_for.end()) continue;
        for (const model::ComponentInstance& comp : actor.components) {
            if (comp.system != static_instance_system()) continue;
            for (const auto& [id, value] : comp.fields) {
                const auto* asset = id == *asset_field ? std::get_if<Symbol64>(&value.v) : nullptr;
                if (asset != nullptr && canonical(roots, static_cast<u64>(*asset)) != canonical(roots, built->second))
                    swapped.push_back(static_cast<u64>(actor.nodeid));
            }
        }
    }
    return swapped;
}

std::unordered_map<u64, u64> lightmap_row_sources(const model::Document& doc, const StaticInstanceResource& table) {
    std::unordered_map<u64, u64> sources;
    const std::unordered_map<u64, u64> roots = uncut_roots(doc);
    const CsNameHash             sim = static_instance_system();
    const std::optional<FieldId> asset_field = record_field_id(sim, "asset");
    if (!asset_field.has_value()) return sources;
    const auto field = [](const model::ComponentInstance& comp, FieldId id) -> const model::FieldValue* {
        for (const auto& [f, value] : comp.fields) {
            if (f == id) return &value;
        }
        return nullptr;
    };
    std::unordered_set<u64> has_row;
    for (const StaticInstance& row : table.instances) has_row.insert(row.actor);
    const auto baked = [&](u64 actor) { return find_lightmap_mesh(table, lightmap_mesh_key(actor, 0)) != nullptr; };
    const RowModels built_for = recorded_row_models(doc);
    const auto owns_row = [&](u64 nodeid, const Symbol64* asset) {
        if (has_row.count(nodeid) == 0) return false;
        const auto built = built_for.find(nodeid);
        return built == built_for.end() || asset == nullptr
               || canonical(roots, built->second) == canonical(roots, static_cast<u64>(*asset));
    };

    struct Placed {
        u64             nodeid;
        const Symbol64* asset;
    };
    std::vector<Placed>          placed;
    std::unordered_map<u64, u64> template_by_asset;   // asset -> the placed prop a sourceless copy takes
    for (const model::Actor* actor : model::actors_in_canonical_order(doc)) {
        for (const model::ComponentInstance& comp : actor->components) {
            if (comp.system != sim) continue;
            const model::FieldValue* asset_value = field(comp, *asset_field);
            const Placed p{static_cast<u64>(actor->nodeid), asset_value ? std::get_if<Symbol64>(&asset_value->v) : nullptr};
            placed.push_back(p);
            if (p.asset == nullptr || !owns_row(p.nodeid, p.asset)) continue;
            const auto [it, fresh] = template_by_asset.emplace(canonical(roots, static_cast<u64>(*p.asset)), p.nodeid);
            if (!fresh && !baked(it->second) && baked(p.nodeid)) it->second = p.nodeid;
        }
    }
    for (const Placed& p : placed) {
        if (owns_row(p.nodeid, p.asset)) {
            sources.emplace(p.nodeid, p.nodeid);
            continue;
        }
        if (p.asset == nullptr) continue;
        const u64 model = canonical(roots, static_cast<u64>(*p.asset));
        const auto found = template_by_asset.find(model);
        if (found != template_by_asset.end()) sources.emplace(p.nodeid, found->second);
    }
    return sources;
}

// -- carried lightmap spans (S5) ----------------------------------------------------------------------------

namespace {

constexpr FieldId kCarryRecipesField{8};
CarryFaults g_carry_faults;

bool signed_less(u64 a, u64 b) { return static_cast<i64>(a) < static_cast<i64>(b); }

u64 pick_key(VertexSource pick) { return (u64{pick.row} << 32) | pick.vertex; }

std::vector<u32> counts_of(const std::vector<std::span<const u32>>& rows) {
    std::vector<u32> counts;
    counts.reserve(rows.size());
    for (const std::span<const u32> row : rows) counts.push_back(static_cast<u32>(row.size()));
    return counts;
}

std::vector<u32> counts_of(const CarryRecipe& recipe) {
    std::vector<u32> counts;
    counts.reserve(recipe.rows.size());
    for (const std::vector<VertexSource>& row : recipe.rows) counts.push_back(static_cast<u32>(row.size()));
    return counts;
}

bool rows_fit(const std::vector<std::span<const u32>>& rows, std::span<const u32> counts) {
    if (rows.size() != counts.size()) return false;
    for (std::size_t m = 0; m < rows.size(); ++m)
        if (rows[m].size() != counts[m]) return false;
    return true;
}

// Root picks over one prop's rows: the root rows themselves, or a derived instance's rows read back
// through its recipe (every derived vertex names the root vertex it came from).
class RootUvLookup {
public:
    RootUvLookup(std::vector<std::span<const u32>> rows, const CarryRecipe* recipe) : rows_(std::move(rows)), derived_(recipe != nullptr) {
        if (!derived_) return;
        std::size_t picks = 0;
        for (const std::vector<VertexSource>& row : recipe->rows) picks += row.size();
        by_pick_.reserve(picks);
        for (std::size_t m = 0; m < recipe->rows.size() && m < rows_.size(); ++m) {
            const std::vector<VertexSource>& row = recipe->rows[m];
            for (std::size_t v = 0; v < row.size() && v < rows_[m].size(); ++v) by_pick_.emplace(pick_key(row[v]), rows_[m][v]);
        }
    }

    std::optional<u32> at(VertexSource pick) const {
        if (derived_) {
            const auto found = by_pick_.find(pick_key(pick));
            return found != by_pick_.end() ? std::optional<u32>(found->second) : std::nullopt;
        }
        if (pick.row >= rows_.size() || pick.vertex >= rows_[pick.row].size()) return std::nullopt;
        return rows_[pick.row][pick.vertex];
    }

private:
    std::vector<std::span<const u32>> rows_;
    bool                              derived_;
    std::unordered_map<u64, u32>      by_pick_;
};

std::optional<std::vector<std::vector<u32>>> remap(const RootUvLookup& lookup, const std::vector<std::vector<VertexSource>>& picks) {
    std::vector<std::vector<u32>> rows(picks.size());
    for (std::size_t m = 0; m < picks.size(); ++m) {
        rows[m].reserve(picks[m].size());
        for (VertexSource pick : picks[m]) {
            if (g_carry_faults.stock_order) pick.vertex = static_cast<u32>(rows[m].size());
            const std::optional<u32> uv = lookup.at(pick);
            if (!uv) return std::nullopt;
            rows[m].push_back(*uv);
        }
        if (g_carry_faults.borrowed_texel && !rows[m].empty()) std::fill(rows[m].begin(), rows[m].end(), rows[m].front());
    }
    return rows;
}

Diagnostic carry_refusal(std::string code, std::string message, u64 subject) {
    return {Severity::Blocking, std::move(code), std::move(message), std::to_string(subject), {}};
}

model::Resource* opaque_resource(model::Document& doc, std::string_view type_name) {
    const auto name = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(type_name)));
    for (model::Resource& r : doc.resources)
        if (r.kind == model::ResourceKind::Opaque && r.name == name && std::holds_alternative<model::OpaqueBody>(r.body)) return &r;
    return nullptr;
}

template <class T>
void append_diagnostics(std::vector<Diagnostic>& out, const Result<T>& r) {
    out.insert(out.end(), r.diagnostics().begin(), r.diagnostics().end());
}

}  // namespace

std::vector<std::span<const u32>> rows_of(const RowUvs& rows, u64 actor) {
    std::vector<std::span<const u32>> out;
    for (u32 m = 0;; ++m) {
        const auto found = rows.find(lightmap_mesh_key(actor, m));
        if (found == rows.end()) return out;
        out.push_back(found->second);
    }
}

namespace {

// The recipe's rows read from the actor's own near rows in the pool. A coarser level only draws vertices its near rows
// hold, so a bake made before the levels changed still lights the new ones. Near rows lead, one per root row.
std::optional<std::vector<std::vector<u32>>> read_from_near_rows(std::span<const std::span<const u32>> rows, const CarryRecipe& recipe) {
    std::unordered_map<u64, u32> uv_of;
    std::unordered_set<u32> read;
    const auto key = [](VertexSource pick) { return u64{pick.row} << 32 | pick.vertex; };
    for (std::size_t m = 0; m < rows.size() && m < recipe.rows.size(); ++m) {
        const std::vector<VertexSource>& picks = recipe.rows[m];
        if (picks.empty() || picks.size() != rows[m].size() || !read.insert(picks.front().row).second) break;
        for (std::size_t v = 0; v < picks.size(); ++v) uv_of.emplace(key(picks[v]), rows[m][v]);
    }
    std::vector<std::vector<u32>> out(recipe.rows.size());
    for (std::size_t m = 0; m < out.size(); ++m) {
        out[m].reserve(recipe.rows[m].size());
        for (const VertexSource pick : recipe.rows[m]) {
            const auto uv = uv_of.find(key(pick));
            if (uv == uv_of.end()) return std::nullopt;
            out[m].push_back(uv->second);
        }
    }
    return out;
}

}  // namespace

PoolCarry carry_over_pool(const RowUvs& rows, u64 actor, const CarryRecipe& recipe) {
    PoolCarry out;
    out.owner = recipe.owner;
    if (rows_fit(rows_of(rows, actor), counts_of(recipe))) {
        out.fit = PoolCarryFit::Charted;
        return out;
    }
    if (std::optional<std::vector<std::vector<u32>>> own = read_from_near_rows(rows_of(rows, actor), recipe)) {
        out.fit = PoolCarryFit::Carried;
        out.owner = actor;
        out.rows = std::move(*own);
        return out;
    }
    std::vector<std::span<const u32>> owner = rows_of(rows, recipe.owner);
    if (!rows_fit(owner, recipe.owner_counts)) return out;
    std::optional<std::vector<std::vector<u32>>> carried = remap(RootUvLookup(std::move(owner), nullptr), recipe.rows);
    if (!carried) return out;
    out.fit = PoolCarryFit::Carried;
    out.rows = std::move(*carried);
    return out;
}

namespace {

bool read_recipe_record(Reader& r, u64& actor, CarryRecipe& recipe) {
    u32 owner_rows = 0, rows = 0;
    if (!(r.get(actor) && r.get(recipe.owner) && r.get(recipe.pose) && r.get(owner_rows) && owner_rows <= r.remaining() / sizeof(u32)))
        return false;
    recipe.owner_counts.resize(owner_rows);
    for (u32& n : recipe.owner_counts) r.get(n);
    if (!(r.get(rows) && rows <= r.remaining() / sizeof(u32))) return false;
    recipe.rows.resize(rows);
    for (std::vector<VertexSource>& row : recipe.rows) {
        u32 n = 0;
        if (!(r.get(n) && n <= r.remaining() / (2 * sizeof(u32)))) return false;
        row.resize(n);
        for (VertexSource& pick : row) {
            r.get(pick.row);
            r.get(pick.vertex);
        }
    }
    return true;
}

void put_recipe_record(Writer& w, u64 actor, const CarryRecipe& recipe) {
    w.put(actor);
    w.put(recipe.owner);
    w.put(recipe.pose);
    w.put(static_cast<u32>(recipe.owner_counts.size()));
    for (const u32 n : recipe.owner_counts) w.put(n);
    w.put(static_cast<u32>(recipe.rows.size()));
    for (const std::vector<VertexSource>& row : recipe.rows) {
        w.put(static_cast<u32>(row.size()));
        for (const VertexSource pick : row) {
            w.put(pick.row);
            w.put(pick.vertex);
        }
    }
}

}  // namespace

Result<CarryRecipes> recorded_carry_recipes(const model::OpaqueBody& body) {
    const model::OpaqueRawField* field = field_of(body, kCarryRecipesField);
    if (field == nullptr) return CarryRecipes{};
    Reader r(field->bytes);
    u32 count = 0;
    CarryRecipes recipes;
    bool ok = r.get(count);
    for (u32 i = 0; ok && i < count; ++i) {
        u64 actor = 0;
        CarryRecipe recipe;
        ok = read_recipe_record(r, actor, recipe) && recipes.emplace(actor, std::move(recipe)).second;
    }
    if (!ok || r.remaining() != 0) {
        return Result<CarryRecipes>({malformed(lightmap_uv_emitter().type_name, "the carried lightmap recipes are torn")});
    }
    return recipes;
}

model::OpaqueBody lightmap_uv_body_with_carry_recipes(model::OpaqueBody body, const CarryRecipes& recipes) {
    std::erase_if(body.fields, [](const model::OpaqueRawField& f) { return f.id == kCarryRecipesField; });
    if (recipes.empty()) return body;
    std::vector<u64> actors;
    actors.reserve(recipes.size());
    for (const auto& entry : recipes) actors.push_back(entry.first);
    std::sort(actors.begin(), actors.end());   // the body's bytes do not depend on the map's order
    Writer w;
    w.put(static_cast<u32>(actors.size()));
    for (const u64 actor : actors) put_recipe_record(w, actor, recipes.at(actor));
    body.fields.push_back({kCarryRecipesField, registry::ValueKind::Bytes, std::move(w.bytes)});
    return body;
}

namespace {

// What the static-instance table and the lightmap UV pool hold, decoded.
struct CarryState {
    StaticInstanceResource table;
    std::vector<u32>       pool;
    DonorCharts            donors;
    CarryRecipes           recipes;
};

Result<CarryState> read_carry_state(const model::OpaqueBody& si_body, const model::OpaqueBody& uv_body) {
    for (const model::OpaqueBody* body : {&si_body, &uv_body})
        for (const model::OpaqueRawField& f : body->fields) perf::counters().bytes_decoded += f.bytes.size();
    Result<std::vector<u8>> table_bytes = static_instance_model_from_body(si_body);
    if (!table_bytes.has_value()) return Result<CarryState>(std::vector<Diagnostic>(table_bytes.diagnostics().begin(), table_bytes.diagnostics().end()));
    Result<StaticInstanceResource> decoded = decode_static_instance_resource(table_bytes.value());
    Result<std::vector<u32>> pool_read = lightmap_uvs_from_body(uv_body);
    Result<DonorCharts> donors_read = recorded_donor_charts(uv_body);
    Result<CarryRecipes> recipes_read = recorded_carry_recipes(uv_body);
    if (!decoded.has_value() || !pool_read.has_value() || !donors_read.has_value() || !recipes_read.has_value()) {
        std::vector<Diagnostic> d;
        append_diagnostics(d, decoded);
        append_diagnostics(d, pool_read);
        append_diagnostics(d, donors_read);
        append_diagnostics(d, recipes_read);
        return Result<CarryState>(std::move(d));
    }
    return CarryState{std::move(decoded.value()), std::move(pool_read.value()), std::move(donors_read.value()),
                      std::move(recipes_read.value())};
}

// `state` is what `si_body` and `uv_body` hold now.
Status carry_spans_into(model::OpaqueBody& si_body, model::OpaqueBody& uv_body, CarryState state, std::span<const DerivedSpan> spans) {
    StaticInstanceResource& table = state.table;
    std::vector<u32>& pool = state.pool;
    DonorCharts& donors = state.donors;
    CarryRecipes& recipes = state.recipes;

    RowUvs pool_rows, donor_rows;
    pool_rows.reserve(table.meshes.size());
    for (const StaticInstanceMesh& m : table.meshes) {
        if (u64{m.first_lightmap_vertex} + m.lightmap_vertex_count <= pool.size())
            pool_rows.emplace(m.bake_id, std::span<const u32>(pool.data() + m.first_lightmap_vertex, m.lightmap_vertex_count));
    }
    donor_rows.reserve(donors.size());
    for (const auto& [key, chart] : donors) donor_rows.emplace(key, std::span<const u32>(chart));
    std::unordered_map<u64, const StaticInstance*> instance_of;
    instance_of.reserve(table.instances.size());
    for (const StaticInstance& row : table.instances) instance_of.emplace(row.actor, &row);
    const std::unordered_set<u64> actor_set(table.actor_set.begin(), table.actor_set.end());

    // Everything is read before anything is written: the kept part is its own source.
    struct Planned {
        const DerivedSpan*                           span{};
        std::optional<CarryRecipe>                   recipe;   // none for a rowless source
        std::vector<std::vector<u32>>                uvs;
        std::optional<std::vector<std::vector<u32>>> donor;
        StaticInstance                               row;
        bool                                         new_row{};
        bool                                         in_actor_set{};
    };
    std::vector<Planned> planned;
    planned.reserve(spans.size());
    std::unordered_set<u64> carried;
    for (const DerivedSpan& d : spans) {
        if (!carried.insert(d.actor).second) {
            return Status({carry_refusal("LIGHTMAP.CARRY.TWICE", "a split names one derived instance twice", d.actor)});
        }
        const auto source_row = instance_of.find(d.source);
        if (source_row == instance_of.end()) {
            return Status({carry_refusal("LIGHTMAP.CARRY.NO_SOURCE", "the prop a split was made from has no static-instance row", d.source)});
        }
        std::vector<std::span<const u32>> source_rows = rows_of(pool_rows, d.source);
        if (source_rows.size() != lightmap_meshes_of(table, d.source).size()) {
            return Status({carry_refusal("LIGHTMAP.CARRY.TORN", "a lightmap row of the split prop addresses UVs past the pool", d.source)});
        }
        Planned p;
        p.span = &d;
        p.row = *source_row->second;
        p.new_row = !instance_of.contains(d.actor);
        p.in_actor_set = actor_set.contains(d.source) && !actor_set.contains(d.actor);
        if (!source_rows.empty()) {
            // A source cut before reads back through its own recipe while its rows are still the ones it carried.
            const auto prior = recipes.find(d.source);
            const CarryRecipe* through = prior != recipes.end() && rows_fit(source_rows, counts_of(prior->second)) ? &prior->second : nullptr;
            CarryRecipe recipe;
            recipe.owner = through ? through->owner : d.source;
            recipe.owner_counts = through ? through->owner_counts : counts_of(source_rows);
            recipe.pose = d.pose;
            recipe.rows = d.vertex_source;
            std::vector<std::span<const u32>> source_donor = rows_of(donor_rows, d.source);
            std::optional<std::vector<std::vector<u32>>> uvs = remap(RootUvLookup(std::move(source_rows), through), d.vertex_source);
            if (!uvs) {
                return Status({carry_refusal("LIGHTMAP.CARRY.PICK",
                                             "a derived vertex names a vertex the split prop's lightmap rows do not hold", d.actor)});
            }
            p.uvs = std::move(*uvs);
            if (!source_donor.empty()) {
                const CarryRecipe* donor_through = through && rows_fit(source_donor, counts_of(*through)) ? through : nullptr;
                p.donor = remap(RootUvLookup(std::move(source_donor), donor_through), d.vertex_source);
                if (!p.donor) {
                    return Status({carry_refusal("LIGHTMAP.CARRY.PICK",
                                                 "a derived vertex names a vertex the split prop's donor chart does not hold", d.actor)});
                }
            }
            p.recipe = std::move(recipe);
        }
        planned.push_back(std::move(p));
    }

    std::unordered_set<u64> stale_keys;
    for (const u64 actor : carried) {
        for (u32 m = 0; pool_rows.contains(lightmap_mesh_key(actor, m)) || find_lightmap_mesh(table, lightmap_mesh_key(actor, m)); ++m)
            stale_keys.insert(lightmap_mesh_key(actor, m));
        for (u32 m = 0; donors.erase(lightmap_mesh_key(actor, m)) != 0; ++m) {}
        recipes.erase(actor);
    }
    std::erase_if(table.meshes, [&](const StaticInstanceMesh& m) { return stale_keys.contains(m.bake_id); });
    for (Planned& p : planned) {
        const u64 actor = p.span->actor;
        for (u32 m = 0; m < p.uvs.size(); ++m) {
            table.meshes.push_back({lightmap_mesh_key(actor, m), static_cast<u32>(pool.size()), static_cast<u32>(p.uvs[m].size())});
            pool.insert(pool.end(), p.uvs[m].begin(), p.uvs[m].end());
            if (p.donor) donors[lightmap_mesh_key(actor, m)] = std::move((*p.donor)[m]);
        }
        if (p.new_row) {
            StaticInstance row = p.row;
            row.actor = actor;
            row.model_slot = static_cast<u32>(table.instances.size());   // keeps the slots a permutation; export re-slots it
            const auto at = std::upper_bound(table.instances.begin(), table.instances.end(), row,
                                             [](const StaticInstance& a, const StaticInstance& b) { return signed_less(a.actor, b.actor); });
            table.instances.insert(at, row);
        }
        if (p.in_actor_set) table.actor_set.insert(std::upper_bound(table.actor_set.begin(), table.actor_set.end(), actor, signed_less), actor);
        if (p.recipe) recipes[actor] = std::move(*p.recipe);
    }
    std::sort(table.meshes.begin(), table.meshes.end(),
              [](const StaticInstanceMesh& a, const StaticInstanceMesh& b) { return signed_less(a.bake_id, b.bake_id); });
    table.lightmap_uv_bytes = pool.size() * kLightmapUvBytes;

    Result<std::vector<u8>> encoded = encode_static_instance_resource(table);
    if (!encoded.has_value()) return Status(std::vector<Diagnostic>(encoded.diagnostics().begin(), encoded.diagnostics().end()));
    for (model::OpaqueRawField& field : si_body.fields)
        if (field.id == kRemainderField) field.bytes = std::move(encoded.value());
    uv_body = lightmap_uv_body_with_carry_recipes(
        lightmap_uv_body_with_donor_charts(lightmap_uv_body_with_pool(std::move(uv_body), encode_lightmap_uv_pool(pool)), donors), recipes);
    return Status{};
}

}  // namespace

Status carry_spans(model::Document& doc, std::span<const DerivedSpan> spans) {
    model::Resource* si_res = opaque_resource(doc, static_instance_emitter().type_name);
    model::Resource* uv_res = opaque_resource(doc, lightmap_uv_emitter().type_name);
    if (si_res == nullptr || uv_res == nullptr) {
        return Status({{Severity::Blocking, "LIGHTMAP.CARRY.NO_POOL", "the level has no static-instance table or lightmap UV pool",
                        std::string(lightmap_uv_emitter().type_name), {}}});
    }
    model::OpaqueBody& si_body = std::get<model::OpaqueBody>(si_res->body);
    model::OpaqueBody& uv_body = std::get<model::OpaqueBody>(uv_res->body);
    Result<CarryState> state = read_carry_state(si_body, uv_body);
    if (!state.has_value()) return Status(std::vector<Diagnostic>(state.diagnostics().begin(), state.diagnostics().end()));
    return carry_spans_into(si_body, uv_body, std::move(state.value()), spans);
}

// The table and pool are decoded once: the spans are planned from the same state the carry writes from.
Status give_copies_own_rows(model::Document& doc, std::span<const CopyRows> copies) {
    perf::PhaseScope phase(perf::Phase::give_copies_own_rows);
    model::Resource* si_res = opaque_resource(doc, static_instance_emitter().type_name);
    model::Resource* uv_res = opaque_resource(doc, lightmap_uv_emitter().type_name);
    if (si_res == nullptr || uv_res == nullptr || copies.empty()) return Status{};
    model::OpaqueBody& si_body = std::get<model::OpaqueBody>(si_res->body);
    model::OpaqueBody& uv_body = std::get<model::OpaqueBody>(uv_res->body);
    Result<CarryState> state = read_carry_state(si_body, uv_body);
    if (!state.has_value()) return Status(std::vector<Diagnostic>(state.diagnostics().begin(), state.diagnostics().end()));
    const StaticInstanceResource& table = state.value().table;
    const std::vector<u32>& pool = state.value().pool;
    RowUvs pool_rows;
    for (const StaticInstanceMesh& m : table.meshes) {
        if (u64{m.first_lightmap_vertex} + m.lightmap_vertex_count <= pool.size())
            pool_rows.emplace(m.bake_id, std::span<const u32>(pool.data() + m.first_lightmap_vertex, m.lightmap_vertex_count));
    }
    std::unordered_set<u64> has_row;
    for (const StaticInstance& row : table.instances) has_row.insert(row.actor);

    // An uncut source's copy picks each vertex of its rows; a cut one's reads through its recipe's root picks.
    std::vector<DerivedSpan> spans;
    for (const CopyRows& c : copies) {
        if (has_row.contains(c.copy) || !has_row.contains(c.source)) continue;
        const std::vector<std::span<const u32>> source_rows = rows_of(pool_rows, c.source);
        const auto prior = state.value().recipes.find(c.source);
        DerivedSpan span{c.copy, c.source, c.source_pose, {}};
        if (prior != state.value().recipes.end() && rows_fit(source_rows, counts_of(prior->second))) {
            span.vertex_source = prior->second.rows;
        } else {
            span.vertex_source.resize(source_rows.size());
            for (u32 m = 0; m < source_rows.size(); ++m) {
                span.vertex_source[m].reserve(source_rows[m].size());
                for (u32 v = 0; v < source_rows[m].size(); ++v) span.vertex_source[m].push_back({m, v});
            }
        }
        spans.push_back(std::move(span));
    }
    if (spans.empty()) return Status{};
    return carry_spans_into(si_body, uv_body, std::move(state.value()), spans);
}

Result<model::OpaqueBody> static_instance_body_with_row_model(model::OpaqueBody body, u64 actor, u64 built_for) {
    Result<RowModels> read = recorded_row_models(body);
    if (!read.has_value()) return Result<model::OpaqueBody>(std::vector<Diagnostic>(read.diagnostics().begin(), read.diagnostics().end()));
    if (g_carry_faults.row_model_unrecorded) return body;
    RowModels models = std::move(read.value());
    models.emplace(actor, built_for);
    std::vector<std::pair<u64, u64>> sorted(models.begin(), models.end());
    std::sort(sorted.begin(), sorted.end());   // the body's bytes do not depend on the map's order
    Writer w;
    w.put(static_cast<u32>(sorted.size()));
    for (const auto& [owner, model] : sorted) {
        w.put(owner);
        w.put(model);
    }
    std::erase_if(body.fields, [](const model::OpaqueRawField& f) { return f.id == kRowModelsField; });
    body.fields.push_back({kRowModelsField, registry::ValueKind::Bytes, std::move(w.bytes)});
    return body;
}

Result<bool> drop_carried_charts(model::OpaqueBody& uv_pool, const StaticInstanceResource& table, u64 actor) {
    Result<DonorCharts> donors_read = recorded_donor_charts(uv_pool);
    Result<CarryRecipes> recipes_read = recorded_carry_recipes(uv_pool);
    if (!donors_read.has_value() || !recipes_read.has_value()) {
        std::vector<Diagnostic> d;
        append_diagnostics(d, donors_read);
        append_diagnostics(d, recipes_read);
        return Result<bool>(std::move(d));
    }
    DonorCharts donors = std::move(donors_read.value());
    CarryRecipes recipes = std::move(recipes_read.value());
    std::unordered_set<u64> keys;
    for (u32 m = 0; find_lightmap_mesh(table, lightmap_mesh_key(actor, m)) != nullptr; ++m) keys.insert(lightmap_mesh_key(actor, m));
    const std::size_t charts = std::erase_if(donors, [&](const auto& chart) { return keys.contains(chart.first); });
    const std::size_t recipe = recipes.erase(actor);
    if (charts + recipe == 0) return false;
    uv_pool = lightmap_uv_body_with_carry_recipes(lightmap_uv_body_with_donor_charts(std::move(uv_pool), donors), recipes);
    return true;
}

namespace {

Vec3 vec_add(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3 vec_sub(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3 vec_scaled(Vec3 v, f32 s) { return {v.x * s, v.y * s, v.z * s}; }
Vec3 vec_cross(Vec3 a, Vec3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
f32  vec_length(Vec3 v) { return std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z); }

// Quaternions are unit, as every stored rotation is.
Vec3 vec_rotated(Quat q, Vec3 v) {
    const Vec3 u{q.x, q.y, q.z};
    const Vec3 t = vec_scaled(vec_cross(u, v), 2.f);
    return vec_add(vec_add(v, vec_scaled(t, q.w)), vec_cross(u, t));
}

f32 scale_ratio(f32 now, f32 ref) { return ref != 0.f ? now / ref : 1.f; }

CsNameHash cr_system_named(std::string_view type_name) {
    for (const CrEmitter& e : cr_emitters())
        if (e.type_name == type_name) return e.system;
    return CsNameHash{};
}

template <class T>
const T* bounds_value(const model::ComponentInstance& c, const std::optional<FieldId>& id) {
    if (!id) return nullptr;
    for (const auto& [field, value] : c.fields)
        if (field == *id) return std::get_if<T>(&value.v);
    return nullptr;
}

// Clears a bounds value to stock's all-zero bytes (so -0.0 counts as set); true when it was set.
template <class T>
bool clear_bounds_value(model::ComponentInstance& c, const std::optional<FieldId>& id) {
    static constexpr T zero{};
    if (!id) return false;
    for (auto& [field, value] : c.fields) {
        if (!(field == *id)) continue;
        T* v = std::get_if<T>(&value.v);
        if (v == nullptr || std::memcmp(v, &zero, sizeof(T)) == 0) return false;
        *v = zero;
        return true;
    }
    return false;
}

}  // namespace

Vec3 carry_point(const Trs& ref, const Trs& now, Vec3 p) {
    Vec3 local = vec_rotated({-ref.rot.x, -ref.rot.y, -ref.rot.z, ref.rot.w}, vec_sub(p, ref.pos));
    local = {local.x * scale_ratio(now.scale.x, ref.scale.x), local.y * scale_ratio(now.scale.y, ref.scale.y),
             local.z * scale_ratio(now.scale.z, ref.scale.z)};
    return vec_add(vec_rotated(now.rot, local), now.pos);
}

f32 largest_scale_ratio(const Trs& ref, const Trs& now) {
    return std::max({std::fabs(scale_ratio(now.scale.x, ref.scale.x)), std::fabs(scale_ratio(now.scale.y, ref.scale.y)),
                     std::fabs(scale_ratio(now.scale.z, ref.scale.z))});
}

Trs bounds_reference_pose(const std::unordered_map<u64, Trs>& import_poses, const model::Actor& actor) {
    const auto it = import_poses.find(static_cast<u64>(actor.nodeid));
    if (it != import_poses.end()) return it->second;
    static const CsNameHash transform = cr_system_named("CTransformCRWin10");
    static const std::optional<FieldId> rot_id = record_field_id(transform, "init_rotation");
    static const std::optional<FieldId> pos_id = record_field_id(transform, "init_position");
    static const std::optional<FieldId> scale_id = record_field_id(transform, "init_scale");
    for (const model::ComponentInstance& comp : actor.components) {
        if (comp.system != transform) continue;
        const Quat* rot = bounds_value<Quat>(comp, rot_id);
        const Vec3* pos = bounds_value<Vec3>(comp, pos_id);
        const Vec3* scale = bounds_value<Vec3>(comp, scale_id);
        if (rot != nullptr && pos != nullptr && scale != nullptr) return Trs{*rot, *pos, *scale};
    }
    return actor.transform;
}

std::vector<model::ComponentInstance> bounds_after_model_swap(const model::Actor& actor) {
    static const CsNameHash aabb = cr_system_named("CLevelAABBCRWin10");
    static const CsNameHash sphere = cr_system_named("CBoundingSphereCRWin10");
    static const std::optional<FieldId> lo_id = record_field_id(aabb, "box.b");
    static const std::optional<FieldId> hi_id = record_field_id(aabb, "box.t");
    static const std::optional<FieldId> x_id = record_field_id(sphere, "centerx");
    static const std::optional<FieldId> y_id = record_field_id(sphere, "centery");
    static const std::optional<FieldId> z_id = record_field_id(sphere, "centerz");
    static const std::optional<FieldId> r_id = record_field_id(sphere, "radius");
    std::vector<model::ComponentInstance> cleared;
    if (g_carry_faults.model_bounds_kept) return cleared;
    for (const model::ComponentInstance& c : actor.components) {
        if (c.system != aabb && c.system != sphere) continue;
        model::ComponentInstance next = c;
        bool changed = false;
        if (c.system == aabb) {
            changed |= clear_bounds_value<Vec3>(next, lo_id);
            changed |= clear_bounds_value<Vec3>(next, hi_id);
        } else {
            changed |= clear_bounds_value<f32>(next, x_id);
            changed |= clear_bounds_value<f32>(next, y_id);
            changed |= clear_bounds_value<f32>(next, z_id);
            changed |= clear_bounds_value<f32>(next, r_id);
        }
        if (changed) cleared.push_back(std::move(next));
    }
    return cleared;
}

bool rows_are_cloned(const model::Actor& actor) {
    if (g_carry_faults.copies_share_texels) return false;
    for (const model::ComponentInstance& comp : actor.components) {
        if (comp.system != static_instance_system()) continue;
        for (const auto& [id, value] : comp.fields)
            if (id == copied_from_field() && std::holds_alternative<u64>(value.v)) return true;
    }
    return false;
}

Result<std::size_t> give_rowless_import_pieces_rows(model::Document& doc, std::vector<ActorId>* pieces) {
    const model::Resource* si_res = opaque_resource(doc, static_instance_emitter().type_name);
    const std::optional<FieldId> asset_field = record_field_id(static_instance_system(), "asset");
    if (si_res == nullptr || opaque_resource(doc, lightmap_uv_emitter().type_name) == nullptr || !asset_field) return std::size_t{0};
    Result<std::vector<u8>> table_bytes = static_instance_model_from_body(std::get<model::OpaqueBody>(si_res->body));
    if (!table_bytes.has_value()) return Result<std::size_t>(std::vector<Diagnostic>(table_bytes.diagnostics().begin(), table_bytes.diagnostics().end()));
    Result<StaticInstanceResource> decoded = decode_static_instance_resource(table_bytes.value());
    if (!decoded.has_value()) return Result<std::size_t>(std::vector<Diagnostic>(decoded.diagnostics().begin(), decoded.diagnostics().end()));
    std::unordered_set<u64> has_row;
    for (const StaticInstance& row : decoded.value().instances) has_row.insert(row.actor);

    // Every piece cut from one import, and every copy of one, draws a mesh with the same split root.
    std::unordered_map<u64, u32> root_of_mesh;
    std::unordered_map<u32, u64> model_of_resource;
    std::unordered_map<u64, u32> submeshes_of;
    for (const model::Resource& r : doc.resources) {
        if (const auto* mesh = std::get_if<model::MeshBody>(&r.body)) {
            root_of_mesh.emplace(static_cast<u64>(r.name), static_cast<u32>(mesh->split_root.value_or(r.id)));
            model_of_resource.emplace(static_cast<u32>(r.id), static_cast<u64>(r.name));
            submeshes_of.emplace(static_cast<u64>(r.name), static_cast<u32>(mesh->submeshes.size()));
        }
    }
    std::map<u64, MeshRowFit> fits;
    std::unordered_map<u32, u64> row_holder_of_root;
    std::vector<std::pair<const model::Actor*, u32>> rowless;
    for (const model::Actor* actor : model::actors_in_canonical_order(doc)) {
        for (const model::ComponentInstance& comp : actor->components) {
            if (comp.system != static_instance_system()) continue;
            for (const auto& [id, value] : comp.fields) {
                const Symbol64* asset = id == *asset_field ? std::get_if<Symbol64>(&value.v) : nullptr;
                const auto root = asset ? root_of_mesh.find(static_cast<u64>(*asset)) : root_of_mesh.end();
                if (root == root_of_mesh.end()) continue;
                const auto root_model = model_of_resource.find(root->second);
                fits.emplace(root->first, MeshRowFit{root->first, root_model != model_of_resource.end() ? root_model->second : root->first,
                                                     submeshes_of.at(root->first)});
                if (has_row.contains(static_cast<u64>(actor->nodeid))) row_holder_of_root.emplace(root->second, static_cast<u64>(actor->nodeid));
                else rowless.emplace_back(actor, root->second);
            }
        }
    }
    std::vector<DerivedSpan> spans;
    for (const auto& [actor, root] : rowless) {
        const auto holder = row_holder_of_root.find(root);
        if (holder == row_holder_of_root.end()) continue;
        spans.push_back({static_cast<u64>(actor->nodeid), holder->second, actor->transform, {}});
        if (pieces != nullptr && (pieces->empty() || pieces->back() != actor->id)) pieces->push_back(actor->id);
    }
    if (!spans.empty()) {
        if (Status s = carry_spans(doc, spans); !s.ok()) return Result<std::size_t>(std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end()));
    }
    std::vector<MeshRowFit> fit_list;
    for (const auto& entry : fits) fit_list.push_back(entry.second);
    Result<std::size_t> fitted = fit_mesh_asset_rows(doc, fit_list);
    if (!fitted.has_value()) return fitted;
    return spans.size() + fitted.value();
}

Result<std::size_t> fit_mesh_asset_rows(model::Document& doc, std::span<const MeshRowFit> fits) {
    model::Resource* si_res = opaque_resource(doc, static_instance_emitter().type_name);
    if (si_res == nullptr || fits.empty() || g_carry_faults.mesh_rows_unfit) return std::size_t{0};
    Result<std::vector<u8>> table_bytes = static_instance_model_from_body(std::get<model::OpaqueBody>(si_res->body));
    if (!table_bytes.has_value()) return Result<std::size_t>(std::vector<Diagnostic>(table_bytes.diagnostics().begin(), table_bytes.diagnostics().end()));
    Result<StaticInstanceResource> decoded = decode_static_instance_resource(table_bytes.value());
    if (!decoded.has_value()) return Result<std::size_t>(std::vector<Diagnostic>(decoded.diagnostics().begin(), decoded.diagnostics().end()));
    StaticInstanceResource& table = decoded.value();

    const auto by_model = [](const StaticInstanceAsset& a, u64 m) { return static_cast<i64>(a.model) < static_cast<i64>(m); };
    const auto row_of = [&](u64 model) {
        const auto at = std::lower_bound(table.assets.begin(), table.assets.end(), model, by_model);
        return at != table.assets.end() && at->model == model ? at : table.assets.end();
    };
    std::size_t fitted = 0;
    for (const MeshRowFit& fit : fits) {
        if (fit.submeshes == 0) continue;
        auto row = row_of(fit.model);
        if (row != table.assets.end() && row->shaderset_row_count == fit.submeshes) continue;
        const auto from = row != table.assets.end() ? row : row_of(fit.source);
        if (from == table.assets.end() || from->shaderset_row_count == 0
            || u64{from->first_shaderset} + from->shaderset_row_count > table.shadersets.size()) continue;
        // An import's run repeats the one shaderset it was placed with, so its rows serve any submesh.
        std::vector<KeyValue64> run;
        run.reserve(fit.submeshes);
        for (u32 i = 0; i < fit.submeshes; ++i) run.push_back(table.shadersets[from->first_shaderset + std::min(i, from->shaderset_row_count - 1)]);
        u32 first = 0, old_count = 0;
        if (row != table.assets.end()) {
            first = row->first_shaderset;
            old_count = row->shaderset_row_count;
        } else {
            StaticInstanceAsset added = *from;
            added.model = fit.model;
            row = std::lower_bound(table.assets.begin(), table.assets.end(), fit.model, by_model);
            // The run sits where the asset row does, as the stock tables lay them out.
            first = row != table.assets.end() ? row->first_shaderset : static_cast<u32>(table.shadersets.size());
            row = table.assets.insert(row, added);
        }
        row->first_shaderset = first;
        row->shaderset_row_count = fit.submeshes;
        for (StaticInstanceAsset& a : table.assets) {
            if (&a != &*row && a.first_shaderset >= first + old_count) a.first_shaderset = a.first_shaderset - old_count + fit.submeshes;
        }
        table.shadersets.erase(table.shadersets.begin() + first, table.shadersets.begin() + first + old_count);
        table.shadersets.insert(table.shadersets.begin() + first, run.begin(), run.end());
        ++fitted;
    }
    if (fitted == 0) return std::size_t{0};
    Result<std::vector<u8>> bytes = encode_static_instance_resource(table);
    if (!bytes.has_value()) return Result<std::size_t>(std::vector<Diagnostic>(bytes.diagnostics().begin(), bytes.diagnostics().end()));
    si_res->body = static_instance_model_to_body(std::move(bytes.value()));
    return fitted;
}

void set_carry_faults(CarryFaults faults) noexcept { g_carry_faults = faults; }
const CarryFaults& carry_faults() noexcept { return g_carry_faults; }

namespace {

constexpr u64         kSiSlotOffset[6] = {0x000, 0x040, 0x080, 0x0C0, 0x0F8, 0x130};
constexpr u64         kSiStride[6] = {sizeof(StaticInstanceAsset), sizeof(StaticInstance), sizeof(StaticInstanceMesh),
                                      sizeof(KeyValue64),          sizeof(u64),            sizeof(KeyValue64)};
constexpr std::size_t kInstanceTable = 1, kMeshTable = 2, kActorSetTable = 4;
constexpr u64         kLightmapUvBytesWord = 0x170;
constexpr u64         kModelSlotOffset = 16;   // StaticInstance::model_slot

u64 load_u64(std::span<const u8> b, u64 at) {
    u64 v = 0;
    std::memcpy(&v, b.data() + at, sizeof v);
    return v;
}

u32 load_u32(std::span<const u8> b, u64 at) {
    u32 v = 0;
    std::memcpy(&v, b.data() + at, sizeof v);
    return v;
}

template <class T>
std::span<const u8> bytes_of(const T& v) {
    return {reinterpret_cast<const u8*>(&v), sizeof(T)};
}

u32 raw_id(FieldId id) { return static_cast<u32>(id); }

ResourceNameHash resource_name(std::string_view type_name) {
    return static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(type_name)));
}

// The six SI payloads in place, behind the header checks decode_static_instance_resource makes.
struct SiTables {
    std::span<const u8> bytes;
    u64                 count[6]{};
    u64                 payload[6]{};

    u64 key(std::size_t t, u64 row) const { return load_u64(bytes, payload[t] + row * kSiStride[t]); }
    u64 row_at(std::size_t t, u64 row) const { return payload[t] + row * kSiStride[t]; }

    u64 lower_bound(std::size_t t, u64 k) const {
        u64 lo = 0, hi = count[t];
        while (lo < hi) {
            const u64 mid = lo + (hi - lo) / 2;
            if (signed_less(key(t, mid), k)) lo = mid + 1; else hi = mid;
        }
        return lo;
    }
    u64 upper_bound(std::size_t t, u64 k) const {
        u64 lo = 0, hi = count[t];
        while (lo < hi) {
            const u64 mid = lo + (hi - lo) / 2;
            if (!signed_less(k, key(t, mid))) lo = mid + 1; else hi = mid;
        }
        return lo;
    }
    std::optional<u64> find(std::size_t t, u64 k) const {
        const u64 at = lower_bound(t, k);
        return at < count[t] && key(t, at) == k ? std::optional<u64>(at) : std::nullopt;
    }
};

std::optional<SiTables> read_si_tables(std::span<const u8> bytes) {
    if (bytes.size() < kStaticInstanceHeaderBytes) return std::nullopt;
    SiTables t{bytes};
    u64 payload_bytes = 0;
    for (std::size_t i = 0; i < 6; ++i) {
        const u64 o = kSiSlotOffset[i];
        const u64 count = load_u64(bytes, o + 48);
        if (load_u64(bytes, o) != 0 || load_u64(bytes, o + 16) != 0 || load_u32(bytes, o + 24) != 0 ||
            count > bytes.size() / kSiStride[i] || load_u64(bytes, o + 40) != count || load_u64(bytes, o + 8) != count * kSiStride[i])
            return std::nullopt;
        t.count[i] = count;
        payload_bytes += count * kSiStride[i];
    }
    if (payload_bytes != bytes.size() - kStaticInstanceHeaderBytes) return std::nullopt;
    u64 at = kStaticInstanceHeaderBytes;
    for (std::size_t i = 0; i < 6; ++i) {
        t.payload[i] = at;
        at += t.count[i] * kSiStride[i];
    }
    return t;
}

void replace_table_count(SpliceBuilder& b, std::size_t table, u64 count) {
    const u64 o = kSiSlotOffset[table];
    const u64 size = count * kSiStride[table];
    b.replace(o + 8, bytes_of(size));
    b.replace(o + 40, bytes_of(count));
    b.replace(o + 48, bytes_of(count));
}

struct DonorRecord {
    u64 key{};
    u64 offset{};
    u64 size{};
};

// Donor charts are written sorted by unsigned key; a field out of that order is left to the legacy writer.
std::optional<std::vector<DonorRecord>> walk_donor_charts(std::span<const u8> f) {
    if (f.size() < sizeof(u32)) return std::nullopt;
    const u32 count = load_u32(f, 0);
    std::vector<DonorRecord> out;
    out.reserve(std::min<u64>(count, f.size() / 12));
    u64 at = sizeof(u32);
    for (u32 i = 0; i < count; ++i) {
        if (f.size() - at < 12) return std::nullopt;
        const u64 key = load_u64(f, at);
        const u64 uvs = load_u32(f, at + 8);
        if (uvs > (f.size() - at - 12) / sizeof(u32)) return std::nullopt;
        if (!out.empty() && out.back().key >= key) return std::nullopt;
        out.push_back({key, at, 12 + uvs * sizeof(u32)});
        at += out.back().size;
    }
    perf::counters().records_walked += count;
    if (at != f.size()) return std::nullopt;
    return out;
}

std::optional<std::size_t> find_donor(const std::vector<DonorRecord>& donors, u64 key) {
    const auto at = std::lower_bound(donors.begin(), donors.end(), key, [](const DonorRecord& d, u64 k) { return d.key < k; });
    return at != donors.end() && at->key == key ? std::optional<std::size_t>(at - donors.begin()) : std::nullopt;
}

bool recipe_index_current(const RecipeIndex& ix, const model::OpaqueRawField* f, u64 generation) {
    if (!ix.built || ix.generation != generation) return false;
    if (f == nullptr) return ix.field_size == 0;
    return f->bytes.size() == ix.field_size && f->bytes.size() >= sizeof(u32) && load_u32(f->bytes, 0) == ix.count;
}

bool build_recipe_index(RecipeIndex& ix, const model::OpaqueRawField* f, u64 generation) {
    ix = RecipeIndex{};
    ix.generation = generation;
    if (f == nullptr) {
        ix.built = true;
        return true;
    }
    const std::span<const u8> bytes = f->bytes;
    perf::counters().bytes_decoded += bytes.size();
    Reader r(bytes);
    u32 count = 0;
    if (!r.get(count)) return false;
    ix.by_actor.reserve(std::min<std::size_t>(count, bytes.size()));
    for (u32 i = 0; i < count; ++i) {
        const u64 at = bytes.size() - r.remaining();
        u64 actor = 0;
        CarryRecipe recipe;
        if (!read_recipe_record(r, actor, recipe)) return false;
        if (!ix.by_actor.emplace(actor, RecipeIndex::Record{at, bytes.size() - r.remaining() - at}).second) return false;
    }
    perf::counters().records_walked += count;
    if (r.remaining() != 0) return false;
    ix.field_size = bytes.size();
    ix.count = count;
    ix.built = true;
    return true;
}

std::optional<CarryRecipe> recipe_at(std::span<const u8> field, RecipeIndex::Record rec) {
    Reader r(field.subspan(rec.offset, rec.size));
    u64 actor = 0;
    CarryRecipe recipe;
    if (!read_recipe_record(r, actor, recipe) || r.remaining() != 0) return std::nullopt;
    return recipe;
}

void move_field_to_end(std::vector<model::FieldOp>& ops, std::vector<u32>& ids, u32 id) {
    const auto at = std::find(ids.begin(), ids.end(), id);
    if (at == ids.end() || at + 1 == ids.end()) return;
    model::FieldOp op;
    op.kind = model::FieldOp::Kind::Move;
    op.index = static_cast<u32>(at - ids.begin());
    op.to = static_cast<u32>(ids.size() - 1);
    op.field.id = FieldId{id};
    ids.erase(at);
    ids.push_back(id);
    ops.push_back(std::move(op));
}

void erase_field(std::vector<model::FieldOp>& ops, std::vector<u32>& ids, const model::OpaqueRawField& field) {
    const auto at = std::find(ids.begin(), ids.end(), raw_id(field.id));
    model::FieldOp op;
    op.kind = model::FieldOp::Kind::Erase;
    op.index = static_cast<u32>(at - ids.begin());
    op.field = field;
    ids.erase(at);
    ops.push_back(std::move(op));
}

void insert_field(std::vector<model::FieldOp>& ops, std::vector<u32>& ids, u32 index, FieldId id, std::vector<u8> bytes) {
    model::FieldOp op;
    op.kind = model::FieldOp::Kind::Insert;
    op.index = index;
    op.field = {id, registry::ValueKind::Bytes, std::move(bytes)};
    ids.insert(ids.begin() + index, raw_id(id));
    ops.push_back(std::move(op));
}

bool has_duplicate_field(const model::OpaqueBody& body) {
    for (std::size_t i = 0; i < body.fields.size(); ++i)
        for (std::size_t j = i + 1; j < body.fields.size(); ++j)
            if (body.fields[i].id == body.fields[j].id) return true;
    return false;
}

}  // namespace

void commit_recipe_index(RecipeIndex& ix, u64 new_generation) {
    RecipeIndex::Staged staged = std::move(ix.staged);
    ix.staged = {};
    if (!staged.valid || !ix.built || ix.generation != staged.base_generation) {
        ix.built = false;
        return;
    }
    for (const auto& [actor, rec] : staged.appended) ix.by_actor[actor] = rec;
    ix.field_size = staged.field_size;
    ix.count = staged.count;
    ix.generation = new_generation;
}

namespace {

// Takes in the last call's staged edit when the field now holds exactly what that edit wrote on top of the indexed
// generation: the generation moved on, and the size, the count and every appended record match. Only a copy appends
// a record, so a field that matches is the one that copy's patch produced; anything else rebuilds by one walk.
void adopt_staged(RecipeIndex& ix, const model::OpaqueRawField* field, u64 generation) {
    const RecipeIndex::Staged& staged = ix.staged;
    const bool moved_on = staged.valid && ix.built && ix.generation == staged.base_generation && generation != ix.generation;
    const u64  size     = field != nullptr ? field->bytes.size() : 0;
    bool       matches  = moved_on && size == staged.field_size;
    if (matches && field != nullptr) matches = size >= sizeof(u32) && load_u32(field->bytes, 0) == staged.count;
    for (std::size_t i = 0; matches && i < staged.appended.size(); ++i) {
        const auto& [actor, rec] = staged.appended[i];
        if (rec.offset > size || rec.size > size - rec.offset) {
            matches = false;
            break;
        }
        Reader      r(std::span<const u8>(field->bytes).subspan(rec.offset, rec.size));
        u64         read_actor = 0;
        CarryRecipe recipe;
        matches = read_recipe_record(r, read_actor, recipe) && r.remaining() == 0 && read_actor == actor;
    }
    if (matches) commit_recipe_index(ix, generation);
    ix.staged = {};
}

}  // namespace

std::optional<model::BodyPatch> lightmap_uv_rows_added(const model::OpaqueBody& uv, std::vector<u8> uvs, const DonorCharts& charts) {
    const model::OpaqueRawField* pool = field_of(uv, kRemainderField);
    if (pool == nullptr || has_duplicate_field(uv)) return std::nullopt;
    model::BodyPatch patch;
    patch.kind = model::ResourceKind::Opaque;
    patch.name = resource_name(lightmap_uv_emitter().type_name);
    patch.native = true;
    patch.sizes_before.push_back({raw_id(kRemainderField), pool->bytes.size()});
    if (!uvs.empty()) patch.field_splices.push_back({raw_id(kRemainderField), pool->bytes.size(), {}, std::move(uvs)});
    if (charts.empty()) return patch;

    std::map<u64, std::vector<u8>> records;   // by key, the order the field keeps
    for (const auto& [key, chart] : charts) {
        Writer w;
        w.put(key);
        w.put(static_cast<u32>(chart.size()));
        for (const u32 word : chart) w.put(word);
        records.emplace(key, std::move(w.bytes));
    }
    const model::OpaqueRawField* held = field_of(uv, kDonorChartsField);
    if (held == nullptr) {
        Writer w;
        w.put(static_cast<u32>(records.size()));
        for (const auto& [key, bytes] : records) w.bytes.insert(w.bytes.end(), bytes.begin(), bytes.end());
        std::vector<u32> ids;
        for (const model::OpaqueRawField& f : uv.fields) ids.push_back(raw_id(f.id));
        const auto recipes = std::ranges::find(ids, raw_id(kCarryRecipesField));
        insert_field(patch.field_ops, ids, static_cast<u32>(recipes - ids.begin()), kDonorChartsField, std::move(w.bytes));
        return patch;
    }
    const std::optional<std::vector<DonorRecord>> donors = walk_donor_charts(held->bytes);
    if (!donors) return std::nullopt;
    SpliceBuilder edits(raw_id(kDonorChartsField), held->bytes);
    std::size_t   count = donors->size() + records.size();
    for (const auto& [key, bytes] : records) {
        const auto at = std::ranges::lower_bound(*donors, key, {}, &DonorRecord::key);
        if (at != donors->end() && at->key == key) {
            edits.erase(at->offset, at->size);
            --count;
        }
        edits.insert(at != donors->end() ? at->offset : held->bytes.size(), bytes);
    }
    edits.replace(0, bytes_of(static_cast<u32>(count)));
    std::optional<std::vector<model::FieldSplice>> splices = std::move(edits).finish();
    if (!splices) return std::nullopt;
    patch.sizes_before.push_back({raw_id(kDonorChartsField), held->bytes.size()});
    for (model::FieldSplice& s : *splices) patch.field_splices.push_back(std::move(s));
    return patch;
}

ProducerResult own_rows_edits(const model::OpaqueBody& si, const model::OpaqueBody& uv, std::span<const CopyRows> copies,
                              RecipeIndex* index, u64 uv_generation) {
    ProducerResult out;
    if (index != nullptr) adopt_staged(*index, field_of(uv, kCarryRecipesField), uv_generation);
    const auto fallback = [&](std::string why) {
        out.patches.clear();
        out.fallback = std::move(why);
        perf::counters().fallbacks += 1;
        return out;
    };
    if (copies.empty()) return out;
    if (has_duplicate_field(si) || has_duplicate_field(uv)) return fallback("own_rows: a field id appears twice in one body");

    const model::OpaqueRawField* si_field = field_of(si, kRemainderField);
    const model::OpaqueRawField* pool_field = field_of(uv, kRemainderField);
    if (si_field == nullptr || pool_field == nullptr || pool_field->bytes.size() % kLightmapUvBytes != 0)
        return fallback("own_rows: malformed static-instance table or UV pool");
    const std::optional<SiTables> tables = read_si_tables(si_field->bytes);
    if (!tables) return fallback("own_rows: malformed static-instance table");
    const SiTables& t = *tables;
    const std::span<const u8> pool_bytes = pool_field->bytes;
    const u64 pool_vertices = pool_bytes.size() / kLightmapUvBytes;

    const model::OpaqueRawField* donor_field = field_of(uv, kDonorChartsField);
    const model::OpaqueRawField* recipe_field = field_of(uv, kCarryRecipesField);
    std::vector<DonorRecord> donors;
    if (donor_field != nullptr) {
        std::optional<std::vector<DonorRecord>> walked = walk_donor_charts(donor_field->bytes);
        if (!walked) return fallback("own_rows: malformed or unsorted donor charts");
        donors = std::move(*walked);
    }
    RecipeIndex  local;
    RecipeIndex& ix = index != nullptr ? *index : local;
    if (!recipe_index_current(ix, recipe_field, uv_generation) && !build_recipe_index(ix, recipe_field, uv_generation)) {
        ix.built = false;
        return fallback("own_rows: malformed carry recipes");
    }

    // Planned from the bodies as they stand, exactly as give_copies_own_rows plans its spans.
    struct Planned {
        const CopyRows*                              copy{};
        std::array<u8, sizeof(StaticInstance)>       row{};
        bool                                         in_actor_set{};
        std::vector<std::vector<u32>>                uvs;
        std::optional<std::vector<std::vector<u32>>> donor;
        std::optional<CarryRecipe>                   recipe;
    };
    std::vector<Planned>    planned;
    std::unordered_set<u64> carried;
    for (const CopyRows& c : copies) {
        const std::optional<u64> source_row = t.find(kInstanceTable, c.source);
        if (t.find(kInstanceTable, c.copy) || !source_row) continue;
        if (!carried.insert(c.copy).second) return fallback("own_rows: one copy is named twice");
        Planned p;
        p.copy = &c;
        std::memcpy(p.row.data(), t.bytes.data() + t.row_at(kInstanceTable, *source_row), p.row.size());
        p.in_actor_set = t.find(kActorSetTable, c.source) && !t.find(kActorSetTable, c.copy);

        std::vector<std::vector<u32>> source_store;
        for (u32 m = 0;; ++m) {
            const std::optional<u64> mesh = t.find(kMeshTable, lightmap_mesh_key(c.source, m));
            if (!mesh) break;
            const u64 first = load_u32(t.bytes, t.row_at(kMeshTable, *mesh) + 8);
            const u64 count = load_u32(t.bytes, t.row_at(kMeshTable, *mesh) + 12);
            if (first + count > pool_vertices) return fallback("own_rows: a source row addresses UVs past the pool");
            std::vector<u32>& row = source_store.emplace_back(count);
            if (count != 0) std::memcpy(row.data(), pool_bytes.data() + first * kLightmapUvBytes, count * kLightmapUvBytes);
        }
        if (!source_store.empty()) {
            const std::vector<std::span<const u32>> source_rows(source_store.begin(), source_store.end());
            std::optional<CarryRecipe> prior;
            if (const auto found = ix.by_actor.find(c.source); found != ix.by_actor.end()) {
                prior = recipe_at(recipe_field->bytes, found->second);
                if (!prior) return fallback("own_rows: malformed carry recipe");
            }
            const CarryRecipe* through = prior && rows_fit(source_rows, counts_of(*prior)) ? &*prior : nullptr;
            CarryRecipe recipe;
            recipe.owner = through ? through->owner : c.source;
            recipe.owner_counts = through ? through->owner_counts : counts_of(source_rows);
            recipe.pose = c.source_pose;
            if (through) {
                recipe.rows = through->rows;
            } else {
                recipe.rows.resize(source_rows.size());
                for (u32 m = 0; m < source_rows.size(); ++m) {
                    recipe.rows[m].reserve(source_rows[m].size());
                    for (u32 v = 0; v < source_rows[m].size(); ++v) recipe.rows[m].push_back({m, v});
                }
            }
            std::optional<std::vector<std::vector<u32>>> uvs = remap(RootUvLookup(source_rows, through), recipe.rows);
            if (!uvs) return fallback("own_rows: a pick names a vertex the source rows do not hold");
            std::vector<std::vector<u32>> donor_store;
            for (u32 m = 0;; ++m) {
                const std::optional<std::size_t> d = find_donor(donors, lightmap_mesh_key(c.source, m));
                if (!d) break;
                const DonorRecord& rec = donors[*d];
                std::vector<u32>& chart = donor_store.emplace_back((rec.size - 12) / sizeof(u32));
                if (!chart.empty()) std::memcpy(chart.data(), donor_field->bytes.data() + rec.offset + 12, rec.size - 12);
            }
            if (!donor_store.empty()) {
                const std::vector<std::span<const u32>> source_donor(donor_store.begin(), donor_store.end());
                const CarryRecipe* donor_through = through && rows_fit(source_donor, counts_of(*through)) ? through : nullptr;
                p.donor = remap(RootUvLookup(source_donor, donor_through), recipe.rows);
                if (!p.donor) return fallback("own_rows: a pick names a vertex the source donor chart does not hold");
            }
            p.uvs = std::move(*uvs);
            p.recipe = std::move(recipe);
        }
        planned.push_back(std::move(p));
    }
    if (planned.empty()) {
        if (index != nullptr) index->staged = {true, uv_generation, ix.field_size, ix.count, {}};
        return out;
    }

    // What the copies' own keys left behind (a reused nodeid): mesh rows, donor charts, a recipe.
    std::unordered_set<u64>         stale_meshes;
    std::unordered_set<std::size_t> stale_donors;
    std::vector<RecipeIndex::Record> stale_recipes;
    for (const Planned& p : planned) {
        const u64 actor = p.copy->copy;
        for (u32 m = 0;; ++m) {
            const std::optional<u64> mesh = t.find(kMeshTable, lightmap_mesh_key(actor, m));
            if (!mesh) break;
            stale_meshes.insert(*mesh);
        }
        for (u32 m = 0;; ++m) {
            const std::optional<std::size_t> d = find_donor(donors, lightmap_mesh_key(actor, m));
            if (!d) break;
            stale_donors.insert(*d);
        }
        if (const auto found = ix.by_actor.find(actor); found != ix.by_actor.end()) stale_recipes.push_back(found->second);
    }

    // Static-instance table.
    SpliceBuilder si_edits(raw_id(kRemainderField), si_field->bytes);
    std::vector<StaticInstanceMesh> new_meshes;
    std::vector<u8>                 appended_uvs;
    u64                             vertices = pool_vertices;
    for (const Planned& p : planned) {
        for (u32 m = 0; m < p.uvs.size(); ++m) {
            new_meshes.push_back({lightmap_mesh_key(p.copy->copy, m), static_cast<u32>(vertices), static_cast<u32>(p.uvs[m].size())});
            vertices += p.uvs[m].size();
            const auto* raw = reinterpret_cast<const u8*>(p.uvs[m].data());
            appended_uvs.insert(appended_uvs.end(), raw, raw + p.uvs[m].size() * kLightmapUvBytes);
        }
    }
    std::sort(new_meshes.begin(), new_meshes.end(),
              [](const StaticInstanceMesh& a, const StaticInstanceMesh& b) { return signed_less(a.bake_id, b.bake_id); });
    for (const u64 row : stale_meshes) si_edits.erase(t.row_at(kMeshTable, row), kSiStride[kMeshTable]);
    for (const StaticInstanceMesh& mesh : new_meshes) {
        const u64 at = t.lower_bound(kMeshTable, mesh.bake_id);
        if (at < t.count[kMeshTable] && t.key(kMeshTable, at) == mesh.bake_id && !stale_meshes.contains(at))
            return fallback("own_rows: a copy's mesh key is another row's");
        si_edits.insert(t.row_at(kMeshTable, at), bytes_of(mesh));
    }

    std::vector<std::array<u8, sizeof(StaticInstance)>> new_rows;
    for (std::size_t i = 0; i < planned.size(); ++i) {
        std::array<u8, sizeof(StaticInstance)> row = planned[i].row;
        const u64 actor = planned[i].copy->copy;
        const u32 slot = static_cast<u32>(t.count[kInstanceTable] + i);   // keeps the slots a permutation; export re-slots it
        std::memcpy(row.data(), &actor, sizeof actor);
        std::memcpy(row.data() + kModelSlotOffset, &slot, sizeof slot);
        new_rows.push_back(row);
    }
    const auto row_actor = [](const std::array<u8, sizeof(StaticInstance)>& row) { return load_u64(row, 0); };
    std::sort(new_rows.begin(), new_rows.end(), [&](const auto& a, const auto& b) { return signed_less(row_actor(a), row_actor(b)); });
    for (const auto& row : new_rows) {
        u64 at = t.upper_bound(kInstanceTable, row_actor(row));
        if (perf::mutant("insert_one_row_late")) at = std::min(at + 1, t.count[kInstanceTable]);
        si_edits.insert(t.row_at(kInstanceTable, at), row);
    }

    std::vector<u64> new_set;
    for (const Planned& p : planned)
        if (p.in_actor_set) new_set.push_back(p.copy->copy);
    std::sort(new_set.begin(), new_set.end(), signed_less);
    for (const u64 actor : new_set) si_edits.insert(t.row_at(kActorSetTable, t.upper_bound(kActorSetTable, actor)), bytes_of(actor));

    replace_table_count(si_edits, kInstanceTable, t.count[kInstanceTable] + new_rows.size());
    replace_table_count(si_edits, kMeshTable, t.count[kMeshTable] - stale_meshes.size() + new_meshes.size());
    replace_table_count(si_edits, kActorSetTable, t.count[kActorSetTable] + new_set.size());
    const u64 uv_bytes = vertices * kLightmapUvBytes;
    si_edits.replace(kLightmapUvBytesWord, bytes_of(uv_bytes));

    std::optional<std::vector<model::FieldSplice>> si_splices = std::move(si_edits).finish();
    if (!si_splices) return fallback("own_rows: overlapping static-instance edits");
    model::BodyPatch si_patch;
    si_patch.kind = model::ResourceKind::Opaque;
    si_patch.name = resource_name(static_instance_emitter().type_name);
    si_patch.native = true;
    si_patch.field_splices = std::move(*si_splices);
    si_patch.sizes_before.push_back({raw_id(kRemainderField), si_field->bytes.size()});
    for (const Planned& p : planned) si_patch.row_notes.push_back({p.copy->copy, true});

    // UV pool body: the pool append, donor charts in key order, recipes appended, and the field layout
    // lightmap_uv_body_with_donor_charts and _with_carry_recipes leave: [the rest] + [6] + [8].
    model::BodyPatch uv_patch;
    uv_patch.kind = model::ResourceKind::Opaque;
    uv_patch.name = resource_name(lightmap_uv_emitter().type_name);
    uv_patch.native = true;
    if (!appended_uvs.empty()) {
        uv_patch.field_splices.push_back({raw_id(kRemainderField), pool_bytes.size(), {}, std::move(appended_uvs)});
        uv_patch.sizes_before.push_back({raw_id(kRemainderField), pool_bytes.size()});
    }

    std::vector<std::pair<u64, std::vector<u8>>> new_donors;
    for (const Planned& p : planned) {
        if (!p.donor) continue;
        for (u32 m = 0; m < p.uvs.size(); ++m) {
            Writer w;
            const std::vector<u32>& chart = (*p.donor)[m];
            w.put(lightmap_mesh_key(p.copy->copy, m));
            w.put(static_cast<u32>(chart.size()));
            for (const u32 uv_word : chart) w.put(uv_word);
            new_donors.emplace_back(lightmap_mesh_key(p.copy->copy, m), std::move(w.bytes));
        }
    }
    std::sort(new_donors.begin(), new_donors.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    const u64 donors_after = donors.size() - stale_donors.size() + new_donors.size();

    std::vector<std::pair<u64, std::vector<u8>>> new_recipes;
    for (const Planned& p : planned) {
        if (!p.recipe) continue;
        Writer w;
        put_recipe_record(w, p.copy->copy, *p.recipe);
        new_recipes.emplace_back(p.copy->copy, std::move(w.bytes));
    }
    const u64  recipes_after = u64{ix.count} - stale_recipes.size() + new_recipes.size();
    const bool skip_layout = perf::mutant("skip_field_layout");

    std::vector<u32> ids;
    for (const model::OpaqueRawField& f : uv.fields) ids.push_back(raw_id(f.id));
    if (donor_field != nullptr && donors_after == 0) erase_field(uv_patch.field_ops, ids, *donor_field);
    if (recipe_field != nullptr && recipes_after == 0) erase_field(uv_patch.field_ops, ids, *recipe_field);
    if (!skip_layout) {
        const bool has6 = std::find(ids.begin(), ids.end(), raw_id(kDonorChartsField)) != ids.end();
        const bool has8 = std::find(ids.begin(), ids.end(), raw_id(kCarryRecipesField)) != ids.end();
        const std::size_t n = ids.size();
        const bool in_place = (!has8 || ids[n - 1] == raw_id(kCarryRecipesField)) &&
                              (!has6 || ids[n - 1 - (has8 ? 1 : 0)] == raw_id(kDonorChartsField));
        if (!in_place) {
            move_field_to_end(uv_patch.field_ops, ids, raw_id(kDonorChartsField));
            move_field_to_end(uv_patch.field_ops, ids, raw_id(kCarryRecipesField));
        }
    }

    if (donor_field != nullptr && donors_after != 0) {
        SpliceBuilder edits(raw_id(kDonorChartsField), donor_field->bytes);
        for (const std::size_t d : stale_donors) edits.erase(donors[d].offset, donors[d].size);
        for (const auto& [key, bytes] : new_donors) {
            const auto at = std::lower_bound(donors.begin(), donors.end(), key, [](const DonorRecord& d, u64 k) { return d.key < k; });
            if (at != donors.end() && at->key == key && !stale_donors.contains(static_cast<std::size_t>(at - donors.begin())))
                return fallback("own_rows: a copy's donor key is another chart's");
            edits.insert(at != donors.end() ? at->offset : donor_field->bytes.size(), bytes);
        }
        edits.replace(0, bytes_of(static_cast<u32>(donors_after)));
        std::optional<std::vector<model::FieldSplice>> splices = std::move(edits).finish();
        if (!splices) return fallback("own_rows: overlapping donor edits");
        if (!splices->empty()) {
            uv_patch.sizes_before.push_back({raw_id(kDonorChartsField), donor_field->bytes.size()});
            for (model::FieldSplice& s : *splices) uv_patch.field_splices.push_back(std::move(s));
        }
    } else if (donor_field == nullptr && !new_donors.empty() && !skip_layout) {
        Writer w;
        w.put(static_cast<u32>(new_donors.size()));
        for (const auto& entry : new_donors) w.bytes.insert(w.bytes.end(), entry.second.begin(), entry.second.end());
        const bool has8 = std::find(ids.begin(), ids.end(), raw_id(kCarryRecipesField)) != ids.end();
        insert_field(uv_patch.field_ops, ids, static_cast<u32>(ids.size() - (has8 ? 1 : 0)), kDonorChartsField, std::move(w.bytes));
    }

    // E1 (design decision Q2): new records go at the end, so a copy never moves the recipe tail.
    RecipeIndex::Staged staged;
    staged.base_generation = uv_generation;
    if (recipe_field != nullptr && recipes_after != 0) {
        SpliceBuilder edits(raw_id(kCarryRecipesField), recipe_field->bytes);
        for (const RecipeIndex::Record& rec : stale_recipes) edits.erase(rec.offset, rec.size);
        u64 at = recipe_field->bytes.size();
        for (const auto& [actor, bytes] : new_recipes) {
            edits.insert(recipe_field->bytes.size(), bytes);
            staged.appended.push_back({actor, {at, bytes.size()}});
            at += bytes.size();
        }
        edits.replace(0, bytes_of(static_cast<u32>(recipes_after)));
        std::optional<std::vector<model::FieldSplice>> splices = std::move(edits).finish();
        if (!splices) return fallback("own_rows: overlapping recipe edits");
        if (!splices->empty()) {
            uv_patch.sizes_before.push_back({raw_id(kCarryRecipesField), recipe_field->bytes.size()});
            for (model::FieldSplice& s : *splices) uv_patch.field_splices.push_back(std::move(s));
        }
        staged.valid = stale_recipes.empty();
        staged.field_size = at;
        staged.count = static_cast<u32>(recipes_after);
    } else if (recipe_field == nullptr && !new_recipes.empty() && !skip_layout) {
        Writer w;
        w.put(static_cast<u32>(new_recipes.size()));
        for (const auto& [actor, bytes] : new_recipes) {
            staged.appended.push_back({actor, {w.bytes.size(), bytes.size()}});
            w.bytes.insert(w.bytes.end(), bytes.begin(), bytes.end());
        }
        staged.valid = true;
        staged.field_size = w.bytes.size();
        staged.count = static_cast<u32>(new_recipes.size());
        insert_field(uv_patch.field_ops, ids, static_cast<u32>(ids.size()), kCarryRecipesField, std::move(w.bytes));
    } else {
        // Untouched (valid as it stands), or emptied and erased (the next call rebuilds a trivial index).
        staged.valid = recipe_field == nullptr || recipes_after != 0;
        staged.field_size = ix.field_size;
        staged.count = ix.count;
    }

    out.patches.push_back(std::move(si_patch));
    if (!uv_patch.field_ops.empty() || !uv_patch.field_splices.empty()) out.patches.push_back(std::move(uv_patch));
    if (index != nullptr) index->staged = std::move(staged);
    return out;
}

}  // namespace echo::codecs
