#include <echo/codecs/collision_model.hpp>
#include <echo/codecs/bvh_resource.hpp>
#include <echo/codecs/matbvh_resource.hpp>
#include <echo/codecs/placement_model.hpp>

#include <echo/document-model/physics.hpp>
#include <echo/spec-registry/registry.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>
#include <string>
#include <type_traits>
#include <unordered_set>
#include <variant>

namespace echo::codecs {
namespace {

constexpr FieldId kStockField{1};
constexpr FieldId kOwnersField{2};
constexpr FieldId kGeomOwnerField{3};
constexpr FieldId kLevelActorsField{4};
constexpr FieldId kTriangleGeomField{5};
constexpr FieldId kBarePropsField{6};
constexpr FieldId kWorldRemovedField{7};
constexpr FieldId kCarriedField{8};
constexpr FieldId kReleasedField{9};
constexpr FieldId kVisibleFacesField{10};   // the carried assets whose soup matches visible faces
constexpr FieldId kCutsField{11};
constexpr FieldId kSmoothingField{12};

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
        static_assert(std::is_trivially_copyable_v<T>);
        const auto* p = reinterpret_cast<const u8*>(&value);
        bytes_.insert(bytes_.end(), p, p + sizeof(T));
    }
    template <class T>
    void put_all(const std::vector<T>& values) {
        put(static_cast<u32>(values.size()));
        for (const T& v : values) put(v);
    }
    std::vector<u8> take() { return std::move(bytes_); }

private:
    std::vector<u8> bytes_;
};

class Reader {
public:
    explicit Reader(std::span<const u8> bytes) : bytes_(bytes) {}
    template <class T>
    bool get(T& value) {
        if (bytes_.size() - at_ < sizeof(T)) return false;
        std::memcpy(&value, bytes_.data() + at_, sizeof(T));
        at_ += sizeof(T);
        return true;
    }
    template <class T>
    bool get_all(std::vector<T>& values) {
        u32 count = 0;
        if (!get(count) || count > (bytes_.size() - at_) / sizeof(T)) return false;
        values.resize(count);
        for (T& v : values) get(v);
        return true;
    }
    bool done() const { return at_ == bytes_.size(); }

private:
    std::span<const u8> bytes_;
    std::size_t         at_{0};
};

const model::OpaqueRawField* field_of(const model::OpaqueBody& body, FieldId id) {
    for (const model::OpaqueRawField& field : body.fields) {
        if (field.id == id) return &field;
    }
    return nullptr;
}

Diagnostic malformed(std::string_view type_name, std::string what) {
    return {Severity::Blocking, "FMT.COLLISION.BODY",
            "the project's " + std::string(type_name) + " model is malformed (" + what
                + "); re-import the level",
            std::string(type_name), {}};
}

model::OpaqueRawField bytes_field(FieldId id, std::vector<u8> bytes) {
    return {id, registry::ValueKind::Bytes, std::move(bytes)};
}

std::vector<u8> encode_smoothing(const std::vector<SmoothingCollision>& list) {
    Writer w;
    w.put(static_cast<u32>(list.size()));
    for (const SmoothingCollision& s : list) {
        w.put(s.key);
        w.put(static_cast<u8>(s.kind));
        w.put(static_cast<u8>(s.deleted ? 1 : 0));
        w.put(s.box);
        w.put(s.stock_box);
        w.put(s.filter);
        w.put(s.surface);
        w.put_all(s.stock);
    }
    return w.take();
}

bool decode_smoothing(std::span<const u8> bytes, std::vector<SmoothingCollision>& out) {
    Reader r(bytes);
    u32 count = 0;
    if (!r.get(count)) return false;
    for (u32 i = 0; i < count; ++i) {
        SmoothingCollision s;
        u8 kind = 0, deleted = 0;
        if (!r.get(s.key) || !r.get(kind) || !r.get(deleted) || !r.get(s.box) || !r.get(s.stock_box) || !r.get(s.filter)
            || !r.get(s.surface) || !r.get_all(s.stock) || kind > static_cast<u8>(SmoothingKind::Panel)) {
            return false;
        }
        s.kind = static_cast<SmoothingKind>(kind);
        s.deleted = deleted != 0;
        out.push_back(std::move(s));
    }
    return r.done();
}

}  // namespace

const ResourceEmitter& bvh_emitter() noexcept {
    static const ResourceEmitter e = emitter_of("CBVHResourceWin10", "SR-FMT-CBVHRESOURCEWIN10");
    return e;
}

const ResourceEmitter& material_types_emitter() noexcept {
    static const ResourceEmitter e =
        emitter_of("CMaterialTypesBVHResourceWin10", "SR-FMT-CMATERIALTYPESBVHRESOURCEWIN10");
    return e;
}

const ResourceEmitter& physics_emitter() noexcept {
    static const ResourceEmitter e = emitter_of("CPhysicsResourceWin10", "SR-FMT-CPHYSICSRESOURCEWIN10");
    return e;
}

namespace {

std::vector<u8> encode_owners(const std::vector<CollisionOwner>& owners) {
    Writer w;
    w.put(static_cast<u32>(owners.size()));
    for (const CollisionOwner& o : owners) {
        w.put(o.nodeid);
        w.put(o.asset);
        w.put(o.import_pose);
    }
    return w.take();
}

bool decode_owners(const std::vector<u8>& bytes, std::vector<CollisionOwner>& out) {
    Reader r(bytes);
    u32 count = 0;
    constexpr std::size_t kOwnerBytes = 2 * sizeof(u64) + sizeof(Trs);
    if (!r.get(count) || bytes.size() != sizeof(u32) + std::size_t{count} * kOwnerBytes) return false;
    out.resize(count);
    for (CollisionOwner& o : out) {
        r.get(o.nodeid);
        r.get(o.asset);
        r.get(o.import_pose);
    }
    return true;
}

std::vector<u8> encode_carried(const std::vector<CarriedCollision>& carried) {
    Writer w;
    w.put(static_cast<u32>(carried.size()));
    for (const CarriedCollision& c : carried) {
        w.put(c.asset);
        w.put(c.surface);
        w.put_all(c.positions);
        w.put_all(c.indices);
    }
    return w.take();
}

bool decode_carried(const std::vector<u8>& bytes, std::vector<CarriedCollision>& out) {
    Reader r(bytes);
    u32 count = 0;
    if (!r.get(count) || count > bytes.size()) return false;
    out.resize(count);
    for (CarriedCollision& c : out) {
        if (!r.get(c.asset) || !r.get(c.surface) || !r.get_all(c.positions) || !r.get_all(c.indices)) return false;
        if (c.indices.size() % 3 != 0) return false;
        for (u32 i : c.indices) {
            if (i >= c.positions.size()) return false;
        }
    }
    return r.done();
}

}  // namespace

model::OpaqueBody bvh_model_to_body(const BvhModel& m) {
    model::OpaqueBody body;
    body.layout = bvh_emitter().layout;
    body.fields.push_back(bytes_field(kStockField, m.stock));
    body.fields.push_back(bytes_field(kOwnersField, encode_owners(m.owners)));
    Writer geoms;
    geoms.put_all(m.geom_owner);
    body.fields.push_back(bytes_field(kGeomOwnerField, geoms.take()));
    Writer actors;
    actors.put_all(m.level_actors);
    body.fields.push_back(bytes_field(kLevelActorsField, actors.take()));
    body.fields.push_back(bytes_field(kBarePropsField, encode_owners(m.bare_props)));
    if (m.world_removed) body.fields.push_back(bytes_field(kWorldRemovedField, {1}));
    if (!m.carried.empty()) body.fields.push_back(bytes_field(kCarriedField, encode_carried(m.carried)));
    if (!m.released.empty()) {
        Writer released;
        released.put_all(m.released);
        body.fields.push_back(bytes_field(kReleasedField, released.take()));
    }
    if (!m.cuts.empty()) {
        Writer cuts;
        cuts.put_all(m.cuts);
        body.fields.push_back(bytes_field(kCutsField, cuts.take()));
    }
    if (!m.smoothing.empty()) body.fields.push_back(bytes_field(kSmoothingField, encode_smoothing(m.smoothing)));
    std::vector<u64> visible;
    for (const CarriedCollision& c : m.carried) {
        if (c.visible_faces) visible.push_back(c.asset);
    }
    if (!visible.empty()) {
        Writer w;
        w.put_all(visible);
        body.fields.push_back(bytes_field(kVisibleFacesField, w.take()));
    }
    return body;
}

namespace {

// Everything but `stock`, the level's own file: tens of megabytes that only an export needs.
Result<BvhModel> bvh_tables_from_body(const model::OpaqueBody& body) {
    const std::string_view type_name = bvh_emitter().type_name;
    const model::OpaqueRawField* stock = field_of(body, kStockField);
    const model::OpaqueRawField* owners = field_of(body, kOwnersField);
    const model::OpaqueRawField* geoms = field_of(body, kGeomOwnerField);
    const model::OpaqueRawField* actors = field_of(body, kLevelActorsField);
    if (stock == nullptr || owners == nullptr || geoms == nullptr || actors == nullptr) {
        return Result<BvhModel>({malformed(type_name, "a field is missing")});
    }
    BvhModel m;
    if (!decode_owners(owners->bytes, m.owners)) {
        return Result<BvhModel>({malformed(type_name, "the owner table is truncated")});
    }
    // Absent in documents saved before bare props were recorded; they then raise no move warning.
    const model::OpaqueRawField* bare = field_of(body, kBarePropsField);
    if (bare != nullptr && !decode_owners(bare->bytes, m.bare_props)) {
        return Result<BvhModel>({malformed(type_name, "the bare prop table is truncated")});
    }
    // Absent unless a blank map removed the level's world geometry.
    if (const model::OpaqueRawField* removed = field_of(body, kWorldRemovedField)) {
        if (removed->bytes != std::vector<u8>{1}) return Result<BvhModel>({malformed(type_name, "the world flag is not 1")});
        m.world_removed = true;
    }
    // Absent until a prop from another level is placed.
    if (const model::OpaqueRawField* carried = field_of(body, kCarriedField)) {
        if (!decode_carried(carried->bytes, m.carried)) {
            return Result<BvhModel>({malformed(type_name, "the carried collision table is truncated")});
        }
    }
    // Absent until a split releases a level prop.
    if (const model::OpaqueRawField* released = field_of(body, kReleasedField)) {
        Reader r(released->bytes);
        if (!r.get_all(m.released) || !r.done() || std::adjacent_find(m.released.begin(), m.released.end(),
                                                                      std::greater_equal<u64>()) != m.released.end()) {
            return Result<BvhModel>({malformed(type_name, "the released prop list is truncated or out of order")});
        }
    }
    if (const model::OpaqueRawField* cuts = field_of(body, kCutsField)) {
        Reader r(cuts->bytes);
        if (!r.get_all(m.cuts) || !r.done()) return Result<BvhModel>({malformed(type_name, "the collision cut list is truncated")});
    }
    if (const model::OpaqueRawField* smoothing = field_of(body, kSmoothingField)) {
        if (!decode_smoothing(smoothing->bytes, m.smoothing)) {
            return Result<BvhModel>({malformed(type_name, "the smoothing collision list is truncated")});
        }
    }
    if (const model::OpaqueRawField* visible = field_of(body, kVisibleFacesField)) {
        Reader r(visible->bytes);
        std::vector<u64> assets;
        if (!r.get_all(assets) || !r.done()) return Result<BvhModel>({malformed(type_name, "the visible-faces list is truncated")});
        for (u64 asset : assets) {
            const auto it = std::lower_bound(m.carried.begin(), m.carried.end(), asset,
                                             [](const CarriedCollision& c, u64 a) { return c.asset < a; });
            if (it == m.carried.end() || it->asset != asset) {
                return Result<BvhModel>({malformed(type_name, "the visible-faces list names an asset with no carried soup")});
            }
            it->visible_faces = true;
        }
    }
    Reader g(geoms->bytes);
    Reader a(actors->bytes);
    if (!g.get_all(m.geom_owner) || !g.done() || !a.get_all(m.level_actors) || !a.done()) {
        return Result<BvhModel>({malformed(type_name, "a table is truncated")});
    }
    for (u32 owner : m.geom_owner) {
        if (owner != kWorldOwned && owner >= m.owners.size()) {
            return Result<BvhModel>({malformed(type_name, "a geom names an owner out of range")});
        }
    }
    return m;
}

}  // namespace

Result<BvhModel> bvh_model_from_body(const model::OpaqueBody& body) {
    Result<BvhModel> m = bvh_tables_from_body(body);
    if (m.has_value()) m.value().stock = field_of(body, kStockField)->bytes;
    return m;
}

namespace {

template <typename Doc>
auto* bvh_resource(Doc& doc) {
    const auto name = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(bvh_emitter().type_name)));
    decltype(&doc.resources.front()) found = nullptr;
    for (auto& res : doc.resources) {
        if (res.kind == model::ResourceKind::Opaque && res.name == name) found = &res;
    }
    return found;
}

}  // namespace

bool stock_world_removed(const model::Document& doc) {
    const model::Resource* res = bvh_resource(doc);
    const auto* body = res != nullptr ? std::get_if<model::OpaqueBody>(&res->body) : nullptr;
    return body != nullptr && field_of(*body, kWorldRemovedField) != nullptr;
}

Status remove_stock_world(model::Document& doc) {
    model::Resource* res = bvh_resource(doc);
    auto* body = res != nullptr ? std::get_if<model::OpaqueBody>(&res->body) : nullptr;
    if (body == nullptr) return Status{};   // a level with no collision model has no world to remove
    Result<BvhModel> m = bvh_model_from_body(*body);
    if (!m.has_value()) return Status({m.diagnostics().begin(), m.diagnostics().end()});
    m.value().world_removed = true;
    *body = bvh_model_to_body(m.value());
    return Status{};
}

model::OpaqueBody material_types_model_to_body(std::vector<u8> stock) {
    model::OpaqueBody body;
    body.layout = material_types_emitter().layout;
    body.fields.push_back(bytes_field(kStockField, std::move(stock)));
    return body;
}

Result<std::vector<u8>> material_types_model_from_body(const model::OpaqueBody& body) {
    const model::OpaqueRawField* stock = field_of(body, kStockField);
    if (stock == nullptr) {
        return Result<std::vector<u8>>({malformed(material_types_emitter().type_name, "the file bytes are missing")});
    }
    return stock->bytes;
}

model::OpaqueBody physics_model_to_body(const PhysicsModel& m) {
    model::OpaqueBody body;
    body.layout = physics_emitter().layout;
    body.fields.push_back(bytes_field(kStockField, m.stock));
    Writer tris;
    tris.put(static_cast<u32>(m.triangle_geom.size()));
    for (const std::vector<u32>& per_body : m.triangle_geom) tris.put_all(per_body);
    body.fields.push_back(bytes_field(kTriangleGeomField, tris.take()));
    return body;
}

namespace {

// Everything but `stock`.
Result<PhysicsModel> physics_tables_from_body(const model::OpaqueBody& body) {
    const std::string_view type_name = physics_emitter().type_name;
    const model::OpaqueRawField* stock = field_of(body, kStockField);
    const model::OpaqueRawField* tris = field_of(body, kTriangleGeomField);
    if (stock == nullptr || tris == nullptr) {
        return Result<PhysicsModel>({malformed(type_name, "a field is missing")});
    }
    PhysicsModel m;
    Reader r(tris->bytes);
    u32 bodies = 0;
    if (!r.get(bodies) || bodies > tris->bytes.size() / sizeof(u32)) {
        return Result<PhysicsModel>({malformed(type_name, "the triangle table is truncated")});
    }
    m.triangle_geom.resize(bodies);
    for (std::vector<u32>& per_body : m.triangle_geom) {
        if (!r.get_all(per_body)) return Result<PhysicsModel>({malformed(type_name, "the triangle table is truncated")});
    }
    if (!r.done()) return Result<PhysicsModel>({malformed(type_name, "the triangle table has trailing bytes")});
    return m;
}

}  // namespace

Result<PhysicsModel> physics_model_from_body(const model::OpaqueBody& body) {
    Result<PhysicsModel> m = physics_tables_from_body(body);
    if (m.has_value()) m.value().stock = field_of(body, kStockField)->bytes;
    return m;
}

FieldId collision_preset_field() noexcept { return registry::kFieldCollisionPreset; }
FieldId collision_surface_field() noexcept { return registry::kFieldCollisionSurface; }
FieldId collision_shape_field() noexcept { return registry::kFieldCollisionShape; }

std::optional<ImportedCollision> imported_collision_of(const model::ComponentInstance& comp) {
    std::optional<ImportedCollision> out;
    for (const auto& [field, value] : comp.fields) {
        if (field == registry::kFieldCollisionPreset) {
            if (!out) out.emplace();
            const u32* preset = std::get_if<u32>(&value.v);
            if (preset != nullptr && is_collision_preset(*preset)) out->preset = static_cast<CollisionPreset>(*preset);
        }
    }
    if (!out) return out;
    for (const auto& [field, value] : comp.fields) {
        if (field != registry::kFieldCollisionSurface) continue;
        if (const u64* surface = std::get_if<u64>(&value.v)) out->surface = *surface;
    }
    return out;
}

void set_imported_collision(model::ComponentInstance& comp, const ImportedCollision& collision) {
    const auto put = [&](FieldId field, registry::ValueKind kind, auto v) {
        model::FieldValue value;
        value.kind = kind;
        value.v = v;
        auto at = std::lower_bound(comp.fields.begin(), comp.fields.end(), field,
                                   [](const auto& held, FieldId id) { return held.first < id; });
        if (at != comp.fields.end() && at->first == field) at->second = std::move(value);
        else comp.fields.emplace(at, field, std::move(value));
    };
    put(registry::kFieldCollisionPreset, registry::ValueKind::U32, static_cast<u32>(collision.preset));
    put(registry::kFieldCollisionSurface, registry::ValueKind::U64, collision.surface);
}

std::size_t derive_missing_imported_collision(model::Document& doc) {
    const std::optional<FieldId> asset_field = record_field_id(static_instance_system(), "asset");
    if (!asset_field) return 0;
    std::unordered_set<u64> document_meshes;
    for (const model::Resource& res : doc.resources) {
        if (res.kind == model::ResourceKind::Mesh && std::holds_alternative<model::MeshBody>(res.body)) {
            document_meshes.insert(static_cast<u64>(res.name));
        }
    }
    std::size_t written = 0;
    for (model::Actor& actor : doc.actors) {
        for (model::ComponentInstance& comp : actor.components) {
            if (comp.system != static_instance_system() || imported_collision_of(comp)) continue;
            for (const auto& [field, value] : comp.fields) {
                const Symbol64* asset = field == *asset_field ? std::get_if<Symbol64>(&value.v) : nullptr;
                if (asset == nullptr || !document_meshes.contains(static_cast<u64>(*asset))) continue;
                set_imported_collision(comp, {});
                ++written;
                break;
            }
        }
    }
    return written;
}

const CarriedCollision* carried_collision_of(const BvhModel& m, u64 asset) {
    const auto it = std::lower_bound(m.carried.begin(), m.carried.end(), asset,
                                     [](const CarriedCollision& c, u64 a) { return c.asset < a; });
    return it != m.carried.end() && it->asset == asset ? &*it : nullptr;
}

std::optional<model::BodyPatch> carry_collision_patch(const model::Document& doc, const CarriedCollision& carried) {
    const model::Resource* res = bvh_resource(doc);
    const auto* body = res != nullptr ? std::get_if<model::OpaqueBody>(&res->body) : nullptr;
    const model::OpaqueRawField* owners = body != nullptr ? field_of(*body, kOwnersField) : nullptr;
    if (owners == nullptr) return std::nullopt;
    const model::OpaqueRawField*  field = field_of(*body, kCarriedField);
    std::vector<CollisionOwner>   owned;
    std::vector<CarriedCollision> held;
    if (!decode_owners(owners->bytes, owned) || (field != nullptr && !decode_carried(field->bytes, held))) return std::nullopt;
    const auto at = std::lower_bound(held.begin(), held.end(), carried.asset,
                                     [](const CarriedCollision& c, u64 a) { return c.asset < a; });
    if (at != held.end() && at->asset == carried.asset) return std::nullopt;
    if (std::ranges::find(owned, carried.asset, &CollisionOwner::asset) != owned.end()) return std::nullopt;

    model::BodyPatch patch;
    patch.kind = res->kind;
    patch.name = res->name;
    patch.native = true;
    std::vector<u8> soup = encode_carried({carried});
    if (field == nullptr) {
        const auto after = std::ranges::find_if(body->fields, [](const model::OpaqueRawField& f) {
            return f.id == kReleasedField || f.id == kCutsField || f.id == kSmoothingField || f.id == kVisibleFacesField;
        });
        model::FieldOp insert;
        insert.kind = model::FieldOp::Kind::Insert;
        insert.index = static_cast<u32>(after - body->fields.begin());
        insert.field = bytes_field(kCarriedField, std::move(soup));
        patch.field_ops.push_back(std::move(insert));
        return patch;
    }
    const u64 offset = encode_carried(std::vector<CarriedCollision>(held.begin(), at)).size();
    soup.erase(soup.begin(), soup.begin() + sizeof(u32));   // its own count
    Writer count;
    count.put(static_cast<u32>(held.size() + 1));
    const u32 id = static_cast<u32>(kCarriedField);
    patch.sizes_before.push_back({id, field->bytes.size()});
    patch.field_splices.push_back({id, offset, {}, std::move(soup)});
    patch.field_splices.push_back({id, 0, std::vector<u8>(field->bytes.begin(), field->bytes.begin() + sizeof(u32)), count.take()});
    return patch;
}

bool is_released(const BvhModel& m, u64 nodeid) {
    return std::binary_search(m.released.begin(), m.released.end(), nodeid);
}

std::optional<model::BodyPatch> split_collision_patch(const model::Document& doc, std::span<const u64> release,
                                                      std::span<const CarriedCollision> carry,
                                                      std::span<const CollisionCut> cuts) {
    const model::Resource* res = bvh_resource(doc);
    const auto* body = res != nullptr ? std::get_if<model::OpaqueBody>(&res->body) : nullptr;
    if (body == nullptr) return std::nullopt;
    Result<BvhModel> collision = bvh_model_from_body(*body);
    if (!collision.has_value()) return std::nullopt;
    BvhModel& m = collision.value();
    m.released.insert(m.released.end(), release.begin(), release.end());
    std::sort(m.released.begin(), m.released.end());
    m.released.erase(std::unique(m.released.begin(), m.released.end()), m.released.end());
    for (const CarriedCollision& c : carry) {
        const auto at = std::lower_bound(m.carried.begin(), m.carried.end(), c.asset,
                                         [](const CarriedCollision& held, u64 a) { return held.asset < a; });
        if (at != m.carried.end() && at->asset == c.asset) {
            *at = c;
        } else {
            m.carried.insert(at, c);
        }
    }
    m.cuts.insert(m.cuts.end(), cuts.begin(), cuts.end());
    model::BodyPatch patch;
    patch.kind = res->kind;
    patch.name = res->name;
    patch.before = *body;
    patch.after = bvh_model_to_body(m);
    return patch;
}

std::optional<CarriedCollision> collision_of_prop(const BvhModel& donor, const model::OpaqueBody* donor_materials,
                                                  u64 nodeid) {
    const auto owner = std::lower_bound(donor.owners.begin(), donor.owners.end(), nodeid,
                                        [](const CollisionOwner& o, u64 n) { return o.nodeid < n; });
    if (owner == donor.owners.end() || owner->nodeid != nodeid) return std::nullopt;
    const u32 owner_index = static_cast<u32>(owner - donor.owners.begin());
    const Trs& pose = owner->import_pose;
    if (std::fabs(pose.scale.x) < 1e-6f || std::fabs(pose.scale.y) < 1e-6f || std::fabs(pose.scale.z) < 1e-6f) {
        return std::nullopt;
    }
    Result<BvhResource> stock = decode_bvh_resource(donor.stock);
    if (!stock.has_value()) return std::nullopt;

    // model = S^-1 R^T (world - t), the inverse of the world = R S model + t the export applies.
    const double x = pose.rot.x, y = pose.rot.y, z = pose.rot.z, w = pose.rot.w;
    const double r[3][3] = {{1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)},
                            {2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)},
                            {2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)}};
    const double inv_scale[3] = {1.0 / pose.scale.x, 1.0 / pose.scale.y, 1.0 / pose.scale.z};
    const auto to_model = [&](Vec3 p) {
        const double d[3] = {p.x - pose.pos.x, p.y - pose.pos.y, p.z - pose.pos.z};
        double m[3];
        for (int i = 0; i < 3; ++i) m[i] = (r[0][i] * d[0] + r[1][i] * d[1] + r[2][i] * d[2]) * inv_scale[i];
        return Vec3{static_cast<f32>(m[0]), static_cast<f32>(m[1]), static_cast<f32>(m[2])};
    };

    CarriedCollision out;
    out.asset = owner->asset;
    std::unordered_set<u32> geoms;
    for (const CollisionTriangle& t : collision_triangles(stock.value())) {
        if (t.geom_id >= donor.geom_owner.size() || donor.geom_owner[t.geom_id] != owner_index) continue;
        geoms.insert(t.geom_id);
        for (Vec3 v : {t.v0, t.v1, t.v2}) {
            out.indices.push_back(static_cast<u32>(out.positions.size()));
            out.positions.push_back(to_model(v));
        }
    }
    if (out.indices.empty()) return std::nullopt;

    if (donor_materials != nullptr) {
        if (Result<std::vector<u8>> bytes = material_types_model_from_body(*donor_materials); bytes.has_value()) {
            if (Result<MaterialTypesResource> table = decode_material_types_resource(bytes.value()); table.has_value()) {
                for (const MaterialTypeEntry& e : table.value().entries) {
                    if (geoms.contains(e.geom_id)) {
                        out.surface = e.material;
                        break;
                    }
                }
            }
        }
    }
    return out;
}

std::optional<CollisionPreset> chosen_collision_preset(const model::ComponentInstance& comp) {
    for (const auto& [field, value] : comp.fields) {
        if (field != registry::kFieldCollisionPreset) continue;
        const u32* preset = std::get_if<u32>(&value.v);
        if (preset == nullptr || !is_collision_preset(*preset)) return std::nullopt;
        return static_cast<CollisionPreset>(*preset);
    }
    return std::nullopt;
}

FieldId collision_custom_field(int word) noexcept {
    switch (word) {
    case 0: return registry::kFieldCollisionCustomFlags;
    case 1: return registry::kFieldCollisionCustomType;
    default: return registry::kFieldCollisionCustomExclusion;
    }
}

bool is_collision_field(FieldId field) noexcept {
    return field == registry::kFieldCollisionPreset || field == registry::kFieldCollisionSurface
        || field == registry::kFieldCollisionCustomFlags || field == registry::kFieldCollisionCustomType
        || field == registry::kFieldCollisionCustomExclusion || field == registry::kFieldCollisionShape;
}

BodyFilter custom_collision_of(const model::ComponentInstance& comp) {
    BodyFilter out;
    for (const auto& [field, value] : comp.fields) {
        const u32* v = std::get_if<u32>(&value.v);
        if (v == nullptr) continue;
        if (field == registry::kFieldCollisionCustomFlags) out.flags = *v;
        else if (field == registry::kFieldCollisionCustomType) out.type_mask = *v;
        else if (field == registry::kFieldCollisionCustomExclusion) out.exclusion = *v;
    }
    return out;
}

std::optional<CollisionPresetSpec> chosen_collision_spec(const model::ComponentInstance& comp) {
    const std::optional<CollisionPreset> preset = chosen_collision_preset(comp);
    if (!preset) return std::nullopt;
    if (*preset == CollisionPreset::Custom) return custom_collision_spec(custom_collision_of(comp));
    return *collision_preset_spec(static_cast<u32>(*preset));
}

CollisionShape chosen_collision_shape(const model::ComponentInstance& comp) {
    for (const auto& [field, value] : comp.fields) {
        if (field != registry::kFieldCollisionShape) continue;
        const u32* shape = std::get_if<u32>(&value.v);
        if (shape != nullptr && *shape <= static_cast<u32>(CollisionShape::Capsule)) return static_cast<CollisionShape>(*shape);
    }
    return CollisionShape::Exact;
}

std::optional<u64> chosen_collision_surface(const model::ComponentInstance& comp) {
    for (const auto& [field, value] : comp.fields) {
        if (field != registry::kFieldCollisionSurface) continue;
        if (const u64* surface = std::get_if<u64>(&value.v)) return *surface;
    }
    return std::nullopt;
}

namespace {

const model::OpaqueBody* opaque_body(const model::Document& doc, std::string_view type_name) {
    const auto name = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(type_name)));
    for (const model::Resource& res : doc.resources) {
        if (res.kind == model::ResourceKind::Opaque && res.name == name) return std::get_if<model::OpaqueBody>(&res.body);
    }
    return nullptr;
}

std::optional<u64> asset_of(const model::ComponentInstance& comp, FieldId asset_field) {
    for (const auto& [field, value] : comp.fields) {
        if (field != asset_field) continue;
        if (const Symbol64* asset = std::get_if<Symbol64>(&value.v)) return static_cast<u64>(*asset);
    }
    return std::nullopt;
}

template <typename T>
Result<CollisionIndex> refused(const Result<T>& failed) {
    return Result<CollisionIndex>(std::vector<Diagnostic>(failed.diagnostics().begin(), failed.diagnostics().end()));
}

}  // namespace

std::unordered_map<u64, u64> keep_all_roots(const model::Document& doc) {
    std::unordered_map<u64, u64> roots;
    for (const model::Resource& res : doc.resources) {
        const auto* edit = res.kind == model::ResourceKind::ModelEdit ? std::get_if<model::ModelEditBody>(&res.body) : nullptr;
        if (edit != nullptr && edit->kept.empty()) roots.emplace(static_cast<u64>(res.name), static_cast<u64>(edit->base));
    }
    return roots;
}

Result<CollisionIndex> CollisionIndex::build(const model::Document& doc) {
    CollisionIndex index;
    index.keep_all_root_ = keep_all_roots(doc);
    for (const model::Resource& res : doc.resources) {
        if (res.kind == model::ResourceKind::ModelEdit) index.derived_models_.insert(static_cast<u64>(res.name));
        const auto* mesh = std::get_if<model::MeshBody>(&res.body);
        if (res.kind == model::ResourceKind::Mesh && mesh != nullptr) {
            index.mesh_triangles_.emplace(static_cast<u64>(res.name), mesh->indices.size() / 3);
        }
    }
    const model::OpaqueBody* bvh_body = opaque_body(doc, bvh_emitter().type_name);
    const model::OpaqueBody* phys_body = opaque_body(doc, physics_emitter().type_name);
    if (bvh_body == nullptr || phys_body == nullptr) return index;   // a level with no collision model

    Result<BvhModel> bvh = bvh_tables_from_body(*bvh_body);
    if (!bvh.has_value()) return refused(bvh);
    Result<PhysicsModel> physics = physics_tables_from_body(*phys_body);
    if (!physics.has_value()) return refused(physics);
    Result<PhysicsResource> stock = decode_physics_resource(field_of(*phys_body, kStockField)->bytes);
    if (!stock.has_value()) return refused(stock);

    const BvhModel& m = bvh.value();
    index.owners_.resize(m.owners.size());
    for (u32 i = 0; i < m.owners.size(); ++i) {
        index.owner_of_nodeid_.emplace(m.owners[i].nodeid, i);
        index.owner_of_asset_.emplace(m.owners[i].asset, i);   // the first owner of an asset is a copy's source
    }
    index.level_actors_.insert(m.level_actors.begin(), m.level_actors.end());
    index.released_.insert(m.released.begin(), m.released.end());
    for (const CarriedCollision& c : m.carried) index.carried_.emplace(c.asset, CarriedFacts{c.indices.size() / 3, c.surface, c.visible_faces});

    const std::vector<std::vector<u32>>& triangle_geom = physics.value().triangle_geom;
    const std::size_t bodies = std::min(triangle_geom.size(), stock.value().bodies.size());
    std::vector<u32> seen_in(m.owners.size(), ~0u);
    for (std::size_t b = 0; b < bodies; ++b) {
        const BodyFilter filter = stock.value().bodies[b].filter();
        for (u32 geom : triangle_geom[b]) {
            if (geom >= m.geom_owner.size() || m.geom_owner[geom] == kWorldOwned) continue;
            const u32 owner = m.geom_owner[geom];
            OwnerWords& o = index.owners_[owner];
            ++o.triangles;
            if (seen_in[owner] == b) continue;
            seen_in[owner] = static_cast<u32>(b);
            ++o.bodies;
            const auto at = std::lower_bound(o.filters.begin(), o.filters.end(), filter);
            if (at == o.filters.end() || *at != filter) o.filters.insert(at, filter);
        }
    }
    return index;
}

ActorCollision CollisionIndex::of(const model::Actor& actor) const {
    ActorCollision out;
    for (const model::ComponentInstance& comp : actor.components) {
        if (comp.system == static_instance_system()) {
            out.component = &comp;
            break;
        }
    }
    const auto stock_owner = [&](u32 owner, CollisionSource source) {
        const OwnerWords& o = owners_[owner];
        if (o.triangles == 0) return;   // owns raycast geometry only: no solver shape to restyle
        out.source = source;
        out.shipped = o.filters;
        out.bodies = o.bodies;
        out.triangles = o.triangles;
    };
    const auto nodeid = static_cast<u64>(actor.nodeid);
    const std::optional<FieldId> asset_field = record_field_id(static_instance_system(), "asset");
    const bool released = released_.contains(nodeid);
    const auto owner = owner_of_nodeid_.find(nodeid);
    if (owner != owner_of_nodeid_.end() && !released) {
        stock_owner(owner->second, CollisionSource::Stock);
    } else if ((released || !level_actors_.contains(nodeid)) && out.component != nullptr && asset_field) {
        // The order the export resolves an asset in (assembler/collision_stage.cpp, collect_edits, §6.6).
        if (std::optional<u64> asset = asset_of(*out.component, *asset_field)) {
            if (const auto carried = carried_.find(*asset); carried != carried_.end()) {
                out.source = derived_models_.contains(*asset) ? CollisionSource::Derived : CollisionSource::Carried;
                out.triangles = carried->second.triangles;
                out.surface = chosen_collision_surface(*out.component).value_or(carried->second.surface);
                out.visible_faces = carried->second.visible_faces;
            } else {
                if (const auto root = keep_all_root_.find(*asset); root != keep_all_root_.end()) asset = root->second;
                if (const auto source = owner_of_asset_.find(*asset); source != owner_of_asset_.end()) {
                    stock_owner(source->second, CollisionSource::StockCopy);
                } else if (const auto mesh = mesh_triangles_.find(*asset); mesh != mesh_triangles_.end()) {
                    out.source = CollisionSource::Imported;
                    out.triangles = mesh->second;
                    out.surface = chosen_collision_surface(*out.component).value_or(~0ull);
                }
            }
        }
    }
    if (out.source == CollisionSource::None) out.component = nullptr;
    if (out.component != nullptr) return out;
    // A movable object: its model is an instance model, and its body comes from that model.
    const std::optional<model::physics::Body> body = model::physics::body(actor);
    if (!body || !body->uses_instance_model()) return out;
    static const CsNameHash instance_model = system_of_type("CInstanceModelCRWin10");
    static const std::optional<FieldId> drawn = record_field_id(instance_model, "asset");
    for (const model::ComponentInstance& comp : actor.components) {
        if (comp.system != instance_model || !drawn) continue;
        const std::optional<u64> asset = asset_of(comp, *drawn);
        const auto mesh = asset ? mesh_triangles_.find(*asset) : mesh_triangles_.end();
        if (mesh == mesh_triangles_.end()) continue;
        out.component = &comp;
        out.source = CollisionSource::Imported;
        out.triangles = mesh->second;
        out.surface = chosen_collision_surface(comp).value_or(~0ull);
        out.movable = true;
        break;
    }
    return out;
}

std::optional<model::BodyPatch> smoothing_collision_patch(const model::Document& doc,
                                                          std::vector<SmoothingCollision> smoothing) {
    const model::Resource* res = bvh_resource(doc);
    const auto* body = res != nullptr ? std::get_if<model::OpaqueBody>(&res->body) : nullptr;
    if (body == nullptr) return std::nullopt;
    Result<BvhModel> collision = bvh_model_from_body(*body);
    if (!collision.has_value()) return std::nullopt;
    BvhModel& m = collision.value();
    std::sort(smoothing.begin(), smoothing.end(), [](const SmoothingCollision& a, const SmoothingCollision& b) { return a.key < b.key; });
    std::erase_if(smoothing, untouched);
    m.smoothing = std::move(smoothing);
    model::BodyPatch patch;
    patch.kind = res->kind;
    patch.name = res->name;
    patch.before = *body;
    patch.after = bvh_model_to_body(m);
    return patch;
}

std::vector<CollisionSlab> level_slabs(const model::Document& doc) {
    const model::OpaqueBody* bvh_body = opaque_body(doc, bvh_emitter().type_name);
    const model::OpaqueBody* phys_body = opaque_body(doc, physics_emitter().type_name);
    if (bvh_body == nullptr || phys_body == nullptr) return {};
    return level_slabs(*bvh_body, *phys_body);
}

std::vector<CollisionSlab> level_slabs(const model::OpaqueBody& bvh_body, const model::OpaqueBody& phys_body) {
    const Result<BvhModel> bvh = bvh_model_from_body(bvh_body);
    const Result<PhysicsModel> physics = physics_model_from_body(phys_body);
    if (!bvh.has_value() || !physics.has_value()) return {};
    const Result<BvhResource> stock_bvh = decode_bvh_resource(bvh.value().stock);
    const Result<PhysicsResource> stock_physics = decode_physics_resource(physics.value().stock);
    if (!stock_bvh.has_value() || !stock_physics.has_value()) return {};
    const std::vector<u32>& owner = bvh.value().geom_owner;
    std::vector<Triangle> prop_render;
    for (const CollisionTriangle& t : collision_triangles(stock_bvh.value())) {
        if (t.geom_id < owner.size() && owner[t.geom_id] != kWorldOwned) prop_render.push_back({t.v0, t.v1, t.v2});
    }
    return find_slabs(solver_triangles(stock_physics.value()), prop_render);
}

std::vector<SolverTriangle> level_solver_triangles(const model::Document& doc) {
    const model::OpaqueBody* phys_body = opaque_body(doc, physics_emitter().type_name);
    return phys_body != nullptr ? level_solver_triangles(*phys_body) : std::vector<SolverTriangle>{};
}

std::vector<SolverTriangle> level_solver_triangles(const model::OpaqueBody& phys_body) {
    const Result<PhysicsModel> physics = physics_model_from_body(phys_body);
    if (!physics.has_value()) return {};
    const Result<PhysicsResource> stock = decode_physics_resource(physics.value().stock);
    return stock.has_value() ? solver_triangles(stock.value()) : std::vector<SolverTriangle>{};
}

}  // namespace echo::codecs
