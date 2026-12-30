#include <echo/scripting/script_points.hpp>

#include <echo/scripting/pe_section_writer.hpp>
#include <echo/scripting/script_const_export.hpp>

#include <algorithm>
#include <bit>
#include <cctype>
#include <cmath>
#include <cstring>
#include <map>
#include <string_view>

namespace echo::script {
namespace {

constexpr std::array<std::string_view, 3> kLanes{".x", ".y", ".z"};
constexpr std::array<std::string_view, 4> kPositionPortSuffixes{"position", "pos", "location", "offset"};

int lane_of(std::string_view port) {
    for (int i = 0; i < 3; ++i)
        if (port.size() > 2 && port.ends_with(kLanes[i])) return i;
    return -1;
}

std::optional<u32> lane_bits(const LiftedConstant& c, std::span<const u8> dll,
                             std::span<const PeSectionHeader> sections) {
    if (!c.is_rdata) return static_cast<u32>(c.bits);
    const std::optional<u32> at = pe_rva_to_offset(sections, static_cast<u32>(c.bits));
    if (!at || *at + 4 > dll.size()) return std::nullopt;
    u32 v = 0;
    std::memcpy(&v, dll.data() + *at, 4);
    return v;
}

Vec3 rotate(const Quat& q, Vec3 v) {
    const Vec3 u{q.x, q.y, q.z};
    const auto cross = [](Vec3 a, Vec3 b) { return Vec3{a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; };
    const Vec3 t = cross(u, v);
    const Vec3 t2{2 * t.x, 2 * t.y, 2 * t.z};
    const Vec3 c = cross(u, t2);
    return {v.x + q.w * t2.x + c.x, v.y + q.w * t2.y + c.y, v.z + q.w * t2.z + c.z};
}

}  // namespace

std::vector<ScriptPoint> script_points(const LiftFacts& facts, std::span<const u8> dll) {
    const auto sections = pe_sections(dll);
    if (!sections) return {};
    struct Lanes { std::array<const LiftedConstant*, 3> lane{}; std::size_t first{}; };
    std::map<std::pair<std::string_view, std::string_view>, Lanes> grouped;
    for (std::size_t i = 0; i < facts.constants.size(); ++i) {
        const LiftedConstant& c = facts.constants[i];
        const int lane = lane_of(c.dst_port);
        if (lane < 0) continue;
        const std::string_view base = std::string_view(c.dst_port).substr(0, c.dst_port.size() - 2);
        auto [it, fresh] = grouped.try_emplace({c.dst_node, base});
        if (fresh) it->second.first = i;
        it->second.lane[lane] = &c;
    }
    std::vector<std::pair<std::size_t, ScriptPoint>> ordered;
    for (const auto& [key, g] : grouped) {
        if (!g.lane[0] || !g.lane[1] || !g.lane[2]) continue;
        ScriptPoint p{std::string(key.first), std::string(key.second), {}, {}, {}};
        bool readable = true;
        for (int i = 0; i < 3 && readable; ++i) {
            const std::optional<u32> bits = lane_bits(*g.lane[i], dll, *sections);
            readable = bits.has_value();
            if (bits) p.bits[i] = *bits;
            const std::optional<ConstSite>& site = g.lane[i]->site;
            if (p.why_not.empty() && (!site || site->kind == ConstSiteKind::Unresolved))
                p.why_not = site ? site->why_not : "the constant's site was not located";
        }
        if (!readable) continue;
        p.value = {std::bit_cast<f32>(p.bits[0]), std::bit_cast<f32>(p.bits[1]), std::bit_cast<f32>(p.bits[2])};
        ordered.emplace_back(g.first, std::move(p));
    }
    std::sort(ordered.begin(), ordered.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<ScriptPoint> points;
    points.reserve(ordered.size());
    for (auto& [first, p] : ordered) points.push_back(std::move(p));
    return points;
}

bool is_location_point(const LiftFacts& facts, const ScriptPoint& point) {
    std::string port = point.port;
    std::transform(port.begin(), port.end(), port.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    // Generic ports (real3val, value_true, arg1, vec3param) carry no kind in their name and stay out with
    // velocity, orientation and colour ports.
    const bool position_named = std::any_of(kPositionPortSuffixes.begin(), kPositionPortSuffixes.end(),
                                            [&](std::string_view suffix) { return port.ends_with(suffix); });
    if (!position_named) return false;
    const std::string w_lane = point.port + ".w";
    return std::none_of(facts.constants.begin(), facts.constants.end(),
                        [&](const LiftedConstant& c) { return c.dst_node == point.node && c.dst_port == w_lane; });
}

std::optional<std::size_t> tie_anchor(Vec3 point, std::span<const Vec3> candidates, f32 tolerance) {
    std::optional<std::size_t> found;
    for (std::size_t i = 0; i < candidates.size(); ++i) {
        const Vec3 d{candidates[i].x - point.x, candidates[i].y - point.y, candidates[i].z - point.z};
        if (d.x * d.x + d.y * d.y + d.z * d.z > tolerance * tolerance) continue;
        if (found) return std::nullopt;
        found = i;
    }
    return found;
}

Vec3 follow_point(Vec3 point, const Trs& before, const Trs& after) {
    const Quat inverse{-before.rot.x, -before.rot.y, -before.rot.z, before.rot.w};
    const Vec3 local = rotate(inverse, {point.x - before.pos.x, point.y - before.pos.y, point.z - before.pos.z});
    const Vec3 moved = rotate(after.rot, local);
    return {moved.x + after.pos.x, moved.y + after.pos.y, moved.z + after.pos.z};
}

Result<std::vector<model::ScriptConstEdit>> script_point_edits(const LiftFacts& facts, u64 asset,
                                                               const ScriptPoint& point, Vec3 next,
                                                               PointEditMutant mutant) {
    const std::array<u32, 3> next_bits{std::bit_cast<u32>(next.x), std::bit_cast<u32>(next.y), std::bit_cast<u32>(next.z)};
    const u32 changed_x = next_bits[0] != point.bits[0] ? next_bits[0] : next_bits[1];
    std::vector<model::ScriptConstEdit> edits;
    for (int i = 0; i < 3; ++i) {
        u32 bits = next_bits[i];
        if (bits == point.bits[i]) {
            if (mutant != PointEditMutant::EveryLane) continue;
            bits = changed_x;
        }
        Result<model::ScriptConstEdit> edit =
            script_const_edit(facts, asset, point.node, point.port + std::string(kLanes[i]), bits);
        if (!edit.ok()) return std::vector<Diagnostic>(edit.diagnostics().begin(), edit.diagnostics().end());
        edits.push_back(std::move(edit.value()));
    }
    return edits;
}

}  // namespace echo::script
