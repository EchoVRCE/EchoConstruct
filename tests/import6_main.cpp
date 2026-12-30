// W6-IMPORT: a missing texture gets a stand-in, a broken part is left out, and a changed source file is noticed by
// OS notifications (debounced, re-armed on the watch key, never polled). CPU only.
//   import6_tests --scratch <dir> [--import-heals-off] [--watch6-mutant no-debounce|no-rearm|poll|drop-always]
//                 [--import6-mutant quote-only|zone-refuse] [--corpus <dir> --roster <tsv>]
//   gltf.uri_missing.stand_in      a glTF naming a missing texture imports, untextured, with IMP.GLTF.IMAGE_MISSING.
//                                  Must-fail: --import-heals-off.
//   gltf.bad_primitive.skipped     a mesh whose accessor does not exist is left out; the good one imports.
//   gltf.skinned.fixed_shape       a mesh on a skeleton imports as a fixed shape in the pose of the file's joints.
//   obj.no_mtllib.plain            usemtl with no material file: a plain material of that name, with a Warning.
//   material.tile.drops            the material of a Library tile goes on a part, as one undo step, or a reason is given.
//   material.preset.glows_evenly   (with --corpus) Glowing and Light panel start with a white glow map; one's own stays.
//   material.tile.on_part          a Library tile and a material's card dragged onto a part's material arrive there.
//   reimport.summary.subject_first a note is matched by Diagnostic::subject before its quoted text (C-O1).
//                                  Must-fail: --import6-mutant quote-only.
//   watch.change_offers_reimport   a write to a watched file comes back as one change naming its owners.
//   watch.debounce_once            three quick writes are one change. Must-fail: no-debounce.
//   watch.rearms_on_generation     a moved key re-arms: the old folder's handle closes, the new one opens.
//                                  Must-fail: no-rearm.
//   watch.rearms_on_locate         a note (C-I3) re-arms with the key unchanged, and the located file is watched.
//   watch.no_poll                  an idle watcher stats no file. Must-fail: poll.
//   source.always_survives_save    auto_reimport round-trips through write/read_import_sources; absent reads false.
//                                  Must-fail: drop-always.
//   ih.zone_shape.tidied           (with --corpus) a sound zone with an unscaled side and a wrong box is tidied with
//                                  IH.ZONE_TIDIED, as one undo step; a three-sided zone is still refused.
//                                  Must-fail: --import6-mutant zone-refuse.
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <echo/foundation/work_counters.hpp>
#include <echo/importers/model_import.hpp>
#include <echo/importers/source_watcher.hpp>
#include <echo/importers/stock_level.hpp>
#include <echo/codecs/sound_volumes.hpp>
#include <echo/document-model/command_stack.hpp>
#include <echo/document-model/document.hpp>
#include <echo/persistence/inherited.hpp>
#include <echo/persistence/project.hpp>
#include <ui/project_assets.hpp>
#include <ui/controller.hpp>
#include <ui/material_presets.hpp>
#include "../src/shell-ui/app/import_result.cpp"
#define ECHO_MATERIAL_DROP_CORE_ONLY
#include "../src/shell-ui/app/material_drop.cpp"
#include "scratch_dir.hpp"
#include "scratch_guard.hpp"

using namespace echo;
namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {

int g_failures = 0;

struct Check {
    const char* name;
    bool        ok{true};
    std::string why;
    void need(bool condition, const std::string& what) {
        if (condition || !ok) return;
        ok = false;
        why = what;
    }
    ~Check() {
        if (ok) {
            std::printf("PASS %s\n", name);
        } else {
            std::printf("FAIL %s: %s\n", name, why.c_str());
            ++g_failures;
        }
        std::fflush(stdout);
    }
};

void write_text(const fs::path& file, const std::string& text) {
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out << text;
}

std::string base64(const std::vector<unsigned char>& bytes) {
    static constexpr char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    for (std::size_t i = 0; i < bytes.size(); i += 3) {
        const unsigned v = (bytes[i] << 16) | ((i + 1 < bytes.size() ? bytes[i + 1] : 0) << 8) | (i + 2 < bytes.size() ? bytes[i + 2] : 0);
        out += kAlphabet[(v >> 18) & 63];
        out += kAlphabet[(v >> 12) & 63];
        out += i + 1 < bytes.size() ? kAlphabet[(v >> 6) & 63] : '=';
        out += i + 2 < bytes.size() ? kAlphabet[v & 63] : '=';
    }
    return out;
}

// One triangle: positions (36 bytes) then TEXCOORD_0 (24 bytes), as a base64 data URI.
std::string triangle_buffer() {
    const float data[] = {0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 1};
    std::vector<unsigned char> bytes(sizeof data);
    std::memcpy(bytes.data(), data, sizeof data);
    return "data:application/octet-stream;base64," + base64(bytes);
}

std::string triangle_gltf(const std::string& extra_meshes, const std::string& extra_nodes, const std::string& material_and_images) {
    return R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0)" + extra_nodes + R"(]}],)"
           R"("buffers":[{"byteLength":60,"uri":")" + triangle_buffer() + R"("}],)"
           R"("bufferViews":[{"buffer":0,"byteOffset":0,"byteLength":36},{"buffer":0,"byteOffset":36,"byteLength":24}],)"
           R"("accessors":[{"bufferView":0,"componentType":5126,"count":3,"type":"VEC3","min":[0,0,0],"max":[1,1,0]},)"
           R"({"bufferView":1,"componentType":5126,"count":3,"type":"VEC2"}],)"
           R"("meshes":[{"name":"Good","primitives":[{"attributes":{"POSITION":0,"TEXCOORD_0":1},"material":0}]})" + extra_meshes + "],"
           R"("nodes":[{"name":"Good","mesh":0})" + (extra_nodes.empty() ? std::string() : R"(,{"name":"Bad","mesh":1})") + "],"
           + material_and_images + "}";
}

bool has_code(std::span<const Diagnostic> diags, std::string_view code, Severity severity) {
    return std::any_of(diags.begin(), diags.end(), [&](const Diagnostic& d) { return d.code == code && d.severity == severity; });
}

const Diagnostic* find_code(std::span<const Diagnostic> diags, std::string_view code) {
    for (const Diagnostic& d : diags) {
        if (d.code == code) return &d;
    }
    return nullptr;
}

Result<importers::ImportedModel> import_file(const fs::path& file) {
    importers::ModelImportOptions options;
    options.file = file;
    options.defer_lightmap_uv = true;
    return importers::import_model(options);
}

void uri_missing_stand_in(const fs::path& dir) {
    Check check{"gltf.uri_missing.stand_in"};
    const fs::path file = dir / "crate.gltf";
    write_text(file, triangle_gltf("", "",
                                   R"("materials":[{"name":"Wood","pbrMetallicRoughness":{"baseColorTexture":{"index":0}}}],)"
                                   R"("textures":[{"source":0}],"images":[{"name":"wood","uri":"wood.png"}])"));
    const Result<importers::ImportedModel> model = import_file(file);
    check.need(model.has_value(), "the import refused: " + (model.diagnostics().empty() ? std::string("no reason")
                                                                                         : model.diagnostics().front().code + " " + model.diagnostics().front().message));
    if (!model.has_value()) return;
    const Diagnostic* missing = find_code(model.diagnostics(), "IMP.GLTF.IMAGE_MISSING");
    check.need(missing != nullptr && missing->severity == Severity::Warning, "no IMP.GLTF.IMAGE_MISSING Warning");
    check.need(missing != nullptr && missing->message.find("'wood.png'") != std::string::npos
                   && missing->message.find("grey stand-in") != std::string::npos && missing->message.find("Reimport") != std::string::npos,
               "the Warning does not name wood.png, the stand-in and Reimport: " + (missing ? missing->message : std::string()));
    check.need(!has_code(model.diagnostics(), "IMP.GLTF.URI_MISSING", Severity::Blocking), "the URI_MISSING refusal is still listed");
    check.need(model.value().materials.size() == 1 && model.value().materials[0].file.texture_missing,
               "the material is not marked texture_missing (the stand-in)");
}

void bad_primitive_skipped(const fs::path& dir) {
    Check check{"gltf.bad_primitive.skipped"};
    const fs::path file = dir / "two_parts.gltf";
    write_text(file, triangle_gltf(R"(,{"name":"Bad","primitives":[{"attributes":{"POSITION":99}}]})", ",1",
                                   R"("materials":[{"name":"Plain"}])"));
    const Result<importers::ImportedModel> model = import_file(file);
    check.need(model.has_value(), "the import refused the whole file for one bad mesh");
    if (!model.has_value()) return;
    check.need(has_code(model.diagnostics(), "IMP.GLTF.PART_SKIPPED", Severity::Warning), "no IMP.GLTF.PART_SKIPPED Warning");
    check.need(model.value().parts.size() == 1, "expected the one good part, got " + std::to_string(model.value().parts.size()));
}

void skinned_fixed_shape(const fs::path& dir) {
    Check check{"gltf.skinned.fixed_shape"};
    const float positions[9] = {0, 0, 0, 1, 0, 0, 0, 1, 0};
    const unsigned char joints[12] = {0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0};
    const float weights[12] = {1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0};
    std::vector<unsigned char> bytes(sizeof positions + sizeof joints + sizeof weights);
    std::memcpy(bytes.data(), positions, sizeof positions);
    std::memcpy(bytes.data() + 36, joints, sizeof joints);
    std::memcpy(bytes.data() + 48, weights, sizeof weights);
    // The body's own place counts for nothing: Hip and Hand, 2 m and 5 m up, carry its three corners.
    const fs::path file = dir / "skinned.gltf";
    write_text(file, R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0,1]}],)"
                     R"("buffers":[{"byteLength":96,"uri":"data:application/octet-stream;base64,)" + base64(bytes) + R"("}],)"
                     R"("bufferViews":[{"buffer":0,"byteLength":36},{"buffer":0,"byteOffset":36,"byteLength":12},{"buffer":0,"byteOffset":48,"byteLength":48}],)"
                     R"("accessors":[{"bufferView":0,"componentType":5126,"count":3,"type":"VEC3","min":[0,0,0],"max":[1,1,0]},)"
                     R"({"bufferView":1,"componentType":5121,"count":3,"type":"VEC4"},{"bufferView":2,"componentType":5126,"count":3,"type":"VEC4"}],)"
                     R"("meshes":[{"primitives":[{"attributes":{"POSITION":0,"JOINTS_0":1,"WEIGHTS_0":2}}]}],)"
                     R"("nodes":[{"name":"Robot","mesh":0,"skin":0,"translation":[100,0,0]},{"name":"Hip","translation":[0,2,0],"children":[2]},)"
                     R"({"name":"Hand","translation":[0,3,0]}],"skins":[{"joints":[1,2]}]})");
    const Result<importers::ImportedModel> model = import_file(file);
    check.need(model.has_value(), "a model on a skeleton was refused");
    if (!model.has_value()) return;
    const Diagnostic* note = find_code(model.diagnostics(), "IMP.GLTF.SKIN_FIXED");
    check.need(note != nullptr && note->message.find("'Robot'") != std::string::npos, "nothing says that Robot is a fixed shape now");
    const Aabb& box = model.value().bounds;
    const auto  near_to = [](Vec3 a, Vec3 b) { return std::abs(a.x - b.x) + std::abs(a.y - b.y) + std::abs(a.z - b.z) < 1e-3f; };
    check.need(near_to(box.lo, {0, 2, 0}) && near_to(box.hi, {1, 5, 0}),
               "the shape is not in its pose: y " + std::to_string(box.lo.y) + " to " + std::to_string(box.hi.y) + ", x to " + std::to_string(box.hi.x));
}

void obj_no_mtllib_plain(const fs::path& dir) {
    Check check{"obj.no_mtllib.plain"};
    const fs::path file = dir / "plain.obj";
    write_text(file, "v 0 0 0\nv 1 0 0\nv 0 1 0\nusemtl Wood\nf 1 2 3\n");
    const Result<importers::ImportedModel> model = import_file(file);
    check.need(model.has_value(), "the OBJ was refused");
    if (!model.has_value()) return;
    check.need(has_code(model.diagnostics(), "IMP.OBJ.MATERIAL_UNKNOWN", Severity::Warning), "no IMP.OBJ.MATERIAL_UNKNOWN Warning");
    const auto& materials = model.value().materials;
    check.need(std::any_of(materials.begin(), materials.end(), [](const importers::ImportedMaterial& m) { return m.name == "Wood"; }),
               "no plain material named Wood");
}

// A Library tile hands over a material's id alone, from a drag or a click. It once went through a drag payload made by
// hand, which ImGui's checks take for none at all: nothing happened, and nothing was said.
void material_tile_drops(const fs::path& dir, const fs::path& corpus) {
    Check check{"material.tile.drops"};
    const fs::path file = dir / "two_parts.obj";
    write_text(file, "v 0 0 0\nv 1 0 0\nv 0 1 0\nv 1 1 0\nusemtl Wood\nf 1 2 3\nusemtl Steel\nf 2 4 3\n");
    const Result<importers::ImportedModel> read = import_file(file);
    ui::EditorController                   c;
    const fs::path                         source(ECHO_SOURCE_DIR), names = source / "recon" / "name_recovery";
    ui::HeadlessOptions                    options;
    options.corpus = corpus;
    options.roster = source / "registry" / "level_roster.tsv";
    options.symbol_pool = names / "symbol_pool.txt";
    options.level_names = names / "level_names.json";
    ui::load_headless_sources(c.session(), options);
    if (!read.has_value() || !c.open_stock_level(corpus, "mpl_arena_a").ok()) return check.need(false, "no level or no model");
    const importers::ImportedModel& m = read.value();
    const Status placed = c.place_imported_model("two_parts", m.parts, m.part_bounds, {}, {m.textures, m.materials, m.part_submesh_materials});
    if (!placed.ok()) return check.need(false, "the model is not placed: " + placed.diagnostics().front().message);
    const ActorId object = c.document().actors.back().id;
    const auto    worn = [&](std::size_t part) { return c.prop_material_slots(object).at(part).material; };
    if (c.prop_material_slots(object).size() != 2) return check.need(false, "the model has no two parts");
    const u64 wood = worn(0), steel = worn(1);
    ui::AssignTarget first_part;
    first_part.prop = object;
    first_part.slot = 0;
    std::optional<ResourceId> tile;   // a copy of a game material that fits the first part
    for (const auto& game : c.level_materials()) {
        if (game.movable_only) continue;
        ui::CreateMaterial copy{.label = "Mine"};
        copy.from.stock = game.material;
        const Result<ResourceId> made = ui::create_material(c, copy);
        if (!made.has_value()) continue;
        if (ui::assignment_fit(c, std::span(&first_part, 1), made.value()).front().fits) {
            tile = made.value();
            break;
        }
        c.undo();
    }
    if (!tile) return check.need(false, "no game material fits the model");

    using Kind = shell::DropOutcome::Kind;
    const std::optional<shell::DroppedMaterial> dropped = shell::dropped_material(c, *tile);
    check.need(dropped.has_value(), "a tile's id is no drop");
    check.need(!shell::dropped_material(c, std::nullopt) && !shell::dropped_material(c, ResourceId{0xFFFFFF}), "a deleted material still drops");
    if (!dropped) return;
    check.need(shell::drop_material(c, object, *dropped, std::nullopt).kind == Kind::ChoosePart, "an unknown part is not asked for");
    const std::size_t        depth = c.session().commands().undo_depth();
    const shell::DropOutcome taken = shell::drop_material(c, object, *dropped, 0);
    check.need(taken.kind == Kind::Assigned && worn(0) == dropped->key, "the part did not take it: " + taken.message);
    check.need(c.session().commands().undo_depth() == depth + 1, "a drop is not one undo step");
    const shell::DropOutcome same = shell::drop_material(c, object, *dropped, 0);
    check.need(same.kind == Kind::Unchanged && !same.message.empty(), "a part that has the material already gives no reason");
    c.undo();
    check.need(worn(0) == wood && worn(1) == steel, "undo does not bring the part's own back");

    // A picture on that part: as its own material's picture, and the other part keeps its look.
    shell::drop_material(c, object, *dropped, 0);
    const fs::path picture = dir / "picture.tga";
    write_text(picture, std::string("\0\0\2\0\0\0\0\0\0\0\0\0\2\0\2\0\x18\0", 18) + std::string(12, '\x40'));
    const std::array<ActorId, 1>                objects{object};
    const Result<std::vector<ui::PicturePlace>> places = ui::picture_places(c, objects, 0u);
    if (!places.has_value() || places.value().size() != 1) return check.need(false, "the part shows no picture");
    const ui::PicturePlace&                      place = places.value().front();
    Result<ui::EditorController::SlotImport>     image = ui::EditorController::import_slot_file(picture, place.format, place.role, place.census);
    if (!image.has_value()) return check.need(false, "the picture is not read: " + image.diagnostics().front().message);
    std::vector<ui::EditorController::SlotImport> pictures;
    pictures.push_back(std::move(image.value()));
    const std::size_t before = c.session().commands().undo_depth();
    const Status      put = ui::put_picture(c, objects, places.value(), std::move(pictures), "Change the picture");
    const auto        shown = ui::picture_places(c, objects, 0u);
    check.need(put.ok() && shown.has_value() && shown.value().front().picture != place.picture && worn(1) == steel, "the picture is not on the part");
    check.need(c.session().commands().undo_depth() == before + 1, "a picture is not one undo step");
    c.undo();
    check.need(ui::picture_places(c, objects, 0u).value().front().picture == place.picture, "undo does not bring the old picture back");
}

// The presets that glow start from a game material, whose glow map is drawn for one part: a small sign on a blank map
// landed on a black corner of it. In the level the blank maps are built on and in one with other glowing materials.
void glowing_presets_even(const fs::path& corpus) {
    Check check{"material.preset.glows_evenly"};
    const fs::path source(ECHO_SOURCE_DIR), names = source / "recon" / "name_recovery";
    for (const char* level : {"mpl_combat_dyson", "mpl_arena_a"}) {
        ui::EditorController c;
        ui::HeadlessOptions  options;
        options.corpus = corpus;
        options.roster = source / "registry" / "level_roster.tsv";
        options.symbol_pool = names / "symbol_pool.txt";
        options.level_names = names / "level_names.json";
        ui::load_headless_sources(c.session(), options);
        if (!c.open_stock_level(corpus, level).ok()) return check.need(false, std::string(level) + " does not open");
        for (int i = 0; i < 600 && ui::capability_index(c) == nullptr; ++i) std::this_thread::sleep_for(100ms);
        // The glow map a material draws: its key and its darkest value, 1 being white.
        const auto glow_map = [&](ResourceId id) {
            std::pair<u64, float> map{0, 0.f};
            const Result<ui::MaterialGraph> graph = ui::material_graph(c, id);
            if (!graph.has_value()) return map;
            for (const ui::Socket& s : graph.value().sockets) {
                if (s.kind != ui::SocketKind::Texture || s.role != codecs::InputRole::Emissive) continue;
                const auto slot = c.material_slot({graph.value().summary.key, id}, Symbol64{s.id.key()->value});
                if (!slot.has_value()) continue;
                map.first = slot.value().texture;
                const auto pixels = c.decode_texture_mip(map.first, 64);
                if (!pixels.has_value()) continue;
                map.second = 1.f;
                const std::vector<float>& rgba = pixels.value().rgba;
                for (std::size_t p = 0; p + 3 < rgba.size(); p += 4) map.second = std::min({map.second, rgba[p], rgba[p + 1], rgba[p + 2]});
            }
            return map;
        };
        for (const char* token : {"glowing", "light_panel"}) {
            const std::string        where = std::string(token) + " in " + level;
            const std::size_t        depth = c.session().commands().undo_depth();
            const Result<ResourceId> made = ui::create_from_preset(c, *ui::find_preset(token), "Sign");
            if (!made.has_value()) return check.need(false, where + ": " + made.diagnostics().front().message);
            const auto [key, darkest] = glow_map(made.value());
            check.need(darkest > 0.99f, where + " has dark places in its glow map: " + std::to_string(darkest));
            check.need(c.session().commands().undo_depth() == depth + 1, where + " is not one undo step");
        }

        // A glow map of the maker's own stays when a preset is put on the material.
        const Result<ResourceId> own = ui::create_from_preset(c, *ui::find_preset("glowing"), "Own picture");
        const std::vector<u64>   pictures = c.map_textures(codecs::InputRole::Albedo);
        if (!own.has_value() || pictures.empty()) return check.need(false, "no material or picture to try");
        const Result<ui::MaterialGraph> graph = ui::material_graph(c, own.value());
        for (const ui::Socket& s : graph.value().sockets) {
            if (s.kind != ui::SocketKind::Texture || s.role != codecs::InputRole::Emissive) continue;
            check.need(c.use_map_texture({graph.value().summary.key, own.value()}, codecs::EditScope::Everywhere, Symbol64{s.id.key()->value}, pictures.front()).ok(),
                       "the glow map does not take a picture");
        }
        const u64 before = glow_map(own.value()).first;
        check.need(ui::apply_preset(c, own.value(), *ui::find_preset("light_panel"), false).ok(), "the preset is refused");
        check.need(glow_map(own.value()).first == before, "the preset takes away a glow map of the maker's own");
    }
}

// What a part's material gets when a drag with this payload is let go on it, through ImGui's own frames.
std::string let_go_on_part(const char* type) {
    std::string got;
    const auto  frame = [&](ImVec2 mouse, bool down) {
        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = {400, 400};
        io.DeltaTime = 1.f / 60.f;
        io.AddMousePosEvent(mouse.x, mouse.y);
        io.AddMouseButtonEvent(0, down);
        ImGui::NewFrame();
        ImGui::SetNextWindowPos({0, 0});
        ImGui::SetNextWindowSize({400, 400});
        ImGui::Begin("drag", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove);
        ImGui::SetCursorScreenPos({10, 10});
        ImGui::InvisibleButton("tile", {80, 80});
        if (ImGui::BeginDragDropSource()) {
            const u64 key = 7;
            ImGui::SetDragDropPayload(type, &key, sizeof key);
            ImGui::EndDragDropSource();
        }
        ImGui::SetCursorScreenPos({10, 200});
        ImGui::InvisibleButton("part", {200, 80});
        if (ImGui::BeginDragDropTarget()) {
            if (const ImGuiPayload* dropped = shell::accept_part_drop()) got = dropped->DataType;
            ImGui::EndDragDropTarget();
        }
        ImGui::End();
        ImGui::EndFrame();
    };
    frame({50, 50}, false);
    frame({50, 50}, true);
    frame({80, 80}, true);
    for (int i = 0; i < 3; ++i) frame({100, 240}, true);
    for (int i = 0; i < 2; ++i) frame({100, 240}, false);
    return got;
}

void material_tile_on_part() {
    Check check{"material.tile.on_part"};
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui::GetIO().IniFilename = nullptr;
    unsigned char* pixels{};
    int            width{}, height{};
    ImGui::GetIO().Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
    check.need(let_go_on_part(shell::kCustomMaterialPayload) == shell::kCustomMaterialPayload, "a material's card is not taken");
    check.need(let_go_on_part(shell::kTilePayload) == shell::kTilePayload, "a Library tile let go on a part does nothing");
    check.need(let_go_on_part("EC_OTHER").empty(), "a part takes a drag that is no look");
    ImGui::DestroyContext();
}

void summary_subject_first() {
    Check check{"reimport.summary.subject_first"};
    std::vector<importers::ImportedMaterial> materials(2);
    materials[0].name = "Wood";
    materials[1].name = "Metal";
    // OBJECTS' notes carry the material as the subject and need not quote it; an older note quotes it and has none.
    Status placed(std::vector<Diagnostic>{
        {Severity::Warning, "UI.IMPORT.NO_FAMILY", "No shaderset in this level can take a base colour texture.", "Wood", {}},
        {Severity::Info, "UI.IMPORT.NORMAL_SCALE", "'Metal' normal map scaled to the family's range.", {}, {}},
    });
    const shell::ImportResult r = shell::summarize_import("Crate", materials, false, placed, {});
    check.need(r.materials.size() == 2, "expected 2 material rows");
    if (r.materials.size() != 2) return;
    check.need(r.materials[0].outcome == shell::MaterialOutcome::NoFamily, "the subject-only note was not matched to Wood");
    check.need(r.materials[1].outcome != shell::MaterialOutcome::NoFamily && r.materials[1].normal_scaled,
               "the quoted note with no subject was not matched to Metal");
}

template <class Pred> bool wait_for(Pred pred, std::chrono::milliseconds limit) {
    const auto until = std::chrono::steady_clock::now() + limit;
    while (!pred()) {
        if (std::chrono::steady_clock::now() > until) return false;
        std::this_thread::sleep_for(20ms);
    }
    return true;
}

bool same_folder(const fs::path& a, const fs::path& b) {
    std::error_code ec;
    return fs::equivalent(a, b, ec);
}

void change_offers_reimport(const fs::path& dir) {
    Check check{"watch.change_offers_reimport"};
    const fs::path file = dir / "w1" / "wood_crate.glb";
    fs::create_directories(file.parent_path());
    write_text(file, "v1");
    write_text(dir / "w1" / "notes.txt", "x");
    importers::SourceWatcher watcher(100ms);
    watcher.watch({{7, file}, {9, file}});
    check.need(watcher.armed_folders().size() == 1, "the folder was not armed");
    write_text(dir / "w1" / "notes.txt", "y");   // not watched: dropped on the worker
    write_text(file, "v2");
    check.need(wait_for([&] { return watcher.pending(); }, 3s), "no change arrived within 3 s");
    std::this_thread::sleep_for(300ms);
    const std::vector<importers::FileChange> changes = watcher.take_changes();
    check.need(changes.size() == 1, "expected one change, got " + std::to_string(changes.size()));
    if (changes.size() != 1) return;
    check.need(changes[0].file.filename() == "wood_crate.glb" && !changes[0].gone, "the change does not name wood_crate.glb");
    check.need(changes[0].ids == std::vector<u64>{7, 9}, "the change does not name both models from the one file");
}

void debounce_once(const fs::path& dir) {
    Check check{"watch.debounce_once"};
    const fs::path file = dir / "w2" / "barrel.glb";
    fs::create_directories(file.parent_path());
    write_text(file, "v1");
    importers::SourceWatcher watcher(500ms);
    watcher.watch({{3, file}});
    check.need(watcher.armed_folders().size() == 1, "the folder was not armed");
    for (int i = 0; i < 3; ++i) {
        write_text(file, "v" + std::to_string(i + 2) + std::string(static_cast<std::size_t>(100 * (i + 1)), 'x'));
        std::this_thread::sleep_for(60ms);
    }
    check.need(wait_for([&] { return watcher.pending(); }, 3s), "no change arrived within 3 s");
    std::this_thread::sleep_for(800ms);
    const std::size_t n = watcher.take_changes().size();
    check.need(n == 1, "three quick writes made " + std::to_string(n) + " changes");
}

void rearms_on_generation(const fs::path& dir) {
    Check check{"watch.rearms_on_generation"};
    const fs::path a = dir / "w3a" / "a.glb";
    const fs::path b = dir / "w3b" / "b.glb";
    fs::create_directories(a.parent_path());
    fs::create_directories(b.parent_path());
    write_text(a, "a");
    write_text(b, "b");
    importers::SourceWatcher watcher(100ms);
    importers::RearmGate gate;
    std::array<u64, 3> key{1, 1, 1};
    if (gate.due(key, false)) watcher.watch({{1, a}});
    std::vector<fs::path> armed = watcher.armed_folders();
    check.need(armed.size() == 1 && same_folder(armed[0], a.parent_path()), "the first project's folder was not armed");
    check.need(!gate.due(key, false), "an unchanged key re-armed");
    key[0] = 2;   // another project opened: the session generation moved
    if (gate.due(key, false)) watcher.watch({{2, b}});
    armed = watcher.armed_folders();
    check.need(armed.size() == 1 && same_folder(armed[0], b.parent_path()),
               "after the key moved the armed folders are not just the new project's");
    write_text(a, "a2");
    std::this_thread::sleep_for(400ms);
    check.need(watcher.take_changes().empty(), "the old project's folder still reports changes");
}

void rearms_on_locate(const fs::path& dir) {
    Check check{"watch.rearms_on_locate"};
    const fs::path old_file = dir / "w4old" / "crate.glb";
    const fs::path located = dir / "w4new" / "crate_v2.glb";
    fs::create_directories(old_file.parent_path());
    fs::create_directories(located.parent_path());
    write_text(located, "v1");
    importers::SourceWatcher watcher(100ms);
    importers::RearmGate gate;
    const std::array<u64, 3> key{5, 5, 5};
    if (gate.due(key, false)) watcher.watch({{4, old_file}});
    // Locate source publishes no edit when its reimport fails: only note_import_sources_changed says so (C-I3).
    check.need(gate.due(key, true), "a note with an unchanged key did not re-arm");
    watcher.watch({{4, located}});
    const std::vector<fs::path> armed = watcher.armed_folders();
    check.need(std::any_of(armed.begin(), armed.end(), [&](const fs::path& f) { return same_folder(f, located.parent_path()); }),
               "the located file's folder was not armed");
    write_text(located, "v2");
    check.need(wait_for([&] { return watcher.pending(); }, 3s), "a change to the located file was not seen");
}

void no_poll(const fs::path& dir) {
    Check check{"watch.no_poll"};
    const fs::path file = dir / "w5" / "idle.glb";
    fs::create_directories(file.parent_path());
    write_text(file, "v1");
    importers::SourceWatcher watcher;
    watcher.watch({{6, file}});
    (void)watcher.armed_folders();
    std::this_thread::sleep_for(450ms);
    check.need(watcher.file_stats() == 0, "an idle watcher stat'ed files " + std::to_string(watcher.file_stats()) + " times");
    check.need(!watcher.pending(), "an idle watcher reported a change");
}

void always_survives_save(const fs::path& dir) {
    Check check{"source.always_survives_save"};
    const fs::path project = dir / "always" / "map.ecproj";
    fs::create_directories(project.parent_path());
    ui::ImportSources sources(2);
    sources[0].name = "crate";
    sources[0].origin.file = dir / "crate.glb";
    sources[0].meshes = {0x11};
    sources[0].auto_reimport = true;
    sources[1].name = "barrel";
    sources[1].origin.file = dir / "barrel.glb";
    sources[1].meshes = {0x22};
    check.need(ui::write_import_sources(project, sources), "write_import_sources failed");
    const ui::ImportSources back = ui::read_import_sources(project);
    check.need(back.size() == 2, "expected 2 records back, got " + std::to_string(back.size()));
    if (back.size() != 2) return;
    check.need(back[0].auto_reimport, "Always for crate did not survive a save and reload");
    check.need(!back[1].auto_reimport, "barrel reads Always although it was never set (an old record reads false)");
    check.need(ui::find_import_source(back, ui::import_source_id("crate")) == &back[0], "the record is not found by its id");
}

std::string roster_parent(const fs::path& roster, std::string_view level) {
    std::ifstream in(roster);
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line.starts_with('#')) continue;
        std::vector<std::string> cols;
        std::stringstream ss(line);
        for (std::string col; std::getline(ss, col, '\t');) cols.push_back(col);
        if (cols.size() > 3 && cols[1] == level) return cols[3];
    }
    return {};
}

void zone_shape_tidied(const fs::path& corpus, const fs::path& roster) {
    Check c{"ih.zone_shape.tidied"};
    constexpr const char* kLevel = "mpl_combat_dyson";   // a stock level with sound zones (audio_parts_tests uses it)
    const std::string parent = roster_parent(roster, kLevel);
    auto doc = std::make_unique<model::Document>();
    model::CommandStack stack(*doc);
    stack.editor().set_level_name(kLevel);
    doc->identity.parent = IdentityFactory::mint(parent);
    const Result<importers::ImportReport> imported = importers::import_stock_level(*doc, stack, {corpus, kLevel, parent});
    stack.take_deltas();
    c.need(imported.has_value(), std::string(kLevel) + " imports");
    const std::optional<codecs::SoundVolumesData> stock = persist::sound_zones(*doc);
    c.need(stock && !stock->volumes.empty() && !stock->volumes.front().hulls.empty(), "the level's zones decode");
    if (!c.ok) return;

    codecs::SoundVolumesData edited = *stock;
    codecs::SoundVolumeHull& hull = edited.volumes.front().hulls.front();
    hull.planes.front()[3] += 0.5f;                // one side moved out half a metre: a real edit
    for (f32& v : hull.planes.front()) v *= 2.f;   // and written not unit length
    hull.bounds.max.x += 1.f;                      // and a box wider than the shape
    c.need(!codecs::sound_hull_law(hull).empty(), "the edited hull breaks a law before the command");
    Result<persist::AuthoredCommand> authored = persist::author_sound_zones(*doc, edited, "Edit Sound Zones");
    c.need(authored.has_value(), "the off-shape zone is accepted, not refused");
    c.need(has_code(authored.diagnostics(), "IH.ZONE_TIDIED", Severity::Info), "the tidy says so (IH.ZONE_TIDIED)");
    if (!c.ok) return;
    const std::size_t depth = stack.undo_depth();
    stack.apply(std::move(authored.value().command));
    c.need(stack.undo_depth() == depth + 1, "the tidied edit is one undo step");
    const std::optional<codecs::SoundVolumesData> stored = persist::sound_zones(*doc);
    c.need(stored && !stored->volumes.empty() && !stored->volumes.front().hulls.empty()
               && codecs::sound_hull_law(stored->volumes.front().hulls.front()).empty(),
           "the stored zone keeps the hull laws");
    c.need(stack.undo() && persist::sound_zones(*doc) && persist::sound_zones(*doc)->volumes.front().hulls.front().planes
                                                              == stock->volumes.front().hulls.front().planes,
           "undo brings the stock zone back");

    codecs::SoundVolumesData open = *stock;
    open.volumes.front().hulls.front().planes.resize(3);
    const Result<persist::AuthoredCommand> refused = persist::author_sound_zones(*doc, open, "Edit Sound Zones");
    c.need(!refused.has_value() && has_code(refused.diagnostics(), "IH.ZONE_SHAPE", Severity::Blocking),
           "a three-sided zone still refuses IH.ZONE_SHAPE");
}

}  // namespace

int main(int argc, char** argv) {
    fs::path scratch, corpus, roster;
    std::string watch_mutant;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--scratch") == 0 && i + 1 < argc) {
            scratch = argv[++i];
        } else if (std::strcmp(argv[i], "--import-heals-off") == 0) {
            _putenv_s("ECHO_IMPORT_MUTANT", "refuse");
        } else if (std::strcmp(argv[i], "--watch6-mutant") == 0 && i + 1 < argc) {
            watch_mutant = argv[++i];
        } else if (std::strcmp(argv[i], "--import6-mutant") == 0 && i + 1 < argc && std::strcmp(argv[i + 1], "quote-only") == 0) {
            shell::set_import_result_mutant(shell::ImportResultMutant::QuoteOnly);
            ++i;
        } else if (std::strcmp(argv[i], "--import6-mutant") == 0 && i + 1 < argc && std::strcmp(argv[i + 1], "zone-refuse") == 0) {
            perf::set_mutants("import6_zone_refuse");
            ++i;
        } else if (std::strcmp(argv[i], "--corpus") == 0 && i + 1 < argc) {
            corpus = argv[++i];
        } else if (std::strcmp(argv[i], "--roster") == 0 && i + 1 < argc) {
            roster = argv[++i];
        }
    }
    if (!watch_mutant.empty()) {
        std::replace(watch_mutant.begin(), watch_mutant.end(), '-', '_');
        perf::set_mutants("watch6_" + watch_mutant);
    }
    if (scratch.empty()) scratch = test::make_scratch_dir("import6");
    std::error_code ec;
    if (!echo::test::claim_scratch(scratch, {corpus, roster})) return 2;

    uri_missing_stand_in(scratch);
    bad_primitive_skipped(scratch);
    skinned_fixed_shape(scratch);
    obj_no_mtllib_plain(scratch);
    if (!corpus.empty()) material_tile_drops(scratch, corpus);
    if (!corpus.empty()) glowing_presets_even(corpus);
    material_tile_on_part();
    summary_subject_first();
    change_offers_reimport(scratch);
    debounce_once(scratch);
    rearms_on_generation(scratch);
    rearms_on_locate(scratch);
    no_poll(scratch);
    always_survives_save(scratch);
    if (!corpus.empty() && !roster.empty()) zone_shape_tidied(corpus, roster);
    std::printf("%s import6_tests: %d failed\n", g_failures == 0 ? "OK" : "FAILED", g_failures);
    return g_failures == 0 ? 0 : 1;
}
