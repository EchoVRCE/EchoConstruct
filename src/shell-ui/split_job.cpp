#include <ui/split_job.hpp>
#include <ui/app_jobs.hpp>

#include <algorithm>
#include <limits>
#include <optional>
#include <utility>
#include <string>

#include <echo/codecs/collision_split.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/mesh_cut.hpp>
#include <echo/codecs/mesh_resource.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/renderer/mesh_scene.hpp>

namespace echo::ui {
namespace {

// world = R S model + t, as the export places a prop.
Vec3 placed(const Trs& pose, Vec3 v) {
    const double x = pose.rot.x, y = pose.rot.y, z = pose.rot.z, w = pose.rot.w;
    const double r[3][3] = {{1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)},
                            {2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)},
                            {2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)}};
    const double s[3] = {double(v.x) * pose.scale.x, double(v.y) * pose.scale.y, double(v.z) * pose.scale.z};
    double out[3];
    for (int i = 0; i < 3; ++i) out[i] = r[i][0] * s[0] + r[i][1] * s[1] + r[i][2] * s[2];
    return {static_cast<f32>(out[0] + pose.pos.x), static_cast<f32>(out[1] + pose.pos.y), static_cast<f32>(out[2] + pose.pos.z)};
}

Status refusal(std::string code, std::string message) {
    Status status;
    status.add({Severity::Blocking, std::move(code), std::move(message), {}, {}});
    return status;
}

Status from(std::span<const Diagnostic> diagnostics) {
    Status status;
    for (const Diagnostic& d : diagnostics) status.add(d);
    return status;
}

model::OpaqueBody* opaque_body(model::Document& doc, std::string_view type_name) {
    const auto name = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(type_name)));
    for (model::Resource& r : doc.resources)
        if (r.kind == model::ResourceKind::Opaque && r.name == name) return std::get_if<model::OpaqueBody>(&r.body);
    return nullptr;
}

const model::Resource* opaque_resource(const model::Document& doc, std::string_view type_name) {
    const auto name = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(type_name)));
    for (const model::Resource& r : doc.resources)
        if (r.kind == model::ResourceKind::Opaque && r.name == name) return &r;
    return nullptr;
}

bool same_body(const model::OpaqueBody& a, const model::OpaqueBody& b) {
    return a.layout == b.layout
           && std::ranges::equal(a.fields, b.fields, [](const model::OpaqueRawField& x, const model::OpaqueRawField& y) {
                  return x.id == y.id && x.kind == y.kind && x.bytes == y.bytes;
              });
}

// Each group's collision now: its model's carried soup, else the lowest-nodeid stock owner's soup of the root
// (what every copy of the root collides as, §6.6). Empty when the level has no collision model.
std::vector<std::optional<codecs::CarriedCollision>> soups_from(const SplitInputs& in) {
    std::vector<std::optional<codecs::CarriedCollision>> soups(in.groups.size());
    const model::Resource* bvh_res = opaque_resource(in.tables, codecs::bvh_emitter().type_name);
    if (bvh_res == nullptr) return soups;
    Result<codecs::BvhModel> bvh = codecs::bvh_model_from_body(std::get<model::OpaqueBody>(bvh_res->body));
    if (!bvh.has_value()) return soups;
    const model::Resource* materials_res = opaque_resource(in.tables, codecs::material_types_emitter().type_name);
    const model::OpaqueBody* materials = materials_res != nullptr ? std::get_if<model::OpaqueBody>(&materials_res->body) : nullptr;
    std::optional<codecs::CarriedCollision> stock;
    for (const codecs::CollisionOwner& owner : bvh.value().owners) {
        if (owner.asset != in.root) continue;
        if ((stock = codecs::collision_of_prop(bvh.value(), materials, owner.nodeid))) break;
    }
    for (std::size_t g = 0; g < in.groups.size(); ++g) {
        const codecs::CarriedCollision* carried = codecs::carried_collision_of(bvh.value(), in.groups[g].model);
        soups[g] = carried != nullptr ? std::optional(*carried) : stock;
    }
    return soups;
}

std::size_t body_bytes(const model::OpaqueBody& body) {
    std::size_t bytes = sizeof body;
    for (const model::OpaqueRawField& f : body.fields) bytes += sizeof f + f.bytes.size();
    return bytes;
}

// A table body set by a split. Its first apply moves in a copy the job made, so the install neither allocates
// nor copies the body; redo and undo copy, as SetResourceBodyCommand does. The journal entry stays the
// set-body command's, so a reopened project replays it as one.
class InstallBody final : public model::Command {
public:
    InstallBody(ResourceId resource, model::OpaqueBody next, model::OpaqueBody previous, std::string label)
        : resource_(resource), first_(next), next_(std::move(next)), previous_(std::move(previous)), label_(std::move(label)) {}

    void apply(model::DocumentEditor& editor) override {
        if (first_) {
            editor.set_resource_body(resource_, std::move(*first_));
            first_.reset();
            return;
        }
        editor.set_resource_body(resource_, next_);
    }
    void        revert(model::DocumentEditor& editor) override { editor.set_resource_body(resource_, previous_); }
    std::string label() const override { return label_; }
    CommandId   coalesce_key() const override { return CommandId{0}; }
    std::size_t approx_bytes() const override { return sizeof(*this) + label_.size() + body_bytes(next_) + body_bytes(previous_); }

private:
    ResourceId                       resource_;
    std::optional<model::OpaqueBody> first_;
    model::OpaqueBody                next_, previous_;
    std::string                      label_;
};

// The changed tables' set-body commands. Authoring serialises each whole body for the journal, which is most of
// what installing them costs, so it is done here and the install only applies them.
Status author_bodies(const SplitInputs& in, SplitResult& out) {
    const auto author = [&](std::string_view type, std::optional<model::OpaqueBody>& next, const model::OpaqueBody* before) -> Status {
        const model::Resource* r = opaque_resource(in.tables, type);
        std::optional<model::OpaqueBody> body = std::exchange(next, std::nullopt);
        if (!body || r == nullptr) return {};
        if (before == nullptr) before = &std::get<model::OpaqueBody>(r->body);
        if (same_body(*before, *body)) return {};
        Result<persist::AuthoredCommand> authored = persist::author_set_resource_body(r->id, r->name, *body, *before, in.label);
        if (!authored.has_value()) return from(authored.diagnostics());
        authored.value().command = std::make_unique<InstallBody>(r->id, std::move(*body), *before, in.label);
        out.body_commands.push_back(std::move(authored.value()));
        return {};
    };
    const model::OpaqueBody* stock_instances = in.static_instances_before ? &*in.static_instances_before : nullptr;
    if (Status s = author(codecs::static_instance_emitter().type_name, out.static_instances, stock_instances); !s.ok()) return s;
    if (Status s = author(codecs::lightmap_uv_emitter().type_name, out.lightmap_pool, nullptr); !s.ok()) return s;
    return author(codecs::bvh_emitter().type_name, out.collision, nullptr);
}

bool keeps(const codecs::KeepSet& kept, u32 row, u32 triangle) {
    if (kept.empty()) return true;
    if (row >= kept.size()) return false;
    return std::ranges::any_of(kept[row], [&](const model::KeptRange& r) { return triangle >= r.first && triangle - r.first < r.count; });
}

u64 kept_triangles(const codecs::KeepSet& kept, std::span<const u32> row_triangles) {
    u64 n = 0;
    if (kept.empty()) {
        for (u32 t : row_triangles) n += t;
        return n;
    }
    for (const auto& row : kept)
        for (const model::KeptRange& r : row) n += r.count;
    return n;
}

// The root's near tier as one triangle list in model space, row after row.
struct NearTier {
    std::vector<Vec3>             pos;
    std::vector<std::vector<u32>> idx;    // per near row, row-local vertex indices offset into `pos`
    std::vector<u32>              rows;   // mesh-table row of each near row
    std::vector<u32>              row_triangles;
};

std::optional<NearTier> near_tier(const codecs::MeshResourceReader& reader) {
    NearTier tier;
    tier.rows = reader.resource().rows_for_distance(0.0f);
    tier.row_triangles = codecs::near_row_triangles(reader.resource());
    for (const u32 row : tier.rows) {
        const std::vector<float> p = reader.positions(row);
        const u32 base = static_cast<u32>(tier.pos.size());
        for (std::size_t i = 0; i + 2 < p.size(); i += 3) tier.pos.push_back({p[i], p[i + 1], p[i + 2]});
        std::vector<u32> ix = reader.indices(row);
        for (u32& i : ix) i += base;
        tier.idx.push_back(std::move(ix));
    }
    return tier;
}

bool g_split_face_refuses = false;

std::optional<Vec3> face_centroid(const std::vector<float>& p, const std::vector<u32>& ix, u32 triangle) {
    if (std::size_t{triangle} * 3 + 2 >= ix.size()) return std::nullopt;
    Vec3 c{};
    for (std::size_t k = 0; k < 3; ++k) {
        const std::size_t v = std::size_t{ix[std::size_t{triangle} * 3 + k]} * 3;
        if (v + 2 >= p.size()) return std::nullopt;
        c.x += p[v] / 3.0f;
        c.y += p[v + 1] / 3.0f;
        c.z += p[v + 2] / 3.0f;
    }
    return c;
}

// The near-tier face closest to `at`; a tie goes to the lowest row, then the lowest triangle.
std::optional<codecs::TriangleRef> nearest_near_face(const codecs::MeshResourceReader& reader, const std::vector<u32>& near, Vec3 at) {
    std::optional<codecs::TriangleRef> best;
    float best_d = std::numeric_limits<float>::infinity();
    for (u32 r = 0; r < near.size(); ++r) {
        const std::vector<u32> ix = reader.indices(near[r]);
        const std::vector<float> p = reader.positions(near[r]);
        for (u32 t = 0; std::size_t{t} * 3 + 2 < ix.size(); ++t) {
            const std::optional<Vec3> c = face_centroid(p, ix, t);
            if (!c) continue;
            const float dx = c->x - at.x, dy = c->y - at.y, dz = c->z - at.z;
            const float d = dx * dx + dy * dy + dz * dz;
            if (d < best_d) {
                best_d = d;
                best = codecs::TriangleRef{r, t};
            }
        }
    }
    return best;
}

// The faces a pick named, as triangles of the root's near tier.
Result<std::vector<codecs::TriangleRef>> root_refs(const SplitInputs& in, const codecs::MeshResourceReader& root, const NearTier& tier) {
    const codecs::MeshResourceReader* drawn = &root;
    codecs::MeshResourceReader derived_reader;
    const bool cut = in.selected_recipe && !in.selected_recipe->kept.empty();
    if (cut) {
        Result<codecs::DerivedModel> derived = codecs::derive_model(*in.selected_recipe, in.root_bytes->header, in.root_bytes->gpu, in.groups.front().model);
        if (!derived.has_value()) return Result<std::vector<codecs::TriangleRef>>(std::vector<Diagnostic>(derived.diagnostics().begin(), derived.diagnostics().end()));
        std::string error;
        if (!derived_reader.decode(derived.value().bytes.header, derived.value().bytes.gpu, error)) {
            return Result<std::vector<codecs::TriangleRef>>({{Severity::Blocking, "UI.SPLIT.DERIVED", "The prop's model could not be read: " + error, {}, {}}});
        }
        drawn = &derived_reader;
    }
    const std::vector<u32> near = drawn->resource().rows_for_distance(0.0f);
    std::vector<codecs::TriangleRef> out;
    u32 moved = 0;
    for (const FaceRef& f : in.faces) {
        const auto at = std::ranges::find(near, f.mesh_row);
        std::optional<codecs::TriangleRef> ref;
        if (at != near.end()) {
            ref = codecs::TriangleRef{static_cast<u32>(at - near.begin()), f.triangle};
        } else if (!g_split_face_refuses) {
            // A face picked on a farther detail level: the game draws the nearest level up close, so its closest
            // face there is the one the user meant.
            const std::optional<Vec3> picked = face_centroid(drawn->positions(f.mesh_row), drawn->indices(f.mesh_row), f.triangle);
            if (picked) ref = nearest_near_face(*drawn, near, *picked);
            moved += ref.has_value();
        }
        if (!ref) {
            return Result<std::vector<codecs::TriangleRef>>({{Severity::Blocking, "UI.SPLIT.FACE",
                                                              "A selected face is no longer part of the prop's model. Select the faces again.", {}, {}}});
        }
        const std::optional<codecs::TriangleRef> rooted = cut ? codecs::root_triangle(in.selected_recipe->kept, tier.row_triangles, *ref) : ref;
        if (!rooted || rooted->row >= tier.row_triangles.size() || rooted->triangle >= tier.row_triangles[rooted->row]) {
            return Result<std::vector<codecs::TriangleRef>>({{Severity::Blocking, "UI.SPLIT.FACE",
                                                              "A selected face is no longer part of the prop's model. Select the faces again.", {}, {}}});
        }
        out.push_back(*rooted);
    }
    std::ranges::sort(out);
    out.erase(std::unique(out.begin(), out.end()), out.end());
    Result<std::vector<codecs::TriangleRef>> refs(std::move(out));
    if (moved > 0) {
        refs.add({Severity::Info, "UI.SPLIT.FACE_NEAREST",
                  std::to_string(moved) + (moved == 1 ? " selected face was" : " selected faces were")
                      + " on a farther detail level of the prop; the closest face up close was used instead.",
                  {}, {}});
    }
    return refs;
}

// The group's collision rebuilt from its parts' render triangles (design decision, FACEDEL R6): a stock soup offset
// from the faces it stood for cannot be told apart from its neighbours' at any fixed distance.
codecs::SoupSplit split_group_soup(const codecs::CarriedCollision& soup, const NearTier& tier, const codecs::KeepSet& kept,
                                   const std::vector<std::vector<u8>>& taken) {
    std::vector<u32> idx;
    std::vector<u8> flags;
    for (u32 row = 0; row < tier.idx.size(); ++row) {
        const std::vector<u32>& ix = tier.idx[row];
        for (u32 t = 0; t * 3 + 2 < ix.size(); ++t) {
            if (!keeps(kept, row, t)) continue;
            idx.insert(idx.end(), {ix[t * 3], ix[t * 3 + 1], ix[t * 3 + 2]});
            flags.push_back(t < taken[row].size() ? taken[row][t] : u8{0});
        }
    }
    return codecs::rebuild_soup(soup, tier.pos, idx, flags);
}

bool g_rest_names_itself = false;

Status one_side_refusal() {
    return refusal("UI.CUT.ONE_SIDE", "The plane does not cross the prop's model, so there is no second half to keep.");
}

// Box Cut on an imported mesh: the cut body replaces the mesh, or the prop's own copy of it.
SplitResult box_cut_import(const SplitInputs& in) {
    SplitResult out;
    const SplitGroup& group = in.groups.front();
    codecs::RowCutStats stats;
    Result<model::MeshBody> cut = codecs::cut_mesh_body(*group.mesh, {*in.box, in.caps}, stats);
    if (!cut.has_value()) {
        out.status = from(cut.diagnostics());
        return out;
    }
    if (stats.replaced == 0) {
        out.status = refusal("UI.CUT.MISSES", "The box does not reach any of the prop's faces.");
        return out;
    }
    if (cut.value().indices.empty()) {
        out.status = refusal("UI.CUT.EVERY_FACE", "The box takes every face of the prop; delete the prop instead.");
        return out;
    }
    out.taken_triangles = stats.replaced;
    out.open_chains = stats.open_chains;
    SplitGroupResult result;
    result.rest.mesh = std::move(cut.value());
    if (!result.rest.mesh->split_root) result.rest.mesh->split_root = group.mesh_id;
    if (group.rest_key == group.model && !g_rest_names_itself) result.rest.mesh->split_root = group.mesh->split_root;
    if (in.piece_box) {
        codecs::RowCutStats piece_stats;
        Result<model::MeshBody> piece = codecs::cut_mesh_body(*group.mesh, {*in.piece_box, in.caps}, piece_stats);
        if (!piece.has_value()) {
            out.status = from(piece.diagnostics());
            return out;
        }
        if (piece_stats.replaced == 0 || piece.value().indices.empty()) {
            out.status = one_side_refusal();
            return out;
        }
        result.piece.mesh = std::move(piece.value());
        if (!result.piece.mesh->split_root) result.piece.mesh->split_root = group.mesh_id;
    }
    out.groups.push_back(std::move(result));
    return out;
}

SplitResult run_import(const SplitInputs& in) {
    if (in.box) return box_cut_import(in);
    SplitResult out;
    const SplitGroup& group = in.groups.front();
    const model::MeshBody& body = *group.mesh;
    const std::size_t triangles = body.indices.size() / 3;
    std::vector<u8> taken(triangles, 0);
    for (const FaceRef& f : in.faces) {
        if (f.triangle >= triangles) {
            out.status = refusal("UI.SPLIT.FACE", "A selected face is no longer part of the prop's model. Select the faces again.");
            return out;
        }
        out.taken_triangles += taken[f.triangle] == 0;
        taken[f.triangle] = 1;
    }
    model::MeshBody source = body;
    if (!source.split_root) source.split_root = group.mesh_id;
    Result<codecs::BodySplit> split = codecs::split_mesh_body(source, taken);
    if (!split.has_value()) {
        out.status = from(split.diagnostics());
        return out;
    }
    SplitGroupResult result;
    result.rest.mesh = std::move(split.value().rest);
    // Changed in place, the rest is the root itself: it cannot name itself as its own root.
    if (group.rest_key == group.model && !g_rest_names_itself) result.rest.mesh->split_root = body.split_root;
    if (!in.delete_piece) result.piece.mesh = std::move(split.value().piece);
    out.groups.push_back(std::move(result));
    return out;
}

bool g_count_by_asset = false;

float axis_of(const Vec3& v, int a) { return a == 0 ? v.x : a == 1 ? v.y : v.z; }

Vec3 rotated(const Quat& q, Vec3 v) { return placed(Trs{q, {}, {1, 1, 1}}, v); }

bool g_box_cut_keeps_soup = false;

// One group of a Box Cut: its model with the cut appended, its collision re-made from the cut model's own faces, and
// with cut_collision the box (three slabs through its centre, each reaching its half-depth) cut from unowned collision.
Status box_cut_group(const SplitInputs& in, std::size_t g, const model::ModelEditBody& recipe, const std::optional<codecs::CarriedCollision>& soup,
                     SplitGroupResult& result, std::vector<u64>& release, std::vector<codecs::CarriedCollision>& carry,
                     std::vector<codecs::CollisionCut>& cuts, std::vector<codecs::DerivedSpan>& spans, SplitResult& out) {
    const SplitGroup& group = in.groups[g];
    model::ModelEditBody cut_edit = recipe;
    cut_edit.cuts.push_back({*in.box, in.caps});
    Result<codecs::DerivedModel> cut_model = codecs::derive_model(cut_edit, in.root_bytes->header, in.root_bytes->gpu, group.rest_key);
    if (!cut_model.has_value()) return from(cut_model.diagnostics());
    const codecs::DeriveStats& stats = cut_model.value().stats;
    if (stats.cut_replaced == 0) {
        if (g == 0) return refusal("UI.CUT.MISSES", "The box does not reach any of the prop's faces.");
        result.skipped = true;
        return {};
    }
    if (g == 0) {
        out.taken_triangles = stats.cut_replaced;
        out.open_chains = stats.cut_open_chains;
    }
    std::optional<codecs::DerivedModel> piece_model;
    if (in.piece_box) {
        model::ModelEditBody piece_edit = recipe;
        piece_edit.cuts.push_back({*in.piece_box, in.caps});
        Result<codecs::DerivedModel> derived = codecs::derive_model(piece_edit, in.root_bytes->header, in.root_bytes->gpu, group.piece_key);
        if (!derived.has_value()) return from(derived.diagnostics());
        if (derived.value().stats.cut_replaced == 0) {
            if (g == 0) return one_side_refusal();
            result.skipped = true;
            return {};
        }
        piece_model = std::move(derived.value());
        result.piece.edit = std::move(piece_edit);
    }
    const auto rebuild_collision = [&](const codecs::DerivedModel& cut, u64 asset) -> Status {
        codecs::MeshResourceReader reader;
        std::string error;
        if (!reader.decode(cut.bytes.header, cut.bytes.gpu, error)) {
            return refusal("MODEL.CUT.DECODE", "The cut model does not read back: " + error);
        }
        const std::optional<NearTier> tier = near_tier(reader);
        if (!tier) return refusal("MODEL.CUT.DECODE", "The cut model has no near tier.");
        std::vector<u32> idx;
        for (const std::vector<u32>& row : tier->idx) idx.insert(idx.end(), row.begin(), row.end());
        const std::vector<u8> none(idx.size() / 3, 0);
        codecs::SoupSplit soups = codecs::rebuild_soup(*soup, tier->pos, idx, none);
        soups.rest.asset = asset;
        carry.push_back(std::move(soups.rest));
        return {};
    };
    if (soup && !g_box_cut_keeps_soup) {
        if (Status s = rebuild_collision(cut_model.value(), group.rest_key); !s.ok()) return s;
        if (piece_model) {
            if (Status s = rebuild_collision(*piece_model, group.piece_key); !s.ok()) return s;
        }
        release.insert(release.end(), group.props.begin(), group.props.end());
    }
    if (in.cut_collision && !in.piece_box) {
        const Obb& box = *in.box;
        for (const Trs& pose : group.poses) {
            for (int a = 0; a < 3; ++a) {
                const int u = (a + 1) % 3, v = (a + 2) % 3;
                const auto corner = [&](float su, float sv, float sa) {
                    float local[3]{};
                    local[u] = su * axis_of(box.half, u);
                    local[v] = sv * axis_of(box.half, v);
                    local[a] = sa * axis_of(box.half, a);
                    const Vec3 r = rotated(box.rot, {local[0], local[1], local[2]});
                    return placed(pose, {box.pos.x + r.x, box.pos.y + r.y, box.pos.z + r.z});
                };
                const Vec3 m0 = corner(-1, -1, 0), m1 = corner(1, -1, 0), m2 = corner(1, 1, 0), m3 = corner(-1, 1, 0);
                const Vec3 top = corner(0, 0, 1), bottom = corner(0, 0, -1);
                const float depth = 0.5f * std::sqrt((top.x - bottom.x) * (top.x - bottom.x) + (top.y - bottom.y) * (top.y - bottom.y)
                                                     + (top.z - bottom.z) * (top.z - bottom.z));
                cuts.push_back({{m0, m1, m2}, depth, depth});
                cuts.push_back({{m0, m2, m3}, depth, depth});
            }
        }
    }
    for (std::size_t p = 0; p < group.props.size(); ++p) {
        spans.push_back({group.props[p], group.props[p], group.poses[p], cut_model.value().vertex_source});
        if (piece_model) spans.push_back({group.pieces[p], group.props[p], group.poses[p], piece_model->vertex_source});
    }
    result.rest.edit = std::move(cut_edit);
    return {};
}

}  // namespace

void set_split_count_by_asset(bool on) noexcept { g_count_by_asset = on; }
void set_split_box_cut_keeps_soup(bool on) noexcept { g_box_cut_keeps_soup = on; }
void set_split_rest_names_itself(bool on) noexcept { g_rest_names_itself = on; }
void set_split_face_heal_mutant_for_test(bool refuse) noexcept { g_split_face_refuses = refuse; }
bool split_count_by_asset() noexcept { return g_count_by_asset; }

std::optional<codecs::CarriedCollision> part_soup(const render::MeshBlobs& root_bytes, const codecs::KeepSet& kept,
                                                  const codecs::CarriedCollision& root_soup, bool visible_faces) {
    codecs::MeshResourceReader root;
    std::string error;
    if (!root.decode(root_bytes.header, root_bytes.gpu, error)) return std::nullopt;
    const std::optional<NearTier> tier = near_tier(root);
    if (!tier) return std::nullopt;
    std::vector<u32> idx;
    std::vector<u8> flags;
    for (u32 row = 0; row < tier->idx.size(); ++row) {
        const std::vector<u32>& ix = tier->idx[row];
        for (u32 t = 0; t * 3 + 2 < ix.size(); ++t) {
            idx.insert(idx.end(), {ix[t * 3], ix[t * 3 + 1], ix[t * 3 + 2]});
            flags.push_back(keeps(kept, row, t) ? u8{1} : u8{0});
        }
    }
    codecs::CarriedCollision out = visible_faces ? codecs::match_visible_faces(root_soup, tier->pos, idx, flags, true)
                                                 : codecs::split_soup(root_soup, tier->pos, idx, flags).taken;
    out.visible_faces = visible_faces;
    return out;
}

namespace {
bool g_import_pieces_rowless = false;

// A piece split off an import is a new prop: it takes its source's static-instance row and no lightmap rows, so the
// bake charts it afresh, and its model an asset row with one shaderset per submesh it kept. Without the rows neither
// the export nor a bound bake can place it, nor a copy of it.
void give_import_pieces_rows(const SplitInputs& in, SplitResult& out) {
    const SplitGroup& group = in.groups.front();
    if (g_import_pieces_rowless || out.groups.empty() || !out.groups.front().piece.mesh) return;
    std::vector<codecs::DerivedSpan> spans;
    for (std::size_t p = 0; p < group.props.size() && p < group.pieces.size(); ++p) spans.push_back({group.pieces[p], group.props[p], group.poses[p], {}});
    model::Document tables = in.tables;
    const Status carried = codecs::carry_spans(tables, spans);
    if (std::ranges::any_of(carried.diagnostics(), [](const Diagnostic& d) { return d.code == "LIGHTMAP.CARRY.NO_POOL"; })) return;
    if (!carried.ok()) {
        out.status = carried;
        return;
    }
    const SplitGroupResult& cut = out.groups.front();
    std::vector<codecs::MeshRowFit> fits{{group.piece_key, group.model, static_cast<u32>(cut.piece.mesh->submeshes.size())}};
    if (cut.rest.mesh) fits.push_back({group.rest_key, group.model, static_cast<u32>(cut.rest.mesh->submeshes.size())});
    if (Result<std::size_t> fitted = codecs::fit_mesh_asset_rows(tables, fits); !fitted.has_value()) {
        out.status = from(fitted.diagnostics());
        return;
    }
    if (const model::OpaqueBody* si = opaque_body(tables, codecs::static_instance_emitter().type_name)) out.static_instances = *si;
    if (const model::OpaqueBody* uv = opaque_body(tables, codecs::lightmap_uv_emitter().type_name)) out.lightmap_pool = *uv;
    if (in.author_bodies) {
        if (Status authored = author_bodies(in, out); !authored.ok()) out.status = authored;
    }
}
}  // namespace

void set_split_import_pieces_rowless(bool on) noexcept { g_import_pieces_rowless = on; }

namespace {
bool g_slice_keeps_one = false;
}
void set_split_slice_keeps_one(bool on) noexcept { g_slice_keeps_one = on; }
bool split_slice_keeps_one() noexcept { return g_slice_keeps_one; }

namespace {
bool g_slice_two_steps = false;
}  // namespace

void set_split_slice_two_steps(bool on) noexcept { g_slice_two_steps = on; }
bool split_slice_two_steps() noexcept { return g_slice_two_steps; }

SplitResult run_split(const SplitInputs& in) {
    const auto started = std::chrono::steady_clock::now();
    SplitResult out;
    const auto finish = [&] {
        out.elapsed = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - started);
        return std::move(out);
    };
    if (in.groups.empty() || (in.faces.empty() && !in.box)) {
        out.status = refusal("UI.SPLIT.NOTHING", "Select the faces to split off first.");
        return finish();
    }
    if (in.groups.front().mesh) {
        out = run_import(in);
        if (out.status.ok()) give_import_pieces_rows(in, out);
        return finish();
    }

    codecs::MeshResourceReader root;
    std::string error;
    if (!in.root_bytes || !root.decode(in.root_bytes->header, in.root_bytes->gpu, error)) {
        out.status = refusal("MODEL.ROOT.MISSING", "The prop's model is not in the game files this editor reads.");
        return finish();
    }
    const std::optional<NearTier> tier = near_tier(root);
    Result<std::vector<codecs::TriangleRef>> refs = in.box ? Result<std::vector<codecs::TriangleRef>>(std::vector<codecs::TriangleRef>{})
                                                           : root_refs(in, root, *tier);
    if (!refs.has_value()) {
        out.status = from(refs.diagnostics());
        return finish();
    }
    out.status = from(refs.diagnostics());
    out.taken_triangles = static_cast<u32>(refs.value().size());
    std::vector<std::vector<u8>> taken(tier->row_triangles.size());
    for (u32 r = 0; r < taken.size(); ++r) taken[r].assign(tier->row_triangles[r], 0);
    for (const codecs::TriangleRef& ref : refs.value()) taken[ref.row][ref.triangle] = 1;

    std::vector<u64> release;
    std::vector<codecs::CarriedCollision> carry;
    std::vector<codecs::DerivedSpan> spans;
    std::vector<codecs::CollisionCut> cuts;
    const std::vector<std::optional<codecs::CarriedCollision>> table_soups = in.soups_from_tables ? soups_from(in)
                                                                                                : std::vector<std::optional<codecs::CarriedCollision>>{};
    for (std::size_t g = 0; g < in.groups.size(); ++g) {
        const SplitGroup& group = in.groups[g];
        SplitGroupResult result;
        const model::ModelEditBody recipe = group.recipe.value_or(model::ModelEditBody{Symbol64{in.root}, in.root_sha, {}, {}, {}, {}});
        const std::optional<codecs::CarriedCollision>& soup = in.soups_from_tables ? table_soups[g] : group.soup;
        if (in.box) {
            if (Status cut = box_cut_group(in, g, recipe, soup, result, release, carry, cuts, spans, out); !cut.ok()) {
                out.status = cut;
                return finish();
            }
            out.groups.push_back(std::move(result));
            continue;
        }
        Result<codecs::KeepSet> rest = codecs::keep_minus(recipe.kept, tier->row_triangles, refs.value());
        Result<codecs::KeepSet> piece = codecs::keep_only(recipe.kept, tier->row_triangles, refs.value());
        if (!rest.has_value() || !piece.has_value()) {
            out.status = from(!rest.has_value() ? rest.diagnostics() : piece.diagnostics());
            return finish();
        }
        if (kept_triangles(piece.value(), tier->row_triangles) == 0) {
            result.skipped = true;
            out.groups.push_back(std::move(result));
            continue;
        }
        if (kept_triangles(rest.value(), tier->row_triangles) == 0) {
            out.status = refusal("UI.SPLIT.EVERY_FACE", "Every face of the prop is selected; duplicate or delete the prop instead.");
            return finish();
        }
        model::ModelEditBody rest_edit = recipe;
        rest_edit.kept = std::move(rest.value());
        Result<codecs::DerivedModel> rest_model = codecs::derive_model(rest_edit, in.root_bytes->header, in.root_bytes->gpu, group.rest_key);
        if (!rest_model.has_value()) {
            out.status = from(rest_model.diagnostics());
            return finish();
        }
        std::optional<codecs::DerivedModel> piece_model;
        if (!in.delete_piece) {
            model::ModelEditBody piece_edit = recipe;
            piece_edit.kept = std::move(piece.value());
            Result<codecs::DerivedModel> derived = codecs::derive_model(piece_edit, in.root_bytes->header, in.root_bytes->gpu, group.piece_key);
            if (!derived.has_value()) {
                out.status = from(derived.diagnostics());
                return finish();
            }
            piece_model = std::move(derived.value());
            result.piece.edit = std::move(piece_edit);
        }
        result.rest.edit = std::move(rest_edit);

        if (soup) {
            codecs::SoupSplit soups = split_group_soup(*soup, *tier, recipe.kept, taken);
            soups.rest.asset = group.rest_key;
            carry.push_back(std::move(soups.rest));
            if (!in.delete_piece) {
                soups.taken.asset = group.piece_key;
                carry.push_back(std::move(soups.taken));
            }
            release.insert(release.end(), group.props.begin(), group.props.end());
        }
        if (in.delete_piece && in.cut_collision) {
            std::vector<Vec3> world(tier->pos.size());
            for (const Trs& pose : group.poses) {
                std::ranges::transform(tier->pos, world.begin(), [&](Vec3 v) { return placed(pose, v); });
                for (u32 row = 0; row < tier->idx.size(); ++row) {
                    const std::vector<u32>& ix = tier->idx[row];
                    for (u32 t = 0; t * 3 + 2 < ix.size() && t < taken[row].size(); ++t) {
                        if (!taken[row][t] || !keeps(recipe.kept, row, t)) continue;
                        cuts.push_back(codecs::face_cut({world[ix[t * 3]], world[ix[t * 3 + 1]], world[ix[t * 3 + 2]]}, world, in.cut_depth));
                    }
                }
            }
        }
        for (std::size_t p = 0; p < group.props.size(); ++p) {
            spans.push_back({group.props[p], group.props[p], group.poses[p], rest_model.value().vertex_source});
            if (piece_model) spans.push_back({group.pieces[p], group.props[p], group.poses[p], piece_model->vertex_source});
        }
        out.groups.push_back(std::move(result));
    }

    model::Document tables = in.tables;
    if (!carry.empty() || !cuts.empty()) {
        std::ranges::sort(release);
        release.erase(std::unique(release.begin(), release.end()), release.end());
        if (std::optional<model::BodyPatch> patch = codecs::split_collision_patch(tables, release, carry, cuts)) out.collision = std::get<model::OpaqueBody>(std::move(patch->after));
    }
    if (!spans.empty()) {
        const Status carried = codecs::carry_spans(tables, spans);
        const bool no_pool = std::ranges::any_of(carried.diagnostics(), [](const Diagnostic& d) { return d.code == "LIGHTMAP.CARRY.NO_POOL"; });
        if (!carried.ok() && !no_pool) {
            out.status = carried;
            return finish();
        }
        if (carried.ok()) {
            if (const model::OpaqueBody* uv = opaque_body(tables, codecs::lightmap_uv_emitter().type_name)) out.lightmap_pool = *uv;
        }
    }
    // Written whole: it also holds the new models' asset rows, added before the job ran.
    if (const model::OpaqueBody* si = opaque_body(tables, codecs::static_instance_emitter().type_name)) out.static_instances = *si;
    if (in.author_bodies) {
        if (Status authored = author_bodies(in, out); !authored.ok()) out.status = authored;
    }
    return finish();
}

SplitJob::SplitJob(SplitInputs inputs) {
    // Freed on the job's thread: the table copies take milliseconds to free.
    result_ = ui::app_async([in = std::make_shared<SplitInputs>(std::move(inputs))]() mutable {
        SplitResult result = run_split(*in);
        in.reset();
        return result;
    });
}

bool SplitJob::ready() const { return result_.wait_for(std::chrono::seconds(0)) == std::future_status::ready; }

SplitResult SplitJob::wait() { return result_.get(); }

}  // namespace echo::ui
