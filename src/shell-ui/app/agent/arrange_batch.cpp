#include "agent/arrange_batch.hpp"

#include <algorithm>
#include <cmath>

#include "agent/spatial_math.hpp"

namespace echo::agent {
namespace {

Json handles_of(const ArrangeTargets& t, std::size_t count) {
    Json ids = Json::array();
    for (std::size_t i = 0; i < count && i < t.size(); ++i) ids.push(Json(t[i].handle));
    return ids;
}

Json op_named(std::string_view name) {
    Json op = Json::object();
    op.set("op", Json(std::string(name)));
    return op;
}

std::string batch(std::string_view label, Json ops) {
    if (ops.size() == 0) return {};
    Json b = Json::object();
    b.set("label", Json(std::string(label)));
    b.set("return", Json("full"));   // the per-op rows carry each op's warnings, which the menu shows (arrange_notices)
    b.set("ops", std::move(ops));
    return b.dump();
}

std::string one_op(std::string_view label, Json op) {
    Json ops = Json::array();
    ops.push(std::move(op));
    return batch(label, std::move(ops));
}

Vec3 floor_centre(const Aabb& b) noexcept { return {(b.lo.x + b.hi.x) * 0.5f, b.lo.y, (b.lo.z + b.hi.z) * 0.5f}; }

f32 reach_xz(const Aabb& b) noexcept { return 0.5f * std::max(b.hi.x - b.lo.x, b.hi.z - b.lo.z); }

const char* axis_name(int axis) { return axis == 0 ? "x" : axis == 1 ? "y" : "z"; }

}  // namespace

Aabb arrange_bounds(const ArrangeTargets& t) noexcept {
    if (t.empty()) return {};
    Aabb out = t.front().bounds;
    for (const ArrangeItem& item : t) {
        out.lo = {std::min(out.lo.x, item.bounds.lo.x), std::min(out.lo.y, item.bounds.lo.y), std::min(out.lo.z, item.bounds.lo.z)};
        out.hi = {std::max(out.hi.x, item.bounds.hi.x), std::max(out.hi.y, item.bounds.hi.y), std::max(out.hi.z, item.bounds.hi.z)};
    }
    return out;
}

std::string mirror_batch(const ArrangeTargets& t, const MirrorChoice& c) {
    if (t.empty()) return {};
    Json op = op_named("mirror");
    op.set("ids", handles_of(t, t.size()));
    if (c.centre) op.set("center", vec_json(*c.centre, 3));
    else if (c.pivot == MirrorPivot::SelectionCentre) op.set("center", vec_json(floor_centre(arrange_bounds(t)), 3));
    else if (c.pivot == MirrorPivot::WorldOrigin) op.set("center", vec_json(Vec3{}, 3));
    switch (c.kind) {
    case MirrorKind::OtherSide: op.set("mode", Json("rotate_180")); break;
    case MirrorKind::MirrorImage: op.set("mode", Json("mirror")); break;
    case MirrorKind::AcrossX:
    case MirrorKind::AcrossZ: {
        const bool across_x = (c.kind == MirrorKind::AcrossX) != g_mutant_arrange_mirror_wrong_axis;
        Json plane = Json::object();
        plane.set("normal", vec_json(across_x ? Vec3{1.f, 0.f, 0.f} : Vec3{0.f, 0.f, 1.f}, 3));
        op.set("mode", Json("mirror"));
        op.set("plane", std::move(plane));
        break;
    }
    case MirrorKind::TurnedCopies: {
        const u32 copies = std::clamp<u32>(c.copies, 2, 36);
        op.set("mode", Json("rotate"));
        op.set("count", Json(static_cast<double>(copies - 1)));
        op.set("deg", Json(360.0 / copies));
        return one_op("Mirror", std::move(op));
    }
    }
    op.set("swap_team", Json(c.swap_team));
    return one_op("Mirror", std::move(op));
}

Vec3 default_array_step(const ArrangeTargets& t) noexcept {
    const Aabb box   = arrange_bounds(t);
    const f32  width = box.hi.x - box.lo.x;
    return {width > 0.01f ? width + 0.25f : 2.f, 0.f, 0.f};
}

std::string array_batch(const ArrangeTargets& t, const ArrayChoice& c) {
    if (t.empty()) return {};
    Json op = op_named("array");
    op.set("ids", handles_of(t, t.size()));
    op.set("n", Json(static_cast<double>(std::clamp<u32>(c.count, 2, 1000))));
    op.set("step", vec_json(c.step, 3));
    if (c.turn != 0.f) op.set("turn", Json(static_cast<double>(c.turn)));
    if (c.drop_to_floor) op.set("snap", Json("surface"));
    return one_op("Array", std::move(op));
}

std::string scatter_batch(const ArrangeTargets& t, const ScatterChoice& c) {
    const Vec3 centre = floor_centre(arrange_bounds(t));
    const f32  radius = std::max(c.radius, 0.5f);
    Json       box    = Json::object();
    box.set("center", vec_json(centre, 3));
    box.set("half", vec_json(Vec3{radius, 2.f, radius}, 3));   // floors 2 m above or below the selection's
    Json ops = Json::array();
    for (std::size_t i = 0; i < t.size(); ++i) {
        Json from = Json::object();
        from.set("copy_of", Json(t[i].handle));
        Json op = op_named("scatter");
        op.set("from", std::move(from));
        op.set("box", box);
        op.set("n", Json(static_cast<double>(std::clamp<u32>(c.count, 1, 1000))));
        op.set("min_spacing", Json(static_cast<double>(std::max(c.spacing, 0.f))));
        op.set("seed", Json(static_cast<double>(c.seed + static_cast<u32>(i))));
        op.set("random_yaw", Json(c.random_turn));
        if (c.random_size) {
            Json range = Json::array();
            range.push(Json(static_cast<double>(std::min(c.size_lo, c.size_hi))));
            range.push(Json(static_cast<double>(std::max(c.size_lo, c.size_hi))));
            op.set("random_scale", std::move(range));
        }
        op.set("allow_fewer", Json(true));   // a crowded area takes what fits instead of refusing the lot
        ops.push(std::move(op));
    }
    return batch("Scatter", std::move(ops));
}

Vec3 copied_point(const CopyPlace& place, const CopySource& source, Vec3 p) noexcept {
    const Vec3 offset = p - source.pos;
    const Vec3 moved  = source.pos + place.move;
    if (dot(place.mirror, place.mirror) > 0.f) return moved + offset - place.mirror * (2.f * dot(offset, place.mirror));
    return moved + quat_rotate(quat_from_yaw_deg(place.turn), offset) * place.size;
}

Aabb copy_bounds(std::span<const CopySource> sources) noexcept {
    ArrangeTargets boxes;
    for (const CopySource& s : sources) boxes.push_back({{}, s.bounds});
    return arrange_bounds(boxes);
}

f32 row_step(f32 gap, f32 size, bool between_edges) noexcept {
    if (!between_edges) return gap;
    return gap < 0.f ? gap - size : gap + size;
}

f32 row_gap(f32 step, f32 size, bool between_edges) noexcept {
    if (!between_edges) return step;
    return step < 0.f ? std::min(step + size, -0.01f) : std::max(step - size, 0.f);
}

std::vector<CopyPlace> row_places(std::size_t sources, Vec3 size, const RowChoice& c) {
    const Vec3 step{row_step(c.gap.x, size.x, c.between_edges), row_step(c.gap.y, size.y, c.between_edges), row_step(c.gap.z, size.z, c.between_edges)};
    std::vector<CopyPlace> out;
    u32                    nth = 0;
    for (u32 y = 0; y < c.count[1]; ++y) {
        for (u32 z = 0; z < c.count[2]; ++z) {
            for (u32 x = 0; x < c.count[0]; ++x, ++nth) {
                if (nth == 0) continue;   // the original
                const Vec3 move{step.x * static_cast<f32>(x), step.y * static_cast<f32>(y), step.z * static_cast<f32>(z)};
                for (std::size_t i = 0; i < sources; ++i) out.push_back({.source = i, .move = move, .turn = c.turn * static_cast<f32>(nth)});
            }
        }
    }
    return out;
}

Vec3 mirror_normal(MirrorKind kind, Vec3 team_normal) noexcept {
    if (kind == MirrorKind::AcrossX) return {1.f, 0.f, 0.f};
    if (kind == MirrorKind::AcrossZ) return {0.f, 0.f, 1.f};
    return team_normal;
}

std::vector<CopyPlace> mirror_places(std::span<const CopySource> sources, const MirrorChoice& c, Vec3 centre, Vec3 normal) {
    std::vector<CopyPlace> out;
    const auto turned = [&](std::size_t i, f32 degrees) {
        const Vec3 offset = sources[i].pos - centre;
        out.push_back({.source = i, .move = quat_rotate(quat_from_yaw_deg(degrees), offset) - offset, .turn = degrees});
    };
    if (c.kind == MirrorKind::TurnedCopies) {
        const u32 copies = std::clamp<u32>(c.copies, 2, 36);
        for (u32 k = 1; k < copies; ++k)
            for (std::size_t i = 0; i < sources.size(); ++i) turned(i, 360.f * static_cast<f32>(k) / static_cast<f32>(copies));
        return out;
    }
    for (std::size_t i = 0; i < sources.size(); ++i) {
        if (c.kind == MirrorKind::OtherSide) {
            turned(i, 180.f);
            continue;
        }
        // The reflected heading, reached by turning: a light has no handedness, so this is its exact mirror image.
        const f32 across = yaw_deg_toward({}, normal);
        out.push_back({.source = i,
                       .move   = normal * (-2.f * dot(sources[i].pos - centre, normal)),
                       .turn   = 2.f * across + 180.f - 2.f * sources[i].heading,
                       .mirror = normal});
    }
    return out;
}

namespace {

Json copy_light_op(const CopySource& source, const CopyPlace& place) {
    Json from = Json::object();
    from.set("copy_of", Json(source.handle));
    Json op = op_named("create");
    op.set("from", std::move(from));
    op.set("at", vec_json(source.pos + place.move, 4));
    if (place.turn != 0.f) op.set("yaw", Json(static_cast<double>(place.turn)));
    return op;
}

}  // namespace

std::string landing_batch(std::span<const CopySource> sources, std::span<const CopyPlace> places) {
    Json ops = Json::array();
    for (const CopyPlace& place : places) {
        if (sources[place.source].light) continue;
        Json op = op_named("array");
        op.set("id", Json(sources[place.source].handle));
        op.set("n", Json(2.0));   // the original and this copy
        op.set("step", vec_json(place.move, 4));
        if (place.turn != 0.f) op.set("turn", Json(static_cast<double>(place.turn)));
        op.set("snap", Json("surface"));
        ops.push(std::move(op));
    }
    return batch("Row or grid", std::move(ops));
}

CopyBatch mirror_copies_batch(std::span<const CopySource> sources, std::span<const CopyPlace> places, const MirrorChoice& c, Vec3 centre) {
    ArrangeTargets objects;
    for (const CopySource& s : sources)
        if (!s.light) objects.push_back({s.handle, s.bounds});
    MirrorChoice choice = c;
    choice.centre       = centre;
    CopyBatch out;
    Json      ops = Json::array();
    if (const std::optional<Json> mirror = Json::parse(mirror_batch(objects, choice))) {
        for (const Json& op : (*mirror)["ops"].items()) {
            ops.push(op);
            out.source_of.push_back(kNoSource);
        }
    }
    for (const CopyPlace& place : places) {
        if (!sources[place.source].light) continue;
        ops.push(copy_light_op(sources[place.source], place));
        out.source_of.push_back(place.source);
    }
    out.json = batch("Mirror", std::move(ops));
    return out;
}

std::vector<std::vector<std::string>> copies_made(const Json& reply, const CopyBatch& made, std::span<const CopySource> sources) {
    std::vector<std::vector<std::string>> out(sources.size());
    const std::span<const Json>           ops = reply["ops"].items();
    for (std::size_t i = 0; i < ops.size() && i < made.source_of.size(); ++i) {
        if (made.source_of[i] != kNoSource) {
            // The copy itself is listed before its parts.
            if (ops[i]["added"].size() > 0) out[made.source_of[i]].push_back(ops[i]["added"].items()[0].as_string());
            continue;
        }
        if (ops[i]["op"].as_string() != "mirror") continue;
        for (const Json& pair : ops[i]["value"].items()) {
            const auto source = std::ranges::find(sources, pair["source"].as_string(), &CopySource::handle);
            if (source != sources.end()) out[static_cast<std::size_t>(source - sources.begin())].push_back(pair["copy"].as_string());
        }
    }
    return out;
}

std::string line_up_batch(const ArrangeTargets& t, int axis, int side) {
    if (t.size() < 2) return {};
    Json op = op_named("place");
    op.set("ids", handles_of(t, t.size()));
    op.set("line_up", Json(axis_name(axis)));
    op.set("to", Json(side < 0 ? "min" : side > 0 ? "max" : "center"));
    return one_op("Line up", std::move(op));
}

std::string spread_batch(const ArrangeTargets& t, int axis) {
    if (t.size() < 3) return {};
    Json op = op_named("place");
    op.set("ids", handles_of(t, t.size()));
    op.set("spread", Json(axis_name(axis)));
    return one_op("Spread out", std::move(op));
}

std::string grid_batch(const ArrangeTargets& t, f32 grid_m) {
    if (t.empty() || !(grid_m > 0.f)) return {};
    Json op = op_named("place");
    op.set("ids", handles_of(t, t.size()));
    op.set("grid_snap", Json(static_cast<double>(grid_m)));
    return one_op("Snap to grid", std::move(op));
}

std::string drop_batch(const ArrangeTargets& t) {
    if (t.empty()) return {};
    Json op = op_named("place");
    op.set("ids", handles_of(t, t.size()));
    op.set("snap", Json("surface"));
    return one_op("Drop to floor", std::move(op));
}

std::string on_top_batch(const ArrangeTargets& t) {
    if (t.size() < 2) return {};
    Json op = op_named("place");
    op.set("ids", handles_of(t, t.size() - 1));
    op.set("on", Json(t.back().handle));
    op.set("align", Json("top-center"));
    op.set("avoid_overlap", Json(true));
    return one_op("Place on top", std::move(op));
}

std::string beside_batch(const ArrangeTargets& t) {
    if (t.size() < 2) return {};
    const ArrangeItem& target = t.back();
    Json               ops    = Json::array();
    for (std::size_t i = 0; i + 1 < t.size(); ++i) {
        Json op = op_named("place");
        op.set("id", Json(t[i].handle));
        op.set("near", Json(target.handle));
        op.set("dist", Json(static_cast<double>(reach_xz(target.bounds) + reach_xz(t[i].bounds) + 0.1f)));
        // At the target's base height, resting on a floor within reach below; in zero-g, where nothing is below,
        // it stays level with the target instead of refusing.
        const f32 height = target.bounds.hi.y - target.bounds.lo.y;
        op.set("offset", vec_json(Vec3{0.f, -0.5f * height, 0.f}, 3));
        op.set("on", Json("floor"));
        op.set("drop_max", Json(static_cast<double>(std::max(2.f, height))));
        op.set("avoid_overlap", Json(true));
        ops.push(std::move(op));
    }
    return batch("Place beside", std::move(ops));
}

std::string replace_batch(const ArrangeTargets& t) {
    if (t.size() < 2) return {};
    Json op = op_named("model.swap");
    op.set("ids", handles_of(t, t.size() - 1));
    op.set("like", Json(t.back().handle));
    return one_op("Replace model", std::move(op));
}

std::string quest_text_after(std::string_view current, QuestChange change) {
    if (change == QuestChange::Automatic) return "auto";
    if (change == QuestChange::Hide) return "hide";
    std::vector<std::string> kept;
    for (std::size_t from = 0; from <= current.size();) {
        const std::size_t comma = std::min(current.find(',', from), current.size());
        std::string_view  token = current.substr(from, comma - from);
        while (!token.empty() && token.front() == ' ') token.remove_prefix(1);
        while (!token.empty() && token.back() == ' ') token.remove_suffix(1);
        from = comma + 1;
        if (token.empty() || token == "auto" || token == "hide") continue;
        if (change != QuestChange::Show && token.starts_with("lod-")) continue;
        kept.emplace_back(token);
    }
    if (change == QuestChange::LowerDetail) kept.insert(kept.begin(), "lod-1");
    if (change == QuestChange::LowestDetail) kept.insert(kept.begin(), "lod-2");
    std::string text;
    for (const std::string& k : kept) text += (text.empty() ? "" : ",") + k;
    return text.empty() ? "auto" : text;
}

std::string quest_batch(const ArrangeTargets& t, const std::vector<std::string>& current, QuestChange change) {
    Json ops = Json::array();
    for (std::size_t i = 0; i < t.size() && i < current.size(); ++i) {
        const std::string next = quest_text_after(current[i], change);
        if (next == current[i]) continue;
        Json fields = Json::object();
        fields.set("quest", Json(next));
        Json op = op_named("set_fields");
        op.set("id", Json(t[i].handle));
        op.set("kind", Json("actor"));
        op.set("fields", std::move(fields));
        ops.push(std::move(op));
    }
    return batch("Quest override", std::move(ops));
}

std::vector<std::string> arrange_notices(const Json& reply) {
    std::size_t              turned = 0;
    std::vector<std::string> out;
    for (const Json& op : reply["ops"].items()) {
        for (const Json& warning : op["warnings"].items()) {
            const std::string text = warning.as_string();
            if (text.starts_with("W_CHIRAL_FALLBACK")) ++turned;
            else if (!text.empty() && std::ranges::find(out, text) == out.end()) out.push_back(text);
        }
    }
    if (turned == 1) {
        out.insert(out.begin(), "Mirror: one object's model has no mirror image, so its copy was turned 180 degrees instead (W_CHIRAL_FALLBACK).");
    } else if (turned > 1) {
        out.insert(out.begin(), "Mirror: " + std::to_string(turned) +
                                    " objects' models have no mirror image, so their copies were turned 180 degrees instead (W_CHIRAL_FALLBACK).");
    }
    return out;
}

}  // namespace echo::agent
