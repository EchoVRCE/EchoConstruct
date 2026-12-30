#include <echo/document-model/minted_name.hpp>
#include <echo/document-model/particle_params.hpp>

#include <echo/document-model/document.hpp>
#include <echo/document-model/nested_edit.hpp>
#include <echo/document-model/physics.hpp>
#include <echo/spec-registry/registry.hpp>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <optional>
#include <string>

namespace echo::model::particle {
namespace {

const std::string kType = std::string(kSystem) + "Win10";   // the registry names layouts by resource type
constexpr std::string_view kTable = "effectparams";
constexpr std::string_view kLeaf[4] = {"SGParticleEffectParam_0", "SGParticleEffectParam_8", "SGParticleEffectParam_16",
                                       "SGParticleEffectParam_24"};

struct PoseFields {
    std::optional<FieldId> attachment, ignore_rot, offset, rot, scale;
};

const PoseFields& pose_fields() {
    static const PoseFields fields{physics::field_id(kType, "attachment"), physics::field_id(kType, "ignoreattachrot"),
                                   physics::field_id(kType, "offset"), physics::field_id(kType, "rot"),
                                   physics::field_id(kType, "scale")};
    return fields;
}

CsNameHash particle_system() {
    static const CsNameHash system = [] {
        const registry::CrLayout* layout = registry::cr_layout_for_type(registry::type_key_of_name(kType));
        return layout != nullptr ? registry::system_key_of(*layout) : CsNameHash{};
    }();
    return system;
}

Diagnostic refusal(std::string code, std::string message) {
    return {Severity::Blocking, std::move(code), std::move(message), std::string(kTable), {}};
}

template <class T>
Result<T> refused(std::string code, std::string message) {
    return Result<T>(std::vector<Diagnostic>{refusal(std::move(code), std::move(message))});
}

ParamType type_of(u32 raw) noexcept { return raw <= 3 ? static_cast<ParamType>(raw) : ParamType::Unknown; }

u64 lo_hi(u32 lo, u32 hi) noexcept { return u64{lo} | (u64{hi} << 32); }
u32 lo(u64 w) noexcept { return static_cast<u32>(w); }
u32 hi(u64 w) noexcept { return static_cast<u32>(w >> 32); }

EffectParam decode_words(const std::array<u64, 4>& w) noexcept {
    EffectParam p;
    p.name = static_cast<Symbol64>(w[0]);
    p.raw_type = lo(w[1]);
    p.type = type_of(p.raw_type);
    const std::array<u32, 5> tail = {hi(w[1]), lo(w[2]), hi(w[2]), lo(w[3]), hi(w[3])};
    const std::size_t first = g_mutant_param_value_at16 ? 1 : 0;
    for (std::size_t k = 0; k < 4; ++k) p.v[k] = std::bit_cast<f32>(tail[first + k]);
    p.pad = tail[4];
    return p;
}

std::optional<u64> word_of(const FieldValue& value) noexcept {
    if (const u64* w = std::get_if<u64>(&value.v)) return *w;
    if (const Symbol64* s = std::get_if<Symbol64>(&value.v)) return static_cast<u64>(*s);
    return std::nullopt;
}

std::optional<std::array<u64, 4>> words_of(const NestedRow& row) {
    std::array<u64, 4> w{};
    for (std::size_t k = 0; k < 4; ++k) {
        const auto leaf = std::ranges::find(row.leaves, kLeaf[k], &std::pair<std::string, FieldValue>::first);
        if (leaf == row.leaves.end()) return std::nullopt;
        const std::optional<u64> word = word_of(leaf->second);
        if (!word) return std::nullopt;
        w[k] = *word;
    }
    return w;
}

void set_word(NestedRow& row, std::size_t k, u64 word) {
    const auto leaf = std::ranges::find(row.leaves, kLeaf[k], &std::pair<std::string, FieldValue>::first);
    leaf->second.v = word;
}

Result<NestedTable> read_table(const ComponentInstance& instance) {
    if (!is_particle(instance)) return refused<NestedTable>("PARTICLE.NOT_EMITTER", "the component is not a particle emitter");
    return read_nested(instance, kTable);
}

Result<std::vector<EffectParam>> decode_rows(const NestedTable& table) {
    std::vector<EffectParam> out;
    out.reserve(table.rows.size());
    for (std::size_t i = 0; i < table.rows.size(); ++i) {
        const std::optional<std::array<u64, 4>> w = words_of(table.rows[i]);
        if (!w) {
            return refused<std::vector<EffectParam>>("PARTICLE.PARAM.ROW_SHAPE",
                                                     "effectparams row " + std::to_string(i) + " lacks one of its four words");
        }
        out.push_back(decode_words(*w));
    }
    return out;
}

const FieldValue* field(const ComponentInstance& c, const std::optional<FieldId>& id) noexcept {
    if (!id) return nullptr;
    const auto it = std::ranges::lower_bound(c.fields, *id, {}, &std::pair<FieldId, FieldValue>::first);
    return it != c.fields.end() && it->first == *id ? &it->second : nullptr;
}

Vec3 vec3_or(const FieldValue* v, Vec3 fallback) noexcept {
    const Vec3* x = v != nullptr ? std::get_if<Vec3>(&v->v) : nullptr;
    return x != nullptr ? *x : fallback;
}

Quat multiply(const Quat& a, const Quat& b) noexcept {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}

Vec3 cross(const Vec3& a, const Vec3& b) noexcept { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }

Vec3 rotate(const Quat& q, const Vec3& v) noexcept {
    const Vec3 u{q.x, q.y, q.z};
    const Vec3 t = cross(u, v);
    const Vec3 t2{2 * t.x, 2 * t.y, 2 * t.z};
    const Vec3 c = cross(u, t2);
    return {v.x + q.w * t2.x + c.x, v.y + q.w * t2.y + c.y, v.z + q.w * t2.z + c.z};
}

// The editor's Euler convention (ui::quat_from_euler_degrees), so the card and the pose agree.
Quat quat_from_degrees(const Vec3& d) noexcept {
    constexpr f32 kHalfRad = 3.14159265358979f / 360.f;
    const f32 c1 = std::cos(d.x * kHalfRad), s1 = std::sin(d.x * kHalfRad);
    const f32 c2 = std::cos(d.y * kHalfRad), s2 = std::sin(d.y * kHalfRad);
    const f32 c3 = std::cos(d.z * kHalfRad), s3 = std::sin(d.z * kHalfRad);
    return {s1 * c2 * c3 + c1 * s2 * s3, c1 * s2 * c3 - s1 * c2 * s3, c1 * c2 * s3 - s1 * s2 * c3, c1 * c2 * c3 + s1 * s2 * s3};
}

Trs compose(const Trs& parent, const Trs& local) noexcept {
    const Vec3 scaled{parent.scale.x * local.pos.x, parent.scale.y * local.pos.y, parent.scale.z * local.pos.z};
    const Vec3 offset = rotate(parent.rot, scaled);
    Trs out;
    out.pos = {parent.pos.x + offset.x, parent.pos.y + offset.y, parent.pos.z + offset.z};
    out.rot = multiply(parent.rot, local.rot);
    out.scale = {parent.scale.x * local.scale.x, parent.scale.y * local.scale.y, parent.scale.z * local.scale.z};
    return out;
}

bool descends_from(const Document& doc, const Actor& actor, ActorId root) {
    const Actor* at = &actor;
    for (std::size_t depth = 0; depth <= doc.actors.size() && at->parent; ++depth) {
        if (*at->parent == root) return true;
        at = find_actor(doc, *at->parent);
        if (at == nullptr) return false;
    }
    return false;
}

}  // namespace

bool is_particle(const ComponentInstance& instance) noexcept {
    return instance.system == particle_system() && instance.system != CsNameHash{};
}

Result<std::vector<EffectParam>> read_params(const ComponentInstance& instance) {
    Result<NestedTable> table = read_table(instance);
    if (!table.has_value()) return Result<std::vector<EffectParam>>(std::vector<Diagnostic>(table.diagnostics().begin(), table.diagnostics().end()));
    return decode_rows(table.value());
}

Result<std::vector<EffectParam>> decode_param_bytes(std::span<const u8> rows32) {
    if (rows32.size() % 32 != 0) {
        return refused<std::vector<EffectParam>>("PARTICLE.PARAM.ROW_SHAPE",
                                                 std::to_string(rows32.size()) + " bytes is not a whole number of 32 B rows");
    }
    std::vector<EffectParam> out;
    out.reserve(rows32.size() / 32);
    for (std::size_t at = 0; at < rows32.size(); at += 32) {
        std::array<u64, 4> w{};
        std::memcpy(w.data(), rows32.data() + at, 32);
        out.push_back(decode_words(w));
    }
    return out;
}

Result<ComponentInstance> set_param(const ComponentInstance& instance, const EffectParam& param) {
    if (param.type == ParamType::Unknown) {
        return refused<ComponentInstance>("PARTICLE.PARAM.TYPE_UNKNOWN", "an input of unknown type is read-only");
    }
    if (!std::ranges::all_of(param.v, [](f32 x) { return std::isfinite(x); })) {
        return refused<ComponentInstance>("E_FIELD_RANGE", "an effect input takes finite numbers only");
    }
    Result<NestedTable> read = read_table(instance);
    if (!read.has_value()) return Result<ComponentInstance>(std::vector<Diagnostic>(read.diagnostics().begin(), read.diagnostics().end()));
    NestedTable table = std::move(read.value());
    const Result<std::vector<EffectParam>> rows = decode_rows(table);
    if (!rows.has_value()) return Result<ComponentInstance>(std::vector<Diagnostic>(rows.diagnostics().begin(), rows.diagnostics().end()));

    const auto& decoded = rows.value();
    const auto hit = std::ranges::find(decoded, param.name, &EffectParam::name);
    const u32 raw_type = static_cast<u32>(param.type);
    const auto bits = [&](std::size_t k) { return std::bit_cast<u32>(param.v[k]); };
    if (hit == decoded.end()) {
        NestedRow row;
        for (std::size_t k = 0; k < 4; ++k) row.leaves.emplace_back(std::string(kLeaf[k]), FieldValue{registry::ValueKind::U64, u64{}});
        table.rows.push_back(std::move(row));
        NestedRow& added = table.rows.back();
        set_word(added, 0, static_cast<u64>(param.name));
        set_word(added, 1, lo_hi(raw_type, bits(0)));
        set_word(added, 2, lo_hi(bits(1), bits(2)));
        set_word(added, 3, lo_hi(bits(3), param.pad));
    } else {
        if (hit->type == ParamType::Unknown) {
            return refused<ComponentInstance>("PARTICLE.PARAM.TYPE_UNKNOWN",
                                              "the stored input has type " + std::to_string(hit->raw_type) + " and is read-only");
        }
        NestedRow& row = table.rows[static_cast<std::size_t>(hit - decoded.begin())];
        const bool full = g_mutant_param_full_row_write;
        if (full) set_word(row, 0, 0);
        set_word(row, 1, lo_hi(raw_type, bits(0)));
        set_word(row, 2, lo_hi(bits(1), bits(2)));
        set_word(row, 3, lo_hi(bits(3), full ? param.pad : hit->pad));
    }
    return write_nested(instance, table);
}

Result<ComponentInstance> erase_param(const ComponentInstance& instance, Symbol64 name) {
    Result<NestedTable> read = read_table(instance);
    if (!read.has_value()) return Result<ComponentInstance>(std::vector<Diagnostic>(read.diagnostics().begin(), read.diagnostics().end()));
    NestedTable table = std::move(read.value());
    const auto hit = std::ranges::find_if(table.rows, [&](const NestedRow& row) {
        const std::optional<std::array<u64, 4>> w = words_of(row);
        return w && static_cast<Symbol64>((*w)[0]) == name;
    });
    if (hit == table.rows.end()) return instance;
    table.rows.erase(hit);
    return write_nested(instance, table);
}

Result<EmitterPose> emitter_world_pose(const Document& doc, ActorId id, u32 component_index) {
    const Actor* actor = find_actor(doc, id);
    if (actor == nullptr) {
        return refused<EmitterPose>("PARTICLE.POSE.NO_ACTOR", "actor " + std::to_string(static_cast<u32>(id)) + " is not in the level");
    }
    if (component_index >= actor->components.size() || !is_particle(actor->components[component_index])) {
        return refused<EmitterPose>("PARTICLE.NOT_EMITTER",
                                    "component " + std::to_string(component_index) + " of '" + persistence::shown_actor_name(actor->name) + "' is not a particle emitter");
    }
    const ComponentInstance& emitter = actor->components[component_index];
    const PoseFields& f = pose_fields();

    EmitterPose pose;
    pose.attach_resolved = true;
    Trs attach = actor->transform;
    const FieldValue* named = field(emitter, f.attachment);
    const std::optional<u64> attachment = named != nullptr ? word_of(*named) : std::nullopt;
    if (attachment && *attachment != 0 && *attachment != ~0ull) {
        const Actor* point = find_actor_by_nodeid(doc, static_cast<ActorNameHash>(*attachment));
        pose.attach_resolved = point != nullptr && descends_from(doc, *point, actor->id);
        if (pose.attach_resolved && !g_mutant_pose_skip_attach) {
            attach.pos = point->transform.pos;
            attach.scale = point->transform.scale;
            const FieldValue* ignore = field(emitter, f.ignore_rot);
            const u32* ignore_rot = ignore != nullptr ? std::get_if<u32>(&ignore->v) : nullptr;
            if (ignore_rot == nullptr || *ignore_rot == 0) attach.rot = point->transform.rot;
        }
    }
    Trs local;
    local.pos = vec3_or(field(emitter, f.offset), {});
    local.rot = quat_from_degrees(vec3_or(field(emitter, f.rot), {}));
    local.scale = vec3_or(field(emitter, f.scale), {1.f, 1.f, 1.f});
    pose.world = compose(attach, local);
    return pose;
}

}  // namespace echo::model::particle
