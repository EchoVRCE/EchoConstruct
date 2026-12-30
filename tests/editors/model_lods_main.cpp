// Q6: "Make lower levels" on a game model and on an imported one: the levels rise, decode again from the files the
// export writes, keep their lightmap spans, and go away with one undo.

#include <echo/codecs/emitters.hpp>
#include <echo/codecs/mesh_encoder.hpp>
#include <echo/codecs/mesh_resource.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/static_instance_resource.hpp>
#include <echo/importers/palette_index.hpp>
#include <ui/controller.hpp>
#include <ui/mesh_source.hpp>
#include <ui/model_lods.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace echo {
namespace {

int                   g_failures = 0;
std::filesystem::path g_corpus;

void inspect_check(bool ok, const std::string& what) {
    std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what.c_str());
    g_failures += !ok;
}

std::string first_message(const Status& s) { return s.diagnostics().empty() ? std::string() : s.diagnostics().front().message; }

const model::OpaqueBody* table(const model::Document& doc, std::string_view type) {
    for (const model::Resource& r : doc.resources)
        if (r.kind == model::ResourceKind::Opaque && static_cast<u64>(r.name) == static_cast<u64>(rad_hash(type))) return std::get_if<model::OpaqueBody>(&r.body);
    return nullptr;
}

std::vector<std::vector<u8>> table_bytes(const model::Document& doc) {
    std::vector<std::vector<u8>> out;
    for (const std::string_view type : {codecs::static_instance_emitter().type_name, codecs::lightmap_uv_emitter().type_name})
        if (const model::OpaqueBody* body = table(doc, type))
            for (const model::OpaqueRawField& f : body->fields) out.push_back(f.bytes);
    return out;
}

// The model file as the editor and the export build it.
bool decode(ui::EditorController& c, u64 model, codecs::MeshResourceReader& reader) {
    ui::CorpusMeshProvider    game(g_corpus, ui::MeshBucket::Instanced);
    ui::DocumentMeshProvider  imports(&c.document(), &game);
    ui::DocumentModelProvider models(&c.document(), &imports);
    render::MeshBlobs         blobs;
    std::string               error;
    return models.fetch(Symbol64{model}, blobs) && reader.decode(blobs.header, blobs.gpu, error)
           && codecs::model_load_facts(blobs.header).ok();
}

void check_levels(ui::EditorController& c, u64 model, const std::string& what) {
    codecs::MeshResourceReader reader;
    inspect_check(decode(c, model, reader), what + ": the model with its new levels decodes and passes the game's load checks");
    const codecs::MeshResource& res = reader.resource();
    bool        rising = res.lod_tiers.size() == 4;
    std::size_t before = ~std::size_t{0};
    for (std::size_t i = 0; rising && i < res.lod_tiers.size(); ++i) {
        const codecs::MeshLodTier& tier = res.lod_tiers[i];
        std::size_t indices = 0;
        for (const u32 row : res.rows_for_distance((tier.near0 + tier.far0) * 0.5f))
            for (u32 d = 0; d < res.meshes[row].draw_count; ++d) indices += res.draws[res.meshes[row].draw_first + d].index_count;
        rising = tier.row_span > 0 && tier.far0 > tier.near0 && (i == 0 ? tier.near0 == 0.0f : tier.near0 == res.lod_tiers[i - 1].far0) && indices < before;
        before = indices;
    }
    inspect_check(rising, what + ": 4 levels, each further out with fewer triangles");
}

void stock_model(ui::EditorController& c) {
    const auto light_rows = [&] {
        const auto bytes = codecs::static_instance_model_from_body(*table(c.document(), codecs::static_instance_emitter().type_name));
        return codecs::decode_static_instance_resource(bytes.value()).value();
    };
    const codecs::StaticInstanceResource before = light_rows();
    // The lightmapped model with the most triangles, so every level is worth keeping.
    std::map<u64, const model::Actor*> placed;
    for (const model::Actor& a : c.document().actors)
        if (const auto m = importers::static_model_of(a); m && codecs::find_lightmap_mesh(before, codecs::lightmap_mesh_key(static_cast<u64>(a.nodeid), 0)))
            placed.emplace(*m, &a);
    u64         model = 0;
    std::size_t most = 0;
    for (const auto& [candidate, actor] : placed) {
        const auto lods = ui::read_model_lods(c, Symbol64{candidate});
        if (lods.has_value() && lods.value().levels.front().triangles > most) {
            most = lods.value().levels.front().triangles;
            model = candidate;
        }
    }
    inspect_check(model != 0, "a placed game model can be read");
    if (model == 0) return;
    const ActorId prop = placed.at(model)->id;
    const auto    tables = table_bytes(c.document());
    const auto    resources = c.document().resources.size();
    const auto    depth = c.session().commands().undo_depth();

    const Status made = ui::make_model_lods(c, Symbol64{model});
    inspect_check(made.ok(), "game model: lower levels are made. " + first_message(made));
    if (!made.ok()) return;
    const model::Actor& actor = *model::find_actor(c.document(), prop);
    const u64           own = importers::static_model_of(actor).value_or(0);
    inspect_check(own != model, "game model: the prop draws the map's own copy");
    check_levels(c, own, "game model");

    codecs::MeshResourceReader reader;
    const codecs::StaticInstanceResource after = light_rows();
    bool match = decode(c, own, reader);
    for (u32 m = 0; match && m < reader.resource().meshes.size(); ++m) {
        const auto* span = codecs::find_lightmap_mesh(after, codecs::lightmap_mesh_key(static_cast<u64>(actor.nodeid), m));
        match = span != nullptr && span->lightmap_vertex_count == reader.resource().vertex_buffers[reader.resource().meshes[m].vertex_buffer].vertex_count;
    }
    inspect_check(match, "game model: every row's lightmap span has the row's vertex count");

    c.undo();
    inspect_check(c.session().commands().undo_depth() == depth && c.document().resources.size() == resources && table_bytes(c.document()) == tables
                      && importers::static_model_of(*model::find_actor(c.document(), prop)) == model,
                  "game model: one undo brings back the model and the level's tables byte for byte");
}

model::MeshBody ball(u32 rings, u32 around) {
    model::MeshBody body;
    for (u32 r = 0; r <= rings; ++r) {
        for (u32 a = 0; a <= around; ++a) {
            const f32 up = 3.14159265f * f32(r) / f32(rings), turn = 6.2831853f * f32(a % around) / f32(around);
            const Vec3 n{std::sin(up) * std::cos(turn), std::cos(up), std::sin(up) * std::sin(turn)};
            body.positions.push_back({n.x * 2.0f, n.y * 2.0f, n.z * 2.0f});
            body.normals.push_back(n);
            body.tangents.push_back({-std::sin(turn), 0.0f, std::cos(turn), 1.0f});
            body.uv0.push_back({f32(a) / f32(around), f32(r) / f32(rings)});
            body.uv1_lightmap.push_back(body.uv0.back());
            if (r == rings || a == around) continue;
            const u32 at = r * (around + 1) + a, below = at + around + 1;
            if (r != 0) body.indices.insert(body.indices.end(), {at, at + 1, below});
            if (r + 1 != rings) body.indices.insert(body.indices.end(), {at + 1, below + 1, below});
        }
    }
    body.submeshes.push_back({0, static_cast<u32>(body.indices.size()), {}});
    return body;
}

void imported_model(ui::EditorController& c) {
    const Aabb   bounds{{-2.0f, -2.0f, -2.0f}, {2.0f, 2.0f, 2.0f}};
    const Status placed = c.place_imported_model("Q6 ball", {ball(48, 64)}, std::span(&bounds, 1), ui::Transform{}, {}, std::nullopt, {}, false,
                                                 codecs::CollisionShape::Exact, {});
    inspect_check(placed.ok(), "imported model: placed. " + first_message(placed));
    if (!placed.ok()) return;
    const u64  model = importers::static_model_of(c.document().actors.back()).value_or(0);
    const auto resources = c.document().resources.size();
    const Status made = ui::make_model_lods(c, Symbol64{model});
    inspect_check(made.ok(), "imported model: lower levels are made. " + first_message(made));
    check_levels(c, model, "imported model");
    c.undo();
    codecs::MeshResourceReader reader;
    inspect_check(c.document().resources.size() == resources && decode(c, model, reader) && reader.resource().meshes.size() == 1,
                  "imported model: one undo takes the levels away");
    c.undo();
}

}  // namespace
}  // namespace echo

int main(int argc, char** argv) {
    using namespace echo;
    if (argc < 3) return std::printf("usage: model_lods_tests <corpus> <level_names.json>\n"), 2;
    g_corpus = argv[1];
    ui::EditorController c;
    (void)c.session().add_level_roster(argv[2]);
    c.session().set_corpus(g_corpus);
    const Status opened = c.open_stock_level(g_corpus, "mpl_arena_a");
    inspect_check(opened.ok(), "the arena opens. " + first_message(opened));
    if (!opened.ok()) return 1;
    stock_model(c);
    imported_model(c);
    return g_failures == 0 ? 0 : 1;
}
