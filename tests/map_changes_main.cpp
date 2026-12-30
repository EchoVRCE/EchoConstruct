// map_changes_tests <corpus> <roster> <templates>: a copy of the arena is compared with a fresh one; the list of changes
// rebuilds the same map without carrying the game's data, and what the list doesn't cover is refused. The list survives
// its file form, game data smuggled into it is refused, and so is a stranger's file that is broken or names other folders.
// Every part of a project is stored or left out for a reason, what is worked out from the game is made again, and the
// user's own files lose their author fields.
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <regex>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include <echo/codecs/collision_model.hpp>
#include <echo/codecs/cr_table.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/material_resource.hpp>
#include <echo/distribution/stock_index.hpp>
#include <echo/document-model/document.hpp>
#include <echo/importers/palette_index.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <echo/persistence/map_changes.hpp>
#include <echo/persistence/project.hpp>
#include <echo/platform/platform.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <miniz.h>
#include <ui/author_fields.hpp>
#include <ui/blockout.hpp>
#include <ui/changes_file.hpp>
#include <ui/controller.hpp>
#include <ui/gizmo_model.hpp>
#include <ui/made_again.hpp>
#include <ui/map_base.hpp>
#include <ui/model_lods.hpp>
#include <ui/open_runner.hpp>
#include <ui/preflight.hpp>
#include <ui/project_parts.hpp>
#include <ui/scene_groups.hpp>

#include "agent/graph_files.hpp"

using namespace echo;

namespace {

int g_failed = 0;

bool check(bool ok, const std::string& what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) ++g_failed;
    return ok;
}

template <class Answer>
bool done(const Answer& answer, const std::string& what) {
    if (!answer.ok()) {
        for (const Diagnostic& d : answer.diagnostics()) std::printf("     %s %s\n", d.code.c_str(), d.message.c_str());
    }
    return check(answer.ok(), what);
}

ui::EditOps edit_ops() {
    ui::EditOps ops;
    ops.remove = [](const model::Document& d, std::span<const ActorId> ids) { return persist::author_delete(d, ids); };
    ops.duplicate = [](const model::Document& d, std::span<const ActorId> ids) { return persist::author_duplicate(d, ids, d.export_name); };
    ops.add_template = [](const model::Document& d, const persist::ActorTemplate& copy, const ui::Transform& at) { return persist::author_add(d, copy, at, d.export_name); };
    ops.reparent = [](const model::Document& d, std::span<const ActorId> ids, ActorId parent) { return persist::author_reparent(d, ids, parent); };
    ops.compound = [](std::vector<persist::AuthoredCommand> parts, std::string label) { return persist::author_compound(std::move(parts), std::move(label)); };
    return ops;
}

// Objects on their own: no parent, no children, a few components.
std::vector<ActorId> single_objects(const model::Document& doc, std::size_t count) {
    std::vector<ActorId> found;
    for (const model::Actor& a : doc.actors) {
        const auto child = [&](const model::Actor& x) { return x.parent == a.id; };
        if (a.parent || a.components.size() < 5 || std::ranges::any_of(doc.actors, child)) continue;
        found.push_back(a.id);
        if (found.size() == count) break;
    }
    return found;
}

bool edit(ui::EditorController& c) {
    const std::vector<ActorId> objects = single_objects(c.document(), 3);
    if (!check(objects.size() == 3, "the arena has three objects to edit")) return false;
    Trs moved = model::find_actor(c.document(), objects[0])->transform;
    moved.pos.x += 1.25f;
    Trs lamp;
    lamp.pos = {3, 4, 5};
    c.select(std::span(&objects[1], 1), ui::SelectMode::Replace);
    return done(c.move_actors(std::span(&objects[0], 1), std::span(&moved, 1)), "moved") && done(c.delete_selected(), "deleted")
           && done(c.duplicate(std::span(&objects[2], 1)), "copied") && done(c.add_light(LightKind::Point, model::LightUse::Both, lamp), "a light added");
}

void list_rebuilds_the_map(const ui::MapComparison& now, const ui::MapChanges& changes) {
    std::size_t bytes = 0;
    for (const persist::MapChange& change : changes.list.changes) bytes += change.value.literals.size();
    check(!changes.list.changes.empty() && bytes < 16 * 1024, "the list holds " + std::to_string(bytes) + " bytes, not blocks of the game's data");
    const Result<persist::MapContent> rebuilt = persist::apply_changes(changes.base->content, changes.list);
    if (done(rebuilt, "the list applies")) check(model::field_equal(rebuilt.value().doc, now.map.doc), "the rebuilt map equals the edited one");
}

void uncovered_is_refused(const ui::MapComparison& now, const persist::MapContent& base) {
    const auto refused = [&](const persist::MapContent& map, std::string_view code) {
        const Result<persist::ChangeList> list = persist::compare_maps(base, map);
        return !list.ok() && list.diagnostics().front().code == code;
    };
    persist::MapContent asset = now.map;
    asset.doc.derived_marks.push_back({model::ResourceKind::Mesh, ResourceNameHash{1}, 2, 3, {}});
    check(refused(asset, "CHANGES.GAME_ASSET"), "a duplicated game asset is refused");
    persist::MapContent quest = now.map;
    quest.carried.files.push_back({.type_name = "quest_only", .locator = "quest.bin"});
    check(refused(quest, "CHANGES.LEVEL_FILES"), "level files the base lacks are refused");
}

persist::MapChange added(persist::ChangeArea area, u64 object, std::vector<u8> value) {
    persist::MapChange c;
    c.area = area;
    c.op = area == persist::ChangeArea::ObjectPart ? persist::ChangeOp::Change : persist::ChangeOp::Add;
    c.object = object;
    c.value.ops.push_back({model::kDeltaLiteral, value.size()});
    c.value.literals = std::move(value);
    return c;
}

// Game data stays out of a list, and a list keeps its meaning as a file.
void game_data_is_refused(const persist::MapContent& base, const persist::ChangeList& list) {
    const persist::FieldNames unnamed{[](u64, u32) { return std::string(); }, [](u64, std::string_view) { return std::optional<u32>(); }};
    const std::vector<u8>     bytes = persist::write_change_list(list, unnamed);
    const Result<persist::ChangeList> read = persist::read_change_list(bytes, unnamed);
    check(read.ok() && persist::write_change_list(read.value(), unnamed) == bytes && done(persist::apply_changes(base, read.value()), "the read list applies"),
          "the list reads back the same");
    done(persist::check_origin(base, list), "the user's own changes may go out");

    const auto refused_for = [&](std::vector<persist::MapChange> smuggled, const std::string& named) {
        persist::ChangeList bad = list;
        bad.changes.insert(bad.changes.end(), smuggled.begin(), smuggled.end());
        const Status answer = persist::check_origin(base, bad);
        return !answer.ok() && answer.diagnostics().front().code == "CHANGES.GAME_DATA" && answer.diagnostics().front().message.find(named) != std::string::npos;
    };
    std::vector<u8> table;
    for (const model::Resource& r : base.doc.resources)
        if (const auto* body = std::get_if<model::OpaqueBody>(&r.body); body != nullptr && !body->fields.empty() && body->fields.front().bytes.size() > table.size()) table = body->fields.front().bytes;
    check(refused_for({added(persist::ChangeArea::Resource, 1, table)}, "table"), "a smuggled game table is refused");
    const std::string name = "combat_payload_cart";
    check(refused_for({added(persist::ChangeArea::Object, 2, {}), added(persist::ChangeArea::ObjectPart, 2, {name.begin(), name.end()})}, name),
          "a smuggled game object is refused by name");
}

// Guards against a crash from numbers in a stranger's file: a length past the data, a name without end, a triangle
// without its corner. The same shape undamaged opens.
void damaged_numbers_are_refused(const persist::MapContent& base, persist::ChangeList list) {
    const auto refused = [](const auto& answer, std::string_view code) { return !answer.ok() && answer.diagnostics().front().code == code; };
    const std::string long_name(2000, 'a');
    persist::ChangeList named = list;
    named.changes.push_back(added(persist::ChangeArea::Object, 2, {}));
    named.changes.push_back(added(persist::ChangeArea::ObjectPart, 2, {long_name.begin(), long_name.end()}));
    check(refused(persist::check_origin(base, named), "CHANGES.TOO_BIG"), "an object name of 2000 letters is refused");

    const persist::FieldNames unnamed{[](u64, u32) { return std::string(); }, [](u64, std::string_view) { return std::optional<u32>(); }};
    list.changes.push_back(added(persist::ChangeArea::Object, 2, std::vector<u8>(64)));
    list.changes.back().value.ops.front().length = 256u << 20;
    check(refused(persist::read_change_list(persist::write_change_list(list, unnamed), unnamed), "CHANGES.DAMAGED"), "a length past the data is refused");

    const std::filesystem::path file = std::filesystem::temp_directory_path() / "map_changes_tests.emk2";
    persist::ProjectSettings    settings;
    settings.level_name = "map";
    model::Document  doc;
    model::MeshBody& mesh = std::get<model::MeshBody>(doc.resources.emplace_back(ResourceId{1}, model::ResourceKind::Mesh, ResourceNameHash{1}, ui::blockout_mesh(ui::default_blockout(ui::BlockoutShape::Stairs))).body);
    const auto opened = [&] {
        done(persist::save(doc, settings, {}, {}, {}, file), "a map with stairs is saved");
        return persist::load(file);
    };
    done(opened(), "and opens");
    mesh.indices.back() = static_cast<u32>(mesh.positions.size());
    check(refused(opened(), "PRJ.SNAPSHOT.TRUNCATED"), "with a triangle past the corners it is refused");

    constexpr u32      kBc7 = 98;
    model::TextureBody picture;
    picture.dxgi_format = kBc7;
    picture.mips.push_back({.width = 8, .height = 8, .blocks = std::vector<u8>(64)});
    doc.resources = {{ResourceId{1}, model::ResourceKind::Texture, ResourceNameHash{1}, picture}};
    done(opened(), "a map with a whole picture opens");
    model::TextureMip& level = std::get<model::TextureBody>(doc.resources.front().body).mips.front();
    level.width = level.height = 4096, level.blocks.resize(16);
    check(refused(opened(), "PRJ.SNAPSHOT.TRUNCATED"), "a picture of 4096 x 4096 with 16 bytes is refused");
    std::filesystem::remove(file);
}

// Guards against a damaged .emk2 ending the editor: whatever a reader throws comes out as a refusal, and the open map stays.
void a_throwing_reader_is_refused(ui::EditorController& c) {
    const std::size_t objects = c.document().actors.size();
    ui::set_open_runner([](const std::function<Status()>&) -> Status { throw std::length_error("a damaged length"); });
    const Status opened = c.open_project(std::filesystem::temp_directory_path() / "map_changes_tests_thrown.emk2");
    ui::set_open_runner({});
    check(!opened.ok() && opened.diagnostics().front().code == "UI.OPEN.DAMAGED", "a map whose reader throws is refused");
    check(c.session().is_open() && c.document().actors.size() == objects, "and the open map stays open");
}

// These stop before the game's files are hashed, which takes longer than a test may.
void strangers_file_is_refused(const ui::MapComparison& now) {
    const std::filesystem::path scratch = std::filesystem::temp_directory_path() / "map_changes_tests";
    std::filesystem::remove_all(scratch);
    std::filesystem::create_directories(scratch);
    const ui::LocalGame here{now.corpus, now.templates, now.names, now.ops, {}};
    const auto          refused = [&](const std::vector<std::pair<std::string, std::string>>& members, std::string_view code) {
        mz_zip_archive zip{};
        mz_zip_writer_init_heap(&zip, 0, 0);
        for (const auto& [name, text] : members) mz_zip_writer_add_mem(&zip, name.c_str(), text.data(), text.size(), MZ_DEFAULT_LEVEL);
        void*       bytes = nullptr;
        std::size_t size = 0;
        mz_zip_writer_finalize_heap_archive(&zip, &bytes, &size);
        std::ofstream(scratch / "map.ecchanges", std::ios::binary).write(static_cast<const char*>(bytes), static_cast<std::streamsize>(size));
        mz_free(bytes);
        mz_zip_writer_end(&zip);
        const Result<ui::ChangesFileOpened> opened = ui::open_changes_file(scratch / "map.ecchanges", scratch / "out", here);
        return !opened.ok() && opened.diagnostics().front().code == code && !std::filesystem::exists(scratch / "out");
    };
    const std::string head = R"({"format":1,"name":"map","source":"mpl_arena_a","game_files":[{"path":"a/b","sha256":"00"}]})";
    check(refused({{"project.json", head}, {"changes.bin", "x"}}, "CHANGES.OTHER_GAME"), "a map of another game version is refused");
    check(refused({{"project.json", head}, {"changes.bin", "x"}, {"models/../../x.glb", "x"}}, "CHANGES.UNSAFE"), "a path out of the map's folder is refused");
    check(refused({{"project.json", R"({"format":1,"name":"../map","source":"mpl_arena_a"})"}, {"changes.bin", "x"}}, "CHANGES.DAMAGED"), "a map name with a path is refused");
    check(refused({{"project.json", std::string(100000, '[')}, {"changes.bin", "x"}}, "CHANGES.DAMAGED"), "a broken file is refused");
    std::filesystem::remove_all(scratch);
}

std::string text_of(const std::filesystem::path& file) {
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

// Guards against silent losses: reads what a project is made of from the source, so a new member, section or file beside
// the project fails here until project_parts.cpp says what becomes of it. What a listed part holds is guarded by the
// writer, which rebuilds the map and compares it before it writes.
void every_part_has_a_place(const std::filesystem::path& source) {
    using enum ui::PartPlace;
    std::size_t found = 0;
    const auto  listed = [&](ui::PartPlace place, const std::string& name) {
        ++found;
        if (ui::find_project_part(place, name) == nullptr) check(false, "\"" + name + "\" is part of a project, but project_parts.cpp doesn't say whether a changes file holds it");
    };
    const auto members = [&](const std::string& text, const std::string& type, ui::PartPlace place) {
        const std::size_t       start = text.find("struct " + type + " {");
        const std::string       body = text.substr(start, text.find("\n};", start) - start);
        static const std::regex member(R"(\n {4}[A-Za-z_][\w:<>, ]*[ >]([a-z_]+)(\{.*\})?;)");
        for (std::sregex_iterator it(body.begin(), body.end(), member), end; it != end; ++it)
            if ((*it)[1] != "doc" && (*it)[1] != "settings") listed(place, (*it)[1]);
    };
    const std::string contracts = text_of(source / "design/contracts/echo_contracts.hpp");
    members(contracts, "Document", Document);
    members(contracts, "ProjectSettings", Settings);
    members(text_of(source / "src/persistence/include/echo/persistence/map_changes.hpp"), "MapContent", Content);

    const std::string       project = text_of(source / "src/persistence/project.cpp");
    static const std::regex section(R"(constexpr u32\s+kSection\w+\s*= (\d+);)");
    for (std::sregex_iterator it(project.begin(), project.end(), section), end; it != end; ++it) listed(Section, (*it)[1]);

    // Endings of files that are no part of a project: half-written ones, and those of other folders.
    const std::set<std::string> elsewhere{".tmp", ".part", ".partial", ".tsv", ".old", ".new", ".bak"};
    for (const char* folder : {"src/shell-ui", "src/persistence"})
        for (const auto& file : std::filesystem::directory_iterator(source / folder)) {
            if (file.path().extension() != ".cpp") continue;
            const std::string text = text_of(file.path());
            for (const std::string_view before : {"+= \"", "session_sidecar_path(project, \""})
                for (std::size_t at = text.find(before); at != std::string::npos; at = text.find(before, at)) {
                    at += before.size();
                    const std::string ending = text.substr(at, text.find('"', at) - at);
                    const bool        a_file = ending.size() > 1 && ending[0] == '.' && ending.find_first_not_of("abcdefghijklmnopqrstuvwxyz_.") == std::string::npos && ending.back() != '.';
                    if (a_file && !elsewhere.contains(ending)) listed(Beside, ending);
                }
        }
    check(found > 60, "a project's " + std::to_string(found) + " parts were read and looked up");
}

// Guards the ruling on detail levels: a game model's detail levels leave the map without the numbers worked out from it and
// come back the same.
void made_parts_come_back(ui::EditorController& c, const persist::MapContent& base, const std::filesystem::path& corpus, const std::filesystem::path& templates) {
    const auto detailed = [&] { return std::ranges::any_of(c.document().resources, [](const model::Resource& r) { return r.kind == model::ResourceKind::ModelEdit; }); };
    std::set<u64> tried;
    for (std::size_t i = 0; i < c.document().actors.size() && !detailed(); ++i)
        for (const model::ComponentInstance& part : c.document().actors[i].components)
            for (const auto& [id, value] : part.fields)
                if (const auto* model = std::get_if<Symbol64>(&value.v); model != nullptr && !detailed() && part.system == codecs::static_instance_system() && tried.insert(static_cast<u64>(*model)).second)
                    (void)ui::make_model_lods(c, *model);
    check(detailed(), "a game model gets detail levels");

    Result<ui::MapComparison> now = ui::comparison_of(c, edit_ops(), templates);
    if (!done(now, "the map with them is taken")) return;
    const Result<u64> whole = ui::leave_out_made_parts(now.value().map, base, corpus);
    if (!done(whole, "what is made from the game is left out")) return;
    const Result<persist::ChangeList> list = persist::compare_maps(base, now.value().map);
    if (!done(list, "then it is listed") || !done(persist::check_origin(base, list.value()), "and nothing in it counts as game data")) return;
    std::size_t largest = 0;
    for (const persist::MapChange& change : list.value().changes)
        if (change.part != static_cast<u64>(model::ResourceKind::Mesh)) largest = std::max(largest, change.value.literals.size());
    check(largest < 4096, "no table entry holds a long list of numbers (" + std::to_string(largest) + " bytes)");
    Result<persist::MapContent> rebuilt = persist::apply_changes(base, list.value());
    if (done(rebuilt, "the list applies") && done(ui::make_left_out_parts(rebuilt.value(), base, corpus), "the left out parts are made"))
        check(persist::content_hash(rebuilt.value()).value() == whole.value(), "and the map is the one it was");
}

// Guards F2 and F5: block-out stairs and a game picture coloured twice go out as sizes, names and a colour, and come back.
// The picture itself stays refused: as it is, compressed again, or under another name.
void own_shapes_go_out_game_pictures_do_not(ui::EditorController& c, const persist::MapContent& base, const std::filesystem::path& corpus, const std::filesystem::path& templates) {
    const model::MeshBody stairs = ui::blockout_mesh(ui::default_blockout(ui::BlockoutShape::Stairs));
    done(ui::add_blockout(c, ui::default_blockout(ui::BlockoutShape::Stairs), Trs{}), "block-out stairs are added");
    bool coloured = false;
    for (const auto& material : c.level_materials()) {
        char name[24];
        std::snprintf(name, sizeof name, "0x%016llX.bin", static_cast<unsigned long long>(material.material));
        const std::string      file = text_of(corpus / "CGMaterialResourceWin10" / name);
        codecs::MaterialReader game;
        std::string            error;
        if (!game.decode({file.begin(), file.end()}, error)) continue;
        const auto colour = [&](u64 input, Rgb with) { return c.set_material_texture_tint({}, {material.material, {}}, codecs::EditScope::Everywhere, input, with).ok(); };
        for (const auto& [input, picture] : game.resource().texture_bindings)
            if (coloured = colour(input, {0.9f, 0.3f, 0.2f}) && colour(input, {0.2f, 0.4f, 0.9f}); coloured) break;
        if (coloured) break;
    }
    const bool one_note = check(coloured && c.document().derived_marks.size() == base.doc.derived_marks.size() + 1, "a game picture is coloured twice, and the map notes one copy");

    const Result<ui::MapComparison> now = ui::comparison_of(c, edit_ops(), templates);
    if (!done(now, "the map with them is taken")) return;
    const auto refused = [&](const persist::MapContent& map, const char* what) {
        const Result<persist::ChangeList> answer = persist::compare_maps(base, map);
        check(!answer.has_value() && std::ranges::any_of(answer.diagnostics(), [](const Diagnostic& d) { return d.code == "CHANGES.GAME_ASSET" && !d.message.empty(); }), what);
    };
    const auto picture_in = [&](persist::MapContent& map) -> model::Resource& {
        const model::DerivedMark& mark = *std::ranges::find_if(map.doc.derived_marks, [&](const model::DerivedMark& m) { return std::ranges::find(base.doc.derived_marks, m) == base.doc.derived_marks.end(); });
        return *std::ranges::find_if(map.doc.resources, [&](const model::Resource& r) { return r.kind == mark.kind && r.name == mark.name; });
    };
    if (one_note) {
        refused(now.value().map, "with the game's picture in it the map is refused");
        persist::MapContent again = now.value().map;
        std::get<model::TextureBody>(picture_in(again).body).mips.front().blocks.front() ^= 1;
        check(!ui::leave_out_made_parts(again, base, corpus).has_value(), "a picture compressed another way is refused");
        persist::MapContent renamed = now.value().map;
        picture_in(renamed).name = ResourceNameHash{0x1234};
        (void)ui::leave_out_made_parts(renamed, base, corpus);
        refused(renamed, "a picture under another name is refused");
    }

    persist::MapContent map = now.value().map;
    const Result<u64>   whole = ui::leave_out_made_parts(map, base, corpus);
    if (!done(whole, "what is made from the game is left out")) return;
    const Result<persist::ChangeList> list = persist::compare_maps(base, map);
    if (!done(list, "then it is listed")) return;
    check(!persist::check_origin(base, list.value()).ok(), "the stairs' numbers also stand in the game's tables");
    if (!done(persist::check_origin(base, list.value(), {}, std::span(&stairs, 1)), "but they are the user's own")) return;
    Result<persist::MapContent> rebuilt = persist::apply_changes(base, list.value());
    if (done(rebuilt, "the list applies") && done(ui::make_left_out_parts(rebuilt.value(), base, corpus), "the left out parts are made"))
        check(persist::content_hash(rebuilt.value()).value() == whole.value(), "and the map is the one it was");
}

// Guards F4: names and tools leave the copy, what it shows and plays stays.
void author_fields_are_cleared() {
    const auto holds = [](const std::vector<u8>& bytes, std::string_view text) { return std::search(bytes.begin(), bytes.end(), text.begin(), text.end()) != bytes.end(); };
    const auto put = [](std::vector<u8>& to, std::string_view text) { to.insert(to.end(), text.begin(), text.end()); };
    const auto put_size = [](std::vector<u8>& to, std::size_t v) {
        for (int i = 0; i < 4; ++i) to.push_back(static_cast<u8>(v >> (8 * i)));
    };
    std::string json = R"({"asset":{"version":"2.0","generator":"Tool X","extras":{"by":"Ann"}},"nodes":[{"name":"door","extras":{"author":["Ann \"A\""],"height":2}}]})";
    json.resize((json.size() + 3) / 4 * 4, ' ');
    std::vector<u8> glb;
    put(glb, "glTF"), put_size(glb, 2), put_size(glb, 20 + json.size()), put_size(glb, json.size()), put(glb, "JSON"), put(glb, json);
    const std::size_t size = glb.size();
    check(ui::clear_author_fields(".GLB", glb) && glb.size() == size && !holds(glb, "Ann") && !holds(glb, "Tool X") && holds(glb, R"("version":"2.0")") && holds(glb, R"("name":"door")") && holds(glb, R"("height":2)"), "a .glb keeps its content without its author");

    std::vector<u8> wav;
    put(wav, "RIFF"), put_size(wav, 4 + 24 + 12 + 12), put(wav, "WAVE"), put(wav, "LIST"), put_size(wav, 16), put(wav, "INFOIART"), put_size(wav, 4), put(wav, "Ann ");
    put(wav, "data"), put_size(wav, 4), put(wav, "Ann!");
    check(ui::clear_author_fields(".wav", wav) && !holds(wav, "Ann ") && holds(wav, "Ann!"), "a .wav keeps its samples without its artist");

    const std::string first("\xFF\xD8\xFF\xE1\x00\x05"
                            "Ann"
                            "\xFF\xDA\x00\x04"
                            "ok"
                            "px\xFF\x00qx",
                            23);
    std::vector<u8> jpg, open_end;
    put(jpg, first), put(jpg, "\xFF\xD9"), put(jpg, first), put(open_end, first);
    check(ui::clear_author_fields(".jpg", jpg) && !holds(jpg, "Ann") && holds(jpg, "qx") && jpg.size() == 48, "a .jpg keeps its pixels without the notes in it and in the second picture behind it");
    check(!ui::clear_author_fields(".jpg", open_end), "a .jpg without an end stays home");

    std::vector<u8> gltf;
    put(gltf, R"({"asset":{"version":"2.0"},"images":[{"uri":"data:image/png;base64,QW5u"}]})");
    check(!ui::clear_author_fields(".gltf", gltf), "a .gltf with a picture written as text stays home");
    check(std::ranges::none_of(std::array{".blend", ".fbx", ".tif", ".tiff", ".gif", ".hdr"}, [](const char* type) {
        std::vector<u8> any(64, u8{'A'});
        return ui::clear_author_fields(type, any);
    }), "so do the types whose notes can't be found for certain");

    std::vector<std::string> read;
    const std::string        obj = ui::clean_obj_text("# by Ann\nmtllib my.mtl\nv 1 2 3\nmap_Bump -bm 1 ../a/n.png\n", [&](std::string_view name) {
        read.emplace_back(name);
        return std::string("x") + std::to_string(read.size());
    });
    check(obj == "mtllib x1\nv 1 2 3\nmap_Bump -bm 1 x2\n" && read == std::vector<std::string>{"my.mtl", "../a/n.png"}, "an .obj loses its comments and names the packed files");
}

// The bytes the game's files were read for by one more start of the program; the list it kept is used when it still fits.
u64 read_at_start(const std::filesystem::path& game, const std::filesystem::path& list) {
    Result<dist::StockIndex> index = dist::StockIndex::load(game, platform::Platform::Win10);
    if (!done(index, "the small game is listed")) return 0;
    const auto reading = std::make_shared<dist::HashProgress>();
    index.value().use_hash_cache(list);
    index.value().follow_hashing(reading);
    done(index.value().stock_hashes(), "its files are read");
    return reading->read;
}

// A script saved as a file to share: the game's own content stays home, and the game is read once, not at every start.
void exported_script_is_compared() {
    const std::filesystem::path scratch = std::filesystem::temp_directory_path() / "map_changes_tests_script";
    std::filesystem::remove_all(scratch);
    const std::filesystem::path game = scratch / "game", corpus = game / "48037dc70b0ecab2", list = scratch / "list.ecsh2";
    const std::filesystem::path game_file = corpus / "0x00000000000000AA" / "0x0000000000000001.bin";
    std::filesystem::create_directories(game_file.parent_path());
    std::string game_text;
    for (u32 n = 1; game_text.size() < 12000; ++n) game_text += "line " + std::to_string(n * 2654435761u) + " of the game ";
    std::ofstream(game_file, std::ios::binary) << game_text;

    const auto with_note = [&](const std::string& note, const char* file) {
        return agent::GraphExport{*script::add_comment({}, note, 0, 0, 200, 100).graph, {}, false, corpus, list, scratch / file};
    };
    const agent::GraphExport own = with_note(std::string(12000, 'a') + " my own note", "own.ecgraph"), copied = with_note(game_text, "copied.ecgraph");
    const auto cancelled = std::make_shared<dist::HashProgress>();
    cancelled->stopped = [] { return true; };
    check(!agent::run_graph_export(own, cancelled).ok() && !std::filesystem::exists(own.file) && !std::filesystem::exists(list), "a cancelled export writes nothing");
    check(done(agent::run_graph_export(own), "an own script is saved as a file") && std::filesystem::exists(own.file), "the file is there");
    const Status refused = agent::run_graph_export(copied);
    check(!refused.ok() && refused.diagnostics().front().code == "SCR.GRAPHFILE.STOCK" && !std::filesystem::exists(copied.file), "a script with the game's content is refused");
    check(read_at_start(game, list) == 0, "the next start reads no file of the game");
    std::ofstream(game_file, std::ios::binary | std::ios::app) << "changed";
    check(read_at_start(game, list) == std::filesystem::file_size(game_file), "a changed game is read again");
    std::filesystem::remove_all(scratch);
}

// Rows of the Scene list showed another object's icon when edits moved the rows and left their number the same.
void every_row_has_its_own_icon(ui::EditorController& c) {
    const std::span<const ui::GizmoKind> shown = ui::scene_gizmos(c);
    const std::vector<ui::GizmoKind>     before(shown.begin(), shown.end());
    const ActorId                        gone = c.document().actors.front().id;
    const ActorId                        copied = c.document().actors.back().id;
    if (!done(c.duplicate(std::span(&copied, 1)), "one object copied") || !done(c.delete_actors(std::span(&gone, 1)), "another deleted")) return;
    std::vector<ui::GizmoKind> expected;
    for (const model::Actor& actor : c.document().actors) {
        std::vector<CsNameHash> systems;
        for (const model::ComponentInstance& comp : actor.components) systems.push_back(comp.system);
        expected.push_back(ui::gizmo_kind_of(systems));
    }
    check(before.size() == expected.size() && before != expected, "as many rows as before, with other icons");
    check(std::ranges::equal(ui::scene_gizmos(c), expected), "every row of the Scene list has its own object's icon");
}

std::vector<u64> carried_collision(const model::Document& doc) {
    const auto name = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(codecs::bvh_emitter().type_name)));
    const auto table = std::ranges::find(doc.resources, name, &model::Resource::name);
    const auto* body = table != doc.resources.end() ? std::get_if<model::OpaqueBody>(&table->body) : nullptr;
    std::vector<u64> models;
    if (body == nullptr) return models;
    if (const auto collision = codecs::bvh_model_from_body(*body); collision.has_value()) {
        for (const codecs::CarriedCollision& c : collision.value().carried) models.push_back(c.asset);
    }
    return models;
}

std::optional<u32> place_in_list(const model::Actor& a) {
    for (const model::ComponentInstance& c : a.components) {
        if (c.instance_name != codecs::actor_extras_instance_name()) continue;
        const auto slot = std::ranges::find(c.fields, codecs::slot_field(), [](const auto& field) { return field.first; });
        if (slot != c.fields.end() && std::holds_alternative<u32>(slot->second.v)) return std::get<u32>(slot->second.v);
    }
    return std::nullopt;
}

// The game counts blocks of moving objects per component type. A placed object goes behind the last one like it, where it starts no new block.
void placed_objects_stand_behind_their_like(ui::EditorController& c) {
    std::map<std::set<CsNameHash>, std::vector<const model::Actor*>> kinds;
    const model::Actor* last = nullptr;
    for (const model::Actor& a : c.document().actors) {
        if (!place_in_list(a)) continue;
        std::set<CsNameHash> systems;
        for (const model::ComponentInstance& component : a.components) systems.insert(component.system);
        kinds[systems].push_back(&a);
        if (last == nullptr || *place_in_list(a) > *place_in_list(*last)) last = &a;
    }
    std::erase_if(kinds, [&](const auto& kind) { return std::ranges::count(kind.second, last) != 0; });
    const auto common = std::ranges::max_element(kinds, {}, [](const auto& kind) { return kind.second.size(); });
    if (!check(common != kinds.end(), "the arena has objects unlike the last one of its list")) return;
    const auto copied = persist::template_from_actor(c.document(), common->second.front()->id);
    if (!done(copied, "one of them can be placed again")) return;
    const u32 end = *place_in_list(*last);

    ui::EditOps ops = edit_ops();
    ops.add = [&](const model::Document& d, ui::PaletteEntryId, const ui::Transform& at) { return persist::author_add(d, copied.value(), at, d.export_name); };
    c.set_edit_ops(std::move(ops));
    if (done(c.add_from_palette(static_cast<ui::PaletteEntryId>(0), {}), "it is placed")) {
        const std::optional<u32> at = place_in_list(c.document().actors.back());
        check(at && *at <= end, "a placed object stands behind the last one like it, not at the end of the list");
        c.undo();
    }
    c.set_edit_ops(edit_ops());
}

// A placed prop adds rows inside tables of tens of megabytes. Undo, redo and the saved file need exactly those rows.
void placed_props_keep_their_rows(ui::EditorController& c, const std::filesystem::path& corpus) {
    const std::filesystem::path scratch = std::filesystem::temp_directory_path() / "map_changes_placed";
    std::filesystem::create_directories(scratch);
    importers::Palette palette;
    if (!done(palette.build(corpus, {"mpl_combat_combustion"}, scratch / "palette.tsv"), "another level's props are listed")) return;
    ui::EditOps ops = edit_ops();
    ops.add = [&](const model::Document& d, ui::PaletteEntryId id, const ui::Transform& at) {
        return importers::author_palette_add(palette, d, static_cast<std::size_t>(id), at, d.export_name);
    };
    c.set_edit_ops(std::move(ops));

    const model::Document        before = c.document();
    std::vector<model::Document> after;
    std::vector<u64>             expected = carried_collision(before);
    for (std::size_t i = 0; i < palette.entries().size() && after.size() < 2; ++i) {
        const importers::PaletteEntry& entry = palette.entries()[i];
        if (entry.instance || entry.physics() || std::ranges::count(expected, entry.model) != 0) continue;
        if (!done(c.add_from_palette(static_cast<ui::PaletteEntryId>(i), entry.pose), "a prop of the other level is placed")) return;
        if (std::ranges::count(carried_collision(c.document()), entry.model) == 0) {   // a prop the level has collision for, or without any
            c.undo();
            continue;
        }
        expected.push_back(entry.model);
        after.push_back(c.document());
    }
    std::ranges::sort(expected);
    if (!check(after.size() == 2, "two props brought their own collision")) return;
    check(carried_collision(after.back()) == expected, "the level holds both collisions beside the ones it had, in order");

    const std::filesystem::path file = scratch / "placed.emk2";
    done(c.save_project(file), "saved");
    const auto read = persist::load(file);
    check(read.has_value() && model::field_equal(read.value().doc, after.back()), "the saved file holds the same map");
    check(c.undo() && model::field_equal(c.document(), after.front()), "undo takes the second prop's rows out again");
    check(c.undo() && model::field_equal(c.document(), before), "undo takes the first prop's rows out again");
    check(c.redo() && c.redo() && model::field_equal(c.document(), after.back()), "redo brings both back");
    c.set_edit_ops(edit_ops());
    std::filesystem::remove_all(scratch);
}

// Some of the arena's props edit some of the lobby's tables whole. The other tables keep their short edits, and the map must not show it.
void arena_props_in_the_lobby_match_the_whole_table_way(ui::EditorController& c, const std::filesystem::path& corpus) {
    if (!done(c.open_stock_level(corpus, "mpl_lobby_b2"), "the lobby opens")) return;
    const std::filesystem::path scratch = std::filesystem::temp_directory_path() / "map_changes_lobby";
    std::filesystem::create_directories(scratch);
    importers::Palette palette;
    if (!done(palette.build(corpus, {"mpl_arena_a"}, scratch / "palette.tsv"), "the arena's props are listed")) return;
    ui::EditOps ops = edit_ops();
    ops.add = [&](const model::Document& d, ui::PaletteEntryId id, const ui::Transform& at) {
        return importers::author_palette_add(palette, d, static_cast<std::size_t>(id), at, d.export_name);
    };
    c.set_edit_ops(std::move(ops));
    const model::Document before = c.document();
    int                   whole = 0;
    for (std::size_t i = 0; i < palette.entries().size() && whole < 3; ++i) {
        const importers::PaletteEntry& entry = palette.entries()[i];
        if (entry.instance || entry.physics()) continue;
        (void)persist::testing::take_last_fallback();
        if (!c.add_from_palette(static_cast<ui::PaletteEntryId>(i), entry.pose).ok()) continue;
        const std::string reason = persist::testing::take_last_fallback();
        if (reason.empty()) {
            c.undo();
            continue;
        }
        ++whole;
        std::printf("whole tables: %s\n", reason.c_str());
        const model::Document placed = c.document();
        check(c.undo() && model::field_equal(c.document(), before), "undo takes the prop out again");
        persist::testing::use_legacy_producers(true);
        const Status again = c.add_from_palette(static_cast<ui::PaletteEntryId>(i), entry.pose);
        persist::testing::use_legacy_producers(false);
        check(again.ok() && model::field_equal(c.document(), placed), "all tables written whole give the same map");
        c.undo();
    }
    check(whole > 0, "a prop goes the whole-table way");
    c.set_edit_ops(edit_ops());
    std::filesystem::remove_all(scratch);
}

// A map an older editor saved gets the same repairs whether it or its autosave is opened: said, and undone in one step.
void an_autosave_is_repaired_as_its_map(ui::EditorController& c) {
    const std::filesystem::path folder = std::filesystem::temp_directory_path() / "map_changes_repairs", map = folder / "arena.emk2";
    std::filesystem::remove_all(folder);
    std::filesystem::create_directories(folder);
    const auto movable = [&c] {
        return std::ranges::any_of(c.document().actors, [&](const model::Actor& a) { return ui::imported_movable_model(c.document(), a).has_value(); });
    };
    if (!done(ui::add_blockout(c, ui::default_blockout(ui::BlockoutShape::Box), Trs{}), "a box is added")) return;
    model::ComponentInstance mover;
    mover.system = codecs::system_of_type("CPlatformCRWin10");
    Result<persist::AuthoredCommand> bare = persist::author_add_component(c.document(), c.document().actors.back().id, std::move(mover), "Add part");
    if (!done(bare, "it gets a mover's part as an older editor added it")) return;
    c.session().commands().apply(std::move(bare.value().command));
    done(c.save_project(map), "the older map is saved");
    c.session().set_map_name("edited");
    done(c.autosave(), "and autosaved");
    check(!movable(), "its box can't move yet");
    for (const bool recover : {false, true}) {
        const std::string way = recover ? "recovered: " : "opened: ";
        const Status      opened = recover ? c.recover_autosave(persist::autosave_path_for(map), map) : c.open_project(map);
        done(opened, way + "it opens");
        check(movable(), way + "the box is movable");
        check(std::ranges::any_of(opened.diagnostics(), [](const Diagnostic& d) { return d.code == "UI.OPEN.MOVERS_REPAIRED"; }), way + "that is said");
        c.undo();
        check(!movable(), way + "Undo puts the old box back");
    }
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 4) return 2;
    ui::EditorController c;
    ui::HeadlessOptions  options;
    options.corpus = argv[1];
    options.roster = argv[2];
    dist::use_registry_dir(std::filesystem::path(argv[2]).parent_path());
    exported_script_is_compared();
    const std::filesystem::path recovered = std::filesystem::path(argv[2]).parent_path().parent_path() / "recon" / "name_recovery";
    options.symbol_pool = recovered / "symbol_pool.txt";
    options.level_names = recovered / "level_names.json";
    c.session().set_corpus(argv[1]);
    ui::load_headless_sources(c.session(), options);
    c.set_edit_ops(edit_ops());
    if (!done(c.open_stock_level(argv[1], "mpl_arena_a"), "the arena opens")) return 1;
    c.session().set_map_name("changes_map");
    if (!edit(c)) return 1;
    const Result<ui::MapComparison> now = ui::comparison_of(c, edit_ops(), argv[3]);
    if (!done(now, "the open map is taken")) return 1;
    const Result<ui::MapChanges> changes = ui::changes_of_map(now.value(), nullptr);
    if (!done(changes, "it compares with a fresh arena")) return 1;
    list_rebuilds_the_map(now.value(), changes.value());
    uncovered_is_refused(now.value(), changes.value().base->content);
    game_data_is_refused(changes.value().base->content, changes.value().list);
    damaged_numbers_are_refused(changes.value().base->content, changes.value().list);
    a_throwing_reader_is_refused(c);
    strangers_file_is_refused(now.value());
    every_part_has_a_place(std::filesystem::path(argv[2]).parent_path().parent_path());
    made_parts_come_back(c, changes.value().base->content, argv[1], argv[3]);
    own_shapes_go_out_game_pictures_do_not(c, changes.value().base->content, argv[1], argv[3]);
    author_fields_are_cleared();
    every_row_has_its_own_icon(c);
    placed_objects_stand_behind_their_like(c);
    placed_props_keep_their_rows(c, argv[1]);
    arena_props_in_the_lobby_match_the_whole_table_way(c, argv[1]);
    an_autosave_is_repaired_as_its_map(c);
    std::printf("%d failed\n", g_failed);
    return g_failed == 0 ? 0 : 1;
}
