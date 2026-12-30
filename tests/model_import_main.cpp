// M3a done-check: File > Import Model's pipeline, headless.
//   model_import_tests [--corpus <dir>] [--level <stem>] [--scratch <dir>] [--only lightmap_page|material_picker]
// A. Orientation: the triaxial fixture (Blender-local x[-0.1,1] y[-0.1,2] z[-0.1,3], tests/blender/make_test_assets.py) must land as
//    x[-0.1,1] y[-0.1,3] z[-2,0.1] from GLB, glTF and Z-up OBJ, and from a .blend when Blender is
//    installed. CONTROL: the Z-up OBJ read as Y-up must NOT land there.
// B. BENCH: a generated 100k-triangle GLB (flat-shaded, so it splits) reads + encodes in <= 2 s.
// C. With a corpus: place into a stock level as ONE undo step carrying its static-instance closure
//    (U4's static_model_closure on a one-row donor); the preview draws it; the export has valid rows
//    and lists each mesh; export -> re-import -> export is a fixed point on the level files; one
//    undo -> export == the stock export; save/reopen.

#include <bit>
#include <algorithm>
#include <cstdlib>
#include <functional>
#include <chrono>
#include <optional>
#include <variant>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstring>
#include <limits>
#include <span>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <ranges>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <echo/assembler/package.hpp>
#include <echo/codecs/bc_encoder.hpp>
#include <echo/codecs/material_convert_rows.hpp>
#include <echo/codecs/material_family.hpp>
#include <echo/codecs/material_coverage.hpp>
#include <echo/codecs/material_law.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/mesh_encoder.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/texture_streaming.hpp>
#include <echo/bakes/bake.hpp>
#include <echo/codecs/static_instance_resource.hpp>
#include <echo/importers/blend_bridge.hpp>
#include <echo/importers/model_import.hpp>
#include <echo/importers/texture_import.hpp>
#include <echo/importers/palette_index.hpp>
#include <echo/renderer/live_scene.hpp>
#include <echo/renderer/material_scene.hpp>
#include <echo/renderer/mesh_scene.hpp>
#include <echo/renderer/preview.hpp>
#include <echo/codecs/material_author.hpp>
#include <echo/codecs/material_resource.hpp>
#include <echo/codecs/texture_resource.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <echo/persistence/patch_set.hpp>
#include <echo/persistence/project.hpp>
#include <ui/capture_cli.hpp>
#include <echo/codecs/cr_table.hpp>
#include <echo/distribution/play.hpp>
#include <echo/importers/texture_tint.hpp>
#include <echo/quest/emit_quest.hpp>
#include <echo/quest/export_verify.hpp>
#include <echo/quest/quest_map_writer.hpp>
#include <echo/quest/row_source.hpp>
#include <echo/quest/texture_quest_encode.hpp>
#include <echo/quest/texture_quest_import.hpp>
#include <echo/spec-registry/registry.hpp>
#include <ui/gamemode_build.hpp>
#include <ui/play_job.hpp>
#include "stock_fixture.hpp"
#include <ui/blockout.hpp>
#include <ui/controller.hpp>
#include <ui/decal_place.hpp>
#include <ui/handle_math.hpp>
#include <ui/level_sources.hpp>
#include <ui/names.hpp>
#include <ui/pending_import.hpp>
#include <ui/picture_panel.hpp>
#include <ui/material_api.hpp>
#include <ui/material_library.hpp>
#include <ui/material_thumbnails.hpp>
#include <ui/preflight.hpp>
#include <echo/importers/texture_cache.hpp>
#include <ui/map_builder.hpp>
#include <ui/map_templates.hpp>
#include <ui/mesh_source.hpp>
#include <ui/transform_gesture.hpp>
#include "scratch_dir.hpp"
#include "stock_models.hpp"
#include "test_paths.hpp"
#include "scratch_guard.hpp"

namespace fs = std::filesystem;
using namespace echo;

namespace {

int g_failed = 0;
bool g_unlit_rows = false;   // --unlit-rows: the lit-row preference check's must-fail
bool g_relit_unlit = false;  // --relit-unlit: the Use-a-lit-shader re-pick check's must-fail

void check(bool ok, const std::string& what) {
    std::cout << (ok ? "ok   " : "FAIL ") << what << "\n";
    if (!ok) ++g_failed;
}

void print_diags(const std::vector<Diagnostic>& diags) {
    for (const Diagnostic& d : diags) std::cout << "     " << d.code << ": " << d.message << "\n";
}

bool close_to(f32 a, f32 b) { return std::fabs(a - b) < 2e-3f; }

std::string box_text(const Aabb& b) {
    char text[160];
    std::snprintf(text, sizeof text, "x[%.3f,%.3f] y[%.3f,%.3f] z[%.3f,%.3f]", b.lo.x, b.hi.x, b.lo.y, b.hi.y,
                  b.lo.z, b.hi.z);
    return text;
}

bool triaxial_oriented(const Aabb& b) {
    return close_to(b.lo.x, -0.1f) && close_to(b.hi.x, 1.f) && close_to(b.lo.y, -0.1f) && close_to(b.hi.y, 3.f)
           && close_to(b.lo.z, -2.f) && close_to(b.hi.z, 0.1f);
}

Result<importers::ImportedModel> load(const fs::path& file, importers::UpAxis up = importers::UpAxis::Z,
                                      const fs::path& work = {}) {
    importers::ModelImportOptions options;
    options.file = file;
    options.up = up;
    options.work_dir = work;
    return importers::import_model(options);
}

void orientation_case(const std::string& label, const fs::path& file, importers::UpAxis up, bool expect,
                      const fs::path& work = {}) {
    Result<importers::ImportedModel> m = load(file, up, work);
    if (!m.has_value()) {
        print_diags(std::vector<Diagnostic>(m.diagnostics().begin(), m.diagnostics().end()));
        return check(false, label + ": imports");
    }
    const bool oriented = triaxial_oriented(m.value().bounds);
    check(oriented == expect, label + (expect ? " lands oriented " : " lands WRONG (as it must) ")
                                  + box_text(m.value().bounds) + " basis: " + m.value().basis);
}

// A flat-shaded grid, `quads` per side, 4 unshared vertices per quad: the shape of a Blender export
// with hard edges, and enough vertices to force the 16-bit split.
// `image_png`, when given, is embedded as images[0] / textures[0] for the material to reference.
void write_grid_glb(const fs::path& file, u32 quads, const std::string& material = {}, std::span<const u8> image_png = {}) {
    std::vector<f32> positions;
    std::vector<u32> indices;
    for (u32 z = 0; z < quads; ++z) {
        for (u32 x = 0; x < quads; ++x) {
            const auto base = static_cast<u32>(positions.size() / 3);
            const f32  h = 0.1f * std::sin(static_cast<f32>(x) * 0.2f) * std::cos(static_cast<f32>(z) * 0.2f);
            for (auto [dx, dz] : {std::pair{0u, 0u}, {1u, 0u}, {1u, 1u}, {0u, 1u}}) {
                positions.insert(positions.end(), {static_cast<f32>(x + dx) * 0.1f, h, static_cast<f32>(z + dz) * 0.1f});
            }
            indices.insert(indices.end(), {base, base + 2, base + 1, base, base + 3, base + 2});
        }
    }
    const f32   extent = static_cast<f32>(quads) * 0.1f;
    const u64   pos_bytes = positions.size() * 4, idx_bytes = indices.size() * 4, png_bytes = image_png.size();
    const bool  image = !image_png.empty();
    std::string json = "{\"asset\":{\"version\":\"2.0\"},\"scene\":0,\"scenes\":[{\"nodes\":[0]}],"
                       "\"nodes\":[{\"name\":\"grid\",\"mesh\":0}],"
                       "\"meshes\":[{\"name\":\"grid\",\"primitives\":[{\"attributes\":{\"POSITION\":0},\"indices\":1"
                       + std::string(material.empty() ? "" : ",\"material\":0") + "}]}],"
                       + (material.empty() ? std::string() : "\"materials\":[" + material + "],")
                       + (image ? "\"images\":[{\"bufferView\":2,\"mimeType\":\"image/png\"}],\"textures\":[{\"source\":0}]," : "") +
                       "\"accessors\":[{\"bufferView\":0,\"componentType\":5126,\"count\":"
                       + std::to_string(positions.size() / 3) + ",\"type\":\"VEC3\",\"min\":[0,-0.1,0],\"max\":["
                       + std::to_string(extent) + ",0.1," + std::to_string(extent) + "]},"
                       "{\"bufferView\":1,\"componentType\":5125,\"count\":" + std::to_string(indices.size())
                       + ",\"type\":\"SCALAR\"}],"
                       "\"bufferViews\":[{\"buffer\":0,\"byteOffset\":0,\"byteLength\":" + std::to_string(pos_bytes)
                       + "},{\"buffer\":0,\"byteOffset\":" + std::to_string(pos_bytes) + ",\"byteLength\":"
                       + std::to_string(idx_bytes) + "}"
                       + (image ? ",{\"buffer\":0,\"byteOffset\":" + std::to_string(pos_bytes + idx_bytes) + ",\"byteLength\":"
                                      + std::to_string(png_bytes) + "}"
                                : std::string())
                       + "],\"buffers\":[{\"byteLength\":" + std::to_string(pos_bytes + idx_bytes + png_bytes) + "}]}";
    while (json.size() % 4 != 0) json += ' ';
    const u32 bin_payload = static_cast<u32>(pos_bytes + idx_bytes + png_bytes);
    const u32 bin_len = (bin_payload + 3u) & ~3u;
    const u32 total = 12 + 8 + static_cast<u32>(json.size()) + 8 + bin_len;
    std::ofstream out(file, std::ios::binary);
    const auto put = [&](u32 v) { out.write(reinterpret_cast<const char*>(&v), 4); };
    put(0x46546C67u);
    put(2);
    put(total);
    put(static_cast<u32>(json.size()));
    put(0x4E4F534Au);
    out.write(json.data(), static_cast<std::streamsize>(json.size()));
    put(bin_len);
    put(0x004E4942u);
    out.write(reinterpret_cast<const char*>(positions.data()), static_cast<std::streamsize>(pos_bytes));
    out.write(reinterpret_cast<const char*>(indices.data()), static_cast<std::streamsize>(idx_bytes));
    out.write(reinterpret_cast<const char*>(image_png.data()), static_cast<std::streamsize>(png_bytes));
    out.write("\0\0\0", bin_len - bin_payload);
}

bool encode_all(const importers::ImportedModel& m) {
    for (const model::MeshBody& part : m.parts) {
        Result<codecs::MeshImage> image = codecs::mesh_image_from_body(part, {}, {});
        if (!image.has_value()) {
            print_diags(std::vector<Diagnostic>(image.diagnostics().begin(), image.diagnostics().end()));
            return false;
        }
        if (!codecs::author_mesh_resource(image.value()).has_value()) return false;
    }
    return true;
}

// Blender makes the .blend fixture itself, from the Z-up OBJ, so no binary fixture is committed.
bool make_blend(const fs::path& blender, const fs::path& obj, const fs::path& blend, const fs::path& work) {
    const fs::path script = work / "make_triaxial_blend.py";
    std::ofstream(script) << "import bpy, sys\n"
                             "a = sys.argv[sys.argv.index('--') + 1:]\n"
                             "bpy.ops.wm.read_factory_settings(use_empty=True)\n"
                             "bpy.ops.wm.obj_import(filepath=a[0], up_axis='Z', forward_axis='Y')\n"
                             "bpy.ops.wm.save_as_mainfile(filepath=a[1])\n";
    const std::string cmd = "\"\"" + blender.string() + "\" -b --factory-startup --python-exit-code 1 --python \""
                            + script.string() + "\" -- \"" + obj.string() + "\" \"" + blend.string() + "\" > \""
                            + (work / "make_blend.log").string() + "\" 2>&1\"";
    return std::system(cmd.c_str()) == 0 && fs::exists(blend);
}

using Files = std::map<std::pair<u64, u64>, std::vector<u8>>;   // (type, name) -> bytes

Files files_of(const Package& pkg) {
    Files out;
    const std::span<const u8> sealed = pkg.bytes();
    std::size_t cursor = 0;
    for (const Package::IndexEntry& e : pkg.index()) {
        out[{static_cast<u64>(e.type), static_cast<u64>(e.name)}].assign(sealed.begin() + cursor, sealed.begin() + cursor + e.bytes);
        cursor += e.bytes;
    }
    return out;
}

// The package's files and the rules rows the map file ships beside them.
Files files_of(const ui::BuiltMap& built) {
    Files out = files_of(built.package);
    for (const ui::RulesRow& r : built.rule_rows) out[{r.type, r.name}] = r.bytes;
    return out;
}

std::string file_differences(const Files& a, const Files& b) {
    std::string out;
    for (const auto& [key, bytes] : a) {
        const auto other = b.find(key);
        if (other == b.end()) out += " missing " + std::to_string(key.first) + "/" + std::to_string(key.second);
        else if (other->second != bytes) out += " differs " + std::to_string(key.first) + "/" + std::to_string(key.second);
    }
    for (const auto& [key, bytes] : b) {
        if (!a.contains(key)) out += " extra " + std::to_string(key.first) + "/" + std::to_string(key.second);
    }
    return out;
}

u64 type_of_directory(const std::string& name) {
    if (name.starts_with("0x")) return std::strtoull(name.c_str() + 2, nullptr, 16);
    return static_cast<u64>(rad_hash(name));
}

// The export's level files laid out as a corpus the stock importer reads, a file keyed by another
// name (a rules row) under its hash. The imported meshes are not level files: a re-import reads them
// as assets, as it does every stock model.
std::map<u64, std::string> corpus_directories(const fs::path& corpus) {
    std::map<u64, std::string> dir_of;
    for (const auto& dir : fs::directory_iterator(corpus)) {
        if (dir.is_directory()) dir_of[type_of_directory(dir.path().filename().string())] = dir.path().filename().string();
    }
    return dir_of;
}

bool write_corpus_files(const Files& files, const fs::path& corpus, const std::string& level, const fs::path& root) {
    const std::map<u64, std::string> dir_of = corpus_directories(corpus);
    for (const auto& [key, bytes] : files) {
        const auto it = dir_of.find(key.first);
        if (it == dir_of.end()) return false;
        char stem[24];
        std::snprintf(stem, sizeof stem, "0x%016llX", static_cast<unsigned long long>(key.second));
        const std::string name = key.second == static_cast<u64>(rad_hash(level)) ? level : std::string(stem);
        fs::create_directories(root / it->second);
        std::ofstream out(root / it->second / (name + ".bin"), std::ios::binary);
        out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        if (!out) return false;
    }
    return true;
}

bool write_scratch_corpus(const Files& files, const fs::path& corpus, const std::string& level, const fs::path& root) {
    std::error_code ec;
    fs::remove_all(root, ec);
    // The game the map runs in: its global levels' CJsonConfigCR rows register the stock settings files.
    fs::create_directories(root / "CJsonConfigCRWin10");
    for (const auto& f : fs::directory_iterator(corpus / "CJsonConfigCRWin10")) {
        fs::copy_file(f.path(), root / "CJsonConfigCRWin10" / f.path().filename(), fs::copy_options::overwrite_existing, ec);
        if (ec) return false;
    }
    return write_corpus_files(files, corpus, level, root);
}

std::optional<codecs::StaticInstanceResource> table_of(const model::Document& doc) {
    std::vector<u8> bytes;
    if (!importers::document_static_instances(doc, bytes)) return std::nullopt;
    Result<codecs::StaticInstanceResource> t = codecs::decode_static_instance_resource(bytes);
    if (!t.has_value()) return std::nullopt;
    return std::move(t.value());
}

bool signed_ascending(const auto& rows, auto key) {
    for (std::size_t i = 1; i < rows.size(); ++i) {
        if (static_cast<i64>(key(rows[i - 1])) >= static_cast<i64>(key(rows[i]))) return false;
    }
    return true;
}

// The one lightmap page the level's own models name (arena: 10); every stock table names at most one.
std::optional<u64> level_lit_page(const codecs::StaticInstanceResource& t, const std::vector<std::pair<u64, u32>>& imported) {
    std::set<u64> pages;
    for (const codecs::StaticInstanceAsset& a : t.assets) {
        const bool ours = std::any_of(imported.begin(), imported.end(), [&](const auto& m) { return m.first == a.model; });
        if (!ours && a.lightmap_page != codecs::kNoLightmapPage) pages.insert(a.lightmap_page);
    }
    if (pages.size() != 1) return std::nullopt;
    return *pages.begin();
}

// Each mesh has an asset row whose shaderset run fits the table and counts its submeshes and reads
// the level's lit page (the page of the stock instance it borrows its lighting from), each placed
// actor an instance row lit from a set that page holds, and both maps stay signed-ascending.
bool closure_rows(const codecs::StaticInstanceResource& t, const std::vector<std::pair<u64, u32>>& meshes,
                  const std::vector<u64>& actors) {
    const std::optional<u64> lit_page = level_lit_page(t, meshes);
    u32 sets = 0;
    for (const codecs::StaticInstance& r : t.instances) {
        const bool ours = std::find(actors.begin(), actors.end(), r.actor) != actors.end();
        if (!ours && r.word8 != codecs::kNoLightmap) sets = std::max(sets, r.word8 + 1);
    }
    bool ok = lit_page.has_value() && signed_ascending(t.assets, [](const auto& a) { return a.model; })
           && signed_ascending(t.instances, [](const auto& r) { return r.actor; });
    for (const auto& [mesh, submeshes] : meshes) {
        const auto a = std::find_if(t.assets.begin(), t.assets.end(), [&](const auto& x) { return x.model == mesh; });
        const bool page_ok = a != t.assets.end() && lit_page && a->lightmap_page == *lit_page;
        if (!page_ok && a != t.assets.end()) std::printf("     asset %016llx reads lightmap page %llu%s\n", static_cast<unsigned long long>(mesh),
                                                     static_cast<unsigned long long>(a->lightmap_page), lit_page ? "" : " (no level lit page)");
        ok = ok && page_ok && a->shaderset_row_count == submeshes
          && u64{a->first_shaderset} + a->shaderset_row_count <= t.shadersets.size();
    }
    for (u64 actor : actors) {
        const auto r = std::find_if(t.instances.begin(), t.instances.end(), [&](const auto& x) { return x.actor == actor; });
        ok = ok && r != t.instances.end() && r->word8 < sets;
    }
    return ok;
}

const Diagnostic* find_code(std::span<const Diagnostic> diags, std::string_view code);
template <class T>
void print_result(const Result<T>& r);

// An imported model with no baked instance to borrow from is unlit, and reads no lightmap page:
// stock's unlit value, not page 0 (which is empty on arena).
void unlit_import_page(const model::Document& placed_doc, const model::Actor& placed_actor, u32 submeshes, u32 vertices) {
    model::Document doc = placed_doc;
    u64 mesh = 0x7E57000000000001ull;   // a model the level does not place yet
    if (const std::optional<codecs::StaticInstanceResource> placed = table_of(doc)) {
        while (std::any_of(placed->assets.begin(), placed->assets.end(), [&](const auto& x) { return x.model == mesh; })) ++mesh;
    }
    const std::string_view pool_type = codecs::lightmap_uv_emitter().type_name;
    const auto pool_name = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(pool_type)));
    std::erase_if(doc.resources, [&](const model::Resource& r) { return r.kind == model::ResourceKind::Opaque && r.name == pool_name; });
    model::ActorImage image;
    image.nodeid = static_cast<ActorNameHash>(0x0123456789ABCDEFull);
    image.transform = placed_actor.transform;
    const Result<std::vector<model::BodyPatch>> patches = importers::document_mesh_closure(mesh, submeshes, vertices, std::nullopt)(doc, image);
    std::optional<codecs::StaticInstanceResource> table;
    if (patches.has_value() && !patches.value().empty()) {
        const model::BodyPatch& edits = patches.value().front();
        const auto stored = std::ranges::find(doc.resources, edits.name, &model::Resource::name);
        model::OpaqueBody after = std::get<model::OpaqueBody>(stored->body);
        Result<std::vector<u8>> bytes = persist::apply_native_forward(after, edits) ? codecs::static_instance_model_from_body(after)
                                                                                    : Result<std::vector<u8>>(std::vector<Diagnostic>{});
        Result<codecs::StaticInstanceResource> decoded = bytes.has_value() ? codecs::decode_static_instance_resource(bytes.value())
                                                                           : Result<codecs::StaticInstanceResource>(std::vector<Diagnostic>{});
        if (decoded.has_value()) table = std::move(decoded.value());
    }
    const auto a = table ? std::find_if(table->assets.begin(), table->assets.end(), [&](const auto& x) { return x.model == mesh; })
                         : std::vector<codecs::StaticInstanceAsset>::iterator{};
    const auto r = table ? std::find_if(table->instances.begin(), table->instances.end(), [&](const auto& x) { return x.actor == 0x0123456789ABCDEFull; })
                         : std::vector<codecs::StaticInstance>::iterator{};
    check(table && a != table->assets.end() && r != table->instances.end() && a->lightmap_page == codecs::kNoLightmapPage
              && r->word8 == codecs::kNoLightmap && find_code(patches.diagnostics(), "CB.SI.UNLIT") != nullptr,
          "CONTROL an import with no lightmap UV pool to borrow into is unlit: page 0xFFFFFFFF, word8 -1, CB.SI.UNLIT");
    if (!table) print_result(patches);
}

std::size_t differing_pixels(const render::CapturedFrame& a, const render::CapturedFrame& b) {
    std::size_t n = 0;
    for (std::size_t i = 0; i + 3 < a.rgba.size() && i + 3 < b.rgba.size(); i += 4) {
        const int d = std::abs(a.rgba[i] - b.rgba[i]) + std::abs(a.rgba[i + 1] - b.rgba[i + 1]) + std::abs(a.rgba[i + 2] - b.rgba[i + 2]);
        n += d > 24 ? 1 : 0;
    }
    return n;
}

struct Viewer {
    render::PreviewPtr renderer;
    std::unique_ptr<ui::ViewportAssets>      assets;
    std::size_t                              flat{};
    std::size_t                              textured{};
    std::size_t                              missing{};
    std::size_t                              absent{};
    std::string                              base_keys;

    bool open(const ui::EditorController& c, const fs::path& corpus, const std::string& level) {
        Result<render::PreviewPtr> created = render::PreviewRenderer::create({});
        if (!created.ok()) return false;
        renderer = std::move(created.value());
        const model::Document* doc = &c.document();
        assets = std::make_unique<ui::ViewportAssets>(
            corpus, level, [doc](std::vector<u8>& out) { return importers::document_static_instances(*doc, out); }, doc);
        if (!renderer->set_scene(render::build_scene(*doc, 1)).ok()) return false;
        const render::MeshScene mesh = render::build_mesh_scene(renderer->scene(), assets->mesh_sources());
        if (!renderer->set_mesh_scene(mesh).ok()) return false;
        if (!renderer->set_material_scene(render::build_material_scene(mesh, assets->material_sources())).ok()) return false;
        flat = renderer->material_scene().batches_flat;
        textured = renderer->material_scene().batches_textured;
        missing = renderer->material_scene().batches_missing;
        absent = renderer->material_scene().textures_absent;
        for (const auto& [key, batches] : renderer->material_scene().base_colour_keys) base_keys += " " + std::to_string(batches) + "x" + std::to_string(key);
        return true;
    }
};

void write_ppm(const fs::path& file, const render::CapturedFrame& f, u32 w, u32 h) {
    std::ofstream out(file, std::ios::binary);
    out << "P6\n" << w << " " << h << "\n255\n";
    for (std::size_t i = 0; i + 3 < f.rgba.size(); i += 4) out.write(reinterpret_cast<const char*>(&f.rgba[i]), 3);
}

void print_status(const Status& s) { print_diags(std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end())); }

template <class T>
void print_result(const Result<T>& r) {
    print_diags(std::vector<Diagnostic>(r.diagnostics().begin(), r.diagnostics().end()));
}

ui::HeadlessOptions headless(const fs::path& corpus, const std::string& level) {
    ui::HeadlessOptions options;
    options.corpus = corpus;
    options.level = level;
    options.roster = fs::path(ECHO_SOURCE_DIR) / "registry" / "level_roster.tsv";
    options.symbol_pool = fs::path(ECHO_SOURCE_DIR) / "recon" / "name_recovery" / "symbol_pool.txt";
    options.level_names = fs::path(ECHO_SOURCE_DIR) / "recon" / "name_recovery" / "level_names.json";
    return options;
}

bool open_level(ui::EditorController& c, const ui::HeadlessOptions& options, const fs::path& corpus, const std::string& level) {
    ui::load_headless_sources(c.session(), options);
    return c.open_stock_level(corpus, level).ok() && c.session().is_open();
}

std::optional<render::CapturedFrame> capture_selection(ui::EditorController& c, const fs::path& corpus, const std::string& level,
                                                       std::size_t& textured, std::optional<render::FlyCamera>& camera) {
    Viewer v;
    if (!v.open(c, corpus, level)) return std::nullopt;
    textured = v.textured;
    if (!camera) {
        const std::optional<Aabb> box = ui::selection_bounds(v.renderer->live_scene(), c.selection());
        if (!box) return std::nullopt;
        camera.emplace();
        camera->yaw = 0.6f;
        camera->pitch = -0.35f;
        camera->frame(*box, 16.f / 9.f);
    }
    Result<render::CapturedFrame> f = v.renderer->capture(*camera, 960, 540, {.selection_outline = false});
    if (!f.has_value()) return std::nullopt;
    return std::move(f.value());
}

// A Blender Emission-shaded panel (a ceiling light): black base colour, emissiveFactor x
// KHR_materials_emissive_strength. Authored on the row imports wear, its law must emit what the file says, which
// is what the bake's emitters and the viewport's glow read. drop_emission strips the carried scalars (must-fail);
// stock_surface authors the glow row as a converted stock material, which keeps the row's mirror (must-fail).
bool box_is(const Aabb& b, Vec3 lo, Vec3 hi) {
    return close_to(b.lo.x, lo.x) && close_to(b.lo.y, lo.y) && close_to(b.lo.z, lo.z) && close_to(b.hi.x, hi.x)
           && close_to(b.hi.y, hi.y) && close_to(b.hi.z, hi.z);
}

// Where an import drops: the box the Import dialog rests on the surface under the view.
bool is_default_albedo(const Vec4& c) {
    const f32 k = importers::kDefaultImportAlbedo;
    return c.x == k && c.y == k && c.z == k && c.w == 1.f;
}

std::string colour_text(const Vec4& c) {
    char text[64];
    std::snprintf(text, sizeof text, "(%.4f %.4f %.4f %.4f)", c.x, c.y, c.z, c.w);
    return text;
}

void placement_section(const fs::path& fixtures, const fs::path& extra_model) {
    // triaxial_two_nodes: the triaxial and a copy whose origin Blender puts at (7, -3, 2), turned 90 degrees about Z
    // and scaled 2. In game axes (x, z, -y) that origin is (7, 2, 3); the file's world box, composed from its nodes
    // independently of the importer, is x -0.1..7.2, y -0.1..8, z -2..4.2.
    Result<importers::ImportedModel> twin = load(fixtures / "triaxial_two_nodes.glb");
    if (!twin.has_value()) {
        print_diags(std::vector<Diagnostic>(twin.diagnostics().begin(), twin.diagnostics().end()));
        return check(false, "triaxial_two_nodes imports");
    }
    const importers::ImportedModel& m = twin.value();
    const Aabb both{{-0.1f, -0.1f, -2.f}, {7.2f, 8.f, 4.2f}};
    check(box_is(m.bounds, both.lo, both.hi), "the Blender copy at (7, -3, 2) lands at game (7, 2, 3): model box " + box_text(m.bounds));
    check(box_is(m.drop_bounds, both.lo, both.hi) && m.placement_notes.empty(),
          "two objects near each other both hold the drop box " + box_text(m.drop_bounds));

    // The shape of a real map: a 100 m ground and props on it, plus one small object 540 m away and 308 m down.
    const importers::ObjectBox scene[] = {
        {"ground", {{-50.f, -0.5f, -50.f}, {50.f, 0.f, 50.f}}, 4},
        {"prop", {{10.f, 0.f, 10.f}, {12.f, 3.f, 12.f}}, 5000},
        {"stray", {{538.f, -309.f, -1.f}, {540.f, -308.f, 1.f}}, 900000},   // AssetsMap's stray is its densest object
        {"lamp", {{-49.f, 0.f, 55.f}, {-48.f, 4.f, 56.f}}, 300},
    };
    const importers::DropAnchor anchor = importers::drop_anchor(scene);
    check(box_is(anchor.bounds, {-50.f, -0.5f, -50.f}, {50.f, 4.f, 56.f}) && anchor.outlying == std::vector<std::size_t>{2},
          "a stray object 540 m away does not move the drop box " + box_text(anchor.bounds) + ", outlying "
              + std::to_string(anchor.outlying.size()));
    const importers::ObjectBox one[] = {{"cube", {{-1.f, -1.f, -1.f}, {1.f, 1.f, 1.f}}, 24}};
    const importers::DropAnchor single = importers::drop_anchor(one);
    check(box_is(single.bounds, {-1.f, -1.f, -1.f}, {1.f, 1.f, 1.f}) && single.outlying.empty(), "one object is its own drop box");

    if (!extra_model.empty()) {
        Result<importers::ImportedModel> extra = load(extra_model);
        check(extra.has_value(), echo::path_utf8(extra_model.filename()) + " imports");
        if (!extra.has_value()) return;
        std::printf("     %s: model box %s, drop box %s\n", echo::path_utf8(extra_model.filename()).c_str(),
                    box_text(extra.value().bounds).c_str(), box_text(extra.value().drop_bounds).c_str());
        for (const std::string& note : extra.value().placement_notes) std::printf("     note: %s\n", note.c_str());
    }
}

void emissive_section(const fs::path& scratch, bool drop_emission, bool stock_surface) {
    const fs::path file = scratch / "emissive_panel.glb";
    write_grid_glb(file, 2,
                   "{\"name\":\"Ceiling Lights\",\"pbrMetallicRoughness\":{\"baseColorFactor\":[0,0,0,1]},"
                   "\"emissiveFactor\":[1,0.83,0.26],\"extensions\":{\"KHR_materials_emissive_strength\":{\"emissiveStrength\":22}}}");
    Result<importers::ImportedModel> loaded = load(file);
    if (!loaded.has_value() || loaded.value().materials.size() != 1) return check(false, "emissive_panel.glb imports with one material");
    model::MaterialBody body = loaded.value().materials.front().body;
    if (drop_emission) {
        std::erase_if(body.scalar_params, [](const auto& p) {
            return p.first == rad_hash("emissive.r") || p.first == rad_hash("emissive.g") || p.first == rad_hash("emissive.b");
        });
    }
    check(body.bakecolor.x == 0.f && body.bakecolor.y == 0.f && body.bakecolor.z == 0.f,
          "the black base colour stays black, as Blender's Emission shader reflects nothing (" + std::to_string(body.bakecolor.x) + ", "
              + std::to_string(body.bakecolor.y) + ", " + std::to_string(body.bakecolor.z) + ")");
    // The level's most used row (the one plain imports wear) first, then a lit glowing stock row.
    std::vector<ui::StockMaterial> rows(1);
    rows[0].row = {0x15452003B5EDFAB6ull, 4};
    for (const codecs::MaterialFamily& f : codecs::material_families()) {
        if (codecs::row_glows(f.shaderset, f.element) && codecs::row_gi_slices(f.shaderset, f.element) > 0) {
            rows.emplace_back().row = {f.shaderset, f.element};
            break;
        }
    }
    if (rows.size() != 2) return check(false, "the family table holds a lit row with glow controls");
    for (ui::StockMaterial& r : rows) {
        r.base_input = 1;
        r.glow = codecs::row_glows(r.row.shaderset, static_cast<u32>(r.row.element));
        r.lit = codecs::row_gi_slices(r.row.shaderset, static_cast<u32>(r.row.element)) > 0;
    }
    check(!rows[0].glow, "row 15452003B5EDFAB6/4 has no glow controls");
    importers::ImportedMaterial placed = loaded.value().materials.front();
    placed.body = body;
    const std::optional<std::size_t> picked = ui::closest_family(rows, placed);
    if (!picked) return check(false, "the panel finds a row");
    std::cout << "  panel row " << std::hex << rows[*picked].row.shaderset << std::dec << "/" << rows[*picked].row.element << std::endl;
    importers::ImportedMaterial plain = placed;
    plain.body.scalar_params.clear();
    check(ui::closest_family(rows, plain) == std::size_t{0}, "a material without emission keeps the most used row");
    // BAKEPARITY: a more used row that samples no GI loses to a lit one, or the import shows none of its bake in game.
    // --unlit-rows clears the lit row's flag (the must-fail).
    std::vector<ui::StockMaterial> unlit_first;
    for (const codecs::MaterialFamily& f : codecs::material_families()) {
        if (!codecs::row_glows(f.shaderset, f.element) && codecs::row_gi_slices(f.shaderset, f.element) == 0) {
            unlit_first.emplace_back().row = {f.shaderset, f.element};
            break;
        }
    }
    if (unlit_first.size() != 1) return check(false, "the family table holds a row that reads no GI");
    unlit_first[0].base_input = 1;
    unlit_first.push_back(rows[0]);
    unlit_first[1].lit = !g_unlit_rows;
    check(ui::closest_family(unlit_first, plain) == std::size_t{1},
          "a material without emission takes a lit row over a more used row that reads no baked lighting");
    // Use a lit shader: a material already on the unlit row moves to the lit one, its textures renamed to that row's.
    std::vector<ui::StockMaterial> relit = unlit_first;
    relit[1].lit = !g_relit_unlit;
    relit[1].glow = relit[0].glow;
    model::MaterialBody on_unlit = plain.body;
    on_unlit.bindings.clear();
    model::TextureBinding base_binding;
    base_binding.input_name = Symbol64{relit[0].base_input};
    on_unlit.bindings.push_back(base_binding);
    base_binding.input_name = Symbol64{0x7777u};
    on_unlit.bindings.push_back(base_binding);
    const std::optional<std::size_t> lit_pick = ui::closest_lit_family(relit, relit[0], on_unlit);
    check(lit_pick == std::size_t{1}, "Use a lit shader picks the lit row for a material drawn by one that reads no baked lighting");
    const model::MaterialBody moved = ui::rebind_family(on_unlit, relit[0], relit[1]);
    check(moved.bindings.size() == 1 && static_cast<u64>(moved.bindings[0].input_name) == relit[1].base_input,
          "Use a lit shader renames the base colour to the lit row's input and drops a binding it has no input for");
    const codecs::MaterialFamily* target = codecs::material_family(rows[*picked].row.shaderset, static_cast<u32>(rows[*picked].row.element));
    if (target == nullptr) return check(false, "the picked row is in the family table");
    codecs::MaterialReader reader;
    std::string error;
    if (!reader.decode(codecs::author_material(body, {}, target), error)) return check(false, "the panel's material authors: " + error);
    const codecs::MaterialLawParams law = codecs::material_law_params(reader.resource());
    const Vec3 emitted{law.emissive_tint.x * law.emissive_intensity, law.emissive_tint.y * law.emissive_intensity,
                       law.emissive_tint.z * law.emissive_intensity};
    const bool emits = (law.flags & codecs::kLawHasEmissive) != 0u;
    check(emits && std::fabs(emitted.x - 22.f) < 0.05f && std::fabs(emitted.y - 18.26f) < 0.05f && std::fabs(emitted.z - 5.72f) < 0.05f,
          "the authored row emits the file's emissiveFactor x strength (" + std::string(emits ? "on: " : "off: ") + std::to_string(emitted.x)
              + ", " + std::to_string(emitted.y) + ", " + std::to_string(emitted.z) + ")");

    // The glow row's stock surface (a near-mirror at 9% diffuse on 15452003B5EDFAB6/11) must not reach the import.
    const codecs::MaterialFamily* glow_row = codecs::material_family(rows[1].row.shaderset, static_cast<u32>(rows[1].row.element));
    model::MaterialBody on_glow_row = body;
    if (stock_surface) {
        on_glow_row.converted_from = Symbol64{0x5354u};
        on_glow_row.look = model::legacy_body_look(on_glow_row);   // the look a converted body takes (F11)
    }
    if (!reader.decode(codecs::author_material(on_glow_row, {}, glow_row), error)) return check(false, "the panel authors on the glow row: " + error);
    const auto property = [&](const char* name) {
        const codecs::MatPropHandle* h = reader.resource().find_property(static_cast<u64>(rad_hash(name)));
        return h != nullptr && h->offset / 4 < reader.resource().properties.size()
                   ? std::bit_cast<f32>(reader.resource().properties[h->offset / 4]) : -1.f;
    };
    const f32 metal = property("layer0.specular.metallicoffset"), rough = property("layer0.specular.sqrtroughness"),
              tint = property("layer0.specular.basecolortintoffset"), diffuse = property("layer0.specular.diffuseintensity");
    check(metal == 0.f && rough == 1.f && tint == 0.f && diffuse == 1.f,
          "the import wears the plain import row's surface on the glow row (metallic " + std::to_string(metal) + ", sqrtroughness "
              + std::to_string(rough) + ", tintoffset " + std::to_string(tint) + ", diffuse " + std::to_string(diffuse) + ")");
}

// E6: the file's roughness reaches the exported material unchanged, on the row plain imports wear; a file without one
// imports fully rough and says so. force_rough plants the old clamp (the import's roughness forced to 1), which must fail.
void roughness_section(const fs::path& scratch, bool force_rough) {
    const codecs::MaterialFamily* row = codecs::material_family(0x15452003B5EDFAB6ull, 4);
    if (row == nullptr) return check(false, "row 15452003B5EDFAB6/4 is in the family table");
    struct Case {
        const char* file;
        const char* material;
        f32         expected;
        bool        noted;
    };
    const Case cases[] = {
        {"rough_03.glb", "{\"name\":\"Gloss\",\"pbrMetallicRoughness\":{\"baseColorFactor\":[0.5,0.5,0.5,1],\"metallicFactor\":0,\"roughnessFactor\":0.3}}", 0.3f, false},
        {"rough_none.glb", "{\"name\":\"Plain\",\"pbrMetallicRoughness\":{\"baseColorFactor\":[0.5,0.5,0.5,1],\"metallicFactor\":0}}", 1.f, true},
    };
    for (const Case& c : cases) {
        const fs::path file = scratch / c.file;
        write_grid_glb(file, 2, c.material);
        Result<importers::ImportedModel> loaded = load(file);
        if (!loaded.has_value() || loaded.value().materials.size() != 1) {
            check(false, std::string(c.file) + " imports with one material");
            continue;
        }
        model::MaterialBody body = loaded.value().materials.front().body;
        if (force_rough) {
            for (auto& [name, value] : body.scalar_params) {
                if (name == rad_hash("roughnessFactor")) value = 1.f;
            }
        }
        codecs::MaterialReader reader;
        std::string error;
        if (!reader.decode(codecs::author_material(body, {}, row), error)) {
            check(false, std::string(c.file) + ": the material authors: " + error);
            continue;
        }
        const codecs::MatPropHandle* h = reader.resource().find_property(static_cast<u64>(rad_hash("layer0.specular.sqrtroughness")));
        const f32 rough = h != nullptr && h->offset / 4 < reader.resource().properties.size()
                              ? std::bit_cast<f32>(reader.resource().properties[h->offset / 4]) : -1.f;
        check(std::abs(rough - c.expected) < 1e-6f,
              std::string(c.file) + ": the exported roughness is the file's " + std::to_string(c.expected) + " (got " + std::to_string(rough) + ")");
        const auto& notes = loaded.value().material_notes;
        const bool noted = std::any_of(notes.begin(), notes.end(), [](const std::string& n) { return n.find("no roughness") != std::string::npos; });
        check(noted == c.noted, std::string(c.file) + (c.noted ? ": the import report says it has no roughness and imports at 1"
                                                               : ": the import report has no missing-roughness line"));
    }
}

// Teal and lime: green leads red clearly and is not below blue.
bool green_dominant(const u8* p) { return p[1] > 40 && p[1] >= p[0] + 24 && p[1] + 8 >= p[2]; }

std::size_t green_pixels(const render::CapturedFrame& f) {
    std::size_t green = 0;
    for (std::size_t i = 0; i + 3 < f.rgba.size(); i += 4) green += green_dominant(&f.rgba[i]) ? 1 : 0;
    return green;
}

// Opens a project the way the viewport does (its imports, materials and bound bake), captures a grid of
// grazing views, then knocks out one preview term at a time, cumulatively, so the step that removes the
// green names the term that draws it.
// The layers whose rim term an authored material draws, e.g. " rim0 rim1"; empty when none.
std::string rim_layers(const std::vector<u8>& bytes) {
    codecs::MaterialReader reader;
    std::string error;
    if (!reader.decode(bytes, error)) return " undecodable (" + error + ")";
    const codecs::MaterialResource& m = reader.resource();
    std::string on;
    for (u32 l = 0; l < 4; ++l) {
        if (codecs::material_rim_params(m, l).enabled) on += " rim" + std::to_string(l);
    }
    return on;
}

// Without a project: every stock row whose own look draws a rim. An import wearing that row (Change material)
// authors with no rim; the same body as a converted stock material keeps it, which the check must refuse.
void rim_fixture_section() {
    model::MaterialBody imported;
    imported.bakecolor = Vec4{0.6f, 0.6f, 0.6f, 1.f};
    imported.scalar_params.emplace_back(rad_hash("metallicFactor"), 0.f);
    std::size_t rim_rows = 0;
    for (const codecs::MaterialFamily& row : codecs::material_families()) {
        for (model::MaterialBody body : {imported, codecs::wear_stock_family(imported, row)}) {
            model::MaterialBody stock = body;
            stock.converted_from = Symbol64{0x5354u};
            stock.look = model::legacy_body_look(stock);
            const std::string stock_rims = rim_layers(codecs::author_material(stock, {}, &row));
            if (stock_rims.empty()) continue;
            ++rim_rows;
            const std::string rims = rim_layers(codecs::author_material(body, {}, &row));
            if (!rims.empty()) {
                char name[40];
                std::snprintf(name, sizeof name, "row %016llx/%u", static_cast<unsigned long long>(row.shaderset), row.element);
                check(false, std::string(name) + ": an import draws" + rims);
            }
        }
    }
    check(rim_rows > 0, "must-fail: the rim check fires on " + std::to_string(rim_rows) +
                            " (row, body) stock looks that draw a rim; each authored rim-free as an import");
}

// The words of a property the authored bytes carry (bare or layer0.), empty when the row has no handle.
std::vector<u32> property_words(const codecs::MaterialResource& m, const std::string& name) {
    const codecs::MatPropHandle* h = m.find_property(static_cast<u64>(rad_hash(name)));
    if (h == nullptr) h = m.find_property(static_cast<u64>(rad_hash("layer0." + name)));
    if (h == nullptr || !h->valid() || h->offset % 4 != 0 || h->offset / 4 + h->size / 4 > m.properties.size()) return {};
    return {m.properties.begin() + h->offset / 4, m.properties.begin() + h->offset / 4 + h->size / 4};
}

// The emission an authored material ships with its flag off: the game adds tint * intensity regardless.
f32 emission_behind_flag(const std::vector<u8>& bytes) {
    codecs::MaterialReader reader;
    std::string error;
    if (!reader.decode(bytes, error)) return -1.f;
    const codecs::MaterialResource& m = reader.resource();
    const std::vector<u32> enabled = property_words(m, "emissive.enabled"), intensity = property_words(m, "emissive.intensity");
    const std::vector<u32> tint = property_words(m, "emissive.tint");
    if (enabled.empty() || enabled[0] != 0 || intensity.empty() || tint.empty()) return 0.f;
    f32 peak = 0.f;
    for (u32 w : tint) peak = std::max(peak, std::abs(std::bit_cast<f32>(w)));
    return peak * std::abs(std::bit_cast<f32>(intensity[0]));
}

// Without a project: an untextured, non-emissive import (his "Ceiling Grid") on every stock row ships no
// emission behind its off flag. The stock look with its flag forced off keeps the row's tint, which must fail.
void emission_fixture_section() {
    model::MaterialBody imported;
    imported.bakecolor = Vec4{0.033f, 0.033f, 0.033f, 1.f};
    imported.scalar_params.emplace_back(rad_hash("roughnessFactor"), 0.5f);
    std::size_t tinted_rows = 0, leaking = 0;
    for (const codecs::MaterialFamily& row : codecs::material_families()) {
        model::MaterialBody stock = imported;
        stock.converted_from = Symbol64{0x5354u};
        stock.look = model::legacy_body_look(stock);
        codecs::MaterialResource flag_only = codecs::material_resource_from_body(stock, {}, &row);
        if (const codecs::MatPropHandle* h = flag_only.find_property(static_cast<u64>(rad_hash("layer0.emissive.enabled")));
            h != nullptr && h->valid() && h->offset / 4 < flag_only.properties.size()) {
            flag_only.properties[h->offset / 4] = 0u;
        }
        if (emission_behind_flag(codecs::encode_material_resource(flag_only)) > 0.f) ++tinted_rows;
        const f32 shipped = emission_behind_flag(codecs::author_material(imported, {}, &row));
        if (shipped != 0.f) {
            ++leaking;
            char name[40];
            std::snprintf(name, sizeof name, "row %016llx/%u", static_cast<unsigned long long>(row.shaderset), row.element);
            check(false, std::string(name) + ": the untextured import ships emission " + std::to_string(shipped) + " behind its off flag");
        }
    }
    check(tinted_rows > 0 && leaking == 0, "must-fail: " + std::to_string(tinted_rows) +
                                               " stock rows ship emission behind an off flag; the untextured import on none");
}

void green_section(const fs::path& corpus, const fs::path& scratch, const fs::path& project) {
    std::error_code ec;
    const fs::path copy = scratch / project.filename();
    fs::copy_file(project, copy, fs::copy_options::overwrite_existing, ec);
    for (const char* suffix : {".imports", ".bake"}) {
        fs::path side = project, side_copy = copy;
        side += suffix;
        side_copy += suffix;
        if (fs::exists(side)) fs::copy(side, side_copy, fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
    }
    ui::CaptureCommand command;
    command.project = copy;
    command.corpus = corpus;
    command.symbol_pool = fs::path(ECHO_SOURCE_DIR) / "recon" / "name_recovery" / "symbol_pool.txt";
    command.level_names = fs::path(ECHO_SOURCE_DIR) / "recon" / "name_recovery" / "level_names.json";
    command.roster = fs::path(ECHO_SOURCE_DIR) / "registry" / "level_roster.tsv";
    command.width = 640;
    command.height = 360;
    Result<render::PreviewPtr> created = ui::load_capture_renderer(command);
    print_result(created);
    if (!created.has_value()) return check(false, "the project opens for capture");
    render::PreviewRenderer& r = *created.value();
    std::cout << "     lighting " << (r.lightmaps().baked_tables ? "baked" : r.lightmaps().active() ? "stock lightmaps" : "unlit") << "\n";
    const render::MeshScene& mesh = r.mesh_scene();
    if (!mesh.has_bounds) return check(false, "the project has mesh bounds");
    ui::EditorController c;
    ui::HeadlessOptions options;
    options.corpus = corpus;
    options.symbol_pool = command.symbol_pool;
    options.roster = command.roster;
    options.level_names = command.level_names;
    ui::load_headless_sources(c.session(), options);
    print_status(c.open_project(copy));
    std::set<u64> import_meshes;
    std::size_t import_materials = 0, rimmed = 0;
    for (const model::Resource& res : c.document().resources) {
        if (res.kind == model::ResourceKind::Mesh) import_meshes.insert(static_cast<u64>(res.name));
        const auto* body = res.kind == model::ResourceKind::Material ? std::get_if<model::MaterialBody>(&res.body) : nullptr;
        if (body == nullptr || body->converted_from) continue;
        ++import_materials;
        const codecs::MaterialFamily* family = codecs::document_material_family(c.document(), res.id, nullptr);
        if (!rim_layers(codecs::author_material(*body, {}, family)).empty()) ++rimmed;
    }
    check(import_materials > 0 && rimmed == 0, std::to_string(import_materials) + " imported material(s), " + std::to_string(rimmed) +
                                                   " authored with a rim term; " + std::to_string(import_meshes.size()) + " document mesh(es)");
    std::vector<bool> import_batch(mesh.batches.size());
    std::size_t import_batches = 0;
    for (std::size_t b = 0; b < mesh.batches.size(); ++b) {
        import_batch[b] = import_meshes.contains(mesh.batches[b].model_asset) || import_meshes.contains(mesh.batches[b].root_model);
        import_batches += import_batch[b] ? 1 : 0;
    }
    std::cout << "     " << import_batches << " of " << mesh.batches.size() << " batches draw an imported mesh\n";
    const Vec3 lo = mesh.bounds.lo, hi = mesh.bounds.hi;
    std::cout << "     bounds lo " << lo.x << "," << lo.y << "," << lo.z << " hi " << hi.x << "," << hi.y << "," << hi.z << "\n";
    std::vector<render::FlyCamera> cameras;
    for (f32 fy : {0.3f, 0.6f}) {
        for (f32 fx : {0.25f, 0.5f, 0.75f}) {
            for (f32 fz : {0.25f, 0.5f, 0.75f}) {
                for (f32 yaw : {0.f, 1.5708f, 3.1416f, 4.7124f}) {
                    render::FlyCamera cam;
                    cam.eye = {lo.x + fx * (hi.x - lo.x), lo.y + fy * (hi.y - lo.y), lo.z + fz * (hi.z - lo.z)};
                    cam.yaw = yaw;
                    cam.pitch = 0.3f;
                    cam.fovy = ui::kFittedGameFovy;
                    cameras.push_back(cam);
                }
            }
        }
    }
    using Step = std::pair<const char*, std::function<void()>>;
    const std::vector<Step> steps = {
        {"baseline", [] {}},
        {"bloom_off", [&] { r.set_bloom(false); }},
        {"rim_off", [&] { r.set_rim_lighting(false); }},
        {"program_emissive_off", [&] { r.set_program_emissive(false); }},
        {"ambient_specular_off", [&] { r.set_ambient_specular(false); }},
        {"specular_map_off", [&] { r.set_specular_map(false); }},
        {"volume_lighting_off", [&] { r.set_volume_lighting(false); }},
        {"material_law_off", [&] { r.set_material_law(false); }},
    };
    std::size_t worst = 0, worst_green = 0;
    std::ofstream summary(scratch / "green.txt");
    for (const Step& step : steps) {
        step.second();
        std::size_t green = 0, pixels = 0, import_green = 0, import_pixels = 0;
        for (std::size_t i = 0; i < cameras.size(); ++i) {
            Result<render::CapturedFrame> f =
                r.capture(cameras[i], command.width, command.height, {.selection_outline = false, .draw_ids = true});
            if (!f.has_value()) return check(false, std::string("capture ") + step.first);
            const std::size_t g = green_pixels(f.value());
            green += g;
            pixels += f.value().rgba.size() / 4;
            const std::vector<u32>& ids = f.value().draw_ids;
            for (std::size_t p = 0; p < ids.size() && p * 4 + 3 < f.value().rgba.size(); ++p) {
                if (ids[p] == 0 || ids[p] > mesh.batches.size() || !import_batch[ids[p] - 1]) continue;
                ++import_pixels;
                import_green += green_dominant(&f.value().rgba[p * 4]) ? 1 : 0;
            }
            if (step.first == std::string_view("baseline") && g > worst_green) {
                worst = i;
                worst_green = g;
            }
            if (i == worst) (void)ui::write_png_file(scratch / (std::string("green_") + step.first + ".png"), f.value());
        }
        summary << step.first << " " << green << " / " << pixels << " view " << worst << " import " << import_green << " / " << import_pixels << "\n";
        std::printf("     IMPORT GREEN %-15s %8zu / %zu px = %.5f\n", step.first, import_green, import_pixels,
                    import_pixels ? static_cast<double>(import_green) / static_cast<double>(import_pixels) : 0.0);
        std::printf("     GREEN %-22s %8zu / %zu px = %.5f   (view %zu: yaw %.2f eye %.1f,%.1f,%.1f)\n", step.first, green, pixels,
                    pixels ? static_cast<double>(green) / static_cast<double>(pixels) : 0.0, worst, cameras[worst].yaw,
                    cameras[worst].eye.x, cameras[worst].eye.y, cameras[worst].eye.z);
    }
}

void material_section(const fs::path& corpus, const std::string& level, const fs::path& scratch, const fs::path& fixtures) {
    Result<importers::ImportedModel> loaded = load(fixtures / "triaxial.glb");
    if (!loaded.has_value()) return check(false, "triaxial.glb imports");
    const importers::ImportedModel& model = loaded.value();
    for (const std::string& note : model.material_notes) std::cout << "     note: " << note << "\n";
    for (const importers::ImportedTexture& t : model.textures) {
        std::cout << "     texture " << t.name << " dxgi=" << t.body.dxgi_format << " mips=" << t.body.mips.size() << "\n";
    }
    const auto format_of = [&](std::string_view input) -> u32 {
        for (const importers::ImportedTexture& t : model.textures) {
            if (t.name.ends_with(input)) return t.body.dxgi_format;
        }
        return 0;
    };
    const u32 base_format = format_of("/basecolor"), normal_format = format_of("/normal");
    check(model.materials.size() == 1 && model.textures.size() == 2, "triaxial.glb brings 1 material with 2 textures");
    check(base_format == 99, "base colour is BC7 sRGB (" + std::to_string(base_format) + ")");
    check(normal_format == 83, "normal map is BC5 (" + std::to_string(normal_format) + ")");

    const ui::HeadlessOptions options = headless(corpus, level);
    ui::EditorController c, control;
    if (!open_level(c, options, corpus, level) || !open_level(control, options, corpus, level)) return check(false, "open " + level + " twice");
    ui::Transform at;
    at.pos = {1.f, 2.f, 3.f};
    ui::EditorController::ImportedMaterials materials{model.textures, model.materials, model.part_submesh_materials};
    const std::size_t resources = c.document().resources.size();
    const Status placed = c.place_imported_model("tri", model.parts, model.part_bounds, at, std::move(materials));
    print_status(placed);
    check(placed.ok() && c.document().resources.size() == resources + model.parts.size() + 3,
          "place textured: +" + std::to_string(c.document().resources.size() - resources) + " resources (mesh + material + 2 textures)");
    check(control.place_imported_model("tri", model.parts, model.part_bounds, at).ok(), "CONTROL place the same model untextured");

    // ── Preview ──
    std::optional<render::FlyCamera> camera;
    std::size_t textured_import = 0, textured_control = 0;
    const std::optional<render::CapturedFrame> a = capture_selection(c, corpus, level, textured_import, camera);
    const std::optional<render::CapturedFrame> b = capture_selection(control, corpus, level, textured_control, camera);
    check(a && b, "both previews capture");
    const std::size_t diff = a && b ? differing_pixels(*a, *b) : 0;
    if (a) write_ppm(scratch / "m3b_textured.ppm", *a, 960, 540);
    if (b) write_ppm(scratch / "m3b_untextured.ppm", *b, 960, 540);
    std::cout << "     textured batches: textured import " << textured_import << " vs untextured " << textured_control << "; pixels differing " << diff << "\n";
    // Both parts bind a layer-0 basecolor now: the authored texture, or the row's stock default.
    check(textured_import == textured_control && textured_import > 0,
          "both imports draw their part as a textured batch (authored basecolor vs the row's stock basecolor); the pixel diff below tells them apart");
    check(diff > 2000, "textured vs untextured import: the pixel diff is visible (> 2000 px)");

    // ── Export ──
    Result<ui::BuiltMap> built = ui::build_map_file(c.session(), {}, "m3b");
    print_result(built);
    if (!built.has_value()) return check(false, "the textured import exports");
    check(std::none_of(built.diagnostics().begin(), built.diagnostics().end(),
                       [](const Diagnostic& d) { return d.code == "ASM.MESH.NO_UV_AREA"; }),
          "CONTROL: a textured import with real UVs exports without the no-UV-area warning");
    const Files files = files_of(built.value().package);
    const u64 texture_type = static_cast<u64>(rad_hash("cgtextureresourceWin10"));
    const u64 texture_gpu = static_cast<u64>(rad_hash("cgtextureresourceWin10gpu"));
    const u64 material_type = static_cast<u64>(rad_hash("CGMaterialResourceWin10"));
    const auto archive = files.find({static_cast<u64>(rad_hash("carchiveresourceWin10")), static_cast<u64>(rad_hash(level))});
    Result<importers::LoadList> list = archive != files.end() ? importers::decode_load_list(archive->second)
                                                              : Result<importers::LoadList>(std::vector<Diagnostic>{});
    const auto listed = [&](u64 type, u64 name) {
        return list.has_value() && std::find(list.value().entries.begin(), list.value().entries.end(), std::pair{type, name}) != list.value().entries.end();
    };
    std::set<u64> texture_names;
    bool shipped = true, in_list = true, codec_fixed = true, bound = true;
    std::size_t authored = 0;
    for (const model::Resource& r : c.document().resources) {
        const u64 name = static_cast<u64>(r.name);
        if (r.kind == model::ResourceKind::Texture) {
            ++authored;
            texture_names.insert(name);
            const auto head = files.find({texture_type, name}), gpu = files.find({texture_gpu, name});
            shipped = shipped && head != files.end() && gpu != files.end();
            in_list = in_list && listed(texture_type, name);
            if (head != files.end() && gpu != files.end()) {
                codecs::TextureReader reader;
                std::string error;
                std::vector<u8> again_head, again_gpu;
                codec_fixed = codec_fixed && reader.decode(head->second, gpu->second, error) && reader.encode(again_head, again_gpu, error)
                              && again_head == head->second && again_gpu == gpu->second;
            }
        }
    }
    for (const model::Resource& r : c.document().resources) {
        if (r.kind != model::ResourceKind::Material) continue;
        ++authored;
        const u64 name = static_cast<u64>(r.name);
        const auto file = files.find({material_type, name});
        shipped = shipped && file != files.end();
        in_list = in_list && listed(material_type, name);
        if (file == files.end()) continue;
        codecs::MaterialReader reader;
        std::string error;
        const bool decoded = reader.decode(file->second, error);
        codec_fixed = codec_fixed && decoded && reader.encode() == file->second;
        const codecs::MaterialFamily* family = codecs::document_material_family(c.document(), r.id);
        bound = bound && decoded && family != nullptr && (reader.resource().flags & codecs::kMaterialOverridesTextures) != 0
                && reader.resource().texture_bindings.size() == family->bindings.size();
        std::size_t laid = 0;
        for (const auto& [input, texture] : decoded ? reader.resource().texture_bindings : decltype(reader.resource().texture_bindings){}) {
            const bool stock = family != nullptr && std::any_of(family->bindings.begin(), family->bindings.end(),
                                                                [&](const auto& b) { return b.first == input && b.second == texture; });
            laid += texture_names.contains(texture) ? 1 : 0;
            bound = bound && (stock || texture_names.contains(texture));
        }
        bound = bound && laid == texture_names.size();
    }
    check(authored == 3 && shipped, "the package carries each texture (header + gpu) and the material");
    check(in_list, "the exported load list names each texture and the material");
    check(bound, "the exported material overrides its shaderset's inputs (flag 0x200): its row's stock bindings with the exported textures laid on top");
    check(codec_fixed, "each exported texture and material decodes and re-encodes to the same bytes");

    // CGInstancedModel::Load requests a texture-streaming resource under every model's name.
    const u64 streaming_type = static_cast<u64>(rad_hash("CGTextureStreamingResourceWin10"));
    bool streamed = true, streamed_listed = true, streamed_scale = true;
    std::size_t meshes = 0;
    for (const model::Resource& r : c.document().resources) {
        const auto* body = std::get_if<model::MeshBody>(&r.body);
        if (r.kind != model::ResourceKind::Mesh || body == nullptr) continue;
        ++meshes;
        const u64 name = static_cast<u64>(r.name);
        streamed_listed = streamed_listed && listed(streaming_type, name);
        const auto file = files.find({streaming_type, name});
        Result<codecs::TextureStreamingResource> ts = file != files.end()
                                                          ? codecs::decode_texture_streaming(file->second)
                                                          : Result<codecs::TextureStreamingResource>(std::vector<Diagnostic>{});
        streamed = streamed && ts.has_value() && codecs::is_model_texture_streaming(ts.value())
                   && std::set<u64>(ts.value().textures.begin(), ts.value().textures.end()) == texture_names;
        if (!ts.has_value()) continue;
        std::vector<float> xyz, uv;
        for (const Vec3& p : body->positions) xyz.insert(xyz.end(), {p.x, p.y, p.z});
        for (const Vec2& t : body->uv0) uv.insert(uv.end(), {t.x, t.y});
        const float expected = codecs::max_world_per_uv_area(xyz, uv, body->indices);
        for (const codecs::TextureStreamingScale& s : ts.value().scales) streamed_scale = streamed_scale && expected > 0.0f && s.scale == expected;
    }
    check(meshes > 0 && streamed, "each imported mesh ships a model-shaped texture-streaming resource naming the textures it binds");
    check(meshes > 0 && streamed_listed, "the exported load list names each mesh's texture-streaming resource");
    check(meshes > 0 && streamed_scale, "each streamed texture's scale is the mesh's densest world/uv0 triangle");

    // The export's model check passes the imported models, and each broken copy of one refuses.
    Result<std::vector<ui::ModelLoadCheck>> loads = ui::check_exported_models(built.value().package, corpus);
    check(loads.has_value() && loads.value().size() == meshes,
          "the export's model check passes each imported model (" + std::to_string(loads.has_value() ? loads.value().size() : 0) +
              " of " + std::to_string(meshes) + " checked)");
    if (!loads.has_value()) print_result(loads);
    if (loads.has_value() && !loads.value().empty()) {
        const ui::ModelLoadCheck& good = loads.value().front();
        const u64 model_type = static_cast<u64>(rad_hash("CGInstancedModelResourceWin10"));
        const std::vector<u8>& header = files.at({model_type, good.model});
        const std::vector<u8>& ts = files.at({streaming_type, good.model});
        ui::CorpusNames names({corpus});
        const auto shipped_or_stock = [&](std::string_view type, u64 name) {
            return files.contains({static_cast<u64>(rad_hash(type)), name}) || names.has(type, name);
        };
        const u32 rows[1] = {static_cast<u32>(good.facts.shadersets)};
        const auto code_of = [](const Result<ui::ModelLoadCheck>& r) { return r.has_value() ? std::string("passed") : r.diagnostics().front().code; };
        const auto run = [&](std::span<const u8> h, std::optional<std::span<const u8>> t, std::span<const u32> si, const ui::ResourceAvailable& a) {
            return code_of(ui::check_model_load(good.model, h, t, si, a));
        };
        check(run(header, ts, rows, shipped_or_stock) == "passed", "CONTROL: the imported model's own files pass the check");
        std::vector<u8> lit = header;
        std::memset(lit.data() + 864, 0, 8);
        check(run(lit, ts, rows, shipped_or_stock) == "EXPORT.MODEL.LIGHTMAP", "+864 = 0 (no lightmap has that name) refuses");
        check(run(header, std::nullopt, rows, shipped_or_stock) == "EXPORT.MODEL.STREAMING", "a model without its streaming resource refuses");
        std::vector<u8> bad_draw = header;
        Result<std::vector<codecs::MeshTablePlacement>> tables = codecs::mesh_table_placements(header);
        const u32 past_end = static_cast<u32>(good.facts.materials.size());
        if (tables.has_value()) std::memcpy(bad_draw.data() + tables.value()[1].payload_offset + 40, &past_end, 4);
        check(tables.has_value() && run(bad_draw, ts, rows, shipped_or_stock) == "EXPORT.MODEL.HEADER",
              "a draw naming a material past the model's table refuses");
        const u32 wrong_rows[1] = {rows[0] + 1};
        check(run(header, ts, wrong_rows, shipped_or_stock) == "EXPORT.MODEL.SHADERSET_COUNT",
              "a static-instance row declaring another shaderset count refuses");
        const auto without = [&](std::string_view dropped) {
            return [&, dropped](std::string_view type, u64 name) { return type != dropped && shipped_or_stock(type, name); };
        };
        check(run(header, ts, rows, without("CGMaterialResourceWin10")) == "EXPORT.MODEL.MATERIAL", "a model whose material does not ship refuses");
        check(good.streaming.empty() || run(header, ts, rows, without("cgtextureresourceWin10")) == "EXPORT.MODEL.STREAMING_TEXTURE",
              "a streamed texture that does not ship refuses");
        for (const ui::ModelLoadCheck& m : loads.value()) {
            std::printf("     model %016llX: %zu draws, %zu materials, %zu shaderset rows, lightmap %016llX, streams",
                        static_cast<unsigned long long>(m.model), m.facts.draws, m.facts.materials.size(), m.facts.shadersets,
                        static_cast<unsigned long long>(m.facts.lightmap));
            for (const auto& [texture, scale] : m.streaming) std::printf(" %016llX@%g", static_cast<unsigned long long>(texture), scale);
            std::printf("\n");
        }
    }

    // The model's shaderset rows are the family the import chose, and that family takes a base colour.
    Result<std::vector<ui::StockMaterial>> families =
        ui::stock_materials(c.document(), [&c](u64 s, std::vector<u8>& out) { return c.shaderset_bytes(s, out); });
    const ActorId prop = c.selection().actors().empty() ? ActorId{} : c.selection().actors().front();
    const std::optional<ui::EditorController::PropMaterial> pm = c.prop_material(prop);
    bool family_ok = pm && families.has_value() && !pm->rows.empty();
    for (const importers::ShadersetRow& row : pm ? pm->rows : std::vector<importers::ShadersetRow>{}) {
        const auto f = std::find_if(families.value().begin(), families.value().end(), [&](const auto& x) { return x.row == row; });
        family_ok = family_ok && f != families.value().end() && f->base_input != 0;
    }
    check(family_ok, "the imported model draws with a stock family that takes a base colour texture");

    // ── Export -> re-import -> export ──
    const fs::path project = scratch / "m3b_project";
    std::error_code ec;
    fs::remove_all(project, ec);
    const Status saved = c.save_project(project);
    print_status(saved);
    ui::EditorController back;
    ui::load_headless_sources(back.session(), options);
    const Status reopened = saved.ok() ? back.open_project(project) : saved;
    print_status(reopened);
    check(saved.ok() && reopened.ok(), "the textured import saves as a project and reopens");
    Result<ui::BuiltMap> rebuilt = reopened.ok() ? ui::build_map_file(back.session(), {}, "m3b") : Result<ui::BuiltMap>(std::vector<Diagnostic>{});
    const std::string moved = rebuilt.has_value() ? file_differences(files, files_of(rebuilt.value().package)) : " (no export)";
    check(rebuilt.has_value() && moved.empty(), "export -> reopen -> export writes the same files, textures and material included" + moved);
    Files tampered = files;
    tampered.find({texture_type, *texture_names.begin()})->second.back() ^= 1;
    check(!file_differences(tampered, files).empty(), "control: one changed texture byte fails the fixed-point comparison");

    // ── The picker on a STOCK prop ──
    ActorId stock{};
    std::optional<ui::EditorController::PropMaterial> current;
    for (const model::Actor& actor : control.document().actors) {
        current = control.prop_material(actor.id);
        if (current && !current->rows.empty()) {
            stock = actor.id;
            break;
        }
    }
    Result<std::vector<ui::StockMaterial>> stock_families =
        ui::stock_materials(control.document(), [&control](u64 s, std::vector<u8>& out) { return control.shaderset_bytes(s, out); });
    std::optional<importers::ShadersetRow> other;
    if (current && stock_families.has_value()) {
        for (const ui::StockMaterial& f : stock_families.value()) {
            if (!(f.row == current->rows.front())) {
                other = f.row;
                break;
            }
        }
    }
    check(current && other, "a stock prop and a different stock material to give it");
    if (!current || !other) return;
    // The open viewport takes the controller's deltas exactly as the shell does, so a pick has to
    // show without a reopen.
    Viewer live;
    const bool live_open = live.open(control, corpus, level);
    check(live_open, "a live viewport opens on the level");
    if (live_open) {
        live.renderer->set_asset_sources({live.assets->mesh_sources(), live.assets->material_sources()});
        control.subscribe([&live, &control](std::span<const model::SceneDelta> deltas) {
            if (live.renderer) live.renderer->apply_deltas(deltas, control.document());
        });
    }
    std::optional<render::FlyCamera> pick_camera;
    if (live_open) {
        control.select(std::span<const ActorId>(&stock, 1), ui::SelectMode::Replace);
        if (const std::optional<Aabb> box = ui::selection_bounds(live.renderer->live_scene(), control.selection())) {
            pick_camera.emplace();
            pick_camera->yaw = 0.6f;
            pick_camera->pitch = -0.35f;
            pick_camera->frame(*box, 16.f / 9.f);
        }
    }
    const auto live_frame = [&]() -> std::optional<render::CapturedFrame> {
        if (!live_open || !pick_camera) return std::nullopt;
        Result<render::CapturedFrame> f = live.renderer->capture(*pick_camera, 960, 540, {.selection_outline = false});
        if (!f.has_value()) return std::nullopt;
        return std::move(f.value());
    };
    const std::optional<render::CapturedFrame> frame_before = live_frame();
    const std::vector<u32> bindings_before = live_open ? live.renderer->material_scene().batch_texture : std::vector<u32>{};

    // Two families can bind the same base-colour texture, so the pick is one that a REOPENED viewport
    // draws differently -- which is also the oracle the live viewport has to match.
    std::size_t reopen_diff = 0;
    std::optional<render::CapturedFrame> frame_reopened;
    if (frame_before && pick_camera) {
        int tried = 0;
        for (const ui::StockMaterial& f : stock_families.value()) {
            if (f.row == current->rows.front() || ++tried > 8) continue;
            if (!control.set_prop_material(stock, f.row).ok()) continue;
            Viewer fresh;
            std::optional<render::CapturedFrame> drawn;
            if (fresh.open(control, corpus, level)) {
                Result<render::CapturedFrame> r = fresh.renderer->capture(*pick_camera, 960, 540, {.selection_outline = false});
                if (r.has_value()) drawn = std::move(r.value());
            }
            if (!control.undo()) break;
            const std::size_t d = drawn ? differing_pixels(*frame_before, *drawn) : 0;
            if (d > 2000) {
                other = f.row;
                reopen_diff = d;
                frame_reopened = std::move(drawn);
                break;
            }
        }
    }
    std::cout << "     a reopened viewport draws the chosen pick with " << reopen_diff << " pixels changed\n";

    std::vector<u8> before, after, undone;
    importers::document_static_instances(control.document(), before);
    const Status picked = control.set_prop_material(stock, *other);
    print_status(picked);
    importers::document_static_instances(control.document(), after);
    const std::optional<render::CapturedFrame> frame_picked = live_frame();
    std::size_t rebound = 0;
    if (live_open) {
        const std::vector<u32>& now_bound = live.renderer->material_scene().batch_texture;
        for (std::size_t i = 0; i < now_bound.size() && i < bindings_before.size(); ++i) rebound += now_bound[i] != bindings_before[i];
    }
    std::cout << "     the pick rebound " << rebound << " batches' base colour in the open viewport\n";
    const std::size_t pick_diff = frame_before && frame_picked ? differing_pixels(*frame_before, *frame_picked) : 0;
    if (frame_before) write_ppm(scratch / "m3b_pick_before.ppm", *frame_before, 960, 540);
    if (frame_picked) write_ppm(scratch / "m3b_pick_after.ppm", *frame_picked, 960, 540);
    const std::size_t live_vs_reopen = frame_picked && frame_reopened ? differing_pixels(*frame_picked, *frame_reopened) : 1;
    check(frame_picked && frame_reopened && live_vs_reopen == 0,
          "the live viewport after the pick draws what a reopen draws: " + std::to_string(live_vs_reopen) + " pixels differ");
    check(frame_before && frame_picked && pick_diff > 2000,
          "the pick shows in the OPEN viewport at once: " + std::to_string(pick_diff) + " pixels differ (> 2000), no reopen");
    const std::optional<ui::EditorController::PropMaterial> now = control.prop_material(stock);
    bool all_other = now.has_value() && now->rows.size() == current->rows.size();
    for (const importers::ShadersetRow& row : now ? now->rows : std::vector<importers::ShadersetRow>{}) all_other = all_other && row == *other;
    check(picked.ok() && before != after && all_other,
          "the picker sets every shaderset row of the stock prop's model (" + std::to_string(current->props_sharing) + " props share it)");
    check(control.undo_label().find("Change material") != std::string::npos, "the undo entry reads '" + control.undo_label() + "'");
    check(control.undo(), "undo");
    importers::document_static_instances(control.document(), undone);
    check(undone == before, "undo restores the stock prop's material (table bytes == before)");
    const std::optional<render::CapturedFrame> frame_undone = live_frame();
    const std::size_t undo_diff = frame_before && frame_undone ? differing_pixels(*frame_before, *frame_undone) : 1;
    check(frame_undone && undo_diff == 0,
          "undo puts the open viewport's pixels back: " + std::to_string(undo_diff) + " pixels differ from before the pick");
    check(control.redo(), "redo");
    std::vector<u8> redone;
    importers::document_static_instances(control.document(), redone);
    check(redone == after, "redo re-applies it");
    const std::optional<render::CapturedFrame> frame_redone = live_frame();
    const std::size_t redo_diff = frame_picked && frame_redone ? differing_pixels(*frame_picked, *frame_redone) : 1;
    const std::size_t redo_vs_before = frame_before && frame_redone ? differing_pixels(*frame_before, *frame_redone) : 0;
    check(frame_redone && redo_diff == 0 && redo_vs_before > 2000,
          "redo shows the pick again: " + std::to_string(redo_diff) + " pixels differ from the pick, "
              + std::to_string(redo_vs_before) + " from before it");
    live.renderer.reset();
}

// L8a: a textured import re-materialled to a stock row still drew its own checker in game, because
// its material's texture map (bit 9) overrode the row's inputs. Picked stock material -> export ->
// decode: the twin draws the row and ships the row's stock material; the untouched import keeps its
// textures; one undo restores both.
// The Material tab's list: every stock row by a recovered name (or an honest "Unnamed material n"),
// each with a picture the viewport's renderer draws of the row on a sphere, off the UI thread and
// kept on disk.
void material_picker_section(const fs::path& corpus, const std::string& level, const fs::path& scratch) {
    ui::EditorController c;
    if (!open_level(c, headless(corpus, level), corpus, level)) return check(false, "open " + level);
    Result<std::vector<ui::StockMaterial>> rows =
        ui::stock_materials(c.document(), [&c](u64 set, std::vector<u8>& out) { return c.shaderset_bytes(set, out); });
    if (!rows.has_value() || rows.value().empty()) return check(false, "the level's stock rows list");
    const std::vector<ui::StockMaterial>& list = rows.value();

    ui::NameTable  names;
    const fs::path ledger = echo::test::names_ledger();
    check(names.load(fs::path(ECHO_SOURCE_DIR) / "recon" / "name_recovery" / "symbol_pool.txt").ok() && fs::exists(ledger)
              && names.add_recovered(ledger).ok(),
          "the symbol pool and the recovery ledger the editor reads load");
    const std::vector<std::string> shown = ui::material_names(list, names);
    std::size_t recovered = 0, unnamed = 0, honest = 0, hex = 0, by_model = 0, with_models = 0;
    for (std::size_t i = 0; i < list.size() && i < shown.size(); ++i) {
        const bool has_name = !names.lookup(list[i].row.shaderset).empty() || (list[i].base_texture && !names.lookup(list[i].base_texture).empty())
                              || std::any_of(list[i].models.begin(), list[i].models.end(), [&](u64 id) { return !names.lookup(id).empty(); });
        by_model += shown[i].starts_with("Material on ");
        with_models += !list[i].models.empty();
        const bool generic = shown[i].starts_with("Unnamed material ");
        recovered += !generic;
        unnamed += generic;
        honest += generic != has_name;
        hex += shown[i].find_first_not_of("0123456789abcdef /#") == std::string::npos;
        if (generic) std::printf("     %s is %s (no ledger name for its shaderset or texture)\n", shown[i].c_str(), list[i].label.c_str());
    }
    std::printf("     picker names: %zu rows, %zu recovered (first: '%s'), %zu named by a model, %zu unnamed\n", list.size(), recovered,
                shown.empty() ? "" : shown.front().c_str(), by_model, unnamed);
    for (std::size_t i = 0; i < shown.size() && i < 12; ++i) std::printf("       %s | %s\n", shown[i].c_str(), ui::material_hint(list[i]).c_str());
    check(with_models == list.size(), "every listed row knows the models that draw it");
    check(std::all_of(list.begin(), list.end(), [](const ui::StockMaterial& m) { return m.layers >= 1; }),
          "every row's hint counts at least one shader layer");
    check(shown.size() == list.size() && honest == list.size(), "a row is 'Unnamed material n' exactly when the ledger names neither its shaderset nor its texture");
    check(hex == 0, "no row shows its hash as its name");

    const fs::path cache = scratch / "material_thumbnails";
    std::error_code ec;
    fs::remove_all(cache, ec);
    // Other builds' folders last used 1..5 hours ago, and a folder no build owns.
    std::vector<fs::path> other_builds;
    for (unsigned hours = 1; hours <= 5; ++hours) {
        char name[24];
        std::snprintf(name, sizeof name, "b%016x", hours);
        const fs::path dir = cache / name;
        fs::create_directories(dir, ec);
        std::ofstream(dir / "0000000000000000.rgba", std::ios::binary) << 'x';
        fs::last_write_time(dir, fs::file_time_type::clock::now() - std::chrono::hours(hours), ec);
        other_builds.push_back(dir);
    }
    const fs::path not_a_build = cache / "notes";
    fs::create_directories(not_a_build, ec);
    using Clock = std::chrono::steady_clock;
    // Every row, plus two the level cannot draw: a shaderset no table lists and a real shaderset at
    // an element past its end. Both must come back without a picture (the must-fail arms).
    std::vector<importers::ShadersetRow> asked;
    for (const ui::StockMaterial& m : list) asked.push_back(m.row);
    const importers::ShadersetRow absent{0x0123456789abcdefull, 0}, past{list.front().row.shaderset, 999};
    asked.push_back(absent);
    asked.push_back(past);
    const auto collect = [&](ui::MaterialThumbnails& worker, double& worst_call_ms, double& total_ms) {
        std::vector<ui::MaterialThumbnails::Done> got;
        const Clock::time_point begin = Clock::now();
        worst_call_ms = 0.0;
        for (const importers::ShadersetRow& r : asked) {
            const Clock::time_point t = Clock::now();
            worker.request(r);
            worst_call_ms = std::max(worst_call_ms, std::chrono::duration<double, std::milli>(Clock::now() - t).count());
        }
        while (got.size() < asked.size() && Clock::now() - begin < std::chrono::seconds(300)) {
            const Clock::time_point t = Clock::now();
            std::vector<ui::MaterialThumbnails::Done> some = worker.take(4);
            worst_call_ms = std::max(worst_call_ms, std::chrono::duration<double, std::milli>(Clock::now() - t).count());
            for (ui::MaterialThumbnails::Done& d : some) got.push_back(std::move(d));
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
        }
        total_ms = std::chrono::duration<double, std::milli>(Clock::now() - begin).count();
        return got;
    };

    constexpr u32 edge = ui::MaterialThumbnails::kEdge;
    std::vector<ui::MaterialThumbnails::Done> first;
    double worst_ms = 0.0, first_ms = 0.0;
    {
        ui::MaterialThumbnails worker;
        worker.start(corpus, level, cache);
        first = collect(worker, worst_ms, first_ms);
    }
    const auto find = [](const std::vector<ui::MaterialThumbnails::Done>& got, const importers::ShadersetRow& r) {
        const auto it = std::find_if(got.begin(), got.end(), [&](const ui::MaterialThumbnails::Done& d) { return d.row == r; });
        return it == got.end() ? nullptr : &*it;
    };
    std::size_t pictured = 0, drawn = 0, not_drawn_near = 0;
    std::set<std::vector<u8>> distinct;
    render::CapturedFrame sheet{edge * 8, edge * static_cast<u32>((list.size() + 7) / 8), {}};
    sheet.rgba.assign(std::size_t{sheet.width} * sheet.height * 4, 0);
    for (std::size_t i = 0; i < list.size(); ++i) {
        const ui::MaterialThumbnails::Done* d = find(first, list[i].row);
        if (d == nullptr || d->rgba.size() != std::size_t{edge} * edge * 4) {
            const bool not_drawn = d != nullptr && d->missing == ui::MaterialThumbnails::Missing::NotDrawn;
            not_drawn_near += not_drawn;
            std::printf("     no picture: %s (%s)%s\n", shown[i].c_str(), list[i].label.c_str(),
                        not_drawn ? ": the props that have it do not draw it at the viewport's detail" : "");
            continue;
        }
        ++pictured;
        distinct.insert(d->rgba);
        // The sphere covers the centre and leaves the corners at the clear colour.
        const u8* centre = d->rgba.data() + (std::size_t{edge / 2} * edge + edge / 2) * 4;
        const u8* corner = d->rgba.data();
        drawn += !std::equal(centre, centre + 3, corner);
        for (u32 y = 0; y < edge; ++y) {
            const std::size_t at = ((static_cast<std::size_t>(i / 8) * edge + y) * sheet.width + (i % 8) * edge) * 4;
            std::copy_n(d->rgba.data() + std::size_t{y} * edge * 4, std::size_t{edge} * 4, sheet.rgba.data() + at);
        }
    }
    write_ppm(scratch / "material_picker_sheet.ppm", sheet, sheet.width, sheet.height);
    std::printf("     thumbnails: %zu of %zu rows pictured, %zu with the sphere drawn, %zu distinct, %.1f s, slowest caller-side call %.2f ms\n",
                pictured, list.size(), drawn, distinct.size(), first_ms / 1000.0, worst_ms);
    const ui::MaterialThumbnails::Done* no_table = find(first, absent);
    const ui::MaterialThumbnails::Done* no_element = find(first, past);
    check(no_table && no_table->rgba.empty() && no_table->missing == ui::MaterialThumbnails::Missing::NoProp && no_element
              && no_element->rgba.empty() && no_element->missing == ui::MaterialThumbnails::Missing::NoProp,
          "MUST-FAIL ARMS: a shaderset the table does not list and an element past its end get no picture");
    check(pictured + not_drawn_near == list.size() && drawn == pictured && not_drawn_near * 10 < list.size(),
          "every stock row a prop draws gets a picture with the material's sphere in it (under 10 % are drawn by no prop up close)");
    check(distinct.size() * 2 > list.size(), "the pictures differ by material (more than half distinct)");
    check(worst_ms < 5.0, "request and take never block the caller (slowest call under 5 ms)");

    const fs::path this_build = ui::MaterialThumbnails::build_folder(cache);
    constexpr std::size_t others_kept = ui::MaterialThumbnails::kBuildsKept - 1;
    std::size_t newest_kept = 0, oldest_removed = 0;
    for (std::size_t i = 0; i < other_builds.size(); ++i) {
        if (i < others_kept) newest_kept += fs::is_directory(other_builds[i]);
        else oldest_removed += !fs::exists(other_builds[i]);
    }
    std::printf("     build folders: this build's %s; %zu of %zu newest others kept, %zu of %zu older removed\n",
                fs::is_directory(this_build) ? "kept" : "MISSING", newest_kept, others_kept, oldest_removed,
                other_builds.size() - others_kept);
    check(fs::is_directory(this_build) && newest_kept == others_kept && oldest_removed == other_builds.size() - others_kept
              && fs::is_directory(not_a_build),
          "this build's folder and the most recently used others stay, older build folders go, other folders are untouched");

    std::size_t files = 0;
    for (const fs::directory_entry& e : fs::directory_iterator(this_build, ec)) files += e.path().extension() == ".rgba";
    std::vector<ui::MaterialThumbnails::Done> again;
    double again_ms = 0.0;
    {
        ui::MaterialThumbnails worker;
        worker.start(corpus, level, cache);
        again = collect(worker, worst_ms, again_ms);
    }
    std::size_t cached_same = 0;
    for (const ui::StockMaterial& m : list) {
        const ui::MaterialThumbnails::Done* a = find(first, m.row);
        const ui::MaterialThumbnails::Done* b = find(again, m.row);
        cached_same += a && b && b->from_cache && b->rgba == a->rgba;
    }
    std::printf("     disk cache: %zu files; a second picker: %zu of %zu from disk, %.2f s\n", files, cached_same, list.size(), again_ms / 1000.0);
    check(files == pictured && cached_same == pictured, "the pictures are kept on disk and a new picker reads them back unchanged");
}

void imported_pick_section(const fs::path& corpus, const std::string& level, const fs::path& fixtures) {
    Result<importers::ImportedModel> loaded = load(fixtures / "triaxial.glb");
    if (!loaded.has_value()) return check(false, "triaxial.glb imports");
    const importers::ImportedModel& model = loaded.value();
    const ui::HeadlessOptions options = headless(corpus, level);
    ui::EditorController c;
    if (!open_level(c, options, corpus, level)) return check(false, "open " + level);
    const auto place = [&](const std::string& name, f32 x) -> ActorId {
        std::set<ActorId> before;
        for (const model::Actor& a : c.document().actors) before.insert(a.id);
        ui::Transform at;
        at.pos = {x, 2.f, 3.f};
        ui::EditorController::ImportedMaterials materials{model.textures, model.materials, model.part_submesh_materials};
        if (!c.place_imported_model(name, model.parts, model.part_bounds, at, std::move(materials)).ok()) return ActorId{};
        for (const model::Actor& a : c.document().actors) {
            if (!before.contains(a.id)) return a.id;
        }
        return ActorId{};
    };
    const ActorId glb = place("tri", 1.f), twin = place("tri_ref", 4.f);
    if (glb == ActorId{} || twin == ActorId{}) return check(false, "place triaxial.glb twice, textured");

    Result<std::vector<ui::StockMaterial>> rows =
        ui::stock_materials(c.document(), [&c](u64 set, std::vector<u8>& out) { return c.shaderset_bytes(set, out); });
    const std::optional<ui::EditorController::PropMaterial> glb_before = c.prop_material(glb), twin_before = c.prop_material(twin);
    if (!glb_before || !twin_before || !rows.has_value()) return check(false, "both imports have a material row, and the level's stock rows list");
    // The level's most used stock row other than the import's own that has a stock family (l1_maps
    // takes arena's most used row-4 material the same way).
    const ui::StockMaterial* row4 = nullptr;
    const codecs::MaterialFamily* family = nullptr;
    for (const ui::StockMaterial& f : rows.value()) {
        const codecs::MaterialFamily* found = codecs::material_family(f.row.shaderset, static_cast<u32>(f.row.element));
        if (found == nullptr || f.row == twin_before->rows.front() || (row4 != nullptr && f.uses <= row4->uses)) continue;
        row4 = &f;
        family = found;
    }
    if (row4 == nullptr) return check(false, "the level has a stock row with a family other than the import's own");
    std::cout << "     picked stock row " << std::hex << row4->row.shaderset << "/" << (row4->row.element & 0xffffffffu) << std::dec
              << " (" << row4->uses << " stock rows, " << family->bindings.size() << " stock texture bindings)\n";

    std::vector<u8> table_before;
    importers::document_static_instances(c.document(), table_before);
    const std::vector<model::Resource> resources_before = c.document().resources;
    const Status picked = c.set_prop_material(twin, row4->row);
    print_status(picked);
    check(picked.ok() && c.undo_label().find("Change material") != std::string::npos, "the picker sets the twin's material (one undo entry)");

    Result<ui::BuiltMap> built = ui::build_map_file(c.session(), {}, "l8a_pick");
    print_result(built);
    if (!built.has_value()) return check(false, "the level with the re-materialled import exports");
    const Files files = files_of(built.value().package);
    const auto si = files.find({static_cast<u64>(rad_hash(codecs::static_instance_emitter().type_name)), static_cast<u64>(rad_hash(level))});
    Result<codecs::StaticInstanceResource> table = si != files.end() ? codecs::decode_static_instance_resource(si->second)
                                                                     : Result<codecs::StaticInstanceResource>(std::vector<Diagnostic>{});
    if (!table.has_value()) return check(false, "the exported static-instance table decodes");
    const auto run_of = [&](u64 mesh) {
        std::vector<importers::ShadersetRow> out;
        for (const codecs::StaticInstanceAsset& a : table.value().assets) {
            if (a.model != mesh) continue;
            for (u32 i = 0; i < a.shaderset_row_count && a.first_shaderset + i < table.value().shadersets.size(); ++i) {
                const codecs::KeyValue64& r = table.value().shadersets[a.first_shaderset + i];
                out.push_back({r.key, r.value});
            }
        }
        return out;
    };
    const std::vector<importers::ShadersetRow> twin_run = run_of(twin_before->model), glb_run = run_of(glb_before->model);
    check(!twin_run.empty() && std::ranges::all_of(twin_run, [&](const importers::ShadersetRow& r) { return r == row4->row; }),
          "exported: the twin's static-instance run draws the picked stock row");
    check(glb_run == glb_before->rows, "exported: the untouched import keeps its own row");

    // Each exported material of the two models, decoded.
    const u64 material_type = static_cast<u64>(rad_hash("CGMaterialResourceWin10"));
    const auto materials_of = [&](u64 mesh) {
        std::vector<codecs::MaterialResource> out;
        for (const model::Resource& r : c.document().resources) {
            const auto* body = std::get_if<model::MeshBody>(&r.body);
            if (body == nullptr || static_cast<u64>(r.name) != mesh) continue;
            for (const model::MeshSubmesh& s : body->submeshes) {
                const model::Resource* m = model::find_resource(c.document(), s.material);
                const auto file = m ? files.find({material_type, static_cast<u64>(m->name)}) : files.end();
                codecs::MaterialReader reader;
                std::string error;
                if (file != files.end() && reader.decode(file->second, error)) out.push_back(reader.resource());
            }
        }
        return out;
    };
    std::set<u64> imported_textures;
    for (const model::Resource& r : c.document().resources) {
        if (r.kind == model::ResourceKind::Texture) imported_textures.insert(static_cast<u64>(r.name));
    }
    const auto lays_import_texture = [&](const codecs::MaterialResource& m) {
        return std::ranges::any_of(m.texture_bindings, [&](const auto& b) { return imported_textures.contains(b.second); });
    };
    const std::vector<codecs::MaterialResource> twin_materials = materials_of(twin_before->model);
    const std::vector<codecs::MaterialResource> glb_materials = materials_of(glb_before->model);
    const std::vector<std::pair<u64, u64>> stock_map(family->bindings.begin(), family->bindings.end());
    const bool stock = !twin_materials.empty() && std::ranges::all_of(twin_materials, [&](const codecs::MaterialResource& m) {
        std::vector<std::pair<u64, u64>> map(m.texture_bindings.begin(), m.texture_bindings.end());
        return map == stock_map && ((m.flags & codecs::kMaterialOverridesTextures) != 0) == !stock_map.empty() &&
               std::ranges::equal(m.properties, family->properties);
    });
    check(stock, "exported: the twin's material is the row's stock material (its texture map, flags and property blob)");
    check(!twin_materials.empty() && std::ranges::none_of(twin_materials, lays_import_texture),
          "exported: the twin's material binds none of the import's textures");
    check(!glb_materials.empty() && std::ranges::all_of(glb_materials, lays_import_texture),
          "CONTROL exported: the untouched import's material still binds its own textures");

    check(c.undo(), "undo the pick");
    std::vector<u8> table_undone;
    importers::document_static_instances(c.document(), table_undone);
    bool bodies_back = c.document().resources.size() == resources_before.size();
    for (std::size_t i = 0; bodies_back && i < resources_before.size(); ++i) {
        const auto* was = std::get_if<model::MaterialBody>(&resources_before[i].body);
        const auto* now = std::get_if<model::MaterialBody>(&c.document().resources[i].body);
        if (was == nullptr) continue;
        bodies_back = now != nullptr && now->bindings.size() == was->bindings.size() && now->scalar_params == was->scalar_params &&
                      now->bakecolor.x == was->bakecolor.x && now->bakecolor.y == was->bakecolor.y && now->bakecolor.z == was->bakecolor.z;
    }
    check(table_undone == table_before && bodies_back, "one undo restores the table and the import's material bodies");
}

const Diagnostic* find_code(std::span<const Diagnostic> diags, std::string_view code) {
    for (const Diagnostic& d : diags) {
        if (d.code == code) return &d;
    }
    return nullptr;
}

// A textured model whose UVs all meet at one point (a palette pick, or a model with no UVs, which
// the reader fills with zeros) ships a positive streaming scale and a warning naming it.
// "Put it on the selected objects": which objects a change may reach. And the problem check in steps, with an import in it.
void worn_targets_section(const fs::path& corpus, const std::string& level, const fs::path& fixtures) {
    using Refusal = ui::WornTargets::Refusal;
    constexpr auto                   alone = codecs::EditScope::OnlySelected, everywhere = codecs::EditScope::Everywhere;
    Result<importers::ImportedModel> loaded = load(fixtures / "triaxial.glb");
    const ui::HeadlessOptions        options = headless(corpus, level);
    ui::EditorController             c;
    if (!loaded.has_value() || !open_level(c, options, corpus, level)) return check(false, "triaxial.glb imports and " + level + " opens");
    ui::EditOps ops;
    ops.duplicate = [&c](const model::Document& d, std::span<const ActorId> ids) { return persist::author_duplicate(d, ids, c.session().map_name()); };
    c.set_edit_ops(std::move(ops));
    const importers::ImportedModel& model = loaded.value();
    const std::size_t               stock = c.document().actors.size();
    if (!c.place_imported_model("tri", model.parts, model.part_bounds, {}, {model.textures, model.materials, model.part_submesh_materials}).ok() || c.document().actors.size() != stock + 1)
        return check(false, "the import is placed");
    const ActorId import = c.document().actors.back().id;
    const auto    worn_by = c.prop_material_slots(import);
    if (worn_by.empty()) return check(false, "the import has a material slot");
    const u64 paint = worn_by.front().material;

    const auto lock = [&](ActorId id) { c.visibility().locked.insert(static_cast<u32>(id)); };
    const auto refused = [&](u64 worn, codecs::EditScope scope, Refusal why) {
        const ui::WornTargets found = ui::targets_wearing(c, worn, scope);
        return found.targets.empty() && found.refusal == why;
    };
    c.select(std::span(&import, 1), ui::SelectMode::Replace);
    check(ui::targets_wearing(c, paint, alone).targets.size() == 1, "an import without copies takes a material on its own");
    const bool copied = c.duplicate(std::span(&import, 1)).ok() && c.document().actors.size() == stock + 2;
    if (!copied) return check(false, "the import is duplicated");
    const auto    other = std::ranges::find_if(c.document().actors | std::views::drop(stock), [&](const model::Actor& a) { return a.id != import; });
    const ActorId copy = other->id;
    c.select(std::span(&import, 1), ui::SelectMode::Replace);
    check(refused(paint, alone, Refusal::SharedImport), "with an unselected copy, Only the selected is refused");
    check(ui::targets_wearing(c, paint, everywhere).targets.size() == 1, "and Every object that shares it, the way out the message names, works");
    lock(copy);
    check(refused(paint, everywhere, Refusal::LockedCopy), "a locked copy keeps its material");
    c.visibility().locked.clear();

    std::map<u64, std::vector<ActorId>> by_model;
    for (const model::Actor& a : c.document().actors) {
        if (const std::optional<u64> drawn = importers::static_model_of(a)) by_model[*drawn].push_back(a.id);
    }
    const auto game = std::ranges::find_if(by_model, [&](const auto& each) {
        const auto slots = c.prop_material_slots(each.second.front());
        return each.second.size() >= 3 && !slots.empty() && !slots.front().imported;
    });
    if (game == by_model.end()) return check(false, level + " has a game model with three props");
    const std::vector<ActorId>& props = game->second;
    const u64                   stock_worn = c.prop_material_slots(props[0]).front().material;
    c.select(std::span(props).first(2), ui::SelectMode::Replace);
    lock(props[0]);
    const ui::WornTargets found = ui::targets_wearing(c, stock_worn, alone);
    check(found.targets.size() == 1 && found.targets[0].prop == props[1] && found.locked == 1, "of two selected game props the locked one is left out and counted");
    check(refused(stock_worn, everywhere, Refusal::LockedCopy), "Every object that shares it stops at a locked one");
    c.select(std::span(props).first(1), ui::SelectMode::Replace);
    check(refused(stock_worn, alone, Refusal::AllLocked), "a locked object alone is refused");
    c.visibility().locked.clear();

    // The check reads which imports are lit by probes once, before its first material, not again in every step.
    const std::vector<ui::MaterialSummary> own = ui::project_materials(c);
    const auto                             shine = std::ranges::find(own, paint, &ui::MaterialSummary::key);
    const std::array<ui::SocketWrite, 2>   values{ui::SocketWrite{"metal", std::array<f32, 4>{0.7f, 0.f, 0.f, 0.f}}, ui::SocketWrite{"roughness", std::array<f32, 4>{0.3f, 0.f, 0.f, 0.f}}};
    if (shine == own.end()) return check(false, "the import's material is one of the project's");
    const Status shone = ui::set_material(c, shine->id, values);
    c.end_material_edit();
    print_status(shone);
    if (!shone.ok()) return check(false, "the import turns to shiny metal");
    ui::MaterialCheckPlace            at;
    std::vector<ui::PreflightFinding> steps;
    const std::vector<ActorId>        unbaked{import, copy};
    while (!ui::material_findings_step(c, at.part < 2 ? std::span<const ActorId>(unbaked) : std::span<const ActorId>(), at, steps)) {
    }
    const auto shiny = std::ranges::find(steps, "MAT.LOOK.SHINY_MOVING", &ui::PreflightFinding::code);
    check(shiny != steps.end() && shiny->actors.size() == 2, "the check in steps walks the map for probe-lit imports once and names both");
}

void no_uv_area_section(const fs::path& corpus, const std::string& level, const fs::path& fixtures) {
    Result<importers::ImportedModel> loaded = load(fixtures / "triaxial.glb");
    if (!loaded.has_value()) return check(false, "triaxial.glb imports");
    importers::ImportedModel model = std::move(loaded.value());
    for (model::MeshBody& part : model.parts) {
        for (Vec2& t : part.uv0) t = {0.5f, 0.5f};
    }
    ui::EditorController c;
    if (!open_level(c, headless(corpus, level), corpus, level)) return check(false, "open " + level);
    std::set<std::string> stock_actors;
    for (const model::Actor& a : c.document().actors) stock_actors.insert(a.name);
    ui::EditorController::ImportedMaterials materials{model.textures, model.materials, model.part_submesh_materials};
    check(c.place_imported_model("palette", model.parts, model.part_bounds, {}, std::move(materials)).ok(),
          "place the textured model with every UV at one point");
    std::vector<std::string> placed;
    for (const model::Actor& a : c.document().actors) {
        if (!stock_actors.contains(a.name)) placed.push_back(a.name);
    }

    Result<ui::BuiltMap> built = ui::build_map_file(c.session(), {}, "m3b");
    print_result(built);
    check(built.has_value(), "the point-UV import exports");
    if (!built.has_value()) return;
    const Diagnostic* warned = find_code(built.diagnostics(), "ASM.MESH.NO_UV_AREA");
    const bool names_it = warned != nullptr && warned->severity == Severity::Warning &&
                          std::any_of(placed.begin(), placed.end(),
                                      [&](const std::string& n) { return warned->message.find("'" + n + "'") != std::string::npos; });
    check(names_it, "the export warns ASM.MESH.NO_UV_AREA, naming the placed object");
    if (warned != nullptr) std::cout << "     " << warned->message << "\n";

    const Files files = files_of(built.value().package);
    const u64 streaming_type = static_cast<u64>(rad_hash("CGTextureStreamingResourceWin10"));
    std::size_t streamed = 0;
    bool scales_ok = true;
    for (const model::Resource& r : c.document().resources) {
        const auto* body = std::get_if<model::MeshBody>(&r.body);
        const auto file = files.find({streaming_type, static_cast<u64>(r.name)});
        if (r.kind != model::ResourceKind::Mesh || body == nullptr || file == files.end()) continue;
        Result<codecs::TextureStreamingResource> ts = codecs::decode_texture_streaming(file->second);
        if (!ts.has_value() || ts.value().scales.empty()) continue;
        std::vector<float> xyz;
        for (const Vec3& p : body->positions) xyz.insert(xyz.end(), {p.x, p.y, p.z});
        float expected = 0.0f;
        for (const model::MeshSubmesh& sm : body->submeshes) {
            const std::span<const u32> draw = std::span<const u32>(body->indices).subspan(sm.first_index, sm.index_count);
            expected = std::max(expected, codecs::no_uv_area_scale(xyz, draw));
        }
        for (const codecs::TextureStreamingScale& s : ts.value().scales) {
            ++streamed;
            scales_ok = scales_ok && s.scale == expected && codecs::is_streamable_scale(s.scale);
            std::printf("     streamed scale %g (surface area %g)\n", s.scale, expected);
        }
    }
    check(streamed > 0 && scales_ok,
          "each streamed texture's scale is the draw's surface area, above 0 (" + std::to_string(streamed) + " scales)");

    Result<std::vector<ui::ModelLoadCheck>> loads = ui::check_exported_models(built.value().package, corpus);
    if (!loads.has_value()) print_result(loads);
    check(loads.has_value() && !loads.value().empty(), "the export's model check passes the point-UV model");
    if (!loads.has_value() || loads.value().empty()) return;
    const ui::ModelLoadCheck& good = loads.value().front();
    const std::vector<u8>& header = files.at({static_cast<u64>(rad_hash("CGInstancedModelResourceWin10")), good.model});
    Result<codecs::TextureStreamingResource> ts = codecs::decode_texture_streaming(files.at({streaming_type, good.model}));
    if (!ts.has_value() || ts.value().scales.empty()) return check(false, "the point-UV model's streaming resource decodes");
    ui::CorpusNames names({corpus});
    const auto shipped_or_stock = [&](std::string_view type, u64 name) {
        return files.contains({static_cast<u64>(rad_hash(type)), name}) || names.has(type, name);
    };
    const u32 rows[1] = {static_cast<u32>(good.facts.shadersets)};
    for (const float bad : {0.0f, -1.0f, std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity()}) {
        codecs::TextureStreamingResource broken = ts.value();
        broken.scales.front().scale = bad;
        const std::vector<u8> bytes = codecs::encode_texture_streaming(broken);
        Result<ui::ModelLoadCheck> r = ui::check_model_load(good.model, header, std::span<const u8>(bytes), rows, shipped_or_stock);
        check(!r.has_value() && r.diagnostics().front().code == "EXPORT.MODEL.STREAMING_SCALE",
              "a streaming scale of " + std::to_string(bad) + " refuses EXPORT.MODEL.STREAMING_SCALE");
    }
}

void write_bmp(const fs::path& file, u8 r, u8 g, u8 b) {
    constexpr u32 side = 16, pixels = side * side * 3, header = 54;
    std::vector<u8> bytes(header);
    const auto put = [&](std::size_t at, u32 v, int n) { for (int i = 0; i < n; ++i) bytes[at + static_cast<std::size_t>(i)] = static_cast<u8>(v >> (8 * i)); };
    bytes[0] = 'B', bytes[1] = 'M';
    put(2, header + pixels, 4), put(10, header, 4), put(14, 40, 4), put(18, side, 4), put(22, side, 4), put(26, 1, 2), put(28, 24, 2), put(34, pixels, 4);
    for (u32 i = 0; i < side * side; ++i) bytes.insert(bytes.end(), {b, g, r});
    std::ofstream(file, std::ios::binary).write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

// The material an import brought along: its picture is replaced, reloaded and reset in the material itself. The user's
// picture stays over a save and a re-import; Reset takes the one the model's file has now, and later re-imports follow it.
void own_pictures_section(const fs::path& corpus, const std::string& level, const fs::path& scratch) {
    ui::EditorController c;
    if (!open_level(c, headless(corpus, level), corpus, level)) return check(false, "the level opens");
    const auto ok = [](bool good, const std::string& what) {
        check(good, what);
        return good;
    };
    const std::string row = "own_pictures.", name = "own_picture_quad";
    std::error_code ec;
    fs::create_directories(scratch, ec);
    const fs::path file = scratch / "quad.obj", in_file = scratch / "quad.bmp", mine = scratch / "mine.bmp";
    std::ofstream(scratch / "quad.mtl") << "newmtl wall\nKd 1 1 1\nmap_Kd quad.bmp\n";
    std::ofstream(file) << "mtllib quad.mtl\nv 0 0 0\nv 1 0 0\nv 1 1 0\nv 0 1 0\nvt 0 0\nvt 1 0\nvt 1 1\nvt 0 1\nusemtl wall\nf 1/1 2/2 3/3\nf 1/1 3/3 4/4\n";
    const auto read = [&]() -> std::optional<importers::ImportedModel> {
        Result<importers::ImportedModel> model = load(file, importers::UpAxis::Y);
        return model.has_value() ? std::optional(std::move(model.value())) : std::nullopt;
    };
    write_bmp(in_file, 220, 20, 20);
    std::optional<importers::ImportedModel> m = read();
    if (!ok(m && c.place_imported_model(name, m->parts, m->part_bounds, ui::Transform{}, {m->textures, m->materials, m->part_submesh_materials},
                                       ui::ImportOrigin{file, 1.f, importers::UpAxis::Y, ui::stamp_source(file).value_or(ui::SourceStamp{})}).ok(), row + "placed")) return;
    const auto source = std::ranges::find(c.import_sources(), name, &ui::ImportSource::name);
    if (!ok(source != c.import_sources().end() && !source->materials.empty(), row + "material_recorded")) return;
    const codecs::MaterialRef ref{source->materials.front().first, std::nullopt};
    const auto material = std::ranges::find_if(c.document().resources, [&](const model::Resource& r) {
        return r.kind == model::ResourceKind::Material && static_cast<u64>(r.name) == ref.stock;
    });
    if (!ok(material != c.document().resources.end(), row + "material")) return;
    const Result<ui::MaterialGraph> graph = ui::material_graph(c, material->id);
    std::optional<Symbol64> input;
    if (graph.has_value()) {
        for (const ui::Socket& s : graph.value().sockets)
            if (!input && s.kind == ui::SocketKind::Texture && s.bound && s.id.key()) input = Symbol64{s.id.key()->value};
    }
    if (!ok(input.has_value(), row + "file_picture_bound")) return;

    using Slot = ui::EditorController::MaterialSlot;
    const auto slot = [&] { return c.material_slot(ref, *input); };
    const auto picture = [&]() -> u64 {   // 0: none
        const Result<Slot> now = slot();
        const model::Resource* t = now.has_value() && now.value().document ? model::find_resource(c.document(), *now.value().document) : nullptr;
        return t != nullptr ? ui::texture_body_hash(std::get<model::TextureBody>(t->body)) : 0;
    };
    const auto done = [](const Status& s) {
        if (!s.ok()) std::printf("    refused: %s\n", s.diagnostics().front().message.c_str());
        return s.ok();
    };
    const auto reimport = [&] {
        const auto record = std::ranges::find(c.import_sources(), name, &ui::ImportSource::name);
        const std::optional<importers::ImportedModel> model = read();
        if (!model || record == c.import_sources().end()) return false;
        const ui::ImportOrigin origin = record->origin;
        return done(c.reimport_model(name, *model, origin));
    };
    const codecs::EditScope all = codecs::EditScope::Everywhere;
    const u64 red = picture();
    check(red != 0 && !slot().value().source, row + "slot_reads");
    check(!c.reset_material_texture(ref, all, *input).ok(), row + "nothing_to_reset");

    write_bmp(mine, 20, 200, 20);
    check(done(c.replace_material_texture_file(ref, all, *input, mine)), row + "replaced");
    const u64 green = picture();
    check(green != 0 && green != red && slot().value().source, row + "draws_the_users_picture");
    write_bmp(mine, 20, 20, 220);
    check(done(c.reload_material_texture(ref, all, *input)), row + "reloaded");
    const u64 blue = picture();
    check(blue != 0 && blue != green && blue != red, row + "draws_the_changed_file");

    const fs::path project = scratch / "own_pictures.emk2";
    if (!ok(done(c.save_project(project)) && done(c.open_project(project)), row + "saved_and_opened")) return;
    check(picture() == blue && slot().value().source, row + "kept_over_a_save");
    // Editors before `.file_pictures` refuse a whole `.materials` for one line they don't know.
    check(fs::exists(fs::path(project) += ".file_pictures") && !fs::exists(fs::path(project) += ".materials"), row + "note_beside_the_layers");
    write_bmp(in_file, 220, 200, 20);
    check(reimport() && picture() == blue, row + "kept_over_a_reimport");
    check(done(c.reset_material_texture(ref, all, *input)), row + "reset");
    const u64 yellow = picture();
    check(yellow != 0 && yellow != blue && yellow != red && !slot().value().source, row + "reset_takes_the_files_picture_of_now");
    write_bmp(in_file, 220, 20, 20);
    check(reimport() && picture() == red, row + "a_reimport_updates_it_again");
}

// A picture given to one part of an object, as a drop on it does. None: every part.
bool give_picture(ui::EditorController& c, std::span<const ActorId> to, std::optional<u32> part, const fs::path& file) {
    const Result<std::vector<ui::PicturePlace>> places = ui::picture_places(c, to, part);
    if (!places.has_value()) {
        print_result(places);
        return false;
    }
    std::vector<ui::EditorController::SlotImport> read;
    for (const ui::PicturePlace& p : places.value()) {
        Result<ui::EditorController::SlotImport> one = ui::EditorController::import_slot_file(file, p.format, p.role, p.census);
        if (!one.has_value()) return false;
        read.push_back(std::move(one.value()));
    }
    const Status put = ui::put_picture(c, to, places.value(), std::move(read), "Change the picture");
    print_status(put);
    return put.ok();
}

// A picture dropped on a face lies flat a little in front of it, upright, its middle where it was dropped.
void hung_picture_rows(ui::EditorController& c, const fs::path& corpus, const std::string& level, ActorId picture, const std::string& row) {
    struct Block {
        std::string       name;
        ui::BlockoutShape shape;
        f32               height;
        Trs               at;
        ActorId           id{};
    };
    std::vector<Block> blocks{{"a_box", ui::BlockoutShape::Box, 2.f, Trs{.pos = {300.f, 60.f, 300.f}}},
                              {"a_turned_box", ui::BlockoutShape::Box, 2.f, Trs{.pos = {340.f, 60.f, 300.f}}},
                              {"a_ramp", ui::BlockoutShape::Ramp, 1.f, Trs{.pos = {380.f, 60.f, 300.f}}}};
    blocks[1].at.rot = ui::quat_from_euler_degrees({20.f, 35.f, 10.f});
    blocks[1].at.scale = {2.f, 0.5f, 1.5f};
    for (Block& block : blocks) {
        check(ui::add_blockout(c, ui::default_blockout(block.shape), block.at).ok(), row + block.name + ".placed");
        block.id = c.selection().actors().front();
    }
    const model::Document& doc = c.document();
    ui::ViewportAssets     assets(corpus, level, [&doc](std::vector<u8>& out) { return importers::document_static_instances(doc, out); }, &doc);
    render::SceneData      scene = render::build_scene(doc, 1);
    render::MeshScene      meshes = render::build_mesh_scene(scene, assets.mesh_sources());
    render::LiveScene      live;
    live.reset(std::move(scene), std::move(meshes));
    const model::MeshBody panel = std::get<model::MeshBody>(model::find_resource(doc, *ui::import_mesh_of(c, picture))->body);

    using ui::inspect::local_to_world, ui::inspect::rotate;
    const auto along = [](Vec3 from, Vec3 by, f32 k) { return Vec3{from.x + by.x * k, from.y + by.y * k, from.z + by.z * k}; };
    const auto dot = [](Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; };
    const auto hangs = [&](const Block& block, const std::string& face, Vec3 out) {
        const std::string name = row + block.name + "." + face;
        const Vec3        normal = rotate(block.at.rot, out), middle = local_to_world(block.at, {0.f, block.height / 2, 0.f});
        const Vec3        eye = along(along(middle, normal, 8.f), {0.7f, 0.9f, 0.5f}, 1.f), to_middle = along(middle, eye, -1.f);
        const Vec3        forward = along({}, to_middle, 1.f / std::sqrt(dot(to_middle, to_middle))), camera_up{0.6f, 0.f, 0.8f};
        const std::optional<render::PickHit> hit = live.pick(render::Ray{eye, forward});
        if (!hit || hit->actor != block.id || !hit->tri) return check(false, name + ".hit");
        const Trs pose = ui::hung_picture(panel, ui::picture_spot(hit->point, ui::surface_normal(*hit->tri, eye), camera_up, forward), {1.f, 1.f, 1.f});
        check(c.move_actors(std::span(&picture, 1), std::span(&pose, 1)).ok(), name + ".moved");
        const Trs hung = model::find_actor(c.document(), picture)->transform;
        f32       nearest = 1.f, farthest = -1.f;
        Vec3      centre{};
        for (const Vec3& corner : panel.positions) {
            const Vec3 from_spot = along(local_to_world(hung, corner), hit->point, -1.f);
            nearest = std::min(nearest, dot(from_spot, normal)), farthest = std::max(farthest, dot(from_spot, normal));
            centre = along(centre, from_spot, 1.f / static_cast<f32>(panel.positions.size()));
        }
        check(nearest > 0.005f && farthest < 0.035f, name + ".flat_in_front (" + std::to_string(nearest) + " to " + std::to_string(farthest) + " m)");
        check(dot(centre, centre) < 0.03f * 0.03f, name + ".where_it_was_dropped");
        const Vec3 top = rotate(hung.rot, {0.f, 1.f, 0.f}), side = rotate(hung.rot, {1.f, 0.f, 0.f});
        const bool lying = std::abs(normal.y) > 0.99f;
        check(lying ? dot(top, camera_up) > 0.99f : top.y > 0.f && std::abs(side.y) < 0.001f, name + ".upright");
    };
    const std::pair<const char*, Vec3> faces[]{{"right", {1.f, 0.f, 0.f}}, {"left", {-1.f, 0.f, 0.f}}, {"top", {0.f, 1.f, 0.f}},
                                               {"bottom", {0.f, -1.f, 0.f}}, {"front", {0.f, 0.f, 1.f}}, {"back", {0.f, 0.f, -1.f}}};
    for (const std::size_t block : {0, 1})
        for (const auto& [face, out] : faces) hangs(blocks[block], face, out);
    hangs(blocks[2], "slope", {0.f, 4.f / std::sqrt(17.f), -1.f / std::sqrt(17.f)});   // 1 m up over 4 m
}

// A picture given to one part of an object: that part alone changes, one undo step takes it back,
// a save keeps it, and a game prop others look like gets a copy of its own.
void picture_on_part_section(const fs::path& corpus, const std::string& level, const fs::path& scratch) {
    ui::EditorController c;
    if (!open_level(c, headless(corpus, level), corpus, level)) return check(false, "the level opens");
    const std::string row = "picture_on_part.";
    std::error_code ec;
    fs::create_directories(scratch, ec);
    const fs::path file = scratch / "two.obj", mine = scratch / "mine.bmp";
    write_bmp(scratch / "two.bmp", 220, 20, 20);
    write_bmp(mine, 20, 200, 20);
    std::ofstream(scratch / "two.mtl") << "newmtl wall\nKd 1 1 1\nmap_Kd two.bmp\nnewmtl roof\nKd 1 1 1\nmap_Kd two.bmp\nnewmtl plain\nKd 1 0 0\n";
    std::ofstream(file) << "mtllib two.mtl\nv 0 0 0\nv 1 0 0\nv 1 1 0\nv 0 1 0\nv 2 0 0\nv 2 1 0\nv 3 0 0\nv 3 1 0\nvt 0 0\nvt 1 0\nvt 1 1\nvt 0 1\n"
                           "usemtl wall\nf 1/1 2/2 3/3\nf 1/1 3/3 4/4\nusemtl roof\nf 2/1 5/2 6/3\nf 2/1 6/3 3/4\nusemtl plain\nf 5/1 7/2 8/3\nf 5/1 8/3 6/4\n";
    Result<importers::ImportedModel> m = load(file, importers::UpAxis::Y);
    if (!m.has_value() || !c.place_imported_model("two_parts", m.value().parts, m.value().part_bounds, ui::Transform{},
                                                  {m.value().textures, m.value().materials, m.value().part_submesh_materials},
                                                  ui::ImportOrigin{file, 1.f, importers::UpAxis::Y, ui::stamp_source(file).value_or(ui::SourceStamp{})}).ok()) {
        return check(false, row + "placed");
    }
    const std::vector<ActorId> object{c.selection().actors().front()};
    const auto pictures = [&](ActorId id) {
        std::vector<u64> shown;
        for (const auto& part : c.prop_material_slots(id)) {
            const Result<ui::PicturePlace> place = ui::picture_place(c, part.material);
            shown.push_back(place.has_value() ? place.value().picture : ~u64{0});
        }
        return shown;
    };
    const auto give = [&](std::span<const ActorId> to, std::optional<u32> part) { return give_picture(c, to, part, mine); };
    const std::vector<u64> before = pictures(object.front());
    check(before.size() == 3, row + "three_parts");
    if (before.size() != 3) return;
    for (const auto& part : c.prop_material_slots(object.front())) {
        const auto own = std::ranges::find_if(c.document().resources, [&](const model::Resource& r) { return r.kind == model::ResourceKind::Material && static_cast<u64>(r.name) == part.material; });
        const bool found = own != c.document().resources.end();
        check(found && ui::material_graph(c, own->id).value().summary.users == 1, row + "one_object_wears_it");
    }

    const std::size_t depth = c.session().commands().undo_depth();
    check(give(object, 1), row + "given");
    const std::vector<u64> after = pictures(object.front());
    check(after.size() == 3 && after[1] != before[1] && after[0] == before[0] && after[2] == before[2], row + "that_part_alone");
    check(c.session().commands().undo_depth() == depth + 1, row + "one_undo_step");
    c.undo();
    check(pictures(object.front()) == before, row + "undone");
    check(give(object, std::nullopt), row + "given_to_every_part");
    const std::vector<u64> all = pictures(object.front());
    check(all.size() == 3 && all[0] != before[0] && all[1] != before[1] && all[2] != before[2], row + "every_part");
    const fs::path project = scratch / "two_parts.emk2";
    const Status saved = c.save_project(project), opened = saved.ok() ? c.open_project(project) : saved;
    print_status(opened);
    check(opened.ok(), row + "saved_and_opened");
    // Opening numbers the objects anew.
    const auto again = std::ranges::find_if(c.document().actors, [&](const model::Actor& a) { return ui::import_mesh_of(c, a.id).has_value(); });
    check(again != c.document().actors.end() && pictures(again->id) == all, row + "kept_over_a_save");

    check(ui::add_blockout(c, ui::default_blockout(ui::BlockoutShape::Box), Trs{}).ok(), row + "box");
    const std::vector<ActorId> box{c.selection().actors().front()};
    check(pictures(box.front()) == std::vector<u64>{0}, row + "a_new_box_has_no_picture");
    check(give(box, std::nullopt) && pictures(box.front()).front() != 0, row + "given_to_a_box");

    check(c.place_imported_model("moving", m.value().parts, m.value().part_bounds, ui::Transform{},
                                 {m.value().textures, m.value().materials, m.value().part_submesh_materials},
                                 ui::ImportOrigin{file, 1.f, importers::UpAxis::Y, ui::stamp_source(file).value_or(ui::SourceStamp{})}, {}, true).ok(), row + "moving_placed");
    const ActorId root = c.selection().actors().front();   // draws nothing itself
    const auto    child = std::ranges::find_if(c.document().actors, [&](const model::Actor& a) { return a.parent == root && ui::import_mesh_of(c, a.id).has_value(); });
    check(pictures(root).empty() && child != c.document().actors.end(), row + "a_moving_model_hangs_under_its_root");
    if (child == c.document().actors.end()) return;
    const std::vector<ActorId> moving{child->id};
    check(ui::drawing_objects(c, std::vector{root, box.front()}) == std::vector{child->id, box.front()}, row + "a_moving_models_root_stands_for_its_parts");
    check(ui::wears_dropped_picture(c, box.front()) && ui::wears_dropped_picture(c, child->id), row + "a_drop_goes_on_a_box_and_an_import");
    const std::vector<u64>     still = pictures(moving.front());
    check(still.size() == 3 && give(moving, 2), row + "given_to_a_moving_model");
    const std::vector<u64> moved = pictures(moving.front());
    check(moved.size() == 3 && still.size() == 3 && moved[2] != still[2] && moved[0] == still[0] && moved[1] == still[1], row + "moving_that_part_alone");

    for (const model::Actor& a : c.document().actors) {
        const std::vector<ActorId> prop{a.id};
        const Result<std::vector<ui::PicturePlace>> places = ui::picture_places(c, prop, 0);
        if (!places.has_value() || places.value().front().scope != codecs::EditScope::OnlySelected) continue;
        const u64  material = places.value().front().ref.stock;
        const auto other = std::ranges::find_if(c.document().actors, [&](const model::Actor& b) {
            const auto parts = b.id != prop.front() ? c.prop_material_slots(b.id) : std::vector<ui::EditorController::PropMaterialSlot>{};
            return !parts.empty() && parts.front().material == material;
        });
        if (other == c.document().actors.end()) continue;
        const ActorId          neighbour = other->id;
        const std::vector<u64> prop_before = pictures(prop.front()), other_before = pictures(neighbour);
        const std::size_t      steps = c.session().commands().undo_depth();
        check(give(prop, 0), row + "given_to_a_game_prop");
        check(pictures(prop.front()) != prop_before && pictures(neighbour) == other_before, row + "its_own_copy");
        check(c.session().commands().undo_depth() == steps + 1, row + "prop_one_undo_step");
        c.undo();
        check(pictures(prop.front()) == prop_before, row + "prop_undone");
        check(!ui::wears_dropped_picture(c, prop.front()), row + "a_drop_hangs_on_what_came_with_the_level");
        ui::EditOps ops;
        ops.duplicate = [&c](const model::Document& d, std::span<const ActorId> ids) { return persist::author_duplicate(d, ids, c.session().map_name()); };
        ops.remove = [](const model::Document& d, std::span<const ActorId> ids) { return persist::author_delete(d, ids); };
        ops.add_template = [&c](const model::Document& d, const persist::ActorTemplate& prop_of, const Trs& at) { return persist::author_add(d, prop_of, at, c.session().map_name()); };
        c.set_edit_ops(std::move(ops));
        const Status copied = c.duplicate(prop);
        print_status(copied);
        const auto copies = c.selection().actors();
        check(copied.ok() && !copies.empty() && copies.front() != prop.front(), row + "copied");
        check(std::ranges::all_of(copies, [&](ActorId id) { return ui::wears_dropped_picture(c, id); }), row + "a_drop_goes_on_a_copied_prop");

        // As the Library places a prop of another level: nothing on it says what it was copied from.
        Result<persist::ActorTemplate> placed = persist::template_from_actor(c.document(), prop.front());
        if (placed.has_value()) placed.value().from_this_level = false;
        c.clear_selection();   // else the copy above would answer for a prop that wasn't placed
        check(ui::gamemode::rename_map(c, "picture_on_part").ok(), row + "named");   // placed props carry the map's name
        check(placed.has_value() && c.place_template(placed.value(), Trs{}, persist::source_level(c.document(), level), "Place").ok(), row + "placed_from_the_library");
        check(!c.selection().actors().empty() && ui::wears_dropped_picture(c, c.selection().actors().front()), row + "a_drop_goes_on_a_placed_prop");

        // As the Import window brings a picture in: through a glTF of its own.
        const auto is_panel = [&](ActorId id) {
            const std::optional<ResourceId> mesh = ui::import_mesh_of(c, id);
            return mesh && ui::is_picture_panel(std::get<model::MeshBody>(model::find_resource(c.document(), *mesh)->body));
        };
        const Result<fs::path> gltf = ui::write_picture_panel(mine, {.width_per_height = 1.5f}, scratch / "panels");
        const Result<importers::ImportedModel> panel = load(gltf.has_value() ? gltf.value() : fs::path(), importers::UpAxis::Y);
        if (!panel.has_value() || !c.place_imported_model("panel", panel.value().parts, panel.value().part_bounds, ui::Transform{},
                                                          {panel.value().textures, panel.value().materials, panel.value().part_submesh_materials}).ok())
            return check(false, row + "picture_imported");
        const ActorId hanging = c.selection().actors().front();
        check(is_panel(hanging), row + "an_imported_picture_is_known");
        hung_picture_rows(c, corpus, level, hanging, row + "hangs_flat_on_");
        const u64 shown = c.prop_material_slots(hanging).front().material;
        check(c.delete_actors(std::span(&hanging, 1)).ok() && !ui::picture_place(c, shown).has_value(), row + "its_last_copy_deleted");
        const Result<std::vector<u8>> png = ui::picture_panel_png(c.document(), shown);
        if (png.has_value()) std::ofstream(scratch / "again.png", std::ios::binary).write(reinterpret_cast<const char*>(png.value().data()), static_cast<std::streamsize>(png.value().size()));
        check(png.has_value() && give(box, std::nullopt) && give_picture(c, box, std::nullopt, scratch / "again.png"), row + "a_deleted_picture_still_goes_on_a_box");
        return check(!is_panel(box.front()) && !is_panel(moving.front()), row + "a_box_and_a_model_are_no_picture");
    }
    check(false, row + "a_game_prop_to_try");
}

// The rows of an exported map file, PC or Quest, by (type of its platform, name).
struct ExportedRows {
    bool quest{};
    std::map<std::pair<u64, u64>, std::vector<u8>> rows;
    std::map<u64, std::vector<const std::vector<u8>*>> by_name;

    u64 type(u64 win10) const { return quest ? quest::emit::android_type(win10).value_or(0) : win10; }
    const std::vector<u8>* find(u64 win10, u64 name) const {
        const auto row = rows.find({type(win10), name});
        return row != rows.end() ? &row->second : nullptr;
    }
};

std::optional<ExportedRows> read_export(const fs::path& file, const fs::path& quest_data) {
    ExportedRows out;
    out.quest = !quest_data.empty();
    if (!out.quest) {
        Result<dist::MapRows> read = dist::read_map_rows(file);
        print_result(read);
        if (!read.has_value()) return std::nullopt;
        out.rows = std::move(read.value());
    } else {
        const Result<quest::QuestMapContents>    contents = quest::read_quest_map_file(file);
        Result<std::unique_ptr<quest::RowSource>> source = quest::open_map_file_source(quest_data, file);
        print_result(contents);
        print_result(source);
        if (!contents.has_value() || !source.has_value()) return std::nullopt;
        for (const dist::ResourceIndexEntry& row : contents.value().adds.resources) {
            Result<std::vector<u8>> bytes = source.value()->read(row.type_hash, row.resource_hash);
            if (!bytes.has_value()) return std::nullopt;
            out.rows[{row.type_hash, row.resource_hash}] = std::move(bytes.value());
        }
    }
    for (const auto& [key, bytes] : out.rows) out.by_name[key.second].push_back(&bytes);
    return out;
}

// What the file says `actor` draws: the model its row names in the level's table of fixed props or of moving objects.
std::optional<u64> exported_model(const ExportedRows& map, ActorNameHash actor) {
    for (const std::string_view table_name : {"CStaticInstanceModelCRWin10", "CInstanceModelCRWin10"}) {
        const registry::CrLayout* layout = registry::cr_layout_for_type(registry::type_key_of_name(table_name));
        const u64                 type = map.type(static_cast<u64>(rad_hash(table_name)));
        for (const auto& [key, bytes] : map.rows) {
            if (key.first != type || layout == nullptr) continue;
            const Result<codecs::CrTable> table = codecs::decode_cr_table(*layout, bytes);
            print_result(table);
            if (!table.has_value()) continue;
            for (const codecs::ComponentRecord& row : table.value().records) {
                if (row.owner != actor) continue;
                for (const auto& [field, value] : row.fields) {
                    const Symbol64* name = std::get_if<Symbol64>(&value.v);
                    if (name != nullptr && map.find(static_cast<u64>(rad_hash("CGInstancedModelResourceWin10")), static_cast<u64>(*name)) != nullptr) return static_cast<u64>(*name);
                }
            }
        }
    }
    return std::nullopt;
}

std::string colour_name(f32 r, f32 g, f32 b) {   // 0 to 1, as in the file
    const auto high = [](f32 v) { return v > 0.45f ? '1' : '0'; };
    return {high(r), high(g), high(b)};
}

// The colour of a texture's largest picture; empty: `name` is none, or it doesn't decode.
std::string exported_colour(const ExportedRows& map, u64 name) {
    const auto type = [](bool sidecar) {
        for (const quest::FamilyType& t : quest::quest_family_types())
            if (t.sidecar == sidecar && t.name == "cgtextureresource") return t.win10;
        return u64{0};
    };
    const std::vector<u8>* const header = map.find(type(false), name);
    if (header == nullptr) return {};
    const std::vector<u8>* const gpu = map.find(type(true), name);
    const std::span<const u8>    pixels = gpu != nullptr ? std::span<const u8>(*gpu) : std::span<const u8>();
    if (!map.quest) {
        const Result<importers::DecodedChain> chain = importers::decode_texture(*header, pixels, [](u64, u32, std::vector<u8>&) { return false; });
        if (!chain.has_value() || chain.value().mips.empty()) return {};
        const std::vector<f32>& texel = chain.value().mips.back().rgba;
        return colour_name(texel[0], texel[1], texel[2]);
    }
    const Result<quest::QuestTextureHeader> read = quest::parse_quest_texture_header(*header);
    if (!read.has_value()) return {};
    const auto images = quest::quest_texture_images(read.value(), *header, pixels, [](u64) { return std::optional<std::vector<u8>>(); });
    if (!images.has_value()) return {};
    const auto levels = quest::decode_quest_texture(read.value(), images.value());
    if (!levels.has_value() || levels.value().empty() || levels.value().front().rgba8.size() < 4) return {};
    const std::vector<u8>& texel = levels.value().front().rgba8;
    return colour_name(texel[0] / 255.f, texel[1] / 255.f, texel[2] / 255.f);
}

// The colours of the pictures in the file that hang on `model`: every row it names, and what those name.
std::set<std::string> exported_colours(const ExportedRows& map, u64 model, const std::set<u64>& pictures) {
    std::set<std::string> colours;
    std::set<u64>         seen{model};
    std::vector<u64>      open{model};
    while (!open.empty()) {
        const u64 name = open.back();
        open.pop_back();
        if (pictures.contains(name)) {
            colours.insert(exported_colour(map, name));
            continue;
        }
        const auto rows = map.by_name.find(name);
        if (rows == map.by_name.end()) continue;
        for (const std::vector<u8>* bytes : rows->second) {
            for (std::size_t at = 0; at + 8 <= bytes->size(); at += 4) {
                u64 word{};
                std::memcpy(&word, bytes->data() + at, sizeof word);
                if (map.by_name.contains(word) && seen.insert(word).second) open.push_back(word);
            }
        }
    }
    return colours;
}

// Four objects get a picture of a colour of their own; the PC and the Quest file have each on its object and no other.
void picture_export_section(const fs::path& corpus, const std::string& level, const fs::path& scratch, const fs::path& quest_data) {
    const std::string row = "picture_export.";
    ui::EditorController c;
    if (!open_level(c, headless(corpus, level), corpus, level)) return check(false, row + "the level opens");
    ui::EditOps ops;
    ops.duplicate = [&c](const model::Document& d, std::span<const ActorId> ids) { return persist::author_duplicate(d, ids, c.session().map_name()); };
    c.set_edit_ops(std::move(ops));
    std::error_code ec;
    fs::create_directories(scratch, ec);
    const fs::path file = scratch / "one.obj";
    write_bmp(scratch / "one.bmp", 220, 220, 220);
    std::ofstream(scratch / "one.mtl") << "newmtl wall\nKd 1 1 1\nmap_Kd one.bmp\n";
    std::ofstream(file) << "mtllib one.mtl\nv 0 0 0\nv 1 0 0\nv 1 1 0\nv 0 1 0\nvt 0 0\nvt 1 0\nvt 1 1\nvt 0 1\nusemtl wall\nf 1/1 2/2 3/3\nf 1/1 3/3 4/4\n";
    const Result<importers::ImportedModel> m = load(file, importers::UpAxis::Y);
    if (!m.has_value()) return check(false, row + "read");
    const auto import = [&](const char* name, bool moves) {
        const Status placed = c.place_imported_model(name, m.value().parts, m.value().part_bounds, ui::Transform{}, {m.value().textures, m.value().materials, m.value().part_submesh_materials},
                                                     ui::ImportOrigin{file, 1.f, importers::UpAxis::Y, ui::stamp_source(file).value_or(ui::SourceStamp{})}, {}, moves);
        print_status(placed);
        return ui::drawing_objects(c, std::vector{c.selection().actors().front()}).front();
    };
    struct Object {
        std::string   what, colour;
        ActorId       id{};
        ActorNameHash name{};
    };
    std::vector<Object> objects{{"import", "010", import("still_quad", false)}, {"moving_import", "001", import("moving_quad", true)}};
    check(ui::add_blockout(c, ui::default_blockout(ui::BlockoutShape::Box), Trs{}).ok(), row + "box");
    objects.push_back({"box", "110", c.selection().actors().front()});
    for (const model::Actor& a : c.document().actors) {
        const std::vector<ActorId> prop{a.id};
        const auto places = ui::picture_places(c, prop, 0);
        if (!places.has_value() || places.value().front().scope != codecs::EditScope::OnlySelected || c.prop_material_slots(a.id).size() != 1) continue;
        const Status copied = c.duplicate(prop);
        print_status(copied);
        if (copied.ok()) objects.push_back({"copied_prop", "101", c.selection().actors().front()});
        break;
    }
    if (objects.size() != 4) return check(false, row + "a_game_prop_to_copy");
    std::set<u64> before;
    for (const model::Resource& r : c.document().resources) before.insert(static_cast<u64>(r.name));
    for (Object& object : objects) {
        const fs::path picture = scratch / (object.what + ".bmp");
        const auto     channel = [&](std::size_t i) { return static_cast<u8>(object.colour[i] == '1' ? 230 : 10); };
        write_bmp(picture, channel(0), channel(1), channel(2));
        check(give_picture(c, std::vector{object.id}, std::nullopt, picture), row + object.what + "_given");
        object.name = model::find_actor(c.document(), object.id)->nodeid;
    }
    std::set<u64> pictures;
    for (const model::Resource& r : c.document().resources)
        if (r.kind == model::ResourceKind::Texture && !before.contains(static_cast<u64>(r.name))) pictures.insert(static_cast<u64>(r.name));

    check(echo::testing::fixture_stock_index(scratch / "stock_fixture").has_value(), row + "stand_in_game");
    const std::string map_name = "picture_export";
    check(ui::gamemode::rename_map(c, map_name).ok(), row + "named");
    ui::JobRequest request;
    request.kind = ui::JobKind::Export;
    request.export_options.map_name = map_name;
    request.export_options.output = scratch / (map_name + ".kfclvl");
    request.author = "model_import_tests";
    request.copy_into_game = false;
    request.install_root = scratch / "stock_fixture" / "install";
    request.export_options.install_root = request.install_root;
    request.targets.quest = !quest_data.empty();
    request.quest_data = quest_data;
    Status refused;
    const std::unique_ptr<ui::PlayJob> job = ui::start_play_job(c, std::move(request), std::make_shared<ui::PlayMonitor>(), refused);
    print_status(refused);
    if (job == nullptr) return check(false, row + "the Export job starts");
    const auto drain = [&job] {
        for (const ui::JobLine& line : job->poll().lines) std::printf("      %s\n", line.text.c_str());
    };
    while (!job->done()) {
        drain();
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    drain();
    check(job->stage() == ui::JobStage::Finished, row + "exported");

    const auto holds_each = [&](const std::string& target, const fs::path& exported, const fs::path& stock) {
        const std::optional<ExportedRows> map = read_export(exported, stock);
        check(map.has_value(), row + target + "_file_reads");
        if (!map) return;
        for (const Object& object : objects) {
            const std::optional<u64> model = exported_model(*map, object.name);
            std::string shown;
            if (model) for (const std::string& colour : exported_colours(*map, *model, pictures)) shown += (shown.empty() ? "" : " ") + colour;
            check(shown == object.colour, row + target + "_" + object.what + ": " + (model ? "its model shows \"" + shown + "\"" : "no model") + ", given " + object.colour);
        }
    };
    holds_each("pc", scratch / (map_name + ".kfclvl"), {});
    if (quest_data.empty()) return;
    const std::string quest_level = quest::quest_load_name(map_name, quest::QuestApk::Standard);
    holds_each("quest", ui::quest_export_folder(scratch, map_name) / quest::quest_map_file_name(quest_level), quest_data);
}

// What a material file shows: its base map's colour times its tint; "grey" when it binds no map, so the shader's own shows.
std::string plain_colour_of(const ExportedRows& map, const std::vector<u8>& bytes) {
    codecs::MaterialReader reader;
    std::string            error;
    if (!reader.decode(bytes, error)) return "unreadable";
    const codecs::MaterialResource& res = reader.resource();
    const auto base = std::ranges::find_if(res.texture_bindings, [](const auto& b) { return codecs::shader_input_role(b.first) == codecs::InputRole::Albedo; });
    if (base == res.texture_bindings.end()) return "grey";
    std::string shown = base->second == static_cast<u64>(rad_hash("common_white")) ? "111" : exported_colour(map, base->second);
    const codecs::MaterialLawParams law = codecs::material_law_params(res);
    if (shown.empty()) return "grey";
    if (law.flags & codecs::kLawHasBaseColour) {
        const std::string tint = colour_name(law.base_tint.x, law.base_tint.y, law.base_tint.z);
        for (std::size_t i = 0; i < 3; ++i) shown[i] = shown[i] == '1' && tint[i] == '1' ? '1' : '0';
    }
    return shown;
}

// The colours of `model`'s materials in the file.
std::set<std::string> exported_plain_colours(const ExportedRows& map, u64 model) {
    std::set<std::string> colours;
    const auto header = map.find(static_cast<u64>(rad_hash("CGInstancedModelResourceWin10")), model);
    if (header == nullptr) return colours;
    const Result<codecs::ModelLoadFacts> facts = codecs::model_load_facts(*header);
    if (!facts.has_value()) return colours;
    for (const u64 material : facts.value().materials)
        if (const std::vector<u8>* bytes = map.find(static_cast<u64>(rad_hash("CGMaterialResourceWin10")), material)) colours.insert(plain_colour_of(map, *bytes));
    return colours;
}

// A model's plain colours and a plain box keep their colour in the exported material, also on levels whose lit
// materials have no colour setting; a one-colour picture shows on both; a re-import and an undo keep it right.
void plain_colour_section(const fs::path& corpus, const std::string& level, const fs::path& scratch, const fs::path& quest_data) {
    const std::string    row = "plain_colour." + level + ".";
    ui::EditorController c;
    ui::EditOps          ops;
    ops.remove = [](const model::Document& d, std::span<const ActorId> ids) { return persist::author_delete(d, ids); };
    ops.add_template = [&c](const model::Document& d, const persist::ActorTemplate& copy, const ui::Transform& at) { return persist::author_add(d, copy, at, c.session().map_name()); };
    ops.compound = [](std::vector<persist::AuthoredCommand> parts, std::string label) { return persist::author_compound(std::move(parts), std::move(label)); };
    if (level.starts_with("blank")) {
        ui::load_headless_sources(c.session(), headless(corpus, level));
        c.set_edit_ops(std::move(ops));
        const Result<ui::MapTemplate> blank = ui::read_template(fs::path(ECHO_SOURCE_DIR) / "data/templates" / (level + ".tsv"));
        if (!blank.has_value() || !ui::create_from_template(c, corpus, blank.value(), "plain_colour", blank.value().parent).ok()) return check(false, row + "made");
    } else if (!open_level(c, headless(corpus, level), corpus, level)) {
        return check(false, row + "opens");
    }
    std::error_code ec;
    fs::create_directories(scratch, ec);
    const fs::path file = scratch / "two.obj";
    const auto     write_colours = [&](const char* left) {
        std::ofstream(scratch / "two.mtl") << "newmtl left\nKd " << left << "\nnewmtl right\nKd 0.1 0.7 0.1\n";
    };
    write_colours("0.8 0.1 0.1");
    std::ofstream(file) << "mtllib two.mtl\nv 0 0 0\nv 1 0 0\nv 1 1 0\nv 2 0 0\nv 3 0 0\nv 3 1 0\nusemtl left\nf 1 2 3\nusemtl right\nf 4 5 6\n";
    const auto origin = [&] { return ui::ImportOrigin{file, 1.f, importers::UpAxis::Y, ui::stamp_source(file).value_or(ui::SourceStamp{})}; };
    const auto import = [&](const char* name) {
        const Result<importers::ImportedModel> m = load(file, importers::UpAxis::Y);
        if (!m.has_value()) return check(false, row + "read");
        const Status placed = c.place_imported_model(name, m.value().parts, m.value().part_bounds, ui::Transform{}, {m.value().textures, m.value().materials, m.value().part_submesh_materials}, origin());
        check(placed.ok(), row + name + "_placed");
    };
    struct Object {
        std::string           what;
        std::set<std::string> colours;
        ActorNameHash         name{};
    };
    std::vector<Object> objects;
    const auto          remember = [&](const char* what, std::set<std::string> colours) {
        const ActorId id = ui::drawing_objects(c, std::vector{c.selection().actors().front()}).front();
        objects.push_back({what, std::move(colours), model::find_actor(c.document(), id)->nodeid});
        return id;
    };
    import("two");
    remember("model", {"100", "010"});
    import("changed");
    remember("reimported_model", {"001", "010"});
    write_colours("0.1 0.1 0.8");
    const Result<importers::ImportedModel> again = load(file, importers::UpAxis::Y);
    if (!again.has_value()) return check(false, row + "read again");
    const Status refreshed = c.reimport_model("changed", again.value(), origin());
    print_status(refreshed);
    check(refreshed.ok(), row + "reimported");
    write_colours("0.8 0.1 0.1");
    const ui::BlockoutParams box = ui::default_blockout(ui::BlockoutShape::Box);
    check(ui::add_blockout(c, box, Trs{}).ok(), row + "box_placed");
    remember("box", {"111"});
    write_bmp(scratch / "blue.bmp", 10, 10, 230);
    check(ui::add_blockout(c, box, Trs{}).ok(), row + "second_box_placed");
    check(give_picture(c, std::vector{remember("box_with_blue_picture", {"001"})}, std::nullopt, scratch / "blue.bmp"), row + "box_picture");
    import("pictured");
    check(give_picture(c, std::vector{remember("model_with_blue_picture", {"001"})}, std::nullopt, scratch / "blue.bmp"), row + "model_picture");
    const std::size_t actors = c.document().actors.size();
    import("undone");
    c.undo();
    check(c.document().actors.size() == actors, row + "undone");

    std::vector<ActorId> in_a_row;
    for (const Object& object : objects)
        for (const model::Actor& a : c.document().actors)
            if (a.nodeid == object.name) in_a_row.push_back(a.id);
    std::vector<Trs> spots;
    for (std::size_t i = 0; i < in_a_row.size(); ++i) spots.push_back(Trs{.pos = {4.f * static_cast<f32>(i), 200.f, 0.f}});
    check(c.move_actors(in_a_row, spots).ok(), row + "moved");
    const fs::path project = scratch / "plain_colour.emk2";
    check(c.save_project(project).ok() && c.open_project(project).ok(), row + "saved_and_opened");

    if (level.starts_with("blank")) {   // its export needs finished lighting, so the material files are read as the export writes them
        std::set<std::string> shown;
        for (const model::Resource& r : c.document().resources) {
            if (r.kind != model::ResourceKind::Material) continue;
            const std::optional<std::vector<u8>> bytes = c.document_material_bytes(r.id);
            if (bytes) shown.insert(plain_colour_of({}, *bytes));
        }
        return check(shown.contains("100") && shown.contains("010") && shown.contains("111"), row + "keeps_red_green_and_light_grey");
    }

    (void)echo::testing::fixture_stock_index(scratch / "stock_fixture");   // only its install folder is used
    const std::string map_name = "plain_colour";
    check(ui::gamemode::rename_map(c, map_name).ok(), row + "named");
    ui::JobRequest request;
    request.kind = ui::JobKind::Export;
    request.export_options.map_name = map_name;
    request.export_options.output = scratch / (map_name + ".kfclvl");
    request.author = "model_import_tests";
    request.copy_into_game = false;
    request.install_root = scratch / "stock_fixture" / "install";
    request.export_options.install_root = request.install_root;
    request.targets.quest = !quest_data.empty();
    request.quest_data = quest_data;
    Status refused;
    const std::unique_ptr<ui::PlayJob> job = ui::start_play_job(c, std::move(request), std::make_shared<ui::PlayMonitor>(), refused);
    print_status(refused);
    if (job == nullptr) return check(false, row + "the Export job starts");
    std::string last;
    while (!job->done()) {
        for (const ui::JobLine& line : job->poll().lines) last += "      " + line.text + "\n";
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    for (const ui::JobLine& line : job->poll().lines) last += "      " + line.text + "\n";
    check(job->stage() == ui::JobStage::Finished, row + "exported");
    if (job->stage() != ui::JobStage::Finished) std::cout << last;

    const auto text = [](const std::set<std::string>& colours) {
        std::string out;
        for (const std::string& colour : colours) out += (out.empty() ? "" : " ") + colour;
        return out;
    };
    if (const std::optional<ExportedRows> map = read_export(scratch / (map_name + ".kfclvl"), {})) {
        for (const Object& object : objects) {
            const std::optional<u64>    model = exported_model(*map, object.name);
            const std::set<std::string> shown = model ? exported_plain_colours(*map, *model) : std::set<std::string>{};
            check(shown == object.colours, row + "pc." + object.what + " shows \"" + text(shown) + "\", wants \"" + text(object.colours) + "\"");
        }
    } else check(false, row + "pc.reads");
    if (quest_data.empty()) return;
    std::set<u64> pictures;
    for (const model::Resource& r : c.document().resources)
        if (r.kind == model::ResourceKind::Texture) pictures.insert(static_cast<u64>(r.name));
    const std::string quest_level = quest::quest_load_name(map_name, quest::QuestApk::Standard);
    const std::optional<ExportedRows> map = read_export(ui::quest_export_folder(scratch, map_name) / quest::quest_map_file_name(quest_level), quest_data);
    if (!map) return check(false, row + "quest.reads");
    for (const Object& object : objects) {
        const std::optional<u64>    model = exported_model(*map, object.name);
        const std::set<std::string> shown = model ? exported_colours(*map, *model, pictures) : std::set<std::string>{};
        check(shown == object.colours, row + "quest." + object.what + " shows \"" + text(shown) + "\", wants \"" + text(object.colours) + "\"");
    }
}

// A project saved before import gave material-less parts a default material: its meshes' submeshes
// name no material. Opening it gives them one, and the level exports.
void old_project_section(const fs::path& corpus, const std::string& level, const fs::path& scratch, const fs::path& fixtures) {
    Result<importers::ImportedModel> loaded = load(fixtures / "triaxial.glb");
    if (!loaded.has_value()) return check(false, "triaxial.glb imports");
    const ui::HeadlessOptions options = headless(corpus, level);
    ui::EditorController c;
    if (!open_level(c, options, corpus, level)) return check(false, "open " + level);
    std::set<u32> stock;
    for (const model::Resource& r : c.document().resources) stock.insert(static_cast<u32>(r.id));
    check(c.place_imported_model("old", loaded.value().parts, loaded.value().part_bounds, {}).ok(), "place a material-less model");

    model::Document old = c.document();
    std::set<u64> imported_meshes;
    std::size_t bare = 0;
    std::erase_if(old.resources, [&](const model::Resource& r) {
        return !stock.contains(static_cast<u32>(r.id)) && r.kind == model::ResourceKind::Material;
    });
    for (model::Resource& r : old.resources) {
        auto* body = std::get_if<model::MeshBody>(&r.body);
        if (stock.contains(static_cast<u32>(r.id)) || body == nullptr) continue;
        imported_meshes.insert(static_cast<u64>(r.name));
        for (model::MeshSubmesh& sm : body->submeshes) {
            sm.material = ResourceId{0};
            ++bare;
        }
    }
    const fs::path project = scratch / "impfix_old_project";
    std::error_code ec;
    fs::remove_all(project, ec);
    const Status saved = persist::save(old, c.session().settings(), {}, {}, {}, project);
    print_status(saved);
    check(saved.ok() && bare > 0, "a project in the old form saves (" + std::to_string(bare) + " submeshes name no material)");

    ui::EditorController back;
    ui::load_headless_sources(back.session(), options);
    const Status reopened = back.open_project(project);
    print_status(reopened);
    check(reopened.ok() && find_code(reopened.diagnostics(), "UI.OPEN.DEFAULT_MATERIAL") != nullptr,
          "the old project opens and says its material-less parts took the default material");
    std::set<u64> materials;
    const model::Resource* upgraded = nullptr;
    bool named = true;
    for (const model::Resource& r : back.document().resources) {
        const auto* body = std::get_if<model::MeshBody>(&r.body);
        if (!imported_meshes.contains(static_cast<u64>(r.name)) || body == nullptr) continue;
        for (const model::MeshSubmesh& sm : body->submeshes) {
            const model::Resource* m = model::find_resource(back.document(), sm.material);
            named = named && m != nullptr && m->kind == model::ResourceKind::Material;
            if (m != nullptr) {
                materials.insert(static_cast<u64>(m->name));
                upgraded = m;
            }
        }
    }
    const auto* body = upgraded != nullptr ? std::get_if<model::MaterialBody>(&upgraded->body) : nullptr;
    check(named && materials.size() == 1 && body != nullptr && body->bindings.empty()
              && body->bakecolor.x == importers::kDefaultImportAlbedo,
          "every upgraded submesh names ONE untextured default material (" + std::to_string(materials.size()) + " named)");
    Result<ui::BuiltMap> built = ui::build_map_file(back.session(), {}, "m3a");
    print_result(built);
    check(built.has_value(), "the upgraded project exports");

    const fs::path resaved = scratch / "impfix_old_project_resaved";
    fs::remove_all(resaved, ec);
    const Status saved_again = back.save_project(resaved);
    ui::EditorController again;
    ui::load_headless_sources(again.session(), options);
    const Status reopened_again = saved_again.ok() ? again.open_project(resaved) : saved_again;
    check(saved_again.ok() && reopened_again.ok() && find_code(reopened_again.diagnostics(), "UI.OPEN.DEFAULT_MATERIAL") == nullptr,
          "saved after the upgrade, the project reopens with nothing left to upgrade");
}

// BK4b: a project saved before import unwrapped lightmap UVs holds imported meshes without them.
// Opening it unwraps them (with a notice), the level exports, and a resave has nothing left to
// upgrade. The unedited stock level is the control: no notice, and save -> reopen -> save is
// byte-identical.
// A saved project is one file.
bool same_bytes(const fs::path& a, const fs::path& b) {
    const auto read_all = [](const fs::path& p) {
        std::ifstream in(p, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), {});
    };
    const std::string left = read_all(a);
    return !left.empty() && left == read_all(b);
}

// Every byte a finished import hands to placement: parts, bounds, part materials, lightmap fields.
bool same_import_bytes(const importers::ImportedModel& a, const importers::ImportedModel& b) {
    const auto same = [](const auto& x, const auto& y) {
        return x.size() == y.size() && (x.empty() || std::memcmp(x.data(), y.data(), x.size() * sizeof(x[0])) == 0);
    };
    bool identical = !a.lightmap_job && !b.lightmap_job && a.parts.size() == b.parts.size() && a.vertices == b.vertices
                  && a.lightmap_uv == b.lightmap_uv && a.has_lightmap_uv == b.has_lightmap_uv
                  && a.part_submesh_materials == b.part_submesh_materials && same(a.part_bounds, b.part_bounds);
    for (std::size_t p = 0; identical && p < a.parts.size(); ++p) {
        const model::MeshBody& x = a.parts[p];
        const model::MeshBody& y = b.parts[p];
        identical = same(x.positions, y.positions) && same(x.normals, y.normals) && same(x.tangents, y.tangents) && same(x.uv0, y.uv0)
                 && same(x.uv1_lightmap, y.uv1_lightmap) && same(x.colors_rgba8, y.colors_rgba8) && same(x.indices, y.indices)
                 && same(x.submeshes, y.submeshes);
    }
    return identical;
}

double ms_since(std::chrono::steady_clock::time_point start) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}

bool wait_until_ready(const ui::PendingImport& pending) {
    const auto start = std::chrono::steady_clock::now();
    while (pending.state() == ui::PendingImport::State::Unwrapping) {
        if (ms_since(start) > 120000.0) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return pending.state() == ui::PendingImport::State::Ready;
}

// The editor's import between load and Place: undo, a level closing, or a discard while its unwrap runs.
void pending_import_section(const fs::path& corpus, const std::string& level, const fs::path& fixtures, const fs::path& grid,
                            const importers::ImportedModel& in_line) {
    const ui::HeadlessOptions options = headless(corpus, level);
    importers::ModelImportOptions deferred;
    deferred.file = grid;
    deferred.defer_lightmap_uv = true;
    // The job's weak reference expires only once its jthread has been joined.
    const auto hold = [&](ui::PendingImport& pending, const ui::EditorController& c) {
        Result<importers::ImportedModel> r = importers::import_model(deferred);
        if (!r.has_value()) return std::weak_ptr<importers::LightmapUnwrapJob>{};
        std::weak_ptr<importers::LightmapUnwrapJob> job = r.value().lightmap_job;
        pending.hold(std::move(r.value()), c.session().generation());
        return job;
    };
    using State = ui::PendingImport::State;

    ui::EditorController c;
    if (!open_level(c, options, corpus, level)) return check(false, "open " + level);
    {
        ui::PendingImport pending;
        const std::weak_ptr<importers::LightmapUnwrapJob> job = hold(pending, c);
        check(pending.state() == State::Unwrapping && !job.expired(), "CONTROL the held import is still unwrapping");
        const auto at = std::chrono::steady_clock::now();
        c.close();
        const bool discarded = pending.follow(c.session());
        const double ms = ms_since(at);
        std::cout << "BENCH unwrap_close_level " << ms << " ms\n";
        check(discarded && pending.state() == State::None && job.expired() && ms < 500.0,
              "closing the level mid-unwrap discards the import and joins its thread (" + std::to_string(ms) + " ms)");
    }
    if (!open_level(c, options, corpus, level)) return check(false, "reopen " + level);
    {
        ui::PendingImport pending;
        const std::weak_ptr<importers::LightmapUnwrapJob> job = hold(pending, c);
        const bool ready = wait_until_ready(pending);
        c.close();
        check(ready && pending.follow(c.session()) && pending.state() == State::None && job.expired(),
              "closing the level after the unwrap finished still discards the import: it never carries into the next level");
    }
    if (!open_level(c, options, corpus, level)) return check(false, "reopen " + level);
    {
        ui::PendingImport pending;
        const std::weak_ptr<importers::LightmapUnwrapJob> job = hold(pending, c);
        const auto at = std::chrono::steady_clock::now();
        pending.discard();
        const double ms = ms_since(at);
        std::cout << "BENCH unwrap_discard " << ms << " ms\n";
        check(pending.state() == State::None && job.expired() && ms < 500.0,
              "discarding the import mid-unwrap joins its thread (" + std::to_string(ms) + " ms)");
    }
    {
        Result<importers::ImportedModel> small = load(fixtures / "triaxial.glb");
        if (!small.has_value()) return check(false, "triaxial.glb imports");
        const std::size_t stock_actors = c.document().actors.size();
        check(c.place_imported_model("tri", small.value().parts, small.value().part_bounds, {}).ok(), "place triaxial.glb");
        const std::size_t with_tri = c.document().actors.size();

        ui::PendingImport pending;
        const std::weak_ptr<importers::LightmapUnwrapJob> job = hold(pending, c);
        check(!pending.finish() && pending.state() == State::Unwrapping, "Place stays gated: finish refuses while the unwrap runs");
        const bool undone = c.undo();
        check(undone && c.document().actors.size() == stock_actors && !pending.follow(c.session())
                  && pending.state() != State::None && !job.expired(),
              "undo mid-unwrap removes the earlier placement and leaves the unplaced import unwrapping");
        const bool finished = wait_until_ready(pending) && pending.finish();
        check(finished && same_import_bytes(*pending.model(), in_line),
              "the import unwrapped across an undo is byte-equal to the in-line import (" + std::to_string(in_line.parts.size()) + " parts)");
        if (!finished) return;
        const importers::ImportedModel& m = *pending.model();
        check(c.place_imported_model("grid", m.parts, m.part_bounds, {}).ok(), "place the finished import");
        const std::size_t with_grid = c.document().actors.size();
        check(with_grid > stock_actors && c.undo() && c.document().actors.size() == stock_actors && c.redo()
                  && c.document().actors.size() == with_grid && with_tri > stock_actors,
              "its placement undoes and redoes as one step, with no unwrap in it");
    }
}

void lightmap_uv_section(const fs::path& corpus, const std::string& level, const fs::path& scratch, const fs::path& fixtures) {
    const ui::HeadlessOptions options = headless(corpus, level);
    std::error_code ec;
    {
        ui::EditorController stock;
        if (!open_level(stock, options, corpus, level)) return check(false, "open " + level);
        const fs::path first = scratch / "bk4b_stock_a", second = scratch / "bk4b_stock_b";
        fs::remove_all(first, ec);
        fs::remove_all(second, ec);
        const Status saved = stock.save_project(first);
        ui::EditorController back;
        ui::load_headless_sources(back.session(), options);
        const Status reopened = saved.ok() ? back.open_project(first) : saved;
        const Status resaved = reopened.ok() ? back.save_project(second) : reopened;
        check(resaved.ok() && find_code(reopened.diagnostics(), "UI.OPEN.LIGHTMAP_UV") == nullptr,
              "CONTROL the unedited stock level reopens with no lightmap UV upgrade");
        check(resaved.ok() && same_bytes(first, second), "CONTROL unedited stock: save -> reopen -> save is byte-identical");
    }

    Result<importers::ImportedModel> loaded = load(fixtures / "triaxial_yup.obj", importers::UpAxis::Y);
    if (!loaded.has_value()) return check(false, "triaxial_yup.obj imports");
    ui::EditorController c;
    if (!open_level(c, options, corpus, level)) return check(false, "open " + level);
    std::set<u32> stock;
    for (const model::Resource& r : c.document().resources) stock.insert(static_cast<u32>(r.id));
    check(c.place_imported_model("lm", loaded.value().parts, loaded.value().part_bounds, {}).ok(), "place triaxial_yup.obj");

    model::Document old = c.document();
    std::set<u64> imported;
    for (model::Resource& r : old.resources) {
        auto* body = std::get_if<model::MeshBody>(&r.body);
        if (stock.contains(static_cast<u32>(r.id)) || body == nullptr) continue;
        imported.insert(static_cast<u64>(r.name));
        body->uv1_lightmap.clear();
    }
    const fs::path project = scratch / "bk4b_old_project";
    fs::remove_all(project, ec);
    const Status saved = persist::save(old, c.session().settings(), {}, {}, {}, project);
    check(saved.ok() && !imported.empty(), "a project in the old form (imported meshes without lightmap UVs) saves");

    ui::EditorController back;
    ui::load_headless_sources(back.session(), options);
    const Status reopened = back.open_project(project);
    print_status(reopened);
    const Diagnostic* notice = find_code(reopened.diagnostics(), "UI.OPEN.LIGHTMAP_UV");
    check(reopened.ok() && notice != nullptr && notice->severity == Severity::Warning,
          "the old project opens and says its imported parts were unwrapped");
    std::size_t valid = 0;
    for (const model::Resource& r : back.document().resources) {
        const auto* body = std::get_if<model::MeshBody>(&r.body);
        if (body != nullptr && imported.contains(static_cast<u64>(r.name)) && importers::mesh::check_lightmap_uv(*body).ok()) ++valid;
    }
    check(valid == imported.size(), "every reopened imported part has a valid lightmap UV set (" + std::to_string(valid) + "/"
                                        + std::to_string(imported.size()) + ")");
    Result<ui::BuiltMap> built = ui::build_map_file(back.session(), {}, "bk4b");
    print_result(built);
    check(built.has_value(), "the upgraded project exports");

    const fs::path resaved = scratch / "bk4b_old_project_resaved", resaved_twice = scratch / "bk4b_old_project_resaved2";
    fs::remove_all(resaved, ec);
    fs::remove_all(resaved_twice, ec);
    const Status saved_again = back.save_project(resaved);
    ui::EditorController again;
    ui::load_headless_sources(again.session(), options);
    const Status reopened_again = saved_again.ok() ? again.open_project(resaved) : saved_again;
    const Status saved_twice = reopened_again.ok() ? again.save_project(resaved_twice) : reopened_again;
    check(saved_twice.ok() && find_code(reopened_again.diagnostics(), "UI.OPEN.LIGHTMAP_UV") == nullptr,
          "saved after the upgrade, the project reopens with nothing left to upgrade");
    check(saved_twice.ok() && same_bytes(resaved, resaved_twice), "the upgraded project's save -> reopen -> save is byte-identical");
}

// IMPORT-LM: before 8c4287f every imported model's SI asset read lightmap page 0 (document_mesh_donor
// wrote a literal 0), a page without textures on every stock level, so the import rendered black and the
// bake refuses the level. The old on-disk form is the fresh import with its imported assets set to page 0:
// the only bytes that code wrote differently (checked against a save by 1b28a5f's importer). Opening it
// re-derives the page as a fresh import does, so the upgraded project is the freshly imported one.
void lightmap_page_section(const fs::path& corpus, const std::string& level, const fs::path& scratch, const fs::path& fixtures) {
    Result<importers::ImportedModel> loaded = load(fixtures / "triaxial.glb");
    if (!loaded.has_value()) return check(false, "triaxial.glb imports");
    const ui::HeadlessOptions options = headless(corpus, level);
    ui::EditorController c;
    if (!open_level(c, options, corpus, level)) return check(false, "open " + level);
    check(c.place_imported_model("page", loaded.value().parts, loaded.value().part_bounds, {}).ok(), "place triaxial.glb");

    std::error_code ec;
    const fs::path fresh = scratch / "lmpage_fresh", old = scratch / "lmpage_old_project", upgraded = scratch / "lmpage_upgraded";
    for (const fs::path& p : {fresh, old, upgraded}) fs::remove_all(p, ec);
    check(persist::save(c.document(), c.session().settings(), {}, {}, {}, fresh).ok(), "the fresh import saves");

    model::Document before = c.document();
    std::vector<std::pair<u64, u32>> imported;
    for (const model::Resource& r : before.resources) {
        if (std::holds_alternative<model::MeshBody>(r.body)) imported.push_back({static_cast<u64>(r.name), 0});
    }
    const auto is_imported = [&](u64 model) {
        return std::any_of(imported.begin(), imported.end(), [&](const auto& m) { return m.first == model; });
    };
    std::optional<codecs::StaticInstanceResource> table = table_of(before);
    if (!table) return check(false, "the placed level's static-instance table decodes");
    const std::optional<u64> lit_page = level_lit_page(*table, imported);
    std::map<u64, u64> fresh_page;
    for (codecs::StaticInstanceAsset& a : table->assets) {
        if (!is_imported(a.model)) continue;
        fresh_page[a.model] = a.lightmap_page;
        a.lightmap_page = 0;
    }
    check(lit_page && *lit_page != 0 && !fresh_page.empty()
              && std::all_of(fresh_page.begin(), fresh_page.end(), [&](const auto& p) { return p.second == *lit_page; }),
          "CONTROL the fresh import reads the level's lit page " + std::to_string(lit_page.value_or(0)) + ", not page 0");
    if (fresh_page.empty()) return;
    const auto si_name = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(codecs::static_instance_emitter().type_name)));
    Result<std::vector<u8>> old_bytes = codecs::encode_static_instance_resource(*table);
    for (model::Resource& r : before.resources) {
        if (r.kind == model::ResourceKind::Opaque && r.name == si_name && old_bytes.has_value()) {
            r.body = codecs::static_instance_model_to_body(std::move(old_bytes.value()));
        }
    }
    check(persist::save(before, c.session().settings(), {}, {}, {}, old).ok(), "a project in the old form (imports on page 0) saves");

    // Without the upgrade the bake refuses the old form, and its refusal names the models off the lit page.
    ui::CorpusLevelSources sources(corpus, c.session().carried());
    const Result<bakes::BakeInputs> stale_gather = bakes::gather_bake_inputs(before, sources, {}, bakes::LightAssignment{});
    const Diagnostic* stale_page = find_code(stale_gather.diagnostics(), "BAKE.GATHER.LIGHT_PAGE");
    char import_hex[24];
    std::snprintf(import_hex, sizeof import_hex, "0x%016llX", static_cast<unsigned long long>(fresh_page.begin()->first));
    if (stale_page != nullptr) std::printf("     %s\n", stale_page->message.c_str());
    check(stale_page != nullptr && stale_page->message.find(import_hex) != std::string::npos
              && stale_page->message.find("page 0,") != std::string::npos,
          "the bake refuses the old form with BAKE.GATHER.LIGHT_PAGE naming the import " + std::string(import_hex) + " and page 0");

    ui::EditorController back;
    ui::load_headless_sources(back.session(), options);
    const Status reopened = back.open_project(old);
    print_status(reopened);
    const Diagnostic* notice = find_code(reopened.diagnostics(), "UI.OPEN.LIGHTMAP_PAGE");
    check(reopened.ok() && notice != nullptr && notice->severity == Severity::Warning,
          "the old project opens and says its imported models were pointed at the level's lit page");
    const std::optional<codecs::StaticInstanceResource> reread = table_of(back.document());
    std::size_t derived = 0;
    for (const codecs::StaticInstanceAsset& a : reread ? reread->assets : std::vector<codecs::StaticInstanceAsset>{}) {
        if (!is_imported(a.model)) continue;
        std::printf("     reopened import %016llx reads lightmap page %llu (fresh import: %llu)\n", static_cast<unsigned long long>(a.model),
                    static_cast<unsigned long long>(a.lightmap_page), static_cast<unsigned long long>(fresh_page[a.model]));
        derived += a.lightmap_page == fresh_page[a.model] ? 1 : 0;
    }
    check(derived == fresh_page.size(), "every reopened import reads the page a fresh import derives (" + std::to_string(derived) + "/"
                                            + std::to_string(fresh_page.size()) + ")");
    check(persist::save(back.document(), back.session().settings(), {}, {}, {}, upgraded).ok() && same_bytes(fresh, upgraded),
          "the upgraded document saves byte-identical to the fresh import's");
    const Result<bakes::BakeInputs> upgraded_gather = bakes::gather_bake_inputs(back.document(), sources, {}, bakes::LightAssignment{});
    print_result(upgraded_gather);
    check(find_code(upgraded_gather.diagnostics(), "BAKE.GATHER.LIGHT_PAGE") == nullptr,
          "the upgraded project gathers for a bake with no lightmap page refusal");
    Result<ui::BuiltMap> built = ui::build_map_file(back.session(), {}, "lmpage");
    print_result(built);
    check(built.has_value(), "the upgraded project exports (EXPORT.SI.LIGHTMAP_PAGE passes)");

    ui::EditorController again;
    ui::load_headless_sources(again.session(), options);
    const Status reopened_again = again.open_project(upgraded);
    check(reopened_again.ok() && find_code(reopened_again.diagnostics(), "UI.OPEN.LIGHTMAP_PAGE") == nullptr,
          "saved after the upgrade, the project reopens with nothing left to upgrade");

    // An old import with no lit instance (it found no stock prop to borrow from) reads no page, as a fresh one would.
    model::Document unlit_doc = before;
    std::set<u64> import_actors;
    for (const model::Actor& a : unlit_doc.actors) {
        if (const std::optional<u64> m = importers::static_model_of(a); m && is_imported(*m)) import_actors.insert(static_cast<u64>(a.nodeid));
    }
    std::optional<codecs::StaticInstanceResource> unlit_table = table_of(unlit_doc);
    if (unlit_table) {
        for (codecs::StaticInstance& r : unlit_table->instances) {
            if (import_actors.contains(r.actor)) r.word8 = codecs::kNoLightmap;
        }
    }
    Result<std::vector<u8>> unlit_bytes = unlit_table ? codecs::encode_static_instance_resource(*unlit_table)
                                                      : Result<std::vector<u8>>(std::vector<Diagnostic>{});
    for (model::Resource& r : unlit_doc.resources) {
        if (r.kind == model::ResourceKind::Opaque && r.name == si_name && unlit_bytes.has_value()) {
            r.body = codecs::static_instance_model_to_body(std::move(unlit_bytes.value()));
        }
    }
    const importers::LightmapPageUpgrade unlit_upgrade = importers::point_imported_models_at_the_level_page(unlit_doc);
    const std::optional<codecs::StaticInstanceResource> unlit_after = table_of(unlit_doc);
    const bool no_page = unlit_after && std::all_of(unlit_after->assets.begin(), unlit_after->assets.end(), [&](const auto& a) {
        return !is_imported(a.model) || a.lightmap_page == codecs::kNoLightmapPage;
    });
    check(!import_actors.empty() && unlit_upgrade.unlit == fresh_page.size() && unlit_upgrade.relit == 0 && no_page,
          "an old import with no lit instance is re-pointed at no page (0xFFFFFFFF), not the lit page (" + std::to_string(unlit_upgrade.unlit)
              + " unlit, " + std::to_string(unlit_upgrade.relit) + " relit)");

    ui::EditorController fresh_open;
    ui::load_headless_sources(fresh_open.session(), options);
    const Status fresh_reopened = fresh_open.open_project(fresh);
    check(fresh_reopened.ok() && find_code(fresh_reopened.diagnostics(), "UI.OPEN.LIGHTMAP_PAGE") == nullptr,
          "CONTROL a project imported by this build opens with no lightmap page upgrade");
}

void level_section(const fs::path& corpus, const std::string& level, const fs::path& scratch,
                   const importers::ImportedModel& model) {
    ui::EditorController c;
    ui::HeadlessOptions options;
    options.corpus = corpus;
    options.level = level;
    options.roster = fs::path(ECHO_SOURCE_DIR) / "registry" / "level_roster.tsv";
    options.symbol_pool = fs::path(ECHO_SOURCE_DIR) / "recon" / "name_recovery" / "symbol_pool.txt";
    options.level_names = fs::path(ECHO_SOURCE_DIR) / "recon" / "name_recovery" / "level_names.json";
    ui::load_headless_sources(c.session(), options);
    c.open_stock_level(corpus, level);
    if (!c.session().is_open()) return check(false, "open " + level);

    const std::size_t actors = c.document().actors.size();
    std::set<u32> stock_resources;
    for (const model::Resource& r : c.document().resources) stock_resources.insert(static_cast<u32>(r.id));
    std::vector<u8> stock_table;
    importers::document_static_instances(c.document(), stock_table);
    Result<ui::BuiltMap> stock_export = ui::build_map_file(c.session(), {}, "m3a");
    print_result(stock_export);
    check(stock_export.has_value(), "the untouched level exports (the stock baseline)");

    ui::Transform at;
    at.pos = {1.f, 2.f, 3.f};
    const Status placed = c.place_imported_model("grid", model.parts, model.part_bounds, at);
    print_status(placed);
    // The grid brings no material, so its submeshes all draw with the one default material import adds.
    std::size_t added_meshes = 0, added_materials = 0, added_other = 0;
    std::set<u64> import_names;
    for (const model::Resource& r : c.document().resources) {
        if (stock_resources.contains(static_cast<u32>(r.id))) continue;
        import_names.insert(static_cast<u64>(r.name));
        (r.kind == model::ResourceKind::Mesh ? added_meshes : r.kind == model::ResourceKind::Material ? added_materials : added_other)++;
    }
    check(placed.ok() && c.document().actors.size() == actors + model.parts.size() && added_meshes == model.parts.size()
              && added_materials == 1 && added_other == 0,
          "place " + std::to_string(model.parts.size()) + " parts into " + level + ": +"
              + std::to_string(c.document().actors.size() - actors) + " actors, +" + std::to_string(added_meshes) + " meshes, +"
              + std::to_string(added_materials) + " material, +" + std::to_string(added_other) + " other resources");
    check(c.selection().size() == model.parts.size(), "the placed parts are selected");
    check(c.undo_label().find("Import grid") != std::string::npos, "the undo entry reads '" + c.undo_label() + "'");

    std::vector<std::pair<u64, u32>> meshes;   // (mesh, submeshes)
    std::set<u64>                    mesh_names;
    for (const model::Resource& r : c.document().resources) {
        if (const auto* body = std::get_if<model::MeshBody>(&r.body)) {
            meshes.emplace_back(static_cast<u64>(r.name), static_cast<u32>(body->submeshes.size()));
            mesh_names.insert(static_cast<u64>(r.name));
        }
    }
    check(meshes.size() == model.parts.size(), "each part is a MeshBody resource");
    std::optional<u64> default_material;
    bool every_draw_default = true;
    for (const model::Resource& r : c.document().resources) {
        const auto* body = std::get_if<model::MeshBody>(&r.body);
        if (body == nullptr || stock_resources.contains(static_cast<u32>(r.id))) continue;
        for (const model::MeshSubmesh& sm : body->submeshes) {
            const model::Resource* m = model::find_resource(c.document(), sm.material);
            const auto* mat = m != nullptr ? std::get_if<model::MaterialBody>(&m->body) : nullptr;
            const bool is_default = mat != nullptr && mat->bindings.empty() && (!default_material || *default_material == static_cast<u64>(m->name));
            if (is_default) default_material = static_cast<u64>(m->name);
            every_draw_default = every_draw_default && is_default;
        }
    }
    check(default_material && every_draw_default, "every submesh of the material-less grid draws with one untextured default material");
    for (const model::Resource& r : c.document().resources) {
        const auto* mat = std::get_if<model::MaterialBody>(&r.body);
        if (mat == nullptr || !default_material || static_cast<u64>(r.name) != *default_material) continue;
        check(is_default_albedo(mat->bakecolor), "the default material's base colour is grey-white " + colour_text(mat->bakecolor));
    }
    std::vector<u64> nodeids;
    for (const model::Actor& a : c.document().actors) {
        if (c.selection().contains(a.id)) nodeids.push_back(static_cast<u64>(a.nodeid));
    }

    const std::optional<codecs::StaticInstanceResource> doc_table = table_of(c.document());
    check(doc_table && closure_rows(*doc_table, meshes, nodeids),
          "Document static-instance table: an asset row per mesh (shaderset run == its submeshes, the level's lit lightmap page) "
          "and an instance row per part (a set on that page)");
    if (!meshes.empty() && !nodeids.empty()) {
        const model::Actor* first = model::find_actor_by_nodeid(c.document(), static_cast<ActorNameHash>(nodeids.front()));
        if (first != nullptr) unlit_import_page(c.document(), *first, meshes.front().second, 3);
    }
    if (doc_table) {
        for (const auto& [mesh, n] : meshes) {
            const auto a = std::find_if(doc_table->assets.begin(), doc_table->assets.end(), [&](const auto& x) { return x.model == mesh; });
            if (a == doc_table->assets.end() || a->shaderset_row_count == 0) continue;
            const codecs::KeyValue64& row = doc_table->shadersets[a->first_shaderset];
            std::printf("     mesh %016llx: %u shaderset(s), borrowed shaderset key %016llx value %016llx\n",
                        static_cast<unsigned long long>(mesh), a->shaderset_row_count, static_cast<unsigned long long>(row.key),
                        static_cast<unsigned long long>(row.value));
            break;
        }
    }

    // Preview
    Viewer with_model;
    const bool opened = with_model.open(c, corpus, level);
    check(opened, "headless preview opens on the placed model");
    std::optional<render::CapturedFrame> placed_frame;
    render::FlyCamera camera;
    std::size_t flat_placed = 0, missing_placed = 0;
    if (opened) {
        flat_placed = with_model.flat;
        missing_placed = with_model.missing;
        const std::optional<Aabb> box = ui::selection_bounds(with_model.renderer->live_scene(), c.selection());
        check(box.has_value(), "the placed parts have drawn bounds");
        camera.yaw = 0.6f;
        camera.pitch = -0.35f;
        if (box) camera.frame(*box, 16.f / 9.f);
        Result<render::CapturedFrame> f = with_model.renderer->capture(camera, 960, 540, {.selection_outline = false});
        if (f.has_value()) {
            placed_frame = std::move(f.value());
            write_ppm(scratch / "m3a_placed.ppm", *placed_frame, 960, 540);
        }
    }

    // Export
    Result<ui::BuiltMap> built = ui::build_map_file(c.session(), {}, "m3a");
    print_result(built);
    check(built.has_value(), "the level with the imported model exports");
    const u64 si_type = static_cast<u64>(rad_hash(codecs::static_instance_emitter().type_name));
    const u64 archive_type = static_cast<u64>(rad_hash("carchiveresourceWin10"));
    const u64 model_type = static_cast<u64>(rad_hash("CGInstancedModelResourceWin10"));
    const u64 level_name = static_cast<u64>(rad_hash(level));
    if (built.has_value()) {
        const Files files = files_of(built.value());
        const auto si = files.find({si_type, level_name});
        Result<codecs::StaticInstanceResource> table = si != files.end() ? codecs::decode_static_instance_resource(si->second)
                                                                         : Result<codecs::StaticInstanceResource>(std::vector<Diagnostic>{});
        check(table.has_value() && closure_rows(table.value(), meshes, nodeids),
              "exported static-instance table: asset + instance rows for every part, keys signed-ascending");
        if (table.has_value()) {
            std::vector<u32> slots;
            for (const auto& r : table.value().instances) slots.push_back(r.model_slot);
            std::sort(slots.begin(), slots.end());
            bool permutation = true;
            for (std::size_t i = 0; i < slots.size(); ++i) permutation = permutation && slots[i] == i;
            check(permutation, "exported model_slot is a permutation of [0, " + std::to_string(slots.size()) + ")");
        }
        const auto archive = files.find({archive_type, level_name});
        Result<importers::LoadList> list = archive != files.end() ? importers::decode_load_list(archive->second)
                                                                  : Result<importers::LoadList>(std::vector<Diagnostic>{});
        bool listed = list.has_value(), shipped = true;
        for (u64 mesh : mesh_names) {
            listed = listed && std::find(list.value().entries.begin(), list.value().entries.end(), std::pair{model_type, mesh}) != list.value().entries.end();
            shipped = shipped && files.contains({model_type, mesh});
        }
        check(listed, "the exported load list names every imported mesh");
        check(shipped, "the package carries every imported mesh's header");
        const u64 material_type = static_cast<u64>(rad_hash("CGMaterialResourceWin10"));
        check(default_material && files.contains({material_type, *default_material}) && list.has_value()
                  && std::find(list.value().entries.begin(), list.value().entries.end(), std::pair{material_type, *default_material})
                         != list.value().entries.end(),
              "the package carries the default material and the load list names it");

        // Export -> re-import -> export. Every file the import's resources emit (meshes, their
        // streaming resources, the default material) is an asset the re-import reads by name, as it
        // reads a stock model's; the load list, a level file, still names each one.
        Files level_files;
        for (const auto& [key, bytes] : files) {
            if (!import_names.contains(key.second)) level_files.emplace(key, bytes);
        }
        const fs::path root = scratch / "m3a_reimport";
        check(write_scratch_corpus(level_files, corpus, level, root), "the export's level files written as a scratch corpus");
        // The game's own models the level places or draws as movables sit beneath the level files, as they do in
        // the game (install_placed_stock_models copies both).
        std::set<u64> placed_models;
        for (const auto& a : table.has_value() ? table.value().assets : decltype(table.value().assets){}) placed_models.insert(a.model);
        const u64 movable_type = static_cast<u64>(rad_hash("CInstanceModelCRWin10"));
        bool movables_read = true;
        for (const auto& [key, bytes] : level_files) {
            if (key.first != movable_type) continue;
            Result<std::vector<u64>> drawn = ui::instance_model_table_models(bytes);
            movables_read = movables_read && drawn.has_value();
            if (drawn.has_value()) placed_models.insert(drawn.value().begin(), drawn.value().end());
        }
        check(movables_read, "the export's CInstanceModelCR tables decode");
        const std::size_t stock_models = echo::test::install_placed_stock_models(corpus, root).value_or(0);
        check(stock_models > 0 && stock_models + mesh_names.size() == placed_models.size(),
              "the scratch corpus holds every stock model the level places (" + std::to_string(stock_models) + ")");
        ui::EditorController back;
        ui::HeadlessOptions back_options = options;
        back_options.corpus = root;
        ui::load_headless_sources(back.session(), back_options);
        const Status reimported = back.open_stock_level(root, level);
        print_status(reimported);
        check(reimported.ok(), "the export re-imports");
        // Without the import's files in the game, each placed import model is refused, and nothing else.
        Result<ui::BuiltMap> unprovided = ui::build_map_file(back.session(), {}, "m3a");
        std::set<u64> refused_models;
        bool only_unprovided = !unprovided.has_value();
        for (const Diagnostic& d : unprovided.diagnostics()) {
            if (d.severity != Severity::Blocking) continue;
            only_unprovided = only_unprovided && d.code == "EXPORT.MODEL.NOT_PROVIDED";
            refused_models.insert(static_cast<u64>(std::strtoull(d.subject.c_str(), nullptr, 16)));
        }
        if (!only_unprovided) print_result(unprovided);
        check(only_unprovided && refused_models == mesh_names,
              "re-export with the import's files missing from the game refuses EXPORT.MODEL.NOT_PROVIDED for each placed import model ("
                  + std::to_string(refused_models.size()) + " of " + std::to_string(mesh_names.size()) + ")");
        Files assets;
        for (const auto& [key, bytes] : files) {
            if (import_names.contains(key.second)) assets.emplace(key, bytes);
        }
        check(write_corpus_files(assets, corpus, level, root), "the import's files installed in the scratch game as assets");
        Result<ui::BuiltMap> rebuilt = ui::build_map_file(back.session(), {}, "m3a");
        print_result(rebuilt);
        const std::string moved = rebuilt.has_value() ? file_differences(level_files, files_of(rebuilt.value())) : " (no export)";
        check(rebuilt.has_value() && moved.empty(), "export -> re-import -> export writes the same level files and rules rows" + moved);
        Files tampered = level_files;
        tampered.begin()->second.push_back(0);
        check(rebuilt.has_value() && !file_differences(tampered, files_of(rebuilt.value())).empty(),
              "control: one changed level file fails the fixed-point comparison");
    }

    // One undo
    check(c.undo(), "one undo");
    std::vector<u8> after_undo;
    importers::document_static_instances(c.document(), after_undo);
    check(c.document().actors.size() == actors && after_undo == stock_table,
          "ONE undo removes every part and its static-instance rows (table == stock)");
    Result<ui::BuiltMap> undone = ui::build_map_file(c.session(), {}, "m3a");
    const std::string left = undone.has_value() && stock_export.has_value()
                                 ? file_differences(files_of(stock_export.value().package), files_of(undone.value().package))
                                 : " (no export)";
    check(undone.has_value() && left.empty(), "undo -> export == the stock export (no mesh file, load list entry or row left)" + left);

    Viewer without_model;
    if (opened && placed_frame && without_model.open(c, corpus, level)) {
        Result<render::CapturedFrame> f = without_model.renderer->capture(camera, 960, 540, {.selection_outline = false});
        const std::size_t diff = f.has_value() ? differing_pixels(*placed_frame, f.value()) : 0;
        if (f.has_value()) write_ppm(scratch / "m3a_undone.ppm", f.value(), 960, 540);
        std::printf("     preview: %zu of %u pixels differ placed vs undone; flat batches placed %zu, undone %zu; missing-texture batches placed %zu, undone %zu\n",
                    diff, 960u * 540u, flat_placed, without_model.flat, missing_placed, without_model.missing);
        check(diff > 2000, "the preview draws the imported model (> 2000 px differ from the undone level)");
        // Each part's default material binds its row's stock basecolor, common_white, which ships with
        // the engine and not the corpus: the preview finds no texture for it, as for stock materials that bind it.
        std::printf("     textures absent placed %zu, undone %zu; base keys placed%s\n     base keys undone%s\n", with_model.absent, without_model.absent,
                    with_model.base_keys.c_str(), without_model.base_keys.c_str());
        check(flat_placed == without_model.flat && missing_placed == without_model.missing,
              "each imported part draws as a textured preview batch through its row's stock bindings (none flat, none missing)");
    } else {
        check(false, "preview control opens");
    }

    check(c.redo() && c.document().actors.size() == actors + model.parts.size(), "ONE redo places every part again");

    const fs::path project = scratch / "m3a_import.emk2";
    const Status saved = c.save_project(project);
    print_status(saved);
    check(saved.ok(), "a project holding imported meshes saves (was PRJ.BODY.UNWRITABLE)");
    const Status reopened = c.open_project(project);
    std::size_t vertices = 0, reopened_meshes = 0;
    for (const model::Resource& r : c.document().resources) {
        if (const auto* body = std::get_if<model::MeshBody>(&r.body)) {
            vertices += body->positions.size();
            ++reopened_meshes;
        }
    }
    std::size_t expected_vertices = 0;
    for (const model::MeshBody& p : model.parts) expected_vertices += p.positions.size();
    check(reopened.ok() && reopened_meshes == model.parts.size() && vertices == expected_vertices
              && c.document().actors.size() == actors + model.parts.size(),
          "reopen: " + std::to_string(reopened_meshes) + " meshes, " + std::to_string(vertices) + " vertices, actors kept");
    const std::optional<codecs::StaticInstanceResource> reopened_table = table_of(c.document());
    check(reopened_table && closure_rows(*reopened_table, meshes, nodeids), "reopen keeps the static-instance rows");
    c.undo();
    check(c.document().actors.size() == actors, "one undo after reopen still removes the whole import");
}

}  // namespace

// LIGHTFIX15: a base-colour texture keeps its file's sRGB values through the import. The pixels are read back
// from the imported BC7 blocks; the GPU views format 99 as sRGB and decodes them once.
void albedo_section(const fs::path& scratch) {
    for (const u8 grey : {u8{40}, u8{200}}) {
        model::TextureBody flat;
        flat.dxgi_format = 28;   // R8G8B8A8_UNORM: export_texture_png copies the bytes as they are
        flat.mips.push_back({64, 64, {}});
        for (u32 i = 0; i < 64 * 64; ++i) flat.mips.back().blocks.insert(flat.mips.back().blocks.end(), {grey, grey, grey, 255});
        const Result<std::vector<u8>> png = importers::export_texture_png(flat, codecs::InputRole::Albedo);
        const std::string label = "flat sRGB " + std::to_string(grey) + " base colour";
        if (!png.has_value()) {
            check(false, label + ": the fixture PNG encodes");
            continue;
        }
        const fs::path file = scratch / ("albedo_" + std::to_string(grey) + ".glb");
        write_grid_glb(file, 2, "{\"name\":\"Flat\",\"pbrMetallicRoughness\":{\"baseColorTexture\":{\"index\":0},\"metallicFactor\":0}}",
                       png.value());
        Result<importers::ImportedModel> loaded = load(file);
        if (!loaded.has_value() || loaded.value().materials.size() != 1 || loaded.value().textures.size() != 1) {
            check(false, label + ": imports with one material and one texture");
            continue;
        }
        const importers::ImportedModel& m = loaded.value();
        const model::TextureBody& body = m.textures.front().body;
        const model::TextureMip& top = body.mips.back();
        std::vector<f32> rgba;
        const bool decoded = codecs::decode_bc(body.dxgi_format, top.blocks, (top.width + 3) & ~3u, (top.height + 3) & ~3u, rgba).ok();
        double sum = 0;
        for (std::size_t i = 0; decoded && i < rgba.size(); i += 4) sum += rgba[i] + rgba[i + 1] + rgba[i + 2];
        const double stored = decoded && !rgba.empty() ? sum / (3.0 * static_cast<double>(rgba.size() / 4)) * 255.0 : -1.0;
        const Vec4 factor = m.materials.front().body.bakecolor;
        const bool white_vertices = std::all_of(m.parts.begin(), m.parts.end(), [](const model::MeshBody& p) { return p.colors_rgba8.empty(); });
        char seen[160];
        std::snprintf(seen, sizeof seen, ": stored in format %u (99 = BC7 sRGB) at %.1f/255, base factor (%.2f %.2f %.2f), no vertex colours",
                      body.dxgi_format, stored, factor.x, factor.y, factor.z);
        check(body.dxgi_format == 99 && std::abs(stored - grey) <= 1.0 && factor.x == 1.f && factor.y == 1.f && factor.z == 1.f && white_vertices,
              label + seen);
    }
}

// An import with no material draws grey-white kDefaultImportAlbedo; one with a material keeps its base colour.
// `default_overrides` drops the material import's submesh mapping, so placement hands it the default (the must-fail).
void default_material_section(const fs::path& corpus, const std::string& level, const fs::path& scratch, bool default_overrides) {
    const ui::HeadlessOptions options = headless(corpus, level);
    ui::EditorController c;
    if (!open_level(c, options, corpus, level)) return check(false, "open " + level);
    const auto place = [&](const std::string& name, const std::string& material) -> std::vector<model::MaterialBody> {
        const fs::path file = scratch / (name + ".glb");
        write_grid_glb(file, 2, material);
        Result<importers::ImportedModel> loaded = load(file);
        if (!loaded.has_value()) {
            check(false, name + " imports");
            return {};
        }
        importers::ImportedModel& m = loaded.value();
        if (default_overrides) {
            for (std::vector<int>& part : m.part_submesh_materials) std::fill(part.begin(), part.end(), -1);
        }
        std::set<u32> before;
        for (const model::Resource& r : c.document().resources) before.insert(static_cast<u32>(r.id));
        const Status placed = c.place_imported_model(name, m.parts, m.part_bounds, {}, {m.textures, m.materials, m.part_submesh_materials});
        print_status(placed);
        check(placed.ok(), "place " + name);
        std::vector<model::MaterialBody> added;
        for (const model::Resource& r : c.document().resources) {
            if (r.kind != model::ResourceKind::Material || before.contains(static_cast<u32>(r.id))) continue;
            if (const auto* body = std::get_if<model::MaterialBody>(&r.body)) added.push_back(*body);
        }
        return added;
    };

    const std::vector<model::MaterialBody> bare = place("bare", {});
    check(bare.size() == 1 && bare.front().bindings.empty() && is_default_albedo(bare.front().bakecolor),
          "an import with no material gets one untextured grey-white default " + std::to_string(bare.size()) + " material(s), base "
              + (bare.empty() ? std::string("none") : colour_text(bare.front().bakecolor)));

    const std::vector<model::MaterialBody> teal =
        place("teal", "{\"name\":\"Teal\",\"pbrMetallicRoughness\":{\"baseColorFactor\":[0.2,0.4,0.6,1],\"metallicFactor\":0}}");
    const bool keeps = teal.size() == 1 && teal.front().bakecolor.x == 0.2f && teal.front().bakecolor.y == 0.4f &&
                       teal.front().bakecolor.z == 0.6f && teal.front().bakecolor.w == 1.f;
    check(keeps, "an import with a material keeps its base colour (0.2 0.4 0.6 1): " + std::to_string(teal.size()) + " material(s), base "
                     + (teal.empty() ? std::string("none") : colour_text(teal.front().bakecolor)));
}

// A 16x16 grey PNG whose texel i has alpha alpha_of(i).
std::vector<u8> grey_png_with_alpha(const std::function<u8(u32)>& alpha_of) {
    model::TextureBody t;
    t.dxgi_format = 28;
    t.mips.push_back({16, 16, {}});
    for (u32 i = 0; i < 256; ++i) t.mips.back().blocks.insert(t.mips.back().blocks.end(), {u8{200}, u8{200}, u8{200}, alpha_of(i)});
    const Result<std::vector<u8>> png = importers::export_texture_png(t, codecs::InputRole::Albedo);
    return png.has_value() ? png.value() : std::vector<u8>{};
}

u8 cut_alpha(u32 i) { return static_cast<u8>(i % 16 < 8 ? 0 : 255); }

// F11 P5 (S7): a file material's own asks, each with a --mutant arm that turns its check red.
void fit_section(const fs::path& scratch) {
    const auto load_material = [&](const char* file, const std::string& json,
                                   std::span<const u8> png = {}) -> std::optional<importers::ImportedMaterial> {
        write_grid_glb(scratch / file, 2, json, png);
        Result<importers::ImportedModel> loaded = load(scratch / file);
        if (!loaded.has_value() || loaded.value().materials.size() != 1) {
            check(false, std::string(file) + " imports with one material");
            return std::nullopt;
        }
        return loaded.value().materials.front();
    };
    const auto has_note = [](const importers::ImportedMaterial& m, std::string_view code) {
        return std::any_of(m.notes.begin(), m.notes.end(), [&](const Diagnostic& d) { return d.code == code; });
    };
    std::vector<ui::StockMaterial> rows(3);
    for (u32 i = 0; i < rows.size(); ++i) {
        rows[i].row = {0x15452003B5EDFAB6ull, 4 + i};
        rows[i].base_input = 1;
    }
    rows[1].blend_template = ui::StockTemplate{0xA1, 2, 7, 0x5};
    rows[1].translucent = true;
    rows[2].blend_template = ui::StockTemplate{0xA2, 2, 12, 0x5};
    rows[2].glass_template = rows[2].blend_template;
    rows[2].translucent = true;

    if (const auto glass = load_material("fit_glass.glb", "{\"name\":\"Pane\",\"pbrMetallicRoughness\":{\"baseColorFactor\":[0.8,0.8,0.8,1],"
                                                          "\"metallicFactor\":0,\"roughnessFactor\":0.05},"
                                                          "\"extensions\":{\"KHR_materials_transmission\":{\"transmissionFactor\":1}}}")) {
        importers::ImportedMaterial worn = *glass;
        const std::optional<std::size_t> on_glass = ui::closest_family(rows, worn);
        const bool glass_worn = on_glass == std::size_t{2} && !ui::bind_to_family(worn, rows[2]) && worn.body.blendmode == 12;
        worn = *glass;
        const std::span<const ui::StockMaterial> no_glass(rows.data(), 2);
        const std::optional<std::size_t> on_see_through = ui::closest_family(no_glass, worn);
        const bool see_through = on_see_through == std::size_t{1} && !ui::bind_to_family(worn, rows[1]) && worn.body.blendmode == 7
                                 && std::abs(worn.body.bakecolor.w - importers::kTransmissionOpacity) < 1e-6f;
        check(glass->glass && glass_worn && see_through,
              "a Blender Transmission glass imports see-through when a gated row exists (glass row " + std::string(glass_worn ? "worn" : "missed")
                  + ", see-through row " + (see_through ? "worn" : "missed") + ")");
        worn = *glass;
        const std::optional<std::string> opaque = ui::bind_to_family(worn, rows[0]);
        check(opaque && opaque->find("Transmission") != std::string::npos && worn.body.bakecolor.w == 1.f && worn.body.blendmode == 0,
              "with no see-through row the glass imports opaque and says why (" + opaque.value_or("no note") + ")");
    }

    const auto white = load_material("fit_white.glb", "{\"name\":\"Chalk\",\"pbrMetallicRoughness\":{\"baseColorFactor\":[1,1,1,1],\"metallicFactor\":0}}");
    const auto grey = load_material("fit_grey.glb", "{\"name\":\"Ash\",\"pbrMetallicRoughness\":{\"baseColorFactor\":[0.5,0.5,0.5,1],\"metallicFactor\":0}}");
    if (white && grey) {
        const Vec4 w = white->body.bakecolor;
        check(w.x == importers::kDefaultImportAlbedo && w.y == importers::kDefaultImportAlbedo && w.z == importers::kDefaultImportAlbedo
                  && has_note(*white, "UI.IMPORT.UNUSABLE_WHITE") && grey->body.bakecolor.x == 0.5f && !has_note(*grey, "UI.IMPORT.UNUSABLE_WHITE"),
              "a white-1.0 unusable material imports at 0.8 and says so; a grey one keeps its colour (white " + std::to_string(w.x) + ")");
    }

    if (const auto sign = load_material("fit_unlit.glb", "{\"name\":\"Sign\",\"pbrMetallicRoughness\":{\"baseColorFactor\":[1,0.5,0.2,1]},"
                                                         "\"extensions\":{\"KHR_materials_unlit\":{}}}")) {
        importers::ImportedMaterial glowing = *sign;
        if (sign->unlit) importers::glow_from_base(glowing);
        std::vector<ui::StockMaterial> glow_rows(2);
        for (u32 i = 0; i < glow_rows.size(); ++i) {
            glow_rows[i].row = {0x15452003B5EDFAB6ull, 4 + i};
            glow_rows[i].base_input = 1;
        }
        glow_rows[1].glow = glow_rows[1].lit = true;
        f32 green = -1.f;
        for (const auto& [name, value] : glowing.body.scalar_params) {
            if (name == rad_hash("emissive.g")) green = value;
        }
        check(sign->unlit && ui::closest_family(glow_rows, glowing) == std::size_t{1} && glowing.body.bakecolor.x == 0.f && green == 0.5f,
              "an unlit material places glowing on a glowing row, its colour the glow (emissive g " + std::to_string(green) + ")");
    }

    struct AlphaCase {
        const char*             file;
        std::vector<u8>         png;
        importers::TextureAlpha want;
    };
    const AlphaCase cases[] = {
        {"fit_alpha_none.glb", grey_png_with_alpha([](u32) { return u8{255}; }), importers::TextureAlpha::None},
        {"fit_alpha_cut.glb", grey_png_with_alpha(cut_alpha), importers::TextureAlpha::Binary},
        {"fit_alpha_graded.glb", grey_png_with_alpha([](u32 i) { return static_cast<u8>(i); }), importers::TextureAlpha::Graded},
    };
    std::string got;
    bool all = true;
    for (const AlphaCase& c : cases) {
        const auto leaf = load_material(c.file, "{\"name\":\"Leaf\",\"pbrMetallicRoughness\":{\"baseColorTexture\":{\"index\":0},\"metallicFactor\":0}}", c.png);
        got += " " + std::to_string(leaf ? static_cast<int>(leaf->base_alpha) : -1);
        all = all && leaf && leaf->base_alpha == c.want;
    }
    check(all, "an opaque material's base map alpha is read as none, on/off and graded (got" + got + ", want 0 1 2)");

    if (const auto gem = load_material("fit_asks.glb", "{\"name\":\"Gem\",\"doubleSided\":true,\"pbrMetallicRoughness\":{\"baseColorFactor\":[0.3,0.6,0.9,1]},"
                                                       "\"extensions\":{\"KHR_materials_ior\":{\"ior\":1.7},\"KHR_materials_sheen\":{}}}")) {
        const auto dropped = [&](std::string_view words) {
            return std::any_of(gem->dropped.begin(), gem->dropped.end(), [&](const std::string& d) { return d.find(words) != std::string::npos; });
        };
        check(dropped("index of refraction") && dropped("sheen") && has_note(*gem, "UI.IMPORT.BOTH_SIDES"),
              "the file's unsupported asks are named: dropped extensions and both sides");
    }
}

// F11 P5: an opaque import whose base map has on/off alpha gets the cut-out offer only when its row has that pass (P-1);
// the Info fix applies it as one undo entry.
void fit_offer_section(const fs::path& corpus, const std::string& level, const fs::path& scratch) {
    const ui::HeadlessOptions options = headless(corpus, level);
    ui::EditorController c;
    if (!open_level(c, options, corpus, level)) return check(false, "open " + level);
    const fs::path file = scratch / "fit_offer.glb";
    write_grid_glb(file, 2, "{\"name\":\"Fence\",\"pbrMetallicRoughness\":{\"baseColorTexture\":{\"index\":0},\"metallicFactor\":0}}",
                   grey_png_with_alpha(cut_alpha));
    Result<importers::ImportedModel> loaded = load(file);
    if (!loaded.has_value()) return check(false, "fit_offer.glb imports");
    importers::ImportedModel& m = loaded.value();
    const Status placed = c.place_imported_model("fence", m.parts, m.part_bounds, {}, {m.textures, m.materials, m.part_submesh_materials});
    print_status(placed);
    const bool noted = std::ranges::any_of(placed.diagnostics(), [](const Diagnostic& d) { return d.code == "UI.IMPORT.TEXTURE_ALPHA"; });
    const auto offered = [&] {
        std::optional<ui::PreflightFinding> found;
        for (ui::PreflightFinding& f : ui::material_findings(c)) {
            if (f.code == "UI.IMPORT.TEXTURE_ALPHA") found = std::move(f);
        }
        return found;
    };
    const std::optional<ui::PreflightFinding> offer = offered();
    if (!noted) {
        std::cout << "  NOT EVALUABLE on " << level << ": the fence's row has no cut-out pass, so nothing is offered\n";
        return check(!offer, "no texture-alpha finding without the import's note");
    }
    check(offer && ui::preflight_fix_id(offer->fix) == "use_texture_alpha", "the import's texture-alpha note comes with an Info fix");
    if (!offer) return;
    const auto body = [&]() -> std::optional<model::MaterialBody> {
        for (const model::Resource& r : c.document().resources) {
            if (r.kind == model::ResourceKind::Material && static_cast<u64>(r.name) == offer->material) return std::get<model::MaterialBody>(r.body);
        }
        return std::nullopt;
    };
    const std::optional<model::MaterialBody> before = body();
    const Status applied = ui::apply_fix(c, *offer, {});
    print_status(applied);
    const std::optional<model::MaterialBody> after = body();
    const bool cut = after && before && after->mattype != before->mattype;
    check(applied.ok() && cut && !offered(), "Use the texture's alpha cuts the fence out and the offer goes (mattype "
                                                 + std::to_string(before ? before->mattype : 0) + " -> " + std::to_string(after ? after->mattype : 0) + ")");
    c.undo();
    const std::optional<model::MaterialBody> undone = body();
    check(undone && before && undone->mattype == before->mattype && undone->blendmode == before->blendmode && offered(),
          "one undo puts the fence back opaque and the offer returns");
}

// Corpus-free: which stock row a see-through or cut-out import wears, and the warning when the level has none.
// `give_cutout` gives the opaque row an alpha-tested template (the must-fail: the MASK import then stays quiet).
void alpha_section(bool give_cutout) {
    const auto material = [](const char* name, importers::MaterialAlpha alpha) {
        importers::ImportedMaterial m = importers::default_imported_material();
        m.name = name;
        m.alpha = alpha;
        m.alpha_cutoff = 0.3f;
        return m;
    };
    std::vector<ui::StockMaterial> rows(1);
    rows[0].row = {0x15452003B5EDFAB6ull, 4};
    rows[0].base_input = 1;
    rows[0].cutout = give_cutout;
    if (give_cutout) {
        rows[0].mask_template = ui::StockTemplate{0xB2, 10, 0, 0x2};
    }

    importers::ImportedMaterial mask = material("leaf_cut", importers::MaterialAlpha::Mask);
    check(ui::closest_family(rows, mask) == std::size_t{0}, "a MASK import with no cut-out row takes the opaque row");
    const std::optional<std::string> mask_note = ui::bind_to_family(mask, rows[0]);
    check(mask_note && mask_note->find("'leaf_cut'") != std::string::npos && mask_note->find("opaque") != std::string::npos,
          "the MASK import warns naming the material (" + mask_note.value_or("no warning") + ")");
    check(mask.body.mattype == codecs::kMaterialTypeOpaque && mask.body.blendmode == 0,
          "the MASK import with no cut-out row draws opaque (mattype " + std::to_string(mask.body.mattype) + ", blend "
              + std::to_string(mask.body.blendmode) + ")");

    importers::ImportedMaterial glass = material("pane", importers::MaterialAlpha::Blend);
    const std::optional<std::string> glass_note = ui::bind_to_family(glass, rows[0]);
    check(glass_note && glass_note->find("'pane'") != std::string::npos, "a BLEND import with no translucent row warns naming the material");

    ui::StockMaterial& see_through = rows.emplace_back();
    see_through.row = {0x15452003B5EDFAB6ull, 5};
    see_through.base_input = 1;
    see_through.blend_template = ui::StockTemplate{0xA1, 2, 12, 0x5};
    see_through.translucent = true;
    ui::StockMaterial& cut = rows.emplace_back();
    cut.row = {0x15452003B5EDFAB6ull, 6};
    cut.base_input = 1;
    cut.mask_template = ui::StockTemplate{0xB2, 10, 0, 0x3};
    cut.cutout = true;
    rows[0].cutout = false;

    glass = material("pane", importers::MaterialAlpha::Blend);
    const std::optional<std::size_t> glass_row = ui::closest_family(rows, glass);
    check(glass_row == std::size_t{1}, "a BLEND import takes the level's translucent row");
    if (glass_row) {
        glass.body.flags |= 1u;  // sidedness is the import's own; the template supplies the other flag bits
        const std::optional<std::string> note = ui::bind_to_family(glass, rows[*glass_row]);
        check(!note && glass.body.mattype == 2 && glass.body.blendmode == 12 && glass.body.flags == 0x5,
              "the BLEND import wears the stock template's mattype, blend mode and flags (" + std::to_string(glass.body.mattype) + ", "
                  + std::to_string(glass.body.blendmode) + ", " + std::to_string(glass.body.flags) + ")");
    }
    mask = material("leaf_cut", importers::MaterialAlpha::Mask);
    const std::optional<std::size_t> mask_row = ui::closest_family(rows, mask);
    check(mask_row == std::size_t{2}, "a MASK import takes the level's alpha-tested row");
    if (mask_row) {
        mask.body.flags |= 1u;
        const std::optional<std::string> note = ui::bind_to_family(mask, rows[*mask_row]);
        check(!note && mask.body.mattype == 10 && mask.body.blendmode == 0 && mask.body.flags == 0x3,
              "the MASK import wears the alpha-tested template (" + std::to_string(mask.body.mattype) + ", "
                  + std::to_string(mask.body.blendmode) + ", " + std::to_string(mask.body.flags) + ")");
    }
    importers::ImportedMaterial solid = material("wall", importers::MaterialAlpha::Opaque);
    check(ui::closest_family(rows, solid) == std::size_t{0}, "an opaque import keeps the most used row");
}

// Guards: every edit of a material was called "Change material" in the undo list.
void undo_names_section(const fs::path& corpus, const std::string& level) {
    using codecs::EditScope;
    ui::EditorController c;
    if (!open_level(c, headless(corpus, level), corpus, level)) return check(false, "the level opens");
    codecs::MaterialRef material;
    Symbol64            colour{};
    for (std::size_t i = 0; i < c.document().actors.size() && colour == Symbol64{}; ++i) {
        const model::Actor& actor = c.document().actors[i];
        const auto has = [&](CsNameHash system) { return std::ranges::count(actor.components, system, &model::ComponentInstance::system) != 0; };
        if (!has(codecs::static_instance_system()) || has(codecs::system_of_type("CScriptCRWin10")) || !model::physics::components(actor).empty()) continue;   // no copy of its own
        for (const auto& drawn : c.panel_materials(std::span(&actor.id, 1))) {
            const auto found = std::ranges::find(drawn.properties, "Colour", &codecs::PropertyInfo::label);
            if (!drawn.locked.empty() || found == drawn.properties.end()) continue;
            material = drawn.ref;
            colour = found->name;
            c.select(std::span(&actor.id, 1), ui::SelectMode::Replace);
            break;
        }
    }
    if (colour == Symbol64{}) return check(false, "an object of the level has a colour");
    const std::array<f32, 4> red{0.6f, 0.02f, 0.02f, 1.f};
    const auto step = [&](const Status& done, const char* name) {
        check(done.ok() && c.undo_label() == name, std::string(name) + ": the undo list says '" + c.undo_label() + "'");
        print_status(done);
    };
    step(c.set_material_param(material, EditScope::OnlySelected, colour, red), "Change colour");
    c.undo();
    step(c.set_material_param(material, EditScope::Everywhere, colour, red), "Change colour");
    step(c.reset_material_param(material, EditScope::Everywhere, colour), "Reset colour");
}

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    fs::path corpus = echo::test::corpus_dir();
    std::string level = "mpl_arena_a";
    std::string only;
    const echo::test::ScratchDir default_scratch("emk2_m3a");
    fs::path scratch = default_scratch.path();
    for (int i = 1; i + 1 < argc; ++i) {
        const std::string flag = argv[i];
        if (flag == "--corpus") corpus = argv[i + 1];
        else if (flag == "--level") level = argv[i + 1];
        else if (flag == "--scratch") scratch = argv[i + 1];
        else if (flag == "--only") only = argv[i + 1];
    }
    const bool drop_emission = std::find(argv + 1, argv + argc, std::string_view("--drop-emission")) != argv + argc;
    const bool stock_surface = std::find(argv + 1, argv + argc, std::string_view("--stock-surface")) != argv + argc;
    const bool force_rough = std::find(argv + 1, argv + argc, std::string_view("--force-rough")) != argv + argc;
    g_unlit_rows = std::find(argv + 1, argv + argc, std::string_view("--unlit-rows")) != argv + argc;
    g_relit_unlit = std::find(argv + 1, argv + argc, std::string_view("--relit-unlit")) != argv + argc;
    if (!echo::test::claim_scratch(scratch, {corpus})) return 2;
    const fs::path fixtures = fs::path(ECHO_SOURCE_DIR) / "tests" / "blender";
    if (only == "placement") {
        fs::path extra_model;
        for (int i = 1; i + 1 < argc; ++i)
            if (std::string_view(argv[i]) == "--model") extra_model = argv[i + 1];
        std::cout << "== where an import drops\n";
        placement_section(fixtures, extra_model);
        std::cout << (g_failed == 0 ? "PASS" : "FAIL") << " (" << g_failed << " failed)\n";
        return g_failed == 0 ? 0 : 1;
    }
    if (only == "emissive") {
        std::cout << "== a Blender emissive panel imports as an emitter\n";
        emissive_section(scratch, drop_emission, stock_surface);
        std::cout << (g_failed == 0 ? "PASS" : "FAIL") << " (" << g_failed << " failed)\n";
        return g_failed == 0 ? 0 : 1;
    }
    if (only == "fit") {
        std::string mutant;
        for (int i = 1; i + 1 < argc; ++i) {
            if (std::string_view(argv[i]) == "--mutant") mutant = argv[i + 1];
        }
        using Arm = importers::detail::ImportFixMutant;
        const std::pair<std::string_view, Arm> arms[] = {{"transmission_ignored", Arm::TransmissionIgnored}, {"white_kept", Arm::WhiteKept},
                                                         {"unlit_ignored", Arm::UnlitIgnored},             {"texture_alpha_ignored", Arm::TextureAlphaIgnored},
                                                         {"unnamed_asks", Arm::UnnamedAsks}};
        bool armed = mutant.empty();
        for (const auto& [name, arm] : arms) {
            if (mutant != name) continue;
            importers::detail::set_import_fix_mutant(arm);
            armed = true;
        }
        check(armed, "--mutant " + mutant + " names an arm");
        std::cout << "== a file material's own asks: glass, white, unlit, texture alpha, dropped extensions\n";
        fit_section(scratch);
        if (std::find(argv + 1, argv + argc, std::string_view("--offer")) != argv + argc) {
            std::cout << "== the texture-alpha offer on " << level << "\n";
            fit_offer_section(corpus, level, scratch);
        }
        importers::detail::set_import_fix_mutant(Arm::None);
        std::cout << (g_failed == 0 ? "PASS" : "FAIL") << " (" << g_failed << " failed)\n";
        return g_failed == 0 ? 0 : 1;
    }
    if (only == "alpha") {
        std::cout << "== see-through and cut-out imports: the stock row they wear, or a warning\n";
        alpha_section(std::find(argv + 1, argv + argc, std::string_view("--give-cutout")) != argv + argc);
        std::cout << (g_failed == 0 ? "PASS" : "FAIL") << " (" << g_failed << " failed)\n";
        return g_failed == 0 ? 0 : 1;
    }
    if (only == "albedo") {
        std::cout << "== an import's base-colour texture keeps the file's sRGB values\n";
        albedo_section(scratch);
        std::cout << (g_failed == 0 ? "PASS" : "FAIL") << " (" << g_failed << " failed)\n";
        return g_failed == 0 ? 0 : 1;
    }
    if (only == "default_material") {
        std::cout << "== an import with no material draws grey-white; one with a material keeps it\n";
        default_material_section(corpus, level, scratch,
                                 std::find(argv + 1, argv + argc, std::string_view("--default-overrides")) != argv + argc);
        std::cout << (g_failed == 0 ? "PASS" : "FAIL") << " (" << g_failed << " failed)\n";
        return g_failed == 0 ? 0 : 1;
    }
    if (only == "roughness") {
        std::cout << "== an import's roughness reaches the exported material\n";
        roughness_section(scratch, force_rough);
        std::cout << (g_failed == 0 ? "PASS" : "FAIL") << " (" << g_failed << " failed)\n";
        return g_failed == 0 ? 0 : 1;
    }
    if (only == "undo_names") {
        undo_names_section(corpus, level);
        std::cout << (g_failed == 0 ? "PASS" : "FAIL") << " (" << g_failed << " failed)\n";
        return g_failed == 0 ? 0 : 1;
    }
    if (only == "green") {
        char*       project = nullptr;
        std::size_t length = 0;
        if (_dupenv_s(&project, &length, "ECHO_GREEN_PROJECT") != 0 || project == nullptr) {
            std::cout << "== no ECHO_GREEN_PROJECT: stock rows' rim terms against imports (fixture)\n";
            rim_fixture_section();
            emission_fixture_section();
            std::cout << (g_failed == 0 ? "PASS" : "FAIL") << " (" << g_failed << " failed)\n";
            return g_failed == 0 ? 0 : 1;
        }
        const fs::path project_path = project;
        std::free(project);
        char* out = nullptr;
        if (_dupenv_s(&out, &length, "ECHO_GREEN_OUT") == 0 && out != nullptr) {
            scratch = out;
            std::free(out);
            fs::create_directories(scratch);
        }
        green_section(corpus, scratch, project_path);
        std::cout << (g_failed == 0 ? "PASS" : "FAIL") << " (" << g_failed << " failed)\n";
        return g_failed == 0 ? 0 : 1;
    }
    if (only == "lightmap_page") {
        std::cout << "== project saved with imports on lightmap page 0\n";
        lightmap_page_section(corpus, level, scratch, fixtures);
        std::cout << (g_failed == 0 ? "PASS" : "FAIL") << " (" << g_failed << " failed)\n";
        return g_failed == 0 ? 0 : 1;
    }
    if (only == "material_picker") {
        material_picker_section(corpus, level, scratch);
        std::cout << (g_failed == 0 ? "PASS" : "FAIL") << " (" << g_failed << " failed)\n";
        return g_failed == 0 ? 0 : 1;
    }
    if (only == "own_pictures") {
        own_pictures_section(corpus, level, scratch);
        std::cout << (g_failed == 0 ? "PASS" : "FAIL") << " (" << g_failed << " failed)\n";
        return g_failed == 0 ? 0 : 1;
    }
    if (only == "picture_on_part") {
        picture_on_part_section(corpus, level, scratch);
        std::cout << (g_failed == 0 ? "PASS" : "FAIL") << " (" << g_failed << " failed)\n";
        return g_failed == 0 ? 0 : 1;
    }
    if (only == "picture_export") {   // with --quest <Quest game data> for the Quest file too
        const auto quest = std::find(argv + 1, argv + argc, std::string_view("--quest"));
        picture_export_section(corpus, level, scratch, quest < argv + argc - 1 ? fs::path(quest[1]) : fs::path());
        std::cout << (g_failed == 0 ? "PASS" : "FAIL") << " (" << g_failed << " failed)\n";
        return g_failed == 0 ? 0 : 1;
    }
    if (only == "plain_colour") {   // with --quest <Quest game data> for the Quest file too
        const auto quest = std::find(argv + 1, argv + argc, std::string_view("--quest"));
        plain_colour_section(corpus, level, scratch, quest < argv + argc - 1 ? fs::path(quest[1]) : fs::path());
        std::cout << (g_failed == 0 ? "PASS" : "FAIL") << " (" << g_failed << " failed)\n";
        return g_failed == 0 ? 0 : 1;
    }
    if (only == "worn") {
        worn_targets_section(corpus, level, fixtures);
        std::cout << (g_failed == 0 ? "PASS" : "FAIL") << " (" << g_failed << " failed)\n";
        return g_failed == 0 ? 0 : 1;
    }
    if (!only.empty()) {
        std::cerr << "--only takes lightmap_page or material_picker\n";
        return 64;
    }

    std::cout << "== A. orientation\n";
    orientation_case("triaxial.glb", fixtures / "triaxial.glb", importers::UpAxis::Z, true);
    orientation_case("triaxial_separate.gltf", fixtures / "triaxial_separate.gltf", importers::UpAxis::Z, true);
    orientation_case("triaxial_zup.obj (Z up, the default)", fixtures / "triaxial_zup.obj", importers::UpAxis::Z, true);
    orientation_case("triaxial_yup.obj (Y up)", fixtures / "triaxial_yup.obj", importers::UpAxis::Y, true);
    orientation_case("CONTROL triaxial_zup.obj read as Y up", fixtures / "triaxial_zup.obj", importers::UpAxis::Y, false);

    if (const std::optional<fs::path> blender = importers::find_blender()) {
        std::cout << "     Blender: " << blender->string() << "\n";
        const fs::path blend = scratch / "triaxial.blend";
        fs::remove(blend);
        if (make_blend(*blender, fixtures / "triaxial_zup.obj", blend, scratch)) {
            const auto start = std::chrono::steady_clock::now();
            orientation_case("triaxial.blend via headless Blender", blend, importers::UpAxis::Y, true, scratch);
            const std::chrono::duration<double> s = std::chrono::steady_clock::now() - start;
            std::cout << "     .blend import took " << s.count() << " s\n";
        } else {
            check(false, "Blender made the .blend fixture (see make_blend.log)");
        }
        importers::ModelImportOptions missing;
        missing.file = blend;
        missing.blender = scratch / "no_such_blender.exe";
        missing.work_dir = scratch;
        const Result<importers::ImportedModel> refused = importers::import_model(missing);
        check(!refused.has_value() && !refused.diagnostics().empty()
                  && refused.diagnostics().front().code == "IMP.BLEND.LAUNCH",
              "CONTROL an unusable Blender refuses with a plain message, not a crash");
    } else {
        std::cout << "SKIP .blend: no Blender on this PC\n";
        const Result<importers::ImportedModel> refused = load(fixtures / "triaxial.glb");
        check(refused.has_value(), "GLB still imports without Blender");
    }

    std::cout << "== M3b. materials and textures, the material picker\n";
    material_section(corpus, level, scratch, fixtures);
    imported_pick_section(corpus, level, fixtures);
    std::cout << "== the Material tab's stock list: names and pictures\n";
    material_picker_section(corpus, level, scratch);
    std::cout << "== textured model without UV area\n";
    no_uv_area_section(corpus, level, fixtures);
    std::cout << "== project saved with material-less imports\n";
    old_project_section(corpus, level, scratch, fixtures);
    std::cout << "== BK4b. project saved without lightmap UVs\n";
    lightmap_uv_section(corpus, level, scratch, fixtures);
    std::cout << "== project saved with imports on lightmap page 0\n";
    lightmap_page_section(corpus, level, scratch, fixtures);

    std::cout << "== B. 100k-triangle GLB\n";
    const fs::path grid = scratch / "grid_100k.glb";
    write_grid_glb(grid, 224);
    std::vector<double> runs;
    Result<importers::ImportedModel> big = load(grid);
    for (int run = 0; run < 3 && big.has_value(); ++run) {
        const auto start = std::chrono::steady_clock::now();
        big = load(grid);
        const bool encoded = big.has_value() && encode_all(big.value());
        const std::chrono::duration<double, std::milli> ms = std::chrono::steady_clock::now() - start;
        if (!encoded) break;
        runs.push_back(ms.count());
    }
    if (!big.has_value() || runs.size() != 3) {
        print_diags(std::vector<Diagnostic>(big.diagnostics().begin(), big.diagnostics().end()));
        check(false, "the 100k GLB imports and every part encodes");
    } else {
        std::sort(runs.begin(), runs.end());
        const importers::ImportedModel& m = big.value();
        std::cout << "BENCH import_100k_glb median=" << runs[1] << " ms max=" << runs[2] << " triangles=" << m.triangles
                  << " vertices=" << m.vertices << " parts=" << m.parts.size() << " (read + bake + split + encode)\n";
        bool parts_fit = true;
        for (const model::MeshBody& p : m.parts) parts_fit = parts_fit && p.positions.size() <= importers::kMaxPartVertices;
        check(m.triangles == 100352 && m.parts.size() > 1 && parts_fit, "every part fits a 16-bit index buffer");
        // Timed for the record: the editor defers the unwrap, and the gate below times that import.
    }

    // The editor's import: it returns before the lightmap unwrap, which finishes on its own thread.
    importers::ModelImportOptions deferred;
    deferred.file = grid;
    deferred.defer_lightmap_uv = true;
    std::vector<double> quick;
    std::optional<importers::ImportedModel> late;
    double finish_ms = 0;
    for (int run = 0; run < 3; ++run) {
        const auto start = std::chrono::steady_clock::now();
        Result<importers::ImportedModel> r = importers::import_model(deferred);
        quick.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
        if (!r.has_value()) break;
        if (run == 2) {
            late = std::move(r.value());
            const auto wait_from = std::chrono::steady_clock::now();
            if (!importers::finish_lightmap_uv(*late)) late.reset();
            finish_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - wait_from).count();
        }
    }
    std::sort(quick.begin(), quick.end());
    if (quick.size() == 3) {
        std::cout << "BENCH import_100k_glb_deferred median=" << quick[1] << " ms max=" << quick[2] << " ms; unwrap finished "
                  << finish_ms << " ms after import returned\n";
    }
    check(quick.size() == 3 && quick[2] <= 2000.0, "100k-tri GLB with the unwrap deferred returns <= 2 s (slowest of 3)");
    check(late.has_value() && big.has_value() && same_import_bytes(*late, big.value()) && encode_all(*late),
          "the deferred unwrap's parts are byte-equal to the in-line import's (" + std::to_string(late ? late->parts.size() : 0)
              + " parts) and encode");
    {
        importers::ModelImportOptions small;
        small.file = fixtures / "triaxial.glb";
        Result<importers::ImportedModel> in_line = importers::import_model(small);
        small.defer_lightmap_uv = true;
        Result<importers::ImportedModel> later = importers::import_model(small);
        const bool finished = later.has_value() && importers::finish_lightmap_uv(later.value());
        check(finished && in_line.has_value() && same_import_bytes(later.value(), in_line.value()) && in_line.value().has_lightmap_uv,
              "triaxial.glb: the deferred unwrap is byte-equal to the in-line import's ("
                  + std::to_string(in_line.has_value() ? in_line.value().parts.size() : 0) + " part, with materials)");
    }

    // Cancelled mid-unwrap: finish reports it at once and the model keeps its preview parts.
    Result<importers::ImportedModel> dropped = importers::import_model(deferred);
    if (dropped.has_value()) {
        const std::size_t preview_parts = dropped.value().parts.size();
        const auto cancel_at = std::chrono::steady_clock::now();
        importers::cancel_lightmap_uv(dropped.value());
        const bool finished = importers::finish_lightmap_uv(dropped.value());
        const double cancel_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - cancel_at).count();
        std::cout << "BENCH unwrap_cancel " << cancel_ms << " ms\n";
        check(!finished && cancel_ms < 500.0 && dropped.value().parts.size() == preview_parts && !dropped.value().has_lightmap_uv,
              "a cancelled unwrap stops within 0.5 s (" + std::to_string(cancel_ms) + " ms) and leaves the preview model unchanged");
    }
    {
        // Dropping the model mid-unwrap cancels and joins its thread.
        Result<importers::ImportedModel> abandoned = importers::import_model(deferred);
        const auto drop_at = std::chrono::steady_clock::now();
        abandoned = Result<importers::ImportedModel>(importers::ImportedModel{});
        const double drop_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - drop_at).count();
        check(drop_ms < 500.0, "dropping a model mid-unwrap returns within 0.5 s (" + std::to_string(drop_ms) + " ms)");
    }

    std::cout << "== BK4b. the unplaced import while its unwrap runs\n";
    if (fs::is_directory(corpus) && big.has_value()) pending_import_section(corpus, level, fixtures, grid, big.value());

    std::cout << "== C. place into a level\n";
    if (fs::is_directory(corpus) && big.has_value()) {
        level_section(corpus, level, scratch, big.value());
    } else {
        std::cout << "SKIP level section: no corpus at " << corpus.string() << "\n";
    }

    std::cout << (g_failed == 0 ? "PASS" : "FAIL") << " (" << g_failed << " failed)\n";
    return g_failed == 0 ? 0 : 1;
}
