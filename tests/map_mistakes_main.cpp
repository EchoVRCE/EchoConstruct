// map_mistakes_tests --corpus <dir> --roster <file>: Check map's own rules on the stock arena. The untouched level has no
// mistake, each beginner's mistake is found on the right object, and a deleted object is missed by what used it.
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <functional>
#include <string>

#include <echo/assembler/carried_stage.hpp>
#include <echo/assembler/package.hpp>
#include <echo/bakes/bake.hpp>
#include <echo/codecs/cr_table.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/document-model/gameplay.hpp>
#include <echo/document-model/nested_edit.hpp>
#include <echo/persistence/blob_ref.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <echo/persistence/stock_scripts.hpp>
#include <echo/scripting/model_parts.hpp>
#include <echo/spec-registry/registry.hpp>
#include <ui/bake_job.hpp>
#include <ui/blockout.hpp>
#include <ui/collision_overlay.hpp>
#include <ui/controller.hpp>
#include <ui/finding_producers.hpp>
#include <ui/fixed_walls.hpp>
#include <ui/gated_insert.hpp>
#include <ui/map_builder.hpp>
#include <ui/map_file_open.hpp>
#include <ui/map_mistakes.hpp>
#include <ui/map_templates.hpp>
#include <ui/object_links.hpp>
#include <ui/preflight.hpp>
#include <ui/rules_gaps.hpp>
#include <ui/script_export.hpp>
#include <ui/volume_kinds.hpp>

#include "scratch_dir.hpp"
#include "stock_fixture.hpp"

using namespace echo;

namespace {
int failures = 0;

void check(bool ok, const std::string& what) {
    std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what.c_str());
    failures += !ok;
}

model::Actor& object(model::Document& doc, ActorId id) { return *std::ranges::find(doc.actors, id, &model::Actor::id); }

void places(ui::EditorController& c, const model::Document& arena, const std::vector<codecs::Triangle>& walls) {
    const auto    stock = codecs::import_pose_map(arena);
    const auto    game = model::gameplay::read_gameplay(arena);
    const ActorId spawn = game.spawns[1].actor, other = game.spawns[2].actor, goal = game.goals[0].actor, disc = game.discs[0].actor;
    const auto    solid = [&] {
        for (const codecs::Triangle& w : walls) {
            for (const f32 y : {-0.05f, 0.05f}) {
                const Vec3 at{(w[0].x + w[1].x + w[2].x) / 3, (w[0].y + w[1].y + w[2].y) / 3 + y, (w[0].z + w[1].z + w[2].z) / 3};
                if (std::abs(at.x) < 10 && std::abs(at.z) < 60 && ui::inside_solid(at, walls)) return at;
            }
        }
        return Vec3{};
    }();
    using Mistake = ui::PlaceMistake;
    const struct {
        const char*                           what;
        std::function<void(model::Document&)> make;
        std::optional<Mistake>                found;
        ActorId                               on;
    } kRows[] = {
        {"the untouched arena has no misplaced object", [](model::Document&) {}, {}, {}},
        {"a spawn point moved a little is fine", [&](model::Document& d) { object(d, spawn).transform.pos.x += 0.4f; }, {}, {}},
        {"a spawn point far outside", [&](model::Document& d) { object(d, spawn).transform.pos = {500, 0, 0}; }, Mistake::OutsideLevel, spawn},
        {"the disc below the level", [&](model::Document& d) { object(d, disc).transform.pos.y = -400; }, Mistake::OutsideLevel, disc},
        {"a spawn point inside something solid", [&](model::Document& d) { object(d, spawn).transform.pos = solid; }, Mistake::InWall, spawn},
        {"a spawn point on another", [&](model::Document& d) { object(d, spawn).transform.pos = object(d, other).transform.pos; }, Mistake::SamePlace, other},
        {"a goal turned around", [&](model::Document& d) { object(d, goal).transform.rot = {0, 1, 0, 0}; }, Mistake::FacesAway, goal},
        {"a kill zone over a spawn point",
         [&](model::Document& d) {
             Trs at = object(d, spawn).transform;
             at.scale = {1, 1, 1};
             // Added as the editor does it: adding also stores what the zone's box is measured from.
             if (!c.add_event_volume(at, ui::volumes::scratch_component(*ui::volumes::volume_kind("kill")), "kill", "Add kill zone").ok()) return;
             d = c.document();
             (void)c.undo();
         },
         Mistake::KillZone, spawn},
    };
    for (const auto& row : kRows) {
        model::Document doc = arena;
        row.make(doc);
        const auto found = ui::misplaced(doc, {&*stock, false, [&] { return walls; }});
        const bool ok = row.found ? std::ranges::any_of(found, [&](const ui::Misplaced& m) { return m.mistake == *row.found && m.actor == row.on; }) : found.empty();
        check(ok, row.what);
    }
}

void links(ui::EditorController& c, const model::Document& stock) {
    check(ui::lost_links(c.document(), &stock, {}).empty(), "the untouched arena has no lost link");
    std::array<int, 6> asked{};
    bool               same = true;
    for (std::size_t i = 0; i < stock.actors.size(); i += 9) {
        const auto before = ui::links_to(stock, {static_cast<u64>(stock.actors[i].nodeid)}, {});
        if (before.empty() || asked[static_cast<std::size_t>(before.front().use)]++ != 0) continue;
        const std::array ids{stock.actors[i].id};
        c.select(ids, ui::SelectMode::Replace);
        if (!c.delete_selected().ok()) continue;
        std::size_t users = 0;
        for (const ui::LostLink& l : before) users += model::find_actor(c.document(), l.user) != nullptr;
        const auto after = ui::lost_links(c.document(), &stock, {});
        same &= after.size() >= users;
        c.undo();
        same &= ui::lost_links(c.document(), &stock, {}).empty();
    }
    check(same && std::ranges::count_if(asked, [](int n) { return n > 0; }) >= 3,
          "whatever used a deleted object is still known after the delete emptied its fields, and undo clears it");
    const auto lost_by_step = [&](u64 zone, const char* type = "R15NetVolumeNumberOfPlayersInVolumeExpression", const char* input = "actor") {
        script::GraphNode step;
        step.type = type;
        step.literals[input] = {script::PinType::Symbol, zone, {}};
        step.literals["component"] = {script::PinType::Symbol, ~0ull, {}};
        auto graph = std::make_shared<script::AuthoredGraph>();
        graph->nodes.push_back(std::move(step));
        ui::link_object_symbols(*graph);
        const std::array<ui::GraphOnObject, 1> on{{{stock.actors[0].id, graph}}};
        return ui::lost_links(c.document(), &stock, on);
    };
    const auto missed = lost_by_step(0x12345678ull);
    check(lost_by_step(static_cast<u64>(stock.actors[1].nodeid)).empty() && missed.size() == 1 && missed[0].user == stock.actors[0].id
              && missed[0].use == ui::LinkUse::Script,
          "a step about a zone that isn't in the map is found on the object that runs the script");
    check(lost_by_step(0x12345678ull, "R15NetUserInVolumeExpression", "volume").size() == 1
              && lost_by_step(static_cast<u64>(stock.actors[1].nodeid), "R15NetUserInVolumeExpression", "volume").empty(),
          "so is the zone of \"is this player in a zone\"");
    check(lost_by_step(static_cast<u64>(rad_hash("game_frisbee"))).empty() && lost_by_step(static_cast<u64>(rad_hash("Player"))).empty(),
          "a step about the disc by its second name, or about the player, misses no object");
    const ActorId    disc = model::gameplay::read_gameplay(c.document()).discs.front().actor;
    const std::array ids{disc};
    c.select(ids, ui::SelectMode::Replace);
    const bool deleted = c.delete_selected().ok();
    check(deleted && c.validation().errors() == 0 && std::ranges::any_of(c.validation().issues(), [](const model::ValidationIssue& i) {
              return i.severity == Severity::Warning && (i.code == "VAL.MODE.ARENA.DISC" || i.code == "VAL.DISC.MISSING");
          }),
          "the stock arena without its disc is told and can be exported, though a second disc-like object stays below the floor");
}

bool rules_script(u64 asset) { return asset == 0x08317E89CC3AE611ull || asset == 0x6FA8CC9CD721A563ull; }

// The map a maker of an own mode has: the same objects, without the script that runs the match.
model::Document without_rules(const model::Document& from, const script::GraphStore& store) {
    model::Document doc = from;
    for (const script::Attached& on : script::attached_scripts(from, store, "own_mode")) {
        if (rules_script(on.asset)) std::erase_if(object(doc, on.actor).components, [&](const model::ComponentInstance& c) { return c.instance_name == on.instance; });
    }
    return doc;
}

model::Document without_scripts(const ui::EditorController& c, u64 asset) {
    model::Document doc = c.document();
    for (const script::Attached& on : script::attached_scripts(c.document(), *c.session().graphs(), c.session().export_map_name())) {
        if (!on.graph && on.asset == asset) std::erase_if(object(doc, on.actor).components, [&](const model::ComponentInstance& s) { return s.instance_name == on.instance; });
    }
    return doc;
}

double slowest_look_ms = 0;

std::vector<ui::RulesGap> look_for_gaps(const ui::EditorController& c, const model::Document& doc) {
    std::vector<ui::RulesGap> gaps;
    double                    took = 1e9;
    for (int look = 0; look < 3; ++look) {   // the best of three: other programs run beside a test
        const auto start = std::chrono::steady_clock::now();
        gaps = ui::rules_gaps(doc, c.session().graphs().get(), c.session().export_map_name(), nullptr, false);
        took = std::min(took, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
    }
    slowest_look_ms = std::max(slowest_look_ms, took);
    return gaps;
}

std::vector<ui::RulesGap> gaps_without_rules(const ui::EditorController& c) {
    return look_for_gaps(c, without_rules(c.document(), *c.session().graphs()));
}

const ui::RulesGap* gap_of(const std::vector<ui::RulesGap>& gaps, ui::RulesGapKind kind) {
    const auto at = std::ranges::find(gaps, kind, &ui::RulesGap::kind);
    return at == gaps.end() ? nullptr : &*at;
}

void repaired(ui::EditorController& c, ui::RulesGapKind kind, const std::string& what) {
    const auto before = gaps_without_rules(c);
    const ui::RulesGap* gap = gap_of(before, kind);
    if (gap == nullptr) return check(false, what + ": told");
    const Status done = ui::repair_rules_gap(c, kind, gap->actors);
    if (!done.ok()) std::printf("      %s\n", done.diagnostics().front().message.c_str());
    const script::NodeCatalog* catalog = ui::script_catalog();
    const bool closed = gap_of(gaps_without_rules(c), kind) == nullptr;
    bool       runs   = done.ok() && closed;
    std::printf("      repair ok %d, gap closed %d, script steps known %d\n", done.ok(), closed, catalog != nullptr);
    if (catalog != nullptr) {
        for (const std::string& name : c.session().graphs()->names()) {
            for (const auto& r : script::unsupported_constructs(*c.session().graphs()->get(name), *catalog, c.document())) {
                std::printf("      %s: %s\n", name.c_str(), r.message.c_str());
                runs = false;
            }
        }
    } else {
        runs = false;
    }
    c.undo();
    check(runs && gap_of(gaps_without_rules(c), kind) != nullptr, what + ": told, repaired by one step, told again after undo");
}

// A maker's own match: the game's rules script is taken off its object, then a script of the maker's own is put in.
void own_rules_export(ui::EditorController& c, const std::filesystem::path& corpus) {
    const std::size_t depth = c.session().commands().undo_depth();
    bool              removed = false;
    for (const script::Attached& on : script::attached_scripts(c.document(), *c.session().graphs(), "own_mode")) {
        if (!rules_script(on.asset)) continue;
        const auto& components = model::find_actor(c.document(), on.actor)->components;
        const auto  row = std::ranges::find(components, on.instance, &model::ComponentInstance::instance_name);
        removed = c.remove_component(on.actor, static_cast<int>(row - components.begin()), "Remove the rules").ok();
    }
    const auto scripts_in_export = [&](const model::Document& doc) {
        const auto    blobs = persist::resolve_carried(c.session().carried(), corpus);
        const auto    package = assemble_or_refuse(doc, blobs.value());
        const auto    script = std::ranges::find(codecs::cr_emitters(), std::string_view("CScriptCRWin10"), &codecs::CrEmitter::type_name);
        std::size_t   at = 0;
        for (const Diagnostic& d : package.diagnostics()) {
            if (d.severity == Severity::Blocking) std::printf("      %s %s\n", d.code.c_str(), d.message.c_str());
        }
        if (!package.has_value()) return std::size_t{0};
        for (const Package::IndexEntry& file : package.value().index()) {
            if (file.type == script->type) {
                const auto* layout = registry::cr_layout_for_type(registry::type_key_of_name(script->type_name));
                const auto  table = codecs::decode_cr_table(*layout, package.value().bytes().subspan(at, file.bytes));
                return table.has_value() ? table.value().records.size() : std::size_t{0};
            }
            at += file.bytes;
        }
        return std::size_t{0};
    };
    const auto scripts_in_map = [&] { return script::attached_scripts(c.document(), *c.session().graphs(), "own_mode").size(); };
    check(removed && scripts_in_map() > 0 && scripts_in_export(c.document()) == scripts_in_map(), "an arena without the rules script is written with all its other scripts");

    // What editors up to 0.2.1 saved after a script was removed: the rows behind it kept their numbers.
    model::Document gap = c.document();
    for (model::Actor& actor : gap.actors) {
        for (model::ComponentInstance& comp : actor.components) {
            if (comp.system != codecs::system_of_type("CScriptCRWin10")) continue;
            const auto row = std::ranges::find(comp.fields, codecs::slot_field(), &std::pair<FieldId, model::FieldValue>::first);
            if (u32& number = std::get<u32>(row->second.v); number >= 3) ++number;
        }
    }
    check(scripts_in_export(gap) == scripts_in_map(), "a map saved with a gap in its script rows is written with all its scripts");

    const bool made = ui::repair_rules_gap(c, ui::RulesGapKind::DiscCantScore, std::array{model::gameplay::read_gameplay(c.document()).discs.front().actor}).ok();
    check(made && scripts_in_export(c.document()) == scripts_in_map(), "and with a script of the maker's own as well");
    ui::set_producer_context_source([](const ui::EditorController& from) {   // the editor does this at its start
        ui::ProducerContext context;
        context.graphs = from.session().graphs().get();
        return context;
    });
    const auto found = ui::preflight(c, c.session().graphs().get(), ui::PreflightIntent::Export, std::string(c.session().export_map_name()), {}, {});
    ui::set_producer_context_source(nullptr);
    const auto rules = std::ranges::find(found, std::string("VAL.MODE.ARENA.RULES"), &ui::PreflightFinding::code);
    check(c.validation().errors() == 0 && rules != found.end() && rules->severity == Severity::Warning && rules->fix == ui::PreflightFix::RestoreKit
              && rules->hint.starts_with("That's fine if your own script does this."),
          "the missing rules are a warning with a repair, and fine for a map with a script of its own");
    while (c.session().commands().undo_depth() > depth) c.undo();
}

void rules(ui::EditorController& c, const std::filesystem::path& corpus) {
    using Kind = ui::RulesGapKind;
    if (!c.open_stock_level(corpus, "mpl_arena_a").ok()) return check(false, "mpl_arena_a opens again");
    repaired(c, Kind::DiscCantScore, "a disc without the rules script");
    repaired(c, Kind::GoalShuts, "goals without the rules script");
    own_rules_export(c, corpus);
    const auto spawns = model::gameplay::read_gameplay(c.document()).spawns;
    const auto second = std::ranges::find(spawns, 101u, &model::gameplay::Spawn::id);
    const std::array ids{second->actor};
    c.select(ids, ui::SelectMode::Replace);
    const bool deleted = c.delete_selected().ok();
    check(deleted && gap_of(gaps_without_rules(c), Kind::SpawnNumbers) != nullptr, "orange without spawn point 101");
    repaired(c, Kind::SpawnNumbers, "a gap in the spawn numbers");

    bool payload = false;
    for (const char* level : {"mpl_combat_dyson", "mpl_combat_combustion", "mpl_combat_fission", "mpl_combat_gauss"}) {
        if (!c.open_stock_level(corpus, level).ok()) continue;
        const auto gaps = gaps_without_rules(c);
        payload |= gap_of(gaps, Kind::PayloadStopped) != nullptr;
        check(gap_of(gaps, Kind::CaptureLocked) == nullptr, std::string(level) + ": a capture point the maker didn't place is not told");
        // Requirement: a private combat match that nobody can start is told before the export; the game's own maps can be started.
        const auto nobody_ready = [&](const model::Document& doc, bool private_combat) {
            return gap_of(ui::rules_gaps(doc, c.session().graphs().get(), c.session().export_map_name(), nullptr, private_combat), Kind::NobodyReady) != nullptr;
        };
        const model::Document bare = without_scripts(c, 0xD4653FC2065E8184ull);
        check(!nobody_ready(c.document(), true) && nobody_ready(bare, true) && !nobody_ready(bare, false),
              std::string(level) + ": without its podium only a private match is told to never start");
    }
    check(payload, "a payload without the rules script stands still");
}

// Every combat starting map keeps Dyson's capture point, because the match's scripts name it. Only the capture map has its kit.
void capture_points(ui::EditorController& c, const std::filesystem::path& corpus) {
    using Kind = ui::RulesGapKind;
    const auto make = [&](const std::string& key) {
        const auto t = ui::read_template(std::filesystem::path(ECHO_SOURCE_DIR) / "data" / "templates" / (key + ".tsv"));
        return t.has_value() && ui::create_from_template(c, corpus, t.value(), "own_map", t.value().parent).ok()
            && model::find_actor_by_nodeid(c.document(), static_cast<ActorNameHash>(0x511822C28F234D84ull)) != nullptr;
    };
    const bool blank = make("blank_combat");
    const auto gaps = gaps_without_rules(c);
    check(blank && gap_of(gaps, Kind::CaptureLocked) == nullptr && gap_of(gaps, Kind::PayloadStopped) == nullptr,
          "blank_combat: what is left over from Dyson is not told");
    if (!make("combat_capture_point")) return check(false, "combat_capture_point opens");
    repaired(c, Kind::CaptureLocked, "a placed capture point without the rules script");
}

constexpr u64 kGoHome = 0xC7A0B2702ADF162Bull;   // mp_game_client_state

std::vector<model::ComponentInstance> go_home_rows(const ui::EditorController& c) {
    std::vector<model::ComponentInstance> rows;
    for (const script::Attached& on : script::attached_scripts(c.document(), *c.session().graphs(), c.session().export_map_name())) {
        if (on.asset != kGoHome) continue;
        for (const model::ComponentInstance& row : model::find_actor(c.document(), on.actor)->components)
            if (row.instance_name == on.instance) rows.push_back(row);
    }
    return rows;
}

// Requirement: a match that ends and leaves its players there is told before the export, with a way out that this editor has.
void way_home(ui::EditorController& c, const std::filesystem::path& corpus) {
    using Kind = ui::RulesGapKind;
    const auto told = [&] { return gap_of(look_for_gaps(c, c.document()), Kind::NobodyGoesHome) != nullptr; };
    for (const char* level : {"mpl_arena_a", "mpl_combat_dyson"}) {
        if (!c.open_stock_level(corpus, level).ok()) return check(false, std::string(level) + " opens again");
        const auto stock = go_home_rows(c);
        const auto hosts = script::attached_scripts(c.document(), *c.session().graphs(), c.session().export_map_name());
        const auto host = std::ranges::find(hosts, kGoHome, &script::Attached::asset);
        if (stock.size() != 1) return check(false, std::string(level) + " has the script that takes players home once");
        auto        off = persist::author_set_stock_script(c.document(), kGoHome, false);
        const bool  switched = off.has_value() && c.submit_command(std::move(off.value()), "Switch off").ok();
        const auto  off_gaps = look_for_gaps(c, c.document());
        const auto* off_gap = gap_of(off_gaps, Kind::NobodyGoesHome);
        const bool  on_again = off_gap != nullptr && off_gap->hint.find("switched off") != std::string::npos
                            && ui::repair_rules_gap(c, Kind::NobodyGoesHome, off_gap->actors).ok() && !told() && go_home_rows(c).size() == 1;
        check(switched && on_again && c.undo() && told() && c.undo() && !told(), std::string(level) + ": the script is switched off: told, and the button switches it on");
        const auto& parts = model::find_actor(c.document(), host->actor)->components;
        const auto  part = std::ranges::find(parts, host->instance, &model::ComponentInstance::instance_name);
        const bool  removed = c.remove_component(host->actor, static_cast<int>(part - parts.begin()), "Remove").ok();
        const auto  gaps = look_for_gaps(c, c.document());
        const auto* gap = gap_of(gaps, Kind::NobodyGoesHome);
        // As in an opened exported map: a script that is neither the game's nor readable here.
        model::Document foreign = c.document();
        const auto      other = std::ranges::find_if(hosts, [](const script::Attached& on) { return on.asset != kGoHome && !rules_script(on.asset); });
        for (model::ComponentInstance& row : object(foreign, other->actor).components)
            if (row.instance_name == other->instance)
                for (auto& [id, value] : row.fields)
                    if (id == codecs::record_field_id(row.system, "scriptasset")) value.v = u64{0x1234};
        check(gap != nullptr && gap_of(look_for_gaps(c, foreign), Kind::NobodyGoesHome) == nullptr, std::string(level) + ": a map with a script that can't be read isn't told");
        const bool  repaired = gap != nullptr && ui::repair_rules_gap(c, Kind::NobodyGoesHome, gap->actors).ok() && !told();
        const auto  now = go_home_rows(c);
        bool        same = now.size() == 1 && now[0].instance_name == stock[0].instance_name && now[0].fields.size() == stock[0].fields.size();
        for (std::size_t i = 0; same && i < now[0].fields.size(); ++i) {
            const auto& [id, value] = now[0].fields[i];
            const auto was = std::ranges::find(stock[0].fields, id, [](const auto& f) { return f.first; });
            const auto number = [](const model::FieldValue& field) {
                return std::visit([](const auto& v) -> std::optional<u64> {
                    if constexpr (std::is_arithmetic_v<std::decay_t<decltype(v)>>) return static_cast<u64>(v);
                    else return std::nullopt;
                }, field.v);
            };
            if (id == codecs::slot_field()) continue;
            same = was != stock[0].fields.end() && number(value) && number(value) == number(was->second);
            if (!same) std::printf("      field %u differs from the game's row\n", static_cast<unsigned>(id));
        }
        check(removed && repaired && same, std::string(level) + ": without the script that takes players home it is told, and the button brings the game's own row back");
        check(c.undo() && told(), std::string(level) + ": one undo takes the repair back");
        // The same map without the game's rules: only an end of the maker's own counts, and a step that a player's machine runs is a way home.
        const auto own_mode_told = [&] { return gap_of(gaps_without_rules(c), Kind::NobodyGoesHome) != nullptr; };
        const auto add_own = [&](const char* name, std::initializer_list<const char*> steps) {
            script::AuthoredGraph graph;
            for (const char* type : steps) {
                script::GraphNode node;
                node.id = static_cast<u32>(graph.nodes.size()) + 1;
                node.type = type;
                if (node.id > 1) graph.links.push_back({node.id - 1, 0, node.id});
                graph.nodes.push_back(std::move(node));
            }
            return ui::detail::store_level_graph(c, name, host->actor, std::move(graph), name).has_value();
        };
        const bool endless = !own_mode_told();
        const bool server_end = add_own("own_end", {"OnStart", "R15NetIsServerNode", "R15NetReturnToLobbyNode"}) && own_mode_told();
        const bool own_way = add_own("own_way", {"OnStart", "R15LeaveMPGameNode"}) && !own_mode_told();
        check(endless && server_end && own_way, std::string(level) + ": a mode without an end isn't told, an end on the server is, and a way home of the maker's own closes it");
    }
}

void no_false_alarms(ui::EditorController& c, const std::filesystem::path& corpus) {
    std::size_t maps = 0;
    std::string alarms;
    const auto  look = [&](const std::string& map) {
        ++maps;
        std::size_t rules = 0;
        for (const script::Attached& on : script::attached_scripts(c.document(), *c.session().graphs(), c.session().export_map_name())) rules += rules_script(on.asset);
        std::printf("      %-34s match rules %zu, takes players home %zu\n", map.c_str(), rules, go_home_rows(c).size());
        for (const ui::RulesGap& gap : look_for_gaps(c, c.document())) alarms += "\n      " + map + ": " + gap.message;
    };
    for (const ui::StockLevelEntry& level : ui::enumerate_stock_levels(corpus, c.session().names())) {
        if (c.open_stock_level(corpus, level.name.empty() ? level.stem : level.name).ok()) look(level.name.empty() ? level.stem : level.name);
    }
    const std::size_t           levels = maps;
    const std::filesystem::path templates = std::filesystem::path(ECHO_SOURCE_DIR) / "data" / "templates";
    std::size_t                 listed = 0;
    for (const auto& read : {ui::read_templates(templates), ui::read_starter_templates(templates)}) {
        for (const Result<ui::MapTemplate>& t : read) {
            ++listed;
            if (!t.has_value()) {
                std::printf("      a template can't be read: %s\n", t.diagnostics().front().message.c_str());
                continue;
            }
            const Status made = ui::create_from_template(c, corpus, t.value(), "own_map", t.value().parent);
            const std::string& key = t.value().key;
            if (!made.ok()) {
                std::printf("      %s: %s\n", key.c_str(), made.diagnostics().front().message.c_str());
                continue;
            }
            look(key);
            if (key.starts_with("true_blank_") && key != "true_blank_social") {
                check(go_home_rows(c).size() == 1, key + ": a new map has the script that takes players home, as the hint says");
            }
        }
    }
    std::printf("      %zu levels, %zu of %zu templates; the slowest look took %.2f ms\n", levels, maps - levels, listed, slowest_look_ms);
    check(levels > 20 && maps - levels == listed && alarms.empty(), "no game level and no template is told that its rules are missing" + alarms);
}

// Requirement: what a map from a template never had is not told as deleted, before saving and after opening it again, also on
// a PC whose templates aren't made yet. What its maker does delete is told once the template can be read.
void reopened_blanks(ui::EditorController& c, const std::filesystem::path& corpus) {
    const std::filesystem::path scratch = test::make_scratch_dir("map_mistakes");
    const auto lost = [&](const ui::EditorController::TemplateGap& gap, bool unread) {
        return ui::lost_links(c.document(), ui::stock_to_compare(c.document(), corpus, c.session().settings().level_name, gap, unread), {}, gap.missing).size();
    };
    const auto quiet = [&] {
        const auto found = ui::preflight(c, c.session().graphs().get(), ui::PreflightIntent::Export, std::string(c.session().export_map_name()), {}, {});
        return ui::template_unread(c.session()) && lost(c.template_gap(), true) == 0
            && std::ranges::none_of(found, [](const ui::PreflightFinding& f) { return f.code == "VIS.FILL_OPENS" && f.severity != Severity::Info; });
    };
    for (const std::string key : {"true_blank_arena", "true_blank_combat", "true_blank_social"}) {
        auto t = ui::read_template(std::filesystem::path(ECHO_SOURCE_DIR) / "data" / "templates" / (key + ".tsv"));
        if (!t.has_value()) return check(false, key + " reads");
        t.value().key = "not_made_on_this_pc";
        const bool made = ui::create_from_template(c, corpus, t.value(), "own_map", t.value().parent).ok() && quiet();
        const auto before = codecs::actor_fingerprints(c.document());
        const bool opened = c.save_project(scratch / (key + ".emk2")).ok() && c.open_project(scratch / (key + ".emk2")).ok();
        check(made && opened && codecs::actor_fingerprints(c.document()) == before && quiet(),
              key + ": saved and opened again it has the same objects, and Check map blames nobody for what the template leaves out");
        if (key != "true_blank_arena") continue;

        ui::EditorController::TemplateGap gap;
        gap.source = t.value().source;
        const std::size_t untouched = lost(gap, false);
        for (const u64 kept : t.value().keep) {
            const model::Actor* actor = model::find_actor_by_nodeid(c.document(), static_cast<ActorNameHash>(kept));
            if (actor == nullptr || ui::links_to(c.document(), {kept}, {}).empty()) continue;
            const std::array ids{actor->id};
            c.select(ids, ui::SelectMode::Replace);
            if (!c.delete_selected().ok()) continue;
            gap.missing = {kept};
            break;
        }
        check(untouched == 0 && !gap.missing.empty() && lost(gap, false) > 0, "a piece of the template that is deleted is told to what used it");
    }
    test::remove_tree(scratch);
}

// A section of a lobby and a tutorial lack what a social map needs; a lobby of its own has it.
void reopened_exports(ui::EditorController& c, const std::filesystem::path& corpus) {
    const std::filesystem::path scratch = test::make_scratch_dir("reopened_exports");
    const bool                  ready = testing::fixture_stock_index(scratch / "stock").has_value();
    const auto export_as = [&](const std::string& file) {
        ui::ExportOptions options{"own_map", scratch / file};
        options.install_root = scratch / "stock" / "install";
        const auto written = ui::export_session(ui::snapshot_for_export(c.session()), options, "map_mistakes_tests");
        const auto bytes = fs_bytes::read_all_bytes(scratch / file);
        return written.has_value() && bytes.has_value() ? bytes.value() : std::vector<u8>{};
    };
    const auto stopped = [&] { return std::ranges::any_of(c.validation().issues(), [](const auto& i) { return i.severity == Severity::Blocking; }); };
    for (const auto& [level, own_lobby] : {std::pair<std::string, bool>{"mpl_lobby_b_arena", false}, {"mpl_tutorial_boost", false}, {"mpl_lobby_b2", true}}) {
        const bool exported = ready && c.open_stock_level(corpus, level).ok() && !export_as(level + ".kfclvl").empty();
        const bool opened = exported && ui::open_map_file(c, scratch / (level + ".kfclvl"), corpus).ok();
        const auto before = opened ? export_as("opened.kfclvl") : std::vector<u8>{};
        const std::filesystem::path project = scratch / (level + ".emk2");
        const bool saved = opened && c.save_project(project).ok() && c.open_project(project).ok();
        check(saved && !stopped(), level + ": exported, opened, saved and opened again, nothing stops its next export");
        check(saved && !before.empty() && export_as("saved.kfclvl") == before, level + ": saving changes no byte of that export");
        check(saved && (c.document().level.mode == model::StoredMode::Social) == own_lobby,
              level + (own_lobby ? ": it stays a social map players join" : ": it isn't taken for a map players join on its own"));
    }
    test::remove_tree(scratch);
}

// What the light bake is given, without the numbers a file gives its rows anew.
std::string bake_light(const ui::EditorController& c) {
    const Result<bakes::BakeInputs> in = ui::BakePipeline().gather(ui::snapshot_for_export(c.session()), bakes::BakeQuality::Preview, {});
    if (!in.has_value()) return "refused";
    std::vector<std::string> rows;
    char                     line[256];
    for (const bakes::BakeLight& l : in.value().lights) {
        std::snprintf(line, sizeof line, "lamp %u %u %.4f %.4f %.4f  %.4f %.4f %.4f %.4f %.4f  %u %d %d\n", static_cast<u32>(l.kind), l.flags, l.position.x, l.position.y,
                      l.position.z, l.colour.r, l.colour.g, l.colour.b, l.intensity, l.range, static_cast<u32>(l.rule.route), l.rule.bounce_in_gi, l.baked);
        rows.push_back(line);
    }
    for (const bakes::BakeMaterial& m : in.value().materials) {
        if (m.emissive_factor.r + m.emissive_factor.g + m.emissive_factor.b == 0) continue;
        std::snprintf(line, sizeof line, "glow %.5f %.5f %.5f\n", m.emissive_factor.r, m.emissive_factor.g, m.emissive_factor.b);
        rows.push_back(line);
    }
    std::ranges::sort(rows);
    bakes::LightAssignment rules = in.value().assignment;
    rules.overrides.clear();   // by row; each lamp's own rule is above
    std::string out = bakes::serialise(rules) + "\n";
    for (const std::string& row : rows) out += row;
    return out;
}

// Requirement: a new map opened from its export has its lighting worked out from what its project has. The shipped values
// of a copy of a game level aren't in the file: it opens as before, and says so.
void reopened_new_maps(ui::EditorController& c, const std::filesystem::path& corpus) {
    const std::filesystem::path scratch = test::make_scratch_dir("reopened_light");
    const bool                  ready = testing::fixture_stock_index(scratch / "stock").has_value();
    const auto stock = dist::StockIndex::load(scratch / "stock" / "install", corpus);
    const auto export_as = [&](const std::string& file) {
        auto built = ui::build_map_file(ui::snapshot_for_export(c.session()), ui::ExportOptions{"own_map"}, "map_mistakes_tests");
        if (!built.has_value()) return std::vector<u8>{};
        const Status wrote = dist::write_map_file(built.value().map, stock.value(), scratch / file);
        const auto   bytes = fs_bytes::read_all_bytes(scratch / file);
        return wrote.ok() && bytes.has_value() ? bytes.value() : std::vector<u8>{};
    };
    const auto open = [&](const std::string& map) {
        if (map.starts_with("mpl_")) return c.open_stock_level(corpus, map).ok();
        const auto t = ui::read_template(std::filesystem::path(ECHO_SOURCE_DIR) / "data" / "templates" / (map + ".tsv"));
        return t.has_value() && ui::create_from_template(c, corpus, t.value(), "own_map", t.value().parent).ok();
    };
    // The sun brighter and one lamp more.
    const auto edit = [&] {
        const LightId      sun = c.document().lights[0].id;
        model::LightFields fields = model::read_fields(c.document().lights[0]);
        fields.intensity *= 1.5f;
        ui::Transform at;
        at.pos = {1, 2, 3};
        return c.set_light_fields(sun, fields).ok() && c.add_light(LightKind::Point, model::LightUse::Both, at).has_value();
    };
    const auto unchanged = [&] {
        const auto now = ui::BakePipeline().stock_fingerprints(ui::snapshot_for_export(c.session()));
        return now.has_value() && !bakes::compare(ui::lighting_fingerprints(c.session()), now.value()).lighting_stale;
    };
    for (const std::string map : {"true_blank_arena", "true_blank_combat", "true_blank_social"}) {
        const bool        made = ready && stock.has_value() && open(map);
        const std::string project = made ? bake_light(c) : "";
        const auto        file = export_as("map.kfclvl");
        const bool        edited = made && edit();
        const std::string project_edited = edited ? bake_light(c) : "";
        const bool        exported = !file.empty() && !export_as("edited.kfclvl").empty() && project != project_edited;

        const bool opened = exported && ui::open_map_file(c, scratch / "map.kfclvl", corpus).ok();
        check(opened && bake_light(c) == project && !c.session().lighting_request(), map + ": opened from its export, its light is worked out from the same lamps and rules");
        check(opened && unchanged(), map + ": and the finished lighting in the file still counts");
        const std::filesystem::path project_file = scratch / (map + ".emk2");
        check(opened && c.save_project(project_file).ok() && c.open_project(project_file).ok() && bake_light(c) == project && !c.session().lighting_request(),
              map + ": saved as a project it keeps them");
        check(opened && edit() && bake_light(c) == project_edited, map + ": an edit there gives the light of the same edit in the project");
        check(opened && ui::open_map_file(c, scratch / "edited.kfclvl", corpus).ok() && bake_light(c) == project_edited,
              map + ": lamps the maker changed or added before the export stay as he left them");
    }
    const auto as_before = [&](const std::string& file) {
        return !export_as(file).empty() && ui::open_map_file(c, scratch / file, corpus).ok() && c.document().level.law.empty() && c.session().lighting_request();
    };
    check(ready && open("true_blank_arena") && c.delete_lights(std::array{c.document().lights[1].id}).ok() && as_before("no_fill.kfclvl"),
          "a new map without its fill lamp isn't guessed at");
    check(ready && open("mpl_arena_a") && as_before("copy.kfclvl") && c.document().lights.size() == 138, "a copy of a game level opens as before");
    test::remove_tree(scratch);
}

// Bug of 26 December: in the game a map's lamp stayed on and its box stood still, because the lamp was no part of the object and
// the box was fixed scenery. Check map has to say both, and nothing about a step that never runs.
void steps_in_vain(ui::EditorController& c, const std::filesystem::path& corpus) {
    const auto found = [&](std::string_view code) {
        auto out = ui::script_target_findings(c.document(), *c.session().graphs(), c.session().export_map_name());
        std::erase_if(out, [&](const ui::PreflightFinding& f) { return f.code != code; });
        return out;
    };
    ui::Transform at;
    at.pos = {0, 2, 0};
    const bool ready = c.open_stock_level(corpus, "mpl_arena_a").ok()
                       && ui::repair_rules_gap(c, ui::RulesGapKind::DiscCantScore, std::array{model::gameplay::read_gameplay(c.document()).discs.front().actor}).ok()
                       && ui::add_blockout(c, ui::default_blockout(ui::BlockoutShape::Box), at).ok();
    const auto placed = std::ranges::find_if(c.document().actors, [&](const model::Actor& a) { return ui::imported_static_model(c.document(), a); });
    if (!ready || placed == c.document().actors.end() || c.session().graphs()->names().empty())
        return check(false, "an arena with a box and a script of the maker's own");
    const model::Actor box = *placed;
    const std::string  script = c.session().graphs()->names().front();

    script::AuthoredGraph graph = *c.session().graphs()->get(script);
    const u32             start = graph.nodes.front().id, move = std::ranges::max(graph.nodes, {}, &script::GraphNode::id).id + 1, light = move + 1,
                          hide = light + 1, tint = hide + 1;
    for (const auto& [id, type] : {std::pair{move, "TransformSetPositionNode"}, std::pair{light, "SetLightIntensityNode"}, std::pair{hide, "ShowModelNode"},
                                   std::pair{tint, "SetModelLightColorNode"}}) {
        script::GraphNode step{.id = id, .type = type};
        step.literals["actor"] = {.type = script::PinType::Actor, .bits = static_cast<u64>(box.id)};
        graph.nodes.push_back(step);
    }
    const auto run = [&] { c.session().graphs()->set(script, std::make_shared<const script::AuthoredGraph>(graph)); };
    run();
    check(found("VAL.SCRIPT.TARGET").empty() && found("VAL.SCRIPT.NO_LIGHT").empty(), "steps nothing leads to are not told");

    graph.links.push_back({start, 0, move});
    graph.links.push_back({move, 0, light});
    graph.links.push_back({light, 0, hide});
    graph.links.push_back({hide, 0, tint});
    run();
    const auto parts = found("VAL.SCRIPT.NO_PART");
    check(parts.size() == 2 && parts[0].node == hide && parts[0].fix == ui::PreflightFix::MakeMovable && parts[1].node == tint &&
              parts[1].fix == ui::PreflightFix::RemoveScriptNode,
          "steps for a model part the box doesn't have are told, hiding it with the repair");
    const auto fixed = found("VAL.SCRIPT.TARGET"), lights = found("VAL.SCRIPT.NO_LIGHT");
    check(fixed.size() == 1 && fixed[0].actors == std::vector{box.id} && fixed[0].fix == ui::PreflightFix::MakeMovable,
          "a script that moves fixed scenery is told, with the repair");
    check(lights.size() == 1 && lights[0].node == light && lights[0].fix == ui::PreflightFix::RemoveScriptNode, "a step for an object's own light is told");
    check(fixed.size() == 1 && ui::let_scripts_move(c, fixed[0].actors).ok() && found("VAL.SCRIPT.TARGET").empty(), "after the repair the box is no longer told");

    // Bug of 27 December: "ShowModelNode can't find actor or model", every 3 s, on a box that scripts may move.
    const auto left = found("VAL.SCRIPT.NO_PART");
    check(left.size() == 1 && left[0].node == tint, "and hiding it is no longer told either");
    graph.node(hide)->literals["show"] = {.type = script::PinType::Bool, .bits = 0};
    const auto            game  = script::with_instance_switches(graph, c.document(), "");
    const script::GraphNode* step = game ? game->node(hide) : nullptr;
    const auto            names = script::model_parts(*model::find_actor(c.document(), box.id)).instances;
    check(step != nullptr && names.size() == 1 && step->type == "EnableComponentNode" && step->literals.at("component").bits == names[0] &&
              step->literals.at("type").bits == static_cast<u64>(rad_hash("InstanceModel")) && step->literals.at("enable").bits == 0 && !step->literals.contains("model"),
          "the export hides the box with the step the game uses for its kind of model");

    script::GraphNode waits{.id = tint + 1, .type = std::string(script::kOnEventType)};
    for (std::size_t k = 0; const char* event : {"delegate_OnNetTouchGrab", "delegate_OnItemAdded", "onkilled", "nobody_sends_this"})
        waits.literals[script::listener_literal("event", k++)] = {script::PinType::Symbol, static_cast<u64>(rad_hash(event)), event};
    graph.nodes.push_back(waits);
    run();
    const auto unsent = found("VAL.EVENT.NO_SENDER");
    check(unsent.size() == 1 && unsent[0].message.find("nobody_sends_this") != std::string::npos, "events the game or its server raises have a sender, others don't");
}
}  // namespace

int main(int argc, char** argv) {
    ui::HeadlessOptions options;
    for (int i = 1; i + 1 < argc; i += 2) {
        if (std::string(argv[i]) == "--corpus") options.corpus = argv[i + 1];
        if (std::string(argv[i]) == "--roster") options.roster = argv[i + 1];
    }
    const std::filesystem::path names = options.roster.parent_path().parent_path() / "recon" / "name_recovery";
    options.symbol_pool = names / "symbol_pool.txt";
    options.level_names = names / "level_names.json";
    ui::EditorController c;
    c.session().set_corpus(options.corpus);
    ui::load_headless_sources(c.session(), options);
    ui::EditOps ops;
    ops.remove = [](const model::Document& d, std::span<const ActorId> ids) { return persist::author_delete(d, ids); };
    ops.add_template = [&c](const model::Document& d, const persist::ActorTemplate& copy, const ui::Transform& at) {
        return persist::author_add(d, copy, at, c.session().map_name());
    };
    ops.compound = [](std::vector<persist::AuthoredCommand> parts, std::string label) {
        return persist::author_compound(std::move(parts), std::move(label));
    };
    c.set_edit_ops(std::move(ops));
    if (!c.open_stock_level(options.corpus, "mpl_arena_a").ok()) {
        std::printf("FAIL  mpl_arena_a does not open\n");
        return 1;
    }
    const model::Document arena = c.document();
    places(c, arena, ui::read_shipped_collision(*c.shipped_collision_input()).solver);
    links(c, arena);
    reopened_blanks(c, options.corpus);
    reopened_exports(c, options.corpus);
    reopened_new_maps(c, options.corpus);
    rules(c, options.corpus);
    capture_points(c, options.corpus);
    way_home(c, options.corpus);
    no_false_alarms(c, options.corpus);
    steps_in_vain(c, options.corpus);
    for (int i = 1; i + 1 < argc; i += 2) {
        if (std::string(argv[i]) != "--exported") continue;
        const bool opened = ui::open_map_file(c, argv[i + 1], options.corpus).ok();
        const auto gaps = look_for_gaps(c, c.document());
        std::printf("      %s: takes players home %zu\n", argv[i + 1], go_home_rows(c).size());
        check(opened && gap_of(gaps, ui::RulesGapKind::NobodyGoesHome) == nullptr, "an opened exported map isn't told that nobody goes home");
    }
    return failures == 0 ? 0 : 1;
}
