// Trigger zones stand where their object stands in the exported record (zone_frames.hpp): stock objects untouched and
// moved, copies, the maker's own, kit parts, 0x200, uneven scale, and the zones of a project without references.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <span>
#include <string>
#include <vector>

#include <echo/assembler/placement.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/zone_frames.hpp>
#include <echo/document-model/nested_edit.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <echo/persistence/project.hpp>
#include <echo/spec-registry/registry.hpp>
#include <ui/controller.hpp>
#include <ui/handle_math.hpp>
#include <ui/preflight.hpp>

using namespace echo;

namespace {

int g_failed = 0;
void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    g_failed += ok ? 0 : 1;
}

bool near(f32 a, f32 b) { return std::fabs(a - b) < 1e-3f; }
bool near(Vec3 a, Vec3 b) { return near(a.x, b.x) && near(a.y, b.y) && near(a.z, b.z); }

const Quat kQuarterTurn{0.f, 0.70710678f, 0.f, 0.70710678f};   // +x to -z

model::ComponentInstance zone_of(const char* type, Vec3 centre, Vec3 half, Quat turn = {0.f, 0.f, 0.f, 1.f}, u32 flags = 0x10) {
    model::ComponentInstance zone;
    zone.system = codecs::system_of_type(type);
    zone.fields = codecs::default_record_fields(*codecs::cr_emitter_for_system(zone.system));
    for (auto& [id, value] : zone.fields)
        if (id == *codecs::record_field_id(zone.system, "component_flags")) value.v = flags;
    model::NestedRow box;
    box.leaves = {{"Position", {registry::ValueKind::Vec3, centre}},
                  {"Orientation", {registry::ValueKind::Quat, turn}},
                  {"HalfSize", {registry::ValueKind::Vec3, half}}};
    model::NestedTable boxes;
    boxes.name = "boxes";
    boxes.rows.push_back(std::move(box));
    return model::write_nested(zone, boxes).value();
}

Obb box_in(const model::ComponentInstance& zone) {
    Obb box{};
    const Result<model::NestedTable> table = model::read_nested(zone, "boxes");
    for (const auto& [name, value] : table.value().rows.front().leaves) {
        if (name == "Position") box.pos = std::get<Vec3>(value.v);
        else if (name == "Orientation") box.rot = std::get<Quat>(value.v);
        else box.half = std::get<Vec3>(value.v);
    }
    return box;
}

model::Actor object_at(Vec3 pos, model::ComponentInstance zone) {
    model::Actor actor;
    actor.name = "map/zone";
    actor.nodeid = ActorNameHash{7};
    actor.transform.rot = {0.f, 0.f, 0.f, 1.f};
    actor.transform.pos = pos;
    actor.components.push_back(std::move(zone));
    return actor;
}

Obb exported(const model::Actor& actor) {
    model::ComponentInstance record = actor.components.front();
    PlacementPoses(model::Document{}).derive_record(record.system, actor, record.fields);
    check(!codecs::stored_zone_reference(record), "the reference is not exported");
    return box_in(record);
}

Trs at(Vec3 pos) {
    Trs pose;
    pose.rot = {0.f, 0.f, 0.f, 1.f};
    pose.pos = pos;
    return pose;
}

void own_zones() {
    for (const char* type : {"CEventCRWin10", "CR15KillVolCRWin10", "CCheckpointCRWin10"}) {
        model::Actor actor = object_at({0.f, 0.f, -20.f}, zone_of(type, {1.f, 0.f, 0.f}, {1.f, 2.f, 3.f}));
        codecs::store_zone_reference(actor.components.front(), at({}));
        check(near(exported(actor).pos, {1.f, 0.f, -20.f}), type);
        actor.transform.rot = kQuarterTurn;
        check(near(exported(actor).pos, {0.f, 0.f, -21.f}), "turned with its object");
        actor.transform.scale = {2.f, 2.f, 2.f};
        const Obb grown = exported(actor);
        check(near(grown.pos, {0.f, 0.f, -22.f}) && near(grown.half, {2.f, 4.f, 6.f}), "grown with its object");
    }
}

void world_zones() {
    // Stock, copies and kit parts: world numbers that were right at the reference.
    const model::ComponentInstance stock = zone_of("CEventCRWin10", {5.f, 0.f, 9.f}, {1.f, 1.f, 1.f});
    model::ComponentInstance held = stock;
    codecs::carry_zone_shapes(held.system, at({4.f, 0.f, 9.f}), at({4.f, 0.f, 9.f}), held.fields);
    const Obb same = box_in(held), was = box_in(stock);
    check(std::memcmp(&same, &was, sizeof same) == 0, "an object that has not moved keeps its bytes");
    model::Actor moved = object_at({14.f, 0.f, 9.f}, stock);
    codecs::store_zone_reference(moved.components.front(), at({4.f, 0.f, 9.f}));
    check(near(exported(moved).pos, {15.f, 0.f, 9.f}), "a moved object takes its zone along");

    model::Actor hung = object_at({4.f, 0.f, 0.f}, zone_of("CEventCRWin10", {}, {1.f, 1.f, 1.f}, {0.f, 0.f, 0.f, 1.f}, 0x210));
    codecs::store_zone_reference(hung.components.front(), at({}));
    check(near(exported(hung).pos, {}), "a zone with 0x200 stays as stored");
}

void skewed_box() {
    Trs wide = at({});
    wide.scale = {3.f, 1.f, 1.f};
    bool exact = true;
    const Obb turned{{}, {0.f, 0.38268343f, 0.f, 0.92387953f}, {1.f, 1.f, 1.f}};
    const Obb around = codecs::zone_box_world(at({}), wide, turned, &exact);
    check(!exact && around.half.x > 2.f - 1e-3f, "a skewed box is enclosed and says so");
    (void)codecs::zone_box_world(at({}), wide, {{}, {0.f, 0.f, 0.f, 1.f}, {1.f, 1.f, 1.f}}, &exact);
    check(exact, "a straight box under an uneven scale is exact");

    // The view drags a stock zone's box in its object's frame and stores it back as a world place.
    Trs moved = at({10.f, 0.f, 0.f});
    moved.rot = kQuarterTurn;
    moved.scale = {2.f, 2.f, 2.f};
    const Trs ref = at({4.f, 0.f, 9.f});
    const Obb stock{{5.f, 0.f, 9.f}, {0.f, 0.f, 0.f, 1.f}, {1.f, 1.f, 1.f}};
    const Obb own = codecs::zone_box_on_object(ref, stock);
    const Obb drawn = codecs::zone_box_world(ref, moved, stock);
    const Obb dragged = ui::inspect::box_world({own.pos, own.rot, own.half}, codecs::zone_drag_frame(ref, moved));
    check(near(drawn.pos, dragged.pos) && near(drawn.half, dragged.half), "the handles sit where the box is drawn");
    check(near(codecs::zone_box_from_object(ref, own).pos, stock.pos), "and store it back where it was");
}

void older_projects() {
    const auto marked = [](Vec3 object, Vec3 centre) {
        model::Document doc;
        doc.actors.push_back(object_at(object, zone_of("CEventCRWin10", centre, {1.f, 1.f, 1.f})));
        return codecs::unmarked_zones(doc, {}).front();
    };
    const codecs::UnmarkedZone fresh = marked({0.f, 0.f, -20.f}, {});
    check(!fresh.unsure && near(fresh.reference.pos, {}), "an older zone with the default centre belongs to its object");
    const codecs::UnmarkedZone typed = marked({0.f, 0.f, -20.f}, {4.f, 0.f, -9.f});
    check(typed.unsure && near(typed.reference.pos, {0.f, 0.f, -20.f}), "an older zone with a changed centre is asked about");
    check(near(exported(object_at({0.f, 0.f, -20.f}, zone_of("CEventCRWin10", {4.f, 0.f, -9.f}, {1.f, 1.f, 1.f}))).pos, {4.f, 0.f, -9.f}),
          "and exports as it did");
}

std::string bytes_of(const std::filesystem::path& file) {
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

std::vector<ui::PreflightFinding> asked_about(const ui::EditorController& c) {
    std::vector<ui::PreflightFinding> found = ui::preflight(c, nullptr, ui::PreflightIntent::Export, "zone_frames", {}, {});
    std::erase_if(found, [](const ui::PreflightFinding& f) { return f.code != "VAL.ZONE.PLACE_UNSURE"; });
    return found;
}

// A project file whose zones carry no reference, opened, answered, undone, saved and opened again.
void opening_an_older_project(const std::filesystem::path& scratch) {
    const std::filesystem::path project = scratch / "older.echoproj";
    ui::EditorController c;
    ui::EditOps          ops;
    ops.duplicate = [&c](const model::Document& d, std::span<const ActorId> ids) { return persist::author_duplicate(d, ids, c.session().map_name()); };
    c.set_edit_ops(std::move(ops));
    check(c.new_project("zone_frames", {}).ok() && c.save_project(project).ok(), "a project to work on");
    Result<persist::LoadedProject> file = persist::load(project);
    if (!file.has_value()) return check(false, "read it back");
    model::Document& doc = file.value().doc;
    const Vec3       centres[]{{}, {4.f, 0.f, -9.f}, {1.f, 0.f, 0.f}};
    for (u32 i = 0; i < 3; ++i) {
        model::Actor actor = object_at({0.f, 0.f, -20.f}, zone_of("CEventCRWin10", centres[i], {1.f, 1.f, 1.f}));
        actor.id = ActorId{100 + i};
        actor.name = "map/zone" + std::to_string(i);
        actor.nodeid = ActorNameHash{static_cast<u64>(rad_hash(actor.name))};
        doc.actors.push_back(std::move(actor));
    }
    check(persist::save(doc, file.value().settings, {}, {}, {}, project).ok(), "write it as an older editor did");
    const std::string before = bytes_of(project);

    check(c.open_project(project).ok(), "it opens");
    const auto unmarked = [&] {
        const Result<persist::LoadedProject> now = persist::load(project);
        return now.has_value() && std::ranges::none_of(now.value().doc.actors, [](const model::Actor& a) {
            return std::ranges::any_of(a.components, [](const model::ComponentInstance& row) { return codecs::stored_zone_reference(row).has_value(); });
        });
    };
    check(bytes_of(project) == before && c.undo_label().find("Repair trigger zones") != std::string::npos, "opening writes nothing, and the repair is an undo step");
    c.undo();
    check(c.save_project(project).ok() && unmarked() && asked_about(c).empty(), "undone and saved: the zones are the maker's again");
    check(c.open_project(project).ok(), "and are repaired at the next opening");
    const auto zone = [&](u32 i) -> const model::Actor& {
        return *std::ranges::find(c.document().actors, "map/zone" + std::to_string(i), &model::Actor::name);
    };
    check(near(exported(zone(0)).pos, {0.f, 0.f, -20.f}), "the default centre stands on its object");
    check(near(exported(zone(1)).pos, {4.f, 0.f, -9.f}), "a changed centre is exported where it was");
    std::vector<ui::PreflightFinding> asked = asked_about(c);
    std::ranges::sort(asked, {}, [&](const ui::PreflightFinding& f) { return f.actors != std::vector{zone(1).id}; });
    check(asked.size() == 2 && asked[0].actors == std::vector{zone(1).id} && asked[1].actors == std::vector{zone(2).id}, "only the changed ones are asked about");
    if (asked.size() != 2) return;
    check(!ui::fix_is_safe(asked[0].fix) && !ui::fix_is_safe(asked[0].alt_fix), "neither answer runs under Fix all safe");

    const ActorId donor = zone(1).id;
    const Status copied = c.duplicate(std::span(&donor, 1));
    for (const Diagnostic& d : copied.diagnostics()) std::printf("     %s %s\n", d.code.c_str(), d.message.c_str());
    check(copied.ok() && c.document().actors.size() == doc.actors.size() + 1, "duplicate an older zone");
    check(near(exported(c.document().actors.back()).pos, {4.f, 0.f, -9.f}), "the copy's zone is where the original's is");
    c.undo();

    check(ui::apply_fix(c, asked[0], {}).ok() && asked_about(c).size() == 1, "one click answers for one zone");
    check(near(exported(zone(1)).pos, {4.f, 0.f, -29.f}), "which then stands on its object");
    c.undo();
    check(asked_about(c).size() == 2 && near(exported(zone(1)).pos, {4.f, 0.f, -9.f}), "undo asks again");
    check(ui::apply_fix(c, ui::as_alt_fix(asked[0]), {}).ok() && asked_about(c).empty(), "one click answers for all");
    c.undo();

    check(c.save_project(project).ok() && c.open_project(project).ok(), "saved and opened again");
    asked = asked_about(c);
    check(asked.size() == 2, "an open question is still there");
    check(near(exported(zone(1)).pos, {4.f, 0.f, -9.f}) && near(exported(zone(0)).pos, {0.f, 0.f, -20.f}), "every zone stands where it did");
    if (asked.size() != 2) return;
    check(ui::apply_fix(c, ui::as_alt_fix(asked[0]), {}).ok() && c.save_project(project).ok() && c.open_project(project).ok(), "answered, saved and opened");
    check(asked_about(c).empty() && near(exported(zone(1)).pos, {4.f, 0.f, -29.f}), "nothing is asked twice");
}

}  // namespace

int main(int argc, char** argv) {
    own_zones();
    world_zones();
    skewed_box();
    older_projects();
    if (argc < 2) return std::printf("usage: zone_frames_tests <scratch folder>\n"), 2;
    const std::filesystem::path scratch = argv[1];
    std::filesystem::create_directories(scratch);
    opening_an_older_project(scratch);
    std::printf("%d failed\n", g_failed);
    return g_failed == 0 ? 0 : 1;
}
