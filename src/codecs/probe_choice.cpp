#include <echo/codecs/probe_choice.hpp>

#include <bit>
#include <cmath>

#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/static_instance_resource.hpp>
#include <echo/document-model/document.hpp>

namespace echo::codecs {

namespace {

// An imported actor's position can differ from its scene row by float noise; that is no move.
bool same_position(Vec3 a, Vec3 b) noexcept {
    constexpr f32 eps = 1e-4f;
    return std::fabs(a.x - b.x) <= eps && std::fabs(a.y - b.y) <= eps && std::fabs(a.z - b.z) <= eps;
}

}  // namespace

u32 select_probe(std::span<const ProbePoint> points, Vec3 position) noexcept {
    f32 best = std::bit_cast<f32>(0x7F7FFFFFu);   // FLT_MAX, the caller's initial *a4
    u32 probe = kNoProbeIndex;
    for (const ProbePoint& point : points) {
        const f32 dx = point.position.x - position.x;
        const f32 dy = point.position.y - position.y;
        const f32 dz = point.position.z - position.z;
        const f32 d2 = (dy * dy + dx * dx) + dz * dz;   // the engine's summation order
        if (d2 < best) {
            best = d2;
            probe = point.probeidx;
        }
    }
    return probe;
}

std::unordered_map<u64, StockProbeWord> stock_probe_words(const model::Document& doc, const StaticInstanceResource& table) {
    std::unordered_map<u64, Vec3> stock_positions;
    const auto scene_name = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(scene_emitter().type_name)));
    for (const model::Resource& r : doc.resources) {
        if (r.kind != model::ResourceKind::Opaque || r.name != scene_name) continue;
        const auto* body = std::get_if<model::OpaqueBody>(&r.body);
        Result<ImportPoses> poses = body != nullptr ? scene_import_poses_from_body(*body) : Result<ImportPoses>(ImportPoses{});
        if (poses.has_value()) {
            stock_positions.reserve(poses.value().size());
            for (const auto& [nodeid, pose] : poses.value()) stock_positions.emplace(nodeid, pose.pos);
        }
        break;
    }
    std::unordered_map<u64, StockProbeWord> out;
    out.reserve(table.instances.size());
    for (const StaticInstance& row : table.instances) {
        const auto found = stock_positions.find(row.actor);
        if (found != stock_positions.end()) out.emplace(row.actor, StockProbeWord{row.asset_word, found->second});
    }
    return out;
}

bool keeps_stock_probe_word(const StockProbeWord* stock, Vec3 position, bool stock_set) noexcept {
    return stock_set && stock != nullptr && same_position(stock->chosen_at, position);
}

u16 static_probe_word(const StockProbeWord* stock, Vec3 position, std::span<const ProbePoint> points, bool stock_set) noexcept {
    if (keeps_stock_probe_word(stock, position, stock_set)) return stock->word;
    const u32 probe = select_probe(points, position);
    return probe == kNoProbeIndex ? kNoProbeWord : static_cast<u16>(probe);
}

}  // namespace echo::codecs
