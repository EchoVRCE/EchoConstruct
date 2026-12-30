#include <ui/lod_zone.hpp>
#include <echo/document-model/nested_edit.hpp>
#include <algorithm>
#include <cstring>
#include <variant>

namespace echo::ui {
namespace {

bool g_stem_guard = true;
bool g_owner_guard = true;
bool g_handle_write_guard = true;
bool g_field_write_guard = true;

constexpr std::size_t kBoxRowBytes = 40;
constexpr std::size_t kSphereRowBytes = 16;

template <typename T>
T read_at(std::span<const u8> row, std::size_t at) {
    T v{};
    std::memcpy(&v, row.data() + at, sizeof v);
    return v;
}
template <typename T>
void write_at(std::vector<u8>& row, std::size_t at, const T& v) {
    std::memcpy(row.data() + at, &v, sizeof v);
}

}  // namespace

std::vector<u64> lod_zone_shape_names(const model::ComponentInstance& comp) {
    std::vector<u64> names;
    Result<model::NestedTable> shapes = model::read_nested(comp, "shapes");
    if (!shapes.has_value()) return names;
    for (const model::NestedRow& row : shapes.value().rows) {
        for (const auto& [leaf, value] : row.leaves) {
            if (leaf != "name") continue;
            if (const Symbol64* sym = std::get_if<Symbol64>(&value.v)) names.push_back(static_cast<u64>(*sym));
        }
    }
    return names;
}

const codecs::ShapeRef* lod_zone_shape(const codecs::ShapeSet& set, u64 name) {
    const auto by_key = std::find_if(set.shapes.begin(), set.shapes.end(), [&](const codecs::ShapeRef& s) { return s.key == name; });
    if (by_key != set.shapes.end()) return &*by_key;
    const auto by_map1 = std::find_if(set.shapes.begin(), set.shapes.end(), [&](const codecs::ShapeRef& s) { return s.map1_key == name; });
    return by_map1 != set.shapes.end() ? &*by_map1 : nullptr;
}

std::optional<Obb> zone_box_of(u8 array, std::span<const u8> row) {
    if (array != kZoneBoxArray || row.size() < kBoxRowBytes) return std::nullopt;
    return Obb{read_at<Vec3>(row, 0), read_at<Quat>(row, 12), read_at<Vec3>(row, 28)};
}

std::optional<ZoneSphere> zone_sphere_of(u8 array, std::span<const u8> row) {
    if (array != kZoneSphereArray || row.size() < kSphereRowBytes) return std::nullopt;
    return ZoneSphere{read_at<Vec3>(row, 0), read_at<f32>(row, 12)};
}

std::vector<u8> zone_box_row(std::span<const u8> stored, const Obb& box) {
    std::vector<u8> row(stored.begin(), stored.end());
    if (row.size() < kBoxRowBytes) return row;
    write_at(row, 0, box.pos);
    write_at(row, 12, box.rot);
    write_at(row, 28, box.half);
    return row;
}

std::vector<u8> zone_sphere_row(std::span<const u8> stored, const ZoneSphere& sphere) {
    std::vector<u8> row(stored.begin(), stored.end());
    if (row.size() < kSphereRowBytes) return row;
    write_at(row, 0, sphere.centre);
    write_at(row, 12, sphere.radius);
    return row;
}

void set_lod_zone_stem_guard(bool on) { g_stem_guard = on; }
void set_lod_zone_owner_guard(bool on) { g_owner_guard = on; }
void set_lod_zone_handle_write_guard(bool on) { g_handle_write_guard = on; }
void set_lod_zone_field_write_guard(bool on) { g_field_write_guard = on; }
bool lod_zone_handle_write_guard() { return g_handle_write_guard; }
bool lod_zone_field_write_guard() { return g_field_write_guard; }
bool lod_zone_stem_guard() { return g_stem_guard; }
bool lod_zone_owner_guard() { return g_owner_guard; }

}  // namespace echo::ui
