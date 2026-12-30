// An object's size, focus box and export on a level that is shown with its neighbour levels. Every level numbers its
// objects from the start, so an object of the open level shares its ActorId with one of each layer.
//   section_size_tests --corpus <dir> --roster <tsv> --model <2 x 1.5 x 1 m file> --out <own folder>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include <echo/document-model/document.hpp>
#include <echo/importers/model_import.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <echo/persistence/project.hpp>
#include <echo/renderer/live_scene.hpp>
#include <ui/controller.hpp>
#include <ui/level_layers.hpp>
#include <ui/map_builder.hpp>
#include <ui/map_file_open.hpp>
#include <ui/map_templates.hpp>
#include <ui/mesh_source.hpp>
#include <ui/opening_spot.hpp>
#include <ui/transform_gesture.hpp>

#include "stock_fixture.hpp"

namespace fs = std::filesystem;
using namespace echo;

namespace {

int g_failures = 0;

void check(bool ok, const std::string& what) {
    if (!ok) ++g_failures;
    std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what.c_str());
}

void print(std::span<const Diagnostic> diagnostics) {
    for (const Diagnostic& d : diagnostics)
        if (d.severity == Severity::Blocking) std::printf("      %s: %s\n", d.code.c_str(), d.message.c_str());
}

std::string size_text(const std::optional<Aabb>& b) {
    if (!b) return "nothing";
    char text[96];
    std::snprintf(text, sizeof text, "%.2f x %.2f x %.2f m", b->hi.x - b->lo.x, b->hi.y - b->lo.y, b->hi.z - b->lo.z);
    return text;
}

bool close(Vec3 a, Vec3 b) { return std::abs(a.x - b.x) < 2e-3f && std::abs(a.y - b.y) < 2e-3f && std::abs(a.z - b.z) < 2e-3f; }
bool same(const std::optional<Aabb>& a, const std::optional<Aabb>& b) {
    return a.has_value() == b.has_value() && (!a || (close(a->lo, b->lo) && close(a->hi, b->hi)));
}

// Preview::extend_library without a GPU: the layers' meshes join the library, so their placements have real boxes.
void load_layer_meshes(render::LiveScene& live, ui::ViewportAssets& assets) {
    render::SceneData probe;
    probe.classes = live.take_unresolved_assets();
    probe.instances.resize(probe.classes.size());
    for (u32 c = 0; c < probe.classes.size(); ++c) {
        render::GpuInstance& instance = probe.instances[c];
        instance.world[0] = instance.world[5] = instance.world[10] = 1.f;
        instance.klass = instance.pad = c;
    }
    live.extend_library(probe.classes, render::build_mesh_scene(probe, assets.mesh_sources()));
}

struct Drawn {
    ui::ViewportAssets assets;
    render::LiveScene  live;
    Drawn(const fs::path& corpus, const std::string& level, const model::Document& doc)
        : assets(corpus, level, [&doc](std::vector<u8>& out) { return importers::document_static_instances(doc, out); }, &doc) {
        render::SceneData scene = render::build_scene(doc, 1);
        render::MeshScene meshes = render::build_mesh_scene(scene, assets.mesh_sources());
        live.reset(std::move(scene), std::move(meshes));
    }
};

bool open(ui::EditorController& c, const fs::path& corpus, const fs::path& names, const std::string& level) {
    ui::EditorSession& session = c.session();
    (void)session.load_names(names);
    (void)session.add_level_roster(names.parent_path() / "level_names.json");
    session.set_corpus(corpus);
    if (level != "blank_combat") return c.open_stock_level(corpus, level).ok() && session.is_open();
    ui::EditOps ops;
    ops.remove = [](const model::Document& d, std::span<const ActorId> ids) { return persist::author_delete(d, ids); };
    ops.add_template = [&c](const model::Document& d, const persist::ActorTemplate& copy, const ui::Transform& at) {
        return persist::author_add(d, copy, at, c.session().map_name());
    };
    ops.compound = [](std::vector<persist::AuthoredCommand> parts, std::string label) {
        return persist::author_compound(std::move(parts), std::move(label));
    };
    c.set_edit_ops(std::move(ops));
    const Result<ui::MapTemplate> read = ui::read_template(fs::path(ECHO_SOURCE_DIR) / "data/templates/blank_combat.tsv");
    return read.has_value() && ui::create_from_template(c, corpus, read.value(), "size_test", read.value().parent).ok() && session.is_open();
}

std::optional<fs::path> export_to(const ui::EditorSession& session, const fs::path& file, const fs::path& install) {
    ui::ExportOptions options{"size_test", file, "echo_combat"};
    options.install_root = install;
    options.level_renames = ui::shipped_level_renames(session.document(), session.settings().level_name, options.map_name);
    const Result<fs::path> written = ui::export_session(ui::snapshot_for_export(session), options, "section_size_tests");
    print(written.diagnostics());
    return written.has_value() ? std::optional(written.value()) : std::nullopt;
}

void imported_model(const fs::path& corpus, const fs::path& names, const fs::path& file, const fs::path& out, const std::string& level) {
    ui::EditorController c;
    if (!open(c, corpus, names, level)) return check(false, level + " opens");
    ui::EditorSession& session = c.session();

    importers::ModelImportOptions options;
    options.file = file;
    options.up = importers::UpAxis::Y;
    Result<importers::ImportedModel> model = importers::import_model(options);
    if (!model.has_value()) return check(false, "the model is read");
    const Aabb&   rest = model.value().drop_bounds;
    const Vec3    at{80.373f, -4.995f, -2.131f};
    ui::Transform where;
    where.pos = {at.x - (rest.lo.x + rest.hi.x) / 2, at.y - rest.lo.y, at.z - (rest.lo.z + rest.hi.z) / 2};
    const Aabb expected{{at.x - 1.f, at.y, at.z - 0.5f}, {at.x + 1.f, at.y + 1.5f, at.z + 0.5f}};
    const Status placed = c.place_imported_model("model", model.value().parts, model.value().part_bounds, where,
                                                 {model.value().textures, model.value().materials, model.value().part_submesh_materials});
    if (!placed.ok()) return check(false, level + ": the model is placed");
    const ActorId object = c.selection().actors().front();

    const fs::path before = out / (level + "_alone.kfclvl"), after = out / (level + "_layers.kfclvl");
    const fs::path install = out / "stock_fixture" / "install";
    const auto     alone_file = export_to(session, before, install);

    if (!session.layer_request()) return check(false, level + " asks for its layers");
    ui::LayerLoad load = ui::load_layers(corpus, session.names().roster_levels(), session.layer_request()->level, session.loaded_children());
    for (const Diagnostic& d : load.notes) std::printf("      %s\n", d.message.c_str());
    session.adopt_layers(*session.layer_request(), std::move(load.layers));

    Drawn                                  drawn(corpus, session.settings().level_name, c.document());
    std::vector<std::optional<Aabb>>       alone;
    for (const model::Actor& actor : c.document().actors) alone.push_back(ui::actor_bounds(drawn.live, actor.id));
    drawn.live.set_layers(ui::viewport_layers(corpus, session.layers()));
    load_layer_meshes(drawn.live, drawn.assets);
    std::size_t with_size = 0, wrong = 0;
    for (std::size_t i = 0; i < alone.size(); ++i) {
        with_size += alone[i].has_value();
        wrong += !same(alone[i], ui::actor_bounds(drawn.live, c.document().actors[i].id));
    }
    std::printf("      %s: object %u of %zu, %zu layers\n", level.c_str(), static_cast<u32>(object), alone.size(), session.layers().size());

    const std::optional<Aabb> shown = ui::actor_bounds(drawn.live, object);
    check(same(shown, expected), level + ": Details shows the model's own size (" + size_text(shown) + ")");
    check(same(ui::selection_bounds(drawn.live, c.selection()), expected), level + ": F frames the model alone");
    check(wrong == 0, level + ": every object keeps its size beside the layers (" + std::to_string(wrong) + " of " + std::to_string(with_size) + " wrong)");

    const std::span<const u32> own = drawn.live.placements_of(drawn.live.actor_index(object));
    check(own.size() == 1 && !drawn.live.is_marker(own.front()) && same(drawn.live.world_bounds(own.front()), expected),
          level + ": the model is drawn once, with its own mesh, where it was placed");
    const std::optional<render::PickHit> hit = drawn.live.pick({{at.x, at.y + 1.7f, at.z}, {0.f, -1.f, 0.f}});
    check(hit && hit->actor == object && hit->layer == render::LiveScene::kNone, level + ": a click on the model picks it");

    const auto layers_file = export_to(session, after, install);
    if (!alone_file || !layers_file) return check(false, level + " exports");
    const auto alone_bytes = fs_bytes::read_all_bytes(before), layer_bytes = fs_bytes::read_all_bytes(after);
    check(alone_bytes.has_value() && layer_bytes.has_value() && alone_bytes.value() == layer_bytes.value(), level + ": the layers change no byte of the export");

    ui::EditorController again;
    (void)again.session().load_names(names);
    (void)again.session().add_level_roster(names.parent_path() / "level_names.json");
    const Status reopened = ui::open_map_file(again, after, corpus);
    print(reopened.diagnostics());
    if (!reopened.ok()) return check(false, level + ": the exported map opens");
    const model::Document& doc = again.document();
    Drawn                  exported(corpus, again.session().settings().level_name, doc);
    std::size_t            found = 0;
    for (const model::Actor& actor : doc.actors) found += same(ui::actor_bounds(exported.live, actor.id), expected);
    check(found == 1, level + ": the exported map holds the model once, with its size and place (" + std::to_string(found) + ")");
}

// Of 15 directions around `ahead`, how many end at a drawn surface.
int surfaces_ahead(const render::LiveScene& live, Vec3 eye, Vec3 ahead) {
    render::PickFilter seen;
    seen.markers = seen.hidden_in_game = seen.back_faces = false;
    int found = 0;
    for (const f32 turn : {-0.8f, -0.4f, 0.f, 0.4f, 0.8f}) {
        for (const f32 lift : {-0.4f, 0.f, 0.4f}) found += live.pick({eye, {ahead.x - ahead.z * turn, lift, ahead.z + ahead.x * turn}}, nullptr, seen).has_value();
    }
    return found;
}

// The lobby used to open behind its walls, with only the plain outer shells in view.
void lobby_opens_inside(const fs::path& corpus, const fs::path& names) {
    ui::EditorController lobby;
    if (!open(lobby, corpus, names, "mpl_lobby_b2")) return check(false, "the social lobby opens");
    const Drawn drawn(corpus, "mpl_lobby_b2", lobby.document());
    const auto  spot = ui::opening_spot(lobby.document(), drawn.live);
    check(spot && surfaces_ahead(drawn.live, spot->eye, spot->ahead) == 15, "the social lobby opens inside, with a surface in every direction ahead");
    check(surfaces_ahead(drawn.live, {-3.7f, 8.5f, -32.3f}, {1.f, 0.f, 0.f}) < 15, "the old place behind its walls does not pass that check");}

}  // namespace

int main(int argc, char** argv) {
    fs::path                 corpus, roster, model, out;
    std::vector<std::string> levels;
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string flag = argv[i];
        if (flag == "--corpus") corpus = argv[i + 1];
        else if (flag == "--roster") roster = argv[i + 1];
        else if (flag == "--model") model = argv[i + 1];
        else if (flag == "--out") out = argv[i + 1];
        else if (flag == "--level") levels.push_back(argv[i + 1]);
    }
    if (corpus.empty() || roster.empty() || model.empty() || out.empty()) {
        std::printf("usage: section_size_tests --corpus <dir> --roster <tsv> --model <file> --out <dir> [--level <name>]...\n");
        return 2;
    }
    if (levels.empty()) levels = {"mpl_combat_fission_climax", "mpl_combat_dyson", "blank_combat"};
    const Result<std::vector<persist::RosterEntry>> entries = persist::read_level_roster(roster);
    if (entries.has_value()) persist::install_level_roster(entries.value());
    const fs::path names = roster.parent_path().parent_path() / "recon/name_recovery/symbol_pool.txt";
    fs::create_directories(out);
    check(testing::fixture_stock_index(out / "stock_fixture").has_value(), "a stand-in game install for the export");
    lobby_opens_inside(corpus, names);
    for (const std::string& level : levels) imported_model(corpus, names, model, out, level);
    std::printf("%d failures\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}
