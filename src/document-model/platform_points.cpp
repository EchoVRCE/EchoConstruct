#include <echo/document-model/platform_points.hpp>

#include <echo/document-model/physics.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <span>
#include <variant>

namespace echo::model {
namespace {

PlatformPointFields fields_of(std::string_view type_name) {
    const std::optional<FieldId> begin = physics::field_id(type_name, "update.beginpoint");
    const std::optional<FieldId> end   = physics::field_id(type_name, "update.endpoint");
    if (!begin || !end) return {};
    return {static_cast<CsNameHash>(static_cast<u64>(rad_hash(type_name))), *begin, *end};
}

const std::vector<PlatformPointFields>& known_fields() {
    static const std::vector<PlatformPointFields> known = [] {
        std::vector<PlatformPointFields> out;
        for (const std::string_view type : {"CPlatformCRWin10", "CR15PlatformCRWin10"}) {
            const PlatformPointFields f = fields_of(type);
            if (f.system != CsNameHash{}) out.push_back(f);
        }
        return out;
    }();
    return known;
}

const Vec3* point(const ComponentInstance& row, FieldId field) {
    const auto at = std::ranges::find(row.fields, field, &std::pair<FieldId, FieldValue>::first);
    const Vec3* v = at != row.fields.end() ? std::get_if<Vec3>(&at->second.v) : nullptr;
    return v != nullptr && std::isfinite(v->x) && std::isfinite(v->y) && std::isfinite(v->z) ? v : nullptr;
}

f32 distance2(Vec3 a, Vec3 b) {
    const f32 x = a.x - b.x, y = a.y - b.y, z = a.z - b.z;
    return x * x + y * y + z * z;
}

struct Travel {
    const ComponentInstance* row;
    Vec3                     begin, end;
};

// Rows with begin == end only turn or wait, so their points say nothing about where the object starts.
std::vector<Travel> travelling_rows(const Actor& a) {
    std::vector<Travel> out;
    for (const ComponentInstance& row : a.components) {
        const PlatformPointFields* f = platform_point_fields_of(row.system);
        if (f == nullptr) continue;
        const Vec3* begin = point(row, f->begin);
        const Vec3* end   = point(row, f->end);
        if (begin != nullptr && end != nullptr && distance2(*begin, *end) > 0.0f) out.push_back({&row, *begin, *end});
    }
    return out;
}

}  // namespace

std::span<const PlatformPointFields> platform_point_fields() { return known_fields(); }

const PlatformPointFields* platform_point_fields_of(CsNameHash system) noexcept {
    for (const PlatformPointFields& f : known_fields())
        if (f.system == system) return &f;
    return nullptr;
}

bool has_platform_rows(const Actor& a) noexcept {
    return std::ranges::any_of(a.components, [](const ComponentInstance& row) { return platform_point_fields_of(row.system) != nullptr; });
}

namespace {

Vec3 cross(Vec3 a, Vec3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }

Quat unit(Quat q) {
    const f32 n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    return n > 0.0f && std::isfinite(n) ? Quat{q.x / n, q.y / n, q.z / n, q.w / n} : Quat{0.0f, 0.0f, 0.0f, 1.0f};
}

Vec3 turned(Quat q, Vec3 v) {
    const Vec3 u{q.x, q.y, q.z};
    const Vec3 c = cross(u, v);
    const Vec3 t{2.0f * c.x, 2.0f * c.y, 2.0f * c.z};
    const Vec3 d = cross(u, t);
    return {v.x + q.w * t.x + d.x, v.y + q.w * t.y + d.y, v.z + q.w * t.z + d.z};
}

bool starts_or_ends_at(std::span<const Travel> rows, Vec3 place) {
    const f32 tolerance2 = kPlatformAnchorTolerance * kPlatformAnchorTolerance;
    return std::ranges::any_of(rows, [&](const Travel& t) { return distance2(t.begin, place) <= tolerance2 || distance2(t.end, place) <= tolerance2; });
}

}  // namespace

Vec3 carried_point(Vec3 point, const Trs& before, const Trs& after) {
    const Quat from = unit(before.rot);
    const Vec3 local = turned(Quat{-from.x, -from.y, -from.z, from.w}, {point.x - before.pos.x, point.y - before.pos.y, point.z - before.pos.z});
    const Vec3 out = turned(unit(after.rot), local);
    return {after.pos.x + out.x, after.pos.y + out.y, after.pos.z + out.z};
}

void carry_platform_rows(std::span<ComponentInstance> rows, const Trs& before, const Trs& after) {
    const bool still = before.pos.x == after.pos.x && before.pos.y == after.pos.y && before.pos.z == after.pos.z &&
                       before.rot.x == after.rot.x && before.rot.y == after.rot.y && before.rot.z == after.rot.z && before.rot.w == after.rot.w;
    if (still) return;   // a copy in place keeps its rows bit for bit; the round trip through rotations would not
    for (ComponentInstance& row : rows) {
        const PlatformPointFields* f = platform_point_fields_of(row.system);
        if (f == nullptr) continue;
        for (auto& [field, value] : row.fields) {
            Vec3* v = field == f->begin || field == f->end ? std::get_if<Vec3>(&value.v) : nullptr;
            if (v != nullptr) *v = carried_point(*v, before, after);
        }
    }
}

std::optional<RowsLeftBehind> platform_rows_left_behind(const Actor& a, const Trs* stock) {
    static const std::array<Symbol64, 2> kRestRows{rad_hash("platformcomponent_open"), rad_hash("platformcomponent_path_1")};
    const std::vector<Travel> rows = travelling_rows(a);
    if (rows.empty() || starts_or_ends_at(rows, a.transform.pos)) return std::nullopt;
    if (stock != nullptr && starts_or_ends_at(rows, stock->pos)) return RowsLeftBehind{stock->pos, a.transform.pos, rows.size(), *stock};
    // Nearest is no rule: an object moved along its travel by more than half of it stands nearer its return row.
    const Travel* rest = &rows.front();
    for (const Symbol64 name : kRestRows) {
        const auto named = std::ranges::find(rows, name, [](const Travel& t) { return t.row->instance_name; });
        if (named != rows.end()) {
            rest = &*named;
            break;
        }
    }
    return RowsLeftBehind{rest->begin, a.transform.pos, rows.size(), std::nullopt};
}

std::vector<ComponentInstance> platform_rows_reaimed(const Actor& a, const Trs* stock) {
    std::vector<ComponentInstance> out;
    const std::optional<RowsLeftBehind> behind = platform_rows_left_behind(a, stock);
    if (!behind) return out;
    const Vec3 shift{behind->at.x - behind->home.x, behind->at.y - behind->home.y, behind->at.z - behind->home.z};
    for (const Travel& t : travelling_rows(a)) {
        const PlatformPointFields& f = *platform_point_fields_of(t.row->system);
        ComponentInstance next = *t.row;
        for (auto& [field, value] : next.fields) {
            Vec3* v = field == f.begin || field == f.end ? std::get_if<Vec3>(&value.v) : nullptr;
            if (v == nullptr) continue;
            *v = behind->stock_pose ? carried_point(*v, *behind->stock_pose, a.transform) : Vec3{v->x + shift.x, v->y + shift.y, v->z + shift.z};
        }
        out.push_back(std::move(next));
    }
    return out;
}

}  // namespace echo::model
