// The server file of a map: the stock arena against the server's recorded data, a small map from nothing, PC against Quest,
// and the time a big map takes. server_map_tests <game files> <out folder> [<Echo-RS src/engine/data>]
// The files it writes go through tools/server-map's checker.
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <set>
#include <thread>

#include <ui/play_job.hpp>
#include <ui/server_levels.hpp>
#include <ui/session.hpp>
#include <echo/assembler/collision_stage.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/json_resource.hpp>
#include <echo/codecs/physics_resource.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/tables.hpp>
#include <echo/document-model/mode_spec.hpp>
#include <echo/document-model/nested_edit.hpp>
#include <echo/foundation/data_overlay.hpp>
#include <echo/distribution/install_detect.hpp>
#include <echo/distribution/stock_index.hpp>
#include <echo/importers/stock_level.hpp>
#include <echo/mcp/json.hpp>
#include <ui/game_rules.hpp>
#include <ui/names.hpp>
#include <ui/script_export.hpp>
#include <ui/script_instances.hpp>
#include <ui/server_file.hpp>
#include <ui/server_map_source.hpp>

using namespace echo;
namespace fs = std::filesystem;
namespace sm = dist::server_map;

namespace {
int g_failed = 0;
void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_failed;
}
std::vector<u8> slurp(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}
u64 hash_of(std::string_view s) { return static_cast<u64>(rad_hash(s)); }
std::string hex16(u64 v) {
    char text[17];
    std::snprintf(text, sizeof text, "%016llx", static_cast<unsigned long long>(v));
    return text;
}

ui::LevelFile stock_files(const fs::path& game, std::vector<std::string> levels) {
    return [=](u64 type, u64 name) -> std::vector<u8> {
        for (const char* t : {"CActorDataResource", "CR15NetIdCR", "CR15FrisbeeCR", "CR15NetPhysicsCR", "CPhysicsCR", "CR15FlagCR", "CR15FlagBaseCR", "CEventCR", "CR15NetDamageableCR",
                              "CR15NetVarCR", "CR15NetAIWaypointCR", "CR15NetCaptureVolumeCR", "CR15TrackPointCR", "CR15NetPayloadCR", "CGameLevelResource", "CPhysicsResource", "CInstanceModelCR", "CModelCR"})
            if (const std::string full = std::string(t) + "Win10"; hash_of(full) == type)
                for (const std::string& l : levels)
                    if (hash_of(l) == name) return slurp(importers::corpus_file(game, full, l));
        std::printf("asked for an unknown file %016llx\n", static_cast<unsigned long long>(type));
        return {};
    };
}

std::vector<u8> unhex(const fs::path& p) {
    std::vector<u8> out;
    int             high = -1;
    for (const u8 c : slurp(p)) {
        const int v = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (v < 0) continue;
        if (high < 0) high = v;
        else out.push_back(static_cast<u8>(high << 4 | v)), high = -1;
    }
    return out;
}
template <class T> T at(const std::vector<u8>& b, std::size_t o) {
    T v{};
    if (o + sizeof v <= b.size()) std::memcpy(&v, b.data() + o, sizeof v);
    return v;
}

void save(const fs::path& to, const Result<sm::Written>& w) {
    if (!w.has_value()) {
        for (const Diagnostic& d : w.diagnostics()) std::printf("     %s\n", d.message.c_str());
        return;
    }
    std::ofstream(to, std::ios::binary) << w.value().json;
    std::printf("     %s, %zu bytes\n", to.string().c_str(), w.value().json.size());
    for (const sm::Note& n : w.value().notes) std::printf("     note: %s\n", n.text.c_str());
}

Result<ui::ServerMapSource> stock(const fs::path& game, const std::string& name, std::vector<ui::SourceLevel> levels, std::optional<std::vector<u8>> cart = {}) {
    std::vector<std::string> names;
    for (const ui::SourceLevel& l : levels) names.push_back(l.name);
    ui::ServerMapRequest r;
    r.name = r.stock = name;
    r.made_with = "server_map_tests";
    r.levels = std::move(levels);
    r.file = [level = stock_files(game, names), game, cart](u64 type, u64 name) {
        if (cart && type == hash_of("CR15NetPayloadCRWin10")) return *cart;
        std::vector<u8> bytes = level(type, name);
        if (bytes.empty() && type == hash_of("CPhysicsResourceWin10")) dist::read_corpus_file(game, type, name, bytes);   // an object's own
        return bytes;
    };
    return ui::server_map_source(r);
}

// Guards the values of a payload cart in Details: the game's own carts add none to the file, a changed one adds each.
void cart_values(const fs::path& game) {
    const CsNameHash         system = codecs::system_of_type("CR15NetPayloadCRWin10");
    const codecs::CrEmitter& emitter = *codecs::cr_emitter_for_system(system);
    const auto               track_of = [&](const std::string& level, std::optional<std::vector<u8>> cart) {
        const Result<ui::ServerMapSource> s = stock(game, level, {{"main", level}}, std::move(cart));
        return s.has_value() && s.value().map.track ? *s.value().map.track : sm::Track{};
    };
    for (const char* level : {"mpl_combat_gauss", "mpl_combat_fission"}) {
        const sm::Track t = track_of(level, {});
        check(!t.points.empty() && !t.accel_mps2 && !t.back_after_s && !t.back_factor && !t.back_per_defender, (std::string(level) + ": the game's cart has the usual values").c_str());
    }
    codecs::CrTable cart = codecs::decode_cr_table(emitter, slurp(importers::corpus_file(game, "CR15NetPayloadCRWin10", "mpl_combat_gauss"))).value();
    for (const auto& [name, value] : {std::pair{"accmpss", 2.5f}, {"revdelays", 1.5f}, {"revmult", 2.f}, {"slowrevscale", 0.25f}})
        for (auto& [id, v] : cart.records.front().fields)
            if (id == codecs::record_field_id(system, name)) v.v = value;
    const sm::Track t = track_of("mpl_combat_gauss", codecs::author_cr_table(emitter, cart).value());
    check(t.accel_mps2 == 2.5f && t.back_after_s == 1.5f && t.back_factor == 0.5f && t.back_per_defender == 0.05f, "a changed cart's acceleration, delay and roll-back reach the file");
}

// The numbers of each object that the rules of `flow` send to, by its name in the file.
std::map<std::string, std::vector<u16>> objects_for_rules(const fs::path& game, const std::string& level, const char* flow, ui::ServerMapSource& s) {
    const CsNameHash                system = codecs::system_of_type("CScriptCRWin10");
    const Result<codecs::CrTable>   table = codecs::decode_cr_table(*codecs::cr_emitter_for_system(system), slurp(importers::corpus_file(game, "CScriptCRWin10", level)));
    std::vector<ui::ScriptedObject> scripted;
    if (table.has_value())
        for (const codecs::ComponentRecord& r : table.value().records) {
            model::ComponentInstance c;
            c.system = system;
            c.fields = r.fields;
            scripted.push_back({script::script_asset_of(c), static_cast<u64>(r.owner)});
        }
    for (const std::string_view name : ui::name_for_rules(s, flow, scripted)) std::printf("     %s lacks %.*s\n", level.c_str(), static_cast<int>(name.size()), name.data());
    std::map<std::string, std::vector<u16>> out;
    for (const char* name : {"match", "game_state", "capture", "payload", "gear"})
        if (const auto it = s.map.targets.find(name); it != s.map.targets.end())
            for (const sm::EntryRef& ref : it->second) out[name].push_back(s.map.levels[0].objects[ref.entry].handles[ref.instance.value_or(0)]);
    return out;
}

// Requirement: ids, variables and places of the stock arena are the ones the server recorded from the game.
void arena(const fs::path& game, const fs::path& out, const fs::path& data) {
    Result<ui::ServerMapSource> s = stock(game, "mpl_arena_a", {{"main", "mpl_arena_a"}});
    check(s.has_value(), "the stock arena is read");
    if (!s.has_value()) return save({}, std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end()));
    sm::ServerMap& map = s.value().map;
    if (!data.empty()) {
        const std::vector<u8> ids = unhex(data / "ids_response_arena_4bbc.hex");
        const std::size_t     n = (ids.size() - 8) / 10;
        std::size_t           same = 0, k = 0;
        for (const sm::Object& o : map.levels[0].objects)
            for (const u16 h : o.handles) {
                same += k < n && o.name == at<u64>(ids, 8 + 8 * k) && h == at<u16>(ids, 8 + 8 * n + 2 * k);
                ++k;
            }
        std::printf("     ids: %zu recorded, %zu written, %zu the same name, number and place\n", n, k, same);
        check(n > 0 && same == n && k == n, "arena ids");
        std::size_t rows = 0, equal = 0;
        for (std::size_t i = 0; i < 2; ++i) {
            const std::vector<u8> d = unhex(data / ("replicated_delta_arena_4bbc_s" + std::to_string(i) + ".hex"));
            const std::size_t     count = at<u16>(d, 28);
            check(map.streams.size() == 2 && map.streams[i].size() == count, "arena variables: how many");
            for (std::size_t v = 0; v < count && v < map.streams[i].size(); ++v, ++rows)
                equal += map.streams[i][v].key == at<u64>(d, 30 + 16 * v) && map.streams[i][v].raw == at<u64>(d, 38 + 16 * v);
        }
        std::printf("     variables: %zu recorded, %zu the same key and value\n", rows, equal);
        check(rows > 0 && equal == rows, "arena variables");
    } else std::printf("skip arena ids and variables: no Echo-RS data given\n");
    check(map.goals.size() == 2 && map.goals[0].defended_by == "blue" && map.goals[1].defended_by == "orange", "arena goals");
    const auto names = [&](std::size_t goal, const char* object) { return map.goals[goal].target == "actor/" + hex16(hash_of(object)); };
    check(map.goals.size() == 2 && names(0, "blue_goal") && names(1, "orange_goal"), "each goal names its object");
    for (const sm::Goal& g : map.goals)
        std::printf("     goal %s centre %.4f %.4f %.4f half %.4f %.4f %.4f zone %.3f %.3f %.3f from %zu radii\n", g.defended_by.c_str(), g.box.centre.x, g.box.centre.y, g.box.centre.z,
                    g.box.half.x, g.box.half.y, g.box.half.z, g.zone_centre.x, g.zone_centre.y, g.zone_centre.z, g.zones_from_m.size());
    check(map.disc && map.disc->entry == 0, "the arena's disc is moving object 0");
    if (!data.empty()) {
        const std::vector<u8> solid = slurp(data / "arena_solid_collision.bin");
        std::size_t           theirs = 0, ours = 0;
        for (std::size_t o = 4, b = 0; b < at<u32>(solid, 0); ++b) {
            const u32 v = at<u32>(solid, o), t = at<u32>(solid, o + 4);
            theirs += t;
            o += 8 + v * 6 + t * 6;
        }
        for (const sm::Body& b : map.collision) ours += b.triangles.size() / 3;
        std::printf("     walls: %zu triangles recorded, %zu read\n", theirs, ours);
        check(theirs > 0 && theirs == ours, "arena walls");
    }
    std::printf("     %zu trigger zones, %zu loose objects\n", map.zones.size(), map.loose.size());
    map.modes = {{{"echo_arena"}, "arena", {}, {}, {}, {}}, {{"echo_arena_private"}, "arena_private", {}, {}, {}, {}}};
    objects_for_rules(game, "mpl_arena_a", "arena", s.value());
    const auto entry = [&](const char* name) { return map.targets.contains(name) ? static_cast<int>(map.targets[name].front().entry) : -1; };
    check(entry("match") == 20 && entry("disc_fx") == 0 && entry("rules_panel") == 19, "the objects the arena's rules send to");
    save(out / "mpl_arena_a.server.json", sm::write(map));
}

// Guards: an object of the lobby that the recorded list names wrongly gets a new number, and the server's own rules, which
// go by number, miss every gun taken from it.
void lobby(const fs::path& game) {
    const Result<ui::ServerMapSource> s = stock(game, "mpl_lobby_b2", {{"main", "mpl_lobby_b2"}, {"arena", "mpl_lobby_b_arena"}, {"combat", "mpl_lobby_b_combat"}});
    check(s.has_value(), "the stock lobby is read");
    if (!s.has_value()) return;
    const sm::ServerMap& map = s.value().map;
    bool                 in_a_row = true;
    u16                  next = 0x3A;
    for (const sm::Object& o : map.levels[2].objects)
        for (const u16 handle : o.handles) in_a_row = in_a_row && handle == next++;
    check(in_a_row && next == 0xD5, "every object of its combat room has the number the server recorded");
    check(map.stations.size() == 120 && std::ranges::none_of(map.notes, [](const sm::Note& n) { return n.text.find("no longer has") != std::string::npos; }), "all 120 gun stations keep their variables");
}

// Requirement: what a maker can't change, the game's own scripts, takes one line of the result at most.
void one_line_about_the_game(const ui::ServerFile& file) {
    std::printf("     %zu notes, the log has %zu more about the game's own scripts\n", file.notes.size(), file.game_notes.size());
    for (const ui::ServerFileNote& n : file.notes) std::printf("     note: %s\n", n.text.c_str());
    for (const std::string& n : file.game_notes) std::printf("     log: %s\n", n.c_str());
    check(std::ranges::count_if(file.notes, &ui::ServerFileNote::of_the_game) <= 1 && file.game_notes.size() != 1, "at most one line is about the game's own scripts");
}

// Requirement: a level of the game gets its file without a change in it, for the server's rules or for its own scripts.
void unchanged_level(const fs::path& game, const fs::path& out) {
    dist::use_registry_dir("registry");
    ui::NameTable names;
    names.add_roster("recon/name_recovery/level_names.json");
    check(!ui::stock_server_request(game, "made_yard", names, false), "a level the game doesn't have has no such file");
    for (const bool by_scripts : {false, true}) {
        const std::optional<ui::ServerFileRequest> request = ui::stock_server_request(game, "mpl_arena_a", names, by_scripts);
        check(request.has_value(), "the stock arena can have a file");
        if (!request) return;
        const fs::path folder = out / (by_scripts ? "own_scripts" : "servers_rules");
        fs::create_directories(folder);
        const ui::ServerFile            file = ui::write_server_file(*request, folder, false);
        const std::vector<u8>           bytes = slurp(file.path);
        const std::optional<mcp::Json>  json = mcp::Json::parse(std::string(bytes.begin(), bytes.end()));
        check(json.has_value(), file.why.c_str());
        if (!json) return;
        one_line_about_the_game(file);
        const std::string flow = (*json)["modes"].items().front()["flow"].as_string();
        bool              rules = false;
        for (const mcp::Json& run : (*json)["scripts"]["run"].items()) rules = rules || std::strtoull(run["module"].as_string().c_str(), nullptr, 16) == ui::kArenaRules;
        check(flow == (by_scripts ? "scripts" : "arena") && rules == by_scripts, by_scripts ? "its own rules script runs the match" : "the server's rules run the match, and the game's rules script stays out");
    }
    if (const std::optional<ui::ServerFileRequest> dyson = ui::stock_server_request(game, "mpl_combat_dyson", names, false)) one_line_about_the_game(ui::write_server_file(*dyson, out, false));
    else check(false, "the stock Dyson can have a file");
}

// Requirement: the arena's file has the start values of a private match also when the editor can't find the game's folder (LOCALS1).
void private_start_values(const fs::path& game, const fs::path& out) {
    dist::use_registry_dir("registry");
    ui::NameTable names;
    names.add_roster("recon/name_recovery/level_names.json");
    ui::ServerFileRequest request = ui::stock_server_request(game, "mpl_arena_a", names, true).value();
    const fs::path        folder = out / "start_values", page = folder / "sourcedb/rad15/json/r14/config/uisettings/arena_private_rules.json";
    fs::create_directories(page.parent_path());
    std::ofstream(page) << R"({"pages":[{"rows":[{"path":"MINUTES","value":7}]}]})";
    // Its scripts switch these objects through variables, so none of the ways is named in a script.
    const std::vector<u8> arena = slurp(ui::write_server_file(request, folder, false).path);
    std::size_t           ways = 0;
    const std::string_view written(reinterpret_cast<const char*>(arena.data()), arena.size()), speed = "\"speed_mps\":";
    for (std::size_t at = written.find(speed); at != written.npos; at = written.find(speed, at + 1)) ++ways;
    check(ways == 80, "the ways of 40 of the arena's 50 moving objects; the scripts of the other ten name theirs by an alias");
    const auto values = [&] {
        const ui::ServerFile           file = ui::write_server_file(request, folder, false);
        const std::vector<u8>          bytes = slurp(file.path);
        const std::optional<mcp::Json> json = mcp::Json::parse(std::string(bytes.begin(), bytes.end()));
        std::set<std::string>          found;
        if (json)
            for (const mcp::Json& row : (*json)["scripts"]["locals"].items()) found.insert(row["name"].as_string() + row["start"].dump());
        if (std::ranges::find(file.notes, ui::kNoStartValues, &ui::ServerFileNote::text) != file.notes.end()) found.insert("told");
        return found;
    };
    const auto of = [](const char* name, const char* start) { return hex16(hash_of(name)) + start; };
    check(values() == std::set{of("MINUTES", "{\"i\":10}"), of("SECONDS", "{\"i\":0}"), of("BLUE SCORE", "{\"i\":0}"), of("ORANGE SCORE", "{\"i\":0}")},
          "without the game's folder the arena's file has the game's own start values");
    request.game = folder;
    check(values() == std::set{of("MINUTES", "{\"i\":7}")}, "the page in the game's folder counts first");
}

// Requirement: a map's scripts run its match unless its maker says otherwise or a server can't run the game's rules in it, and
// then the file says why.
void scripts_by_default(const fs::path& game, const fs::path& out) {
    dist::use_registry_dir("registry");
    ui::NameTable names;
    names.add_roster("recon/name_recovery/level_names.json");
    ui::ServerFileRequest request = ui::stock_server_request(game, "mpl_arena_a", names, true).value();
    request.server_rules = false;
    for (const bool lost : {false, true}) {
        if (lost) request.levels.front().scripts[ui::kArenaRules] = {.stock = ui::kArenaRules, .lost = "the test says so"};
        const fs::path folder = out / (lost ? "lost_rules" : "by_default");
        fs::create_directories(folder);
        const std::vector<u8>          bytes = slurp(ui::write_server_file(request, folder, false).path);
        const std::optional<mcp::Json> json = mcp::Json::parse(std::string(bytes.begin(), bytes.end()));
        const std::string              flow = json ? (*json)["modes"].items().front()["flow"].as_string() : "";
        check(flow == (lost ? "arena" : "scripts") && (json->find("note") != nullptr) == lost,
              lost ? "without the game's rules script the server's rules run the match, and the file says why" : "the map's scripts run the match");
    }
    // Requirement: without the maker's choice the kinds in run_by_scripts go by their scripts, if those hold the rules and can end a match.
    const auto automatic = [&](std::vector<std::string_view> kinds, const char* folder, std::shared_ptr<const script::AuthoredGraph> rules) {
        ui::ServerFileRequest r = ui::stock_server_request(game, "mpl_arena_a", names, true).value();
        r.server_rules.reset();
        r.run_by_scripts = std::move(kinds);
        if (rules) r.levels.front().scripts[ui::kArenaRules] = {.graph = std::move(rules), .stock = ui::kArenaRules};
        fs::create_directories(out / folder);
        const std::vector<u8>          bytes = slurp(ui::write_server_file(r, out / folder, false).path);
        const std::optional<mcp::Json> json = mcp::Json::parse(std::string(bytes.begin(), bytes.end()));
        return json ? (*json)["modes"].items().front()["flow"].as_string() + "|" + (*json)["note"].as_string() : std::string("no file");
    };
    check(automatic({}, "automatic", {}) == "arena|" && automatic({"combat_capture"}, "automatic_other", {}) == "arena|", "without a choice the server's rules run a kind that isn't listed");
    check(automatic({"arena"}, "automatic_listed", {}) == "scripts|", "the map's scripts run a listed kind");
    // Requirement: a combat map whose own script names the winner at 0:00 goes by its scripts: the server's rules know only a draw. Not so with the game's objective.
    const auto combat_map = [&](bool objective, bool names_winner, const char* folder, std::string chosen = {}) {
        ui::ServerFileRequest r = ui::stock_server_request(game, "mpl_combat_dyson", names, true).value();
        r.server_rules.reset();
        r.objective = std::move(chosen);
        std::vector<u8> bytes;
        dist::read_corpus_file(game, hash_of("CScriptCRWin10"), hash_of("mpl_combat_dyson"), bytes);
        const codecs::CrTable placed = codecs::decode_cr_table(*codecs::cr_emitter_for_system(codecs::system_of_type("CScriptCRWin10")), bytes).value();
        constexpr u64         kCapturePoint = 0xB7D10BCFFCB2A780ull, kSpawner = 0xE57332952E1CD478ull;
        u64                   other = 0;
        for (const codecs::ComponentRecord& c : placed.records)
            if (const u64 asset = script::script_asset_of({.system = codecs::system_of_type("CScriptCRWin10"), .fields = c.fields});
                asset != kCapturePoint && asset != kSpawner && asset != 0x6FA8CC9CD721A563ull && asset != 0xD15781BBAA4A767Full) other = asset;
        const std::string sends = names_winner ? "321e65da74515d6f" : "3af7d891d236d872";
        r.levels.front().scripts[objective ? other : kCapturePoint] = {.name = "my_round_end", .graph = std::make_shared<script::AuthoredGraph>(script::parse_graph(
            "emk2-graph 2\nnode\t1\tOnEvent\t0\t0\nlit\t1\tevent\t2\tff20bef70ee3749c\t\\0\nnode\t2\tR15NetSendEventNode\t0\t0\nlit\t2\tname\t2\t" + sends + "\t\\0\nlink\t1\t0\t2\n").value())};
        fs::create_directories(out / folder);
        const std::vector<u8>          file = slurp(ui::write_server_file(r, out / folder, false).path);
        const std::optional<mcp::Json> json = mcp::Json::parse(std::string(file.begin(), file.end()));
        return json ? (*json)["modes"].items().front()["flow"].as_string() : std::string("no file");
    };
    check(combat_map(false, true, "own_winner") == "scripts", "a combat map whose own script names the winner at 0:00 goes by its scripts");
    check(combat_map(false, false, "own_no_winner") == "combat_capture", "one whose script names none keeps the server's rules");
    check(combat_map(true, true, "own_winner_and_point") == "combat_capture", "and so does one with the game's capture point");
    check(combat_map(false, true, "own_winner_point_chosen", "capture_point") == "combat_capture", "or one whose maker chose the game's capture point, script or not");
    // Requirement: so does a map whose maker switched the game's rules off and made his own, unless they never end the match.
    const CsNameHash         system = codecs::system_of_type("CScriptCRWin10");
    const codecs::CrEmitter& emitter = *codecs::cr_emitter_for_system(system);
    const FieldId            flags = codecs::record_field_id(system, "component_flags").value();
    std::vector<u8>          stock_rows;
    dist::read_corpus_file(game, hash_of("CScriptCRWin10"), hash_of("mpl_arena_a"), stock_rows);
    u64             replaced = 0;   // a script of the level that the maker's takes the place of
    codecs::CrTable rows = codecs::decode_cr_table(emitter, stock_rows).value();
    for (codecs::ComponentRecord& r : rows.records) {
        const model::ComponentInstance c{.system = system, .fields = r.fields};
        const u64                      asset = script::script_asset_of(c);
        if (asset != ui::kArenaRules) {
            const auto on = std::ranges::find(r.fields, flags, [](const auto& field) { return field.first; });
            const bool off = on == r.fields.end() || (std::get<u32>(on->second.v) & 1u) != 0;
            if (!off && asset != 0xFC4CBAAE440E658Cull && asset != 0xD15781BBAA4A767Full) replaced = asset;   // the server's rules need those two
            continue;
        }
        for (auto& [id, value] : r.fields)
            if (id == flags) value.v = std::get<u32>(value.v) | 1u;
    }
    const std::vector<u8> rules_off = codecs::author_cr_table(emitter, rows).value();
    bool                  told_of_the_disc = false;
    const auto            own_mode = [&](const std::string& last, const char* folder, std::optional<bool> chosen) {
        ui::ServerFileRequest r = ui::stock_server_request(game, "mpl_arena_a", names, true).value();
        r.server_rules = chosen;
        r.levels.front().files[hash_of("CScriptCRWin10")] = rules_off;
        for (const u64 type : ui::server_level_types())
            if (std::vector<u8> bytes; type != hash_of("CScriptCRWin10") && dist::read_corpus_file(game, type, hash_of("mpl_arena_a"), bytes)) r.levels.front().files[type] = std::move(bytes);
        r.levels.front().scripts[replaced] = {.name = "my_mode", .graph = std::make_shared<script::AuthoredGraph>(script::parse_graph(
            "emk2-graph 2\nnode\t1\tOnStart\t0\t0\nnode\t2\t" + last + "\t0\t0\nlink\t1\t0\t2\n").value())};
        fs::create_directories(out / folder);
        const ui::ServerFile           file = ui::write_server_file(r, out / folder, false);
        const std::vector<u8>          bytes = slurp(file.path);
        const std::optional<mcp::Json> json = mcp::Json::parse(std::string(bytes.begin(), bytes.end()));
        const std::string              got = json ? (*json)["modes"].items().front()["flow"].as_string() + "|" + (*json)["note"].as_string() : std::string("no file");
        std::printf("     %s\n", got.c_str());
        told_of_the_disc = std::ranges::any_of(file.notes, [](const ui::ServerFileNote& n) { return n.text.find("nobody can take the disc before") != std::string::npos; });
        return got;
    };
    check(own_mode("R15NetReturnToLobbyNode", "own_rules", {}) == "scripts|", "rules of the maker's own run the match without a choice");
    check(own_mode("R15NetReturnToLobbyNode", "own_rules_chosen", true) == "arena|", "but the maker's choice counts first");
    check(!told_of_the_disc, "a map that plays by its scripts, or by the maker's choice, gets no word about a locked disc");
    check(own_mode("R15NetSetInt", "own_rules_endless", {}).starts_with("arena|The server's own rules run this map's matches, because "), "and rules that never end a match don't run it, and the file says so");
    check(told_of_the_disc, "then the maker hears that the disc is locked until the launch");
    const ui::ServerSteps server = ui::parse_server_steps("0.8.7\tR15NetFlag\tvalue_out\tname\n0.8.7\tR15NetSendEventNode\t\tname\n");
    check(server.steps.contains("R15NetFlag") && server.steps.contains("R15NetFlag.value_out") && server.steps.contains("R15NetSendEventNode"),
          "a step a script asks for a value isn't called missing");
    model::mode::ModeSpec mode;
    const auto            text = [&] {
        std::ostringstream written;
        model::mode::write_mode(written, mode);
        return written.str();
    };
    check(text().find("server_rules") == std::string::npos, "a map without the choice is saved as before");
    mode.server_rules = true;
    const auto again = model::mode::load_mode(text());
    check(again.has_value() && again.value().server_rules, "the maker's choice is saved");
}

// Requirement: "Make all six" gives a host's server folder every file and the list, with no map open. `known`: files made before.
void all_levels(const fs::path& game, const fs::path& out, const fs::path& installed, const fs::path& known) {
    dist::use_registry_dir("registry");
    // The names the editor has from its start: a level's rooms are found by them.
    ui::EditorController c;
    c.session().set_corpus(game);
    ui::HeadlessOptions sources;
    sources.corpus = game;
    sources.roster = "registry/level_roster.tsv";
    sources.symbol_pool = "recon/name_recovery/symbol_pool.txt";
    sources.level_names = "recon/name_recovery/level_names.json";
    ui::load_headless_sources(c.session(), sources);
    const fs::path   folder = out / "server_folder";
    ui::ServerLevels levels(game, installed, "test", folder, c.session().names());
    while (!levels.step()) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    for (const std::string& problem : levels.problems()) std::printf("  %s\n", problem.c_str());
    check(levels.total() == 6 && levels.made() == 6 && levels.problems().empty(), "all six files are made");
    const std::vector<u8> list = slurp(folder / ui::kStockMapsList);
    check(std::ranges::count(list, '=') == 6, "the list names all six");
    if (known.empty()) return;
    for (const fs::directory_entry& file : fs::directory_iterator(folder / "maps"))
        check(slurp(file.path()) == slurp(known / file.path().filename()), ("the same as before: " + file.path().filename().string()).c_str());
}

// Requirement: every map loads the players' level. Where the map's scripts run a match, the one that sets the cease fire comes
// along from there; those that act on players or restart the match don't, because a server does that itself.
void scripts_all_maps_share(const fs::path& game, const fs::path& out) {
    dist::use_registry_dir("registry");
    ui::NameTable names;
    names.add_roster("recon/name_recovery/level_names.json");
    const auto of_the_players = [&](const char* level, bool by_scripts) {
        ui::ServerFileRequest r = ui::stock_server_request(game, level, names, by_scripts).value();
        r.server_rules = !by_scripts;
        const fs::path folder = out / (std::string("shared_") + level + (by_scripts ? "_scripts" : "_server"));
        fs::create_directories(folder);
        const std::vector<u8>          bytes = slurp(ui::write_server_file(r, folder, false).path);
        const std::optional<mcp::Json> json = mcp::Json::parse(std::string(bytes.begin(), bytes.end()));
        std::vector<u64>               scripts;
        check(json.has_value(), level);
        if (json)
            for (const mcp::Json& run : (*json)["scripts"]["run"].items())
                if (run["target"].as_string().ends_with("/players")) scripts.push_back(std::strtoull(run["module"].as_string().c_str(), nullptr, 16));
        return scripts;
    };
    check(of_the_players("mpl_combat_dyson", true) == std::vector{hash_of("mp_combat_weapon_access_controller")}, "a combat map by its scripts takes the cease fire along, and nothing else");
    check(of_the_players("mpl_combat_dyson", false).empty(), "by the server's rules it doesn't: those set it");
    check(of_the_players("mpl_arena_a", true).empty(), "the arena, where nobody calls a cease fire, takes none: the teleport script would restart the match again");
}

// The other stock maps are read whole; their object variables' keys come from the rule and must be the recorded ones.
void combat(const fs::path& game, const fs::path& out, const fs::path& data) {
    // The numbers recorded from the game, which Echo-RS's combat rules send to.
    const std::map<std::string, std::map<std::string, std::vector<u16>>> recorded{
        {"dyson", {{"match", {0xC7}}, {"game_state", {0xAF}}, {"capture", {0xAE}}, {"gear", {0xA5, 0xA6, 0xA7, 0xA8, 0xA9, 0xAA}}}},
        {"combustion", {{"match", {0xB3}}, {"game_state", {0xAA}}, {"capture", {0xA9}}, {"gear", {0xA3, 0xA4}}}},
        {"fission", {{"match", {0xFF}}, {"game_state", {0xEE}}, {"payload", {0x60}}, {"gear", {0xE9, 0xEA}}}},
        {"gauss", {{"match", {0x17A}}, {"game_state", {0x15B}}, {"payload", {0xD0}}, {"gear", {0x159, 0x15A}}}}};
    // Echo-RS's recorded object messages (combat.rs, CAPTURE_PHYS and PAYLOAD_PHYS_*); the first number is 7 patterns x 15.
    const std::map<std::string, std::vector<std::pair<u32, Vec3>>> moving{
        {"dyson", {{105, {-6.242f, -8.318f, -0.022f}}, {106, {44.111f, -10.582f, 0.005f}}, {107, {100.497f, -5.442f, -0.005f}}}},
        {"combustion", {{105, {-6.242f, -8.318f, -0.022f}}, {106, {44.111f, -10.582f, 0.005f}}, {107, {100.497f, -5.442f, -0.005f}}}},
        {"gauss", {{105, {-46.002f, 0.592f, 21.337f}}, {106, {18.210f, -9.664f, -8.365f}}, {107, {50.821f, -1.914f, 24.273f}}, {108, {123.781f, -0.416f, 11.168f}}}},
        {"fission", {{105, {-6.242f, 9.682f, -0.022f}}, {106, {44.111f, -1.582f, 0.005f}}, {107, {100.497f, 3.558f, -0.005f}}, {108, {-59.443f, -3.950f, -4.004f}}}}};
    for (const std::string name : {"dyson", "gauss", "fission", "combustion"}) {
        std::vector<ui::SourceLevel> levels{{"main", "mpl_combat_" + name}};
        if (name == "fission") levels.push_back({"climax", "mpl_combat_fission_climax"});
        const auto                  begun = std::chrono::steady_clock::now();
        Result<ui::ServerMapSource> s = stock(game, "mpl_combat_" + name, levels);
        if (!s.has_value()) {
            check(false, name.c_str());
            save({}, std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end()));
            continue;
        }
        sm::ServerMap& map = s.value().map;
        bool same_places = true;
        std::vector<u32> numbers, wanted;
        for (const auto& [n, at] : moving.at(name)) wanted.push_back(n);
        for (const sm::Loose& l : map.loose) {
            if (l.level != "main") continue;
            const std::size_t i = numbers.size();
            numbers.push_back(l.entry);
            const f32 off = i < wanted.size() ? std::hypot(l.at.x - moving.at(name)[i].second.x, l.at.y - moving.at(name)[i].second.y, l.at.z - moving.at(name)[i].second.z) : 99.f;
            std::printf("     %s: moving object %u at %.3f %.3f %.3f, %.3f m from the recorded place\n", name.c_str(), l.entry, l.at.x, l.at.y, l.at.z, off);
            same_places &= off < 1;   // a cart hovers, and the others had settled
        }
        check(numbers == wanted && same_places, (name + ": the numbers of its moving objects").c_str());
        check(std::ranges::count_if(map.loose, [](const sm::Loose& l) { return l.hull.size() < 4; }) == (name == "gauss" || name == "fission" ? 1 : 0), (name + ": its loose objects have a hull, all but the payload").c_str());
        check(!map.disc, (name + " has no disc").c_str());
        map.zones.clear();   // which ones a server watches needs the scripts
        const char* flow = recorded.at(name).contains("payload") ? "combat_payload" : "combat_capture";
        check(objects_for_rules(game, "mpl_combat_" + name, flow, s.value()) == recorded.at(name), (name + ": the objects the combat rules send to").c_str());
        map.modes = {{{"echo_combat"}, flow, {}, {}, {}, {}}};
        const Result<sm::Written> w = sm::write(map);
        const auto                took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - begun).count();
        std::printf("     %s: read and written in %lld ms\n", name.c_str(), static_cast<long long>(took));
        check(w.has_value() && took < 2000, (name + " in under 2 s").c_str());
        save(out / ("mpl_combat_" + name + ".server.json"), w);
        if (data.empty() || !w.has_value()) continue;
        const std::vector<u8> ids = unhex(data / ("combat_" + name + "_ids.hex"));
        const std::size_t     n = (ids.size() - 8) / 10;
        std::size_t           k = 0, same = 0, renamed = 0;
        for (const sm::Object& o : map.levels[0].objects)
            for (const u16 h : o.handles) {
                // Only Gauss's list is a recording; Echo-RS worked the others out with the names before renaming.
                const u64  theirs = at<u64>(ids, 8 + 8 * k);
                renamed += name != "gauss" && o.name != theirs && o.own_name == theirs;
                const bool equal = k < n && (o.name == theirs || (name != "gauss" && o.own_name == theirs)) && h == at<u16>(ids, 8 + 8 * n + 2 * k);
                if (!equal && k - same < 4)
                    std::printf("     place %zu: %016llx %04x, recorded %016llx %04x\n", k, static_cast<unsigned long long>(o.name), h,
                                static_cast<unsigned long long>(at<u64>(ids, 8 + 8 * k)), at<u16>(ids, 8 + 8 * n + 2 * k));
                same += equal;
                ++k;
            }
        std::printf("     %s: %zu ids recorded, %zu written, %zu the same object, number and place, %zu of them under the new name\n", name.c_str(), n, k, same, renamed);
        check(n > 0 && same == n && k == n, (name + " ids").c_str());
        const std::vector<u8> d = unhex(data / ("combat_" + name + "_rep_s0.hex"));
        std::size_t           found = 0;
        const std::size_t     count = at<u16>(d, 28);
        for (std::size_t v = 0; v < count; ++v) {
            char key[32];
            std::snprintf(key, sizeof key, "\"key\":\"%016llx\"", static_cast<unsigned long long>(at<u64>(d, 30 + 16 * v)));
            found += w.value().json.find(key) != std::string::npos;
        }
        std::printf("     %s: %zu recorded variables, %zu in the file; %zu breakables, %zu track points\n", name.c_str(), count, found, map.breakables.size(),
                    map.track ? map.track->points.size() : 0);
        check(count > 0 && found == count, (name + " variables").c_str());
        if (!map.track) continue;
        // Requirement: scripts on the server hear of a checkpoint, by the event the level itself has on that point.
        std::vector<u64> said;
        for (const sm::TrackPoint& p : map.track->points)
            if (p.kind == "checkpoint") said.push_back(p.says);
        check(said == std::vector{hash_of("ext_major_checkpoint_1_reached"), hash_of("ext_major_checkpoint_2_reached")} &&
                  w.value().json.find("\"says\":\"" + hex16(said[0]) + "\"") != std::string::npos,
              (name + " checkpoints say so").c_str());
    }
}

// Requirement: a track the user made says his own events, on any of its points; no name of the game's is needed.
void own_track(const fs::path& game) {
    constexpr const char* kLevel = "mpl_combat_gauss";
    const u64             theirs = hash_of("ext_major_checkpoint_1_reached"), mine = hash_of("my_bridge_opens");
    ui::ServerMapRequest  r;
    r.name = r.stock = kLevel;
    r.levels = {{"main", kLevel}};
    r.file   = [files = stock_files(game, {kLevel}), game, theirs, mine](u64 type, u64 name) {
        std::vector<u8> bytes = files(type, name);
        if (bytes.empty() && type == hash_of("CPhysicsResourceWin10")) dist::read_corpus_file(game, type, name, bytes);
        if (type == hash_of("CR15TrackPointCRWin10"))
            for (std::size_t o = 0; o + sizeof theirs <= bytes.size(); o += 4)
                if (at<u64>(bytes, o) == theirs) std::memcpy(bytes.data() + o, &mine, sizeof mine);
        return bytes;
    };
    const Result<ui::ServerMapSource> s = ui::server_map_source(r);
    check(s.has_value() && s.value().map.track && std::ranges::count(s.value().map.track->points, mine, &sm::TrackPoint::says) == 1 &&
              std::ranges::count(s.value().map.track->points, theirs, &sm::TrackPoint::says) == 0,
          "a point of the user's own track says the user's event");
}

// Requirement: a map from nothing counts from 001b, a new object's variable gets its key by the rule, and an unequal Quest map
// gets no Quest row.
void small_map(const fs::path& out) {
    sm::ServerMap map;
    map.name = "small_yard";
    map.title = "Small \"yard\"";
    map.levels = {{"main", "small_yard", {}, {{hash_of("yard_rules"), 1, {}}, {hash_of("yard_door"), 1, {}}, {hash_of("yard_lamps"), 3, {}}}}};
    check(sm::number_handles(map.levels, {}).ok() && map.levels[0].objects[2].handles == std::vector<u16>{0x1D, 0x1E, 0x1F}, "new objects count from 001b");
    map.targets = {{"rules", {{"main", 0, {}}}}, {"door", {{"main", 1, {}}}}, {"lamp", {{"main", 2, 1}}}};
    map.streams = {{{hash_of("yard_score"), sm::VarType::Int, sm::Writer::None, {}, 0, false, {}, 0, "yard_score"},
                    {0, sm::VarType::Bool, sm::Writer::None, {}, 1, false, "door", hash_of("open"), "open"}}};
    check(sm::instanced_key(0x43E2DA7914642604ull, 0xB8, 0x165931392DC32F8Bull) == 0x7503DF8C72B9AF22ull, "the recorded key of Dyson's first barrier");
    const Vec3 half{1.f, 1.f, 0.1f};
    map.goals = {{"blue_goal", "blue", {{0, 2, -20}, {0, 0, 0, 1}, half}, {0, 2, -20}, {8.f}}, {"orange_goal", "orange", {{0, 2, 20}, {0, 0, 0, 1}, half}, {0, 2, 20}, {8.f}}};
    map.disc_spawns = {{0, {0, 2, 0}}, {1, {0, 2, 400}}};
    map.zones = {{"hill", true, {true, {{0, 0, 0}, {0, 0, 0, 1}, {}}, 5.f}, "rules", hash_of("hill_enter"), hash_of("hill_leave")}};
    sm::Body floor{{{-150, 0, -150}, {150, 0, -150}, {150, 0, 150}, {-150, 0, 150}}, {0, 1, 2, 0, 2, 3}, false, {}, true, 0};
    sm::Body door{{{-1, 0, 5}, {1, 0, 5}, {1, 3, 5}}, {0, 1, 2}, false, "door", true, 0};
    map.collision = {floor, door};
    map.modes = {{{"echo_arena"}, "relay", {}, {}, {}, {}}};
    map.quest = {{"main", "small_yard_lowspec", {}, {{hash_of("yard_rules"), 1, {}}, {hash_of("yard_lamps"), 3, {}}}}};
    const Result<sm::Written> w = sm::write(map);
    save(out / "small_yard.server.json", w);
    if (!w.has_value()) return check(false, "the small map is written");
    const std::string& json = w.value().json;
    check(json.find("\"platform\":\"quest\"") != std::string::npos, "a Quest map with fewer objects gets its row");
    check(w.value().notes.size() == 1, "the disc place that is too far away is named");
    check(w.value().pc_only.empty(), "with a Quest map nobody is told that Quest players can't join");
    sm::ServerMap pc_map = map;
    pc_map.quest.clear();
    pc_map.no_quest = "The Quest map wasn't made.";
    const Result<sm::Written> pc = sm::write(pc_map);
    check(pc.has_value() && pc.value().pc_only.ends_with(pc_map.no_quest) && pc.value().json.find("\"platform\":\"quest\"") == std::string::npos, "without one the maker is told, with the reason");
    const Result<sm::Written> again = sm::write(map);
    check(again.has_value() && again.value().json == json, "the same map gives the same bytes");
    check(json.find("\"entries\":{\"players\"") == std::string::npos && json.find("\"client quest") == std::string::npos, "with the PC map's names it needs no list of its own");

    // A lobby of three rooms has 107 zones.
    sm::ServerMap many = map;
    while (many.zones.size() < 1024) {
        many.zones.push_back(many.zones.front());
        many.zones.back().id = "hill_" + std::to_string(many.zones.size());
    }
    const Result<sm::Written> most = sm::write(many);
    save(out / "small_yard_1024_zones.server.json", most);
    many.zones.push_back(many.zones.front());
    check(most.has_value() && !sm::write(many).has_value(), "1,024 trigger zones fit, 1,025 don't");
    // Guards a server's frame: discs times zones that notice them.
    many.zones.resize(1000);
    for (sm::Zone& z : many.zones) z.discs = true;
    for (u32 i = 0; i < 51; ++i) many.loose.push_back({"disc_" + std::to_string(i), "main", i + 1, {}, {0, 0, 0, 1}, {}, 0, {}, true});
    const Result<sm::Written> over = sm::write(many);
    many.loose.back().disc = false;
    const Result<sm::Written> fits = sm::write(many);
    check(fits.has_value() && !over.has_value() && over.diagnostics().front().message.starts_with("1000 trigger zones notice discs, and the map has 51 discs."), "too many discs for the zones that notice them are refused");
    check(fits.has_value() && fits.value().json.find(R"("notices":["players","discs"])") != std::string::npos && json.find("notices") == std::string::npos, "a zone says whom it notices, unless it is players only");

    // The game's own Quest levels name the same objects otherwise.
    map.levels[0].objects[1].place = sm::Place{{4, 1, 0}};
    map.levels[0].objects[1].kind = map.levels[0].objects[1].parts = 77;
    map.quest[0].objects.push_back({hash_of("quest_door"), 1, {}, 0, sm::Place{{4, 1.01f, 0}}, 77, 77});
    map.quest[0].objects.push_back({hash_of("quest_only"), 1, {}, 0, sm::Place{{9, 1, 0}}, 77, 77});
    const Result<sm::Written> renamed = sm::write(map);
    save(out / "small_yard_quest.server.json", renamed);
    const std::string of_door = "{\"name\":\"" + hex16(hash_of("quest_door")) + "\",\"handles\":[\"001c\"]}", of_new = "{\"name\":\"" + hex16(hash_of("quest_only")) + "\",\"handles\":[\"0020\"]}";
    check(renamed.has_value() && renamed.value().json.find(of_door) != std::string::npos, "a Quest object with another name has the number of the PC object in its place");
    check(renamed.has_value() && renamed.value().json.find(of_new) != std::string::npos && renamed.value().notes.size() == 2, "an object only Quest has gets a free number, and the maker hears of it");
}
// A level made here, with no game file behind it: objects by name, and tables of components on them.
// A field's value as a level file holds it.
model::FieldValue stored(registry::ValueKind kind, decltype(model::FieldValue::v) v) {
    model::FieldValue out;
    out.kind = kind;
    out.v = std::move(v);
    return out;
}

struct MadeLevel {
    std::map<u64, std::vector<u8>> files;

    std::set<std::string>          pooled;   // of these the level has only the pattern
    std::map<std::string, std::string> second_names;
    Vec3                           scale{1, 1, 1};

    void objects(const std::vector<std::string>& names, const std::map<std::string, std::string>& hangs_on = {}) {
        codecs::ActorTable t;
        for (const std::string& n : names) {
            codecs::ActorRow r;
            r.nodeid = Symbol64{hash_of(n)};
            r.name = r.prefabid = Symbol64{~0ull};
            if (const auto it = second_names.find(n); it != second_names.end()) r.name = Symbol64{hash_of(it->second)};
            r.numpooled = r.parent = 0xFFFF;
            if (pooled.contains(n)) r.numpooled = 15;
            if (const auto it = hangs_on.find(n); it != hangs_on.end()) r.parent = static_cast<u16>(std::ranges::find(names, it->second) - names.begin());
            r.rot = {0, 0, 0, 1};
            r.pos = {1, 2, 3};
            r.scale = scale;
            t.rows.push_back(r);
        }
        t.header_slots.resize(13);
        codecs::grow_actor_table_capacity(t, names.size());
        keep("CActorDataResourceWin10", codecs::author_actor_table(t));
    }
    // Trigger zones without events, each a box around `centre`.
    void zones(const std::vector<std::string>& owners, Vec3 centre, u32 flags = 0x10) {
        const auto value = [](registry::ValueKind kind, auto v) {
            model::FieldValue out;
            out.kind = kind;
            out.v = v;
            return out;
        };
        model::NestedTable boxes;
        boxes.name = "boxes";
        boxes.rows.emplace_back().leaves = {{"Position", value(registry::ValueKind::Vec3, centre)}, {"Orientation", value(registry::ValueKind::Quat, Quat{0, 0, 0, 1})},
                                            {"HalfSize", value(registry::ValueKind::Vec3, Vec3{1, 1, 1})}};
        components("CEventCRWin10", owners, &boxes, 0, [&](const std::string&, auto& values) { values["component_flags"] = value(registry::ValueKind::U32, flags); });
    }
    // Objects whose collision is the physics file `wall`.
    void solid(const std::vector<std::string>& owners, u64 wall) { components("CPhysicsCRWin10", owners, nullptr, wall); }
    using Change = std::function<void(const std::string& owner, std::map<std::string, model::FieldValue>& values)>;
    void components(const char* type, const std::vector<std::string>& owners, const model::NestedTable* table = nullptr, u64 wall = 0, const Change& change = {}) {
        const codecs::CrEmitter* emitter = codecs::cr_emitter_for_system(codecs::system_of_type(type));
        codecs::CrTable          t = codecs::empty_cr_table(*emitter).value();
        for (codecs::TableSlotMeta& slot : t.slots) slot.capacity = owners.size();
        for (const std::string& o : owners) {
            codecs::ComponentRecord r;
            r.owner = ActorNameHash{hash_of(o)};
            r.instance_name = Symbol64{hash_of(o + type)};
            r.slot = static_cast<u32>(t.records.size());
            r.fields = codecs::default_record_fields(*emitter);
            if (table != nullptr) {
                model::ComponentInstance c;
                c.system = codecs::system_of_type(type);
                c.fields = r.fields;
                const Result<model::ComponentInstance> with = model::write_nested(c, *table);
                if (!with.has_value()) return check(false, with.diagnostics().front().message.c_str());
                r.fields = with.value().fields;
            }
            if (wall != 0) {
                const std::optional<FieldId> name = codecs::record_field_id(codecs::system_of_type(type), "assetname");
                std::ranges::find(r.fields, *name, [](const auto& f) { return f.first; })->second.v = Symbol64{wall};
            }
            std::map<std::string, model::FieldValue> values;
            if (change) change(o, values);
            for (const auto& [name, value] : values) {
                const std::optional<FieldId> id = codecs::record_field_id(codecs::system_of_type(type), name);
                if (!id) return check(false, ("a field the game lacks: " + name).c_str());
                std::ranges::find(r.fields, *id, [](const auto& f) { return f.first; })->second = value;
                if (name == "component_flags") r.bitmap_bit = (std::get<u32>(value.v) & 1) != 0;
            }
            t.records.push_back(std::move(r));
        }
        keep(type, codecs::author_cr_table(*emitter, t));
    }

private:
    void keep(const char* type, const Result<std::vector<u8>>& bytes) {
        if (!bytes.has_value()) return check(false, (std::string(type) + ": " + bytes.diagnostics().front().message).c_str());
        files[hash_of(type)] = bytes.value();
    }
};

ui::ServerMapRequest made_request(std::map<std::string, MadeLevel> levels, std::vector<std::string> loads = {}) {
    ui::ServerMapRequest r;
    r.name = "made_yard";
    r.levels = {{"main", "made_yard"}};
    r.loads = std::move(loads);
    r.file = [levels = std::move(levels)](u64 type, u64 name) -> std::vector<u8> {
        for (const auto& [n, level] : levels)
            if (const auto it = level.files.find(type); hash_of(n) == name && it != level.files.end()) return it->second;
        return {};
    };
    return r;
}
Result<ui::ServerMapSource> read_made(const std::map<std::string, MadeLevel>& levels, std::vector<std::string> loads = {}) {
    return ui::server_map_source(made_request(levels, std::move(loads)));
}

// Requirement: a maker is told when none of his scripts ends a match, and not when one may.
void a_mode_without_an_end() {
    const auto ends = [](const std::string& step) { return ui::can_end_a_match("{\"steps\":[{\"do\":\"Branch\"}," + step + "]}"); };
    check(ends("{\"do\":\"R15NetReturnToLobbyNode\"}") && ends("{\"do\":\"R15NetSendEventNode\",\"in\":{\"name\":{\"s\":\"65742a4203576093\"}}}"), "the step and the event that end a match");
    check(ends("{\"do\":\"R15NetSendEventNode\",\"in\":{\"name\":{\"x\":3}}}"), "an event chosen in play may end it");
    check(!ends("{\"do\":\"R15NetSendEventNode\",\"in\":{\"name\":{\"s\":\"00000000000000e1\"}}}") && !ui::can_end_a_match(""), "another event doesn't");
}

// Requirement: a match's values are the map's, in each kind of match, also those of a maker's own script; and the server is told
// of a match only what the scripts do the way the game's do.
void values_of_the_match() {
    MadeLevel yard;
    yard.objects({"rules"});
    yard.components("CR15NetIdCRWin10", {"rules"});
    yard.components("CR15NetVarCRWin10", {"rules"});
    const auto name = [](const char* text) { return "{\"s\":\"" + hex16(hash_of(text)) + "\"}"; };
    const auto has = [](const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; };
    // my_length = private ? my|private : my|public, by way of a local variable that later holds another setting.
    const std::string asked = "[\"ask\",\"R15NetBalanceQueryExpression\",\"routput\",{\"filename\":" + name("mp_arena_rules") + ",\"key\":";
    const std::string by_kind = "[\"op\",\"SelectSymbol\",{\"condition\":[\"op\",\"NotEqualInteger\",{\"a\":[\"op\",\"BoolToInteger\",{\"value\":[\"ask\",\"R15NetGameExpression\",\"matchisprivate\",{}]}],\"b\":{\"i\":0}}],\"if true\":" +
                                name("my|private") + ",\"if false\":" + name("my|public") + "}]";
    const auto set = [](const std::string& value) { return "{\"do\":\"SetVariable\",\"var\":0,\"in\":{\"value\":" + value + "}}"; };
    const std::string steps = set("{\"x\":0}") + "," + set(asked + name("my|overtime") + "}]") + ",{\"do\":\"R15NetSetReal\",\"in\":{\"name\":" + name("my_length") +
                              ",\"value\":[\"var\",0],\"instanced\":{\"b\":false}}}";
    const std::string program = "{\"program\":1,\"name\":\"mine\",\"threads\":1,\"vars\":[],\"starts\":[],\"functions\":[],\"steps\":[" + steps + "],\"values\":[" + asked + by_kind + "}]]}";
    const auto file = [&](const char* settings, std::vector<script::SharedVar> shared, const std::string& more) {
        Result<ui::ServerMapSource> s = read_made({{"made_yard", yard}});
        script::ServerProgram       mine;
        mine.json = program + more;
        mine.shared = std::move(shared);
        const ui::ServerScriptOnObject on{hash_of("mine"), hash_of("rules"), "mine", &mine, {}};
        s.value().map.programs = {{"mine", program, {}, false}};
        ui::add_scripts(s.value(), {&on, 1}, {});
        ui::fill_modes(s.value(), {"echo_arena", "scripts", 4});
        const sm::BalanceDoc doc{"mp_arena_rules", settings};
        ui::start_as_the_settings_say(s.value(), {&doc, 1});
        ui::fill_matches(s.value(), {&on, 1});
        const Result<sm::Written> w = sm::write(s.value().map);
        return w.has_value() ? w.value().json : std::string("not written");
    };
    const script::SharedVar length{hash_of("my_length"), script::VarKind::Real, true};
    const std::string       begins = "{\"key\":\"" + hex16(hash_of("my_length")) + "\",\"raw\":\"";
    const std::string       own = file(R"({"my":{"public":180,"private":240,"overtime":60}})", {length}, {});
    check(has(own, begins + "0000000043340000") && has(own, begins + "0000000043700000"), "a script's own variable begins with the map's setting, 180 s in public and 240 s in private matches");
    check(!has(file(R"({"my":{"overtime":60}})", {length}, {}), begins), "a changed overtime isn't taken for the match's length");
    check(has(own, "\"match/1\"") && has(own, "\"match\": [") && !has(own, "\"waits\"") && !has(own, "\"score\"") && !has(own, "\"locks\""), "of a maker's own rules nothing is guessed");
    std::string words;
    for (const char* state : {"main_loop_update", "pre_match_wait_for_ready_update"}) words += name(state);
    for (const char* event : {"nevt_increment_score_blue", "nevt_increment_score_red"}) words += "\"event\":\"" + hex16(hash_of(event)) + "\"";
    std::vector<script::SharedVar> counted{{hash_of("game_state"), script::VarKind::Symbol, true}};
    for (const char* variable : {"blue_score", "red_score"}) counted.push_back({hash_of(variable), script::VarKind::Int, true});
    const std::string arena = file("{}", counted, words);
    check(has(arena, "\"score\":") && has(arena, "\"goal_for\":") && has(arena, "\"plays\":") && has(arena, "\"waits\":") && !has(arena, "\"clock\":") && !has(arena, "\"over\":"),
          "rules built the game's way: score, goals and states are known; what this script lacks isn't");
}

// What a player's game waits for without end: one list per variable table of the level, an answer for every level that loads.
void made_level() {
    MadeLevel yard;
    yard.objects({"rules", "wall", "crate"});
    yard.components("CR15NetIdCRWin10", {"rules", "wall", "crate"});
    yard.components("CR15NetDamageableCRWin10", {"wall"});
    yard.components("CR15NetPhysicsCRWin10", {"crate"});
    script::ServerProgram counts;
    counts.shared = {{hash_of("points"), script::VarKind::Int, true, false, {}, 0}, {hash_of("open"), script::VarKind::Bool, true, true, 0, 0}};
    const ui::ServerScriptOnObject on_rules{hash_of("count"), hash_of("rules"), "count", &counts, {{"points", "{\"i\":5}"}}};
    const auto written = [&](ui::ServerMapSource& s, const char* flow) {
        s.map.programs = {{"count", "{}", {}, false}};
        ui::add_scripts(s, {&on_rules, 1}, {});
        ui::fill_modes(s, {"echo_arena", flow, 4});
        const Result<sm::Written> w = sm::write(s.map);
        if (!w.has_value()) save({}, w);
        return w.has_value() ? w.value().json : std::string{};
    };
    const auto has = [](const std::string& text, const char* part) { return text.find(part) != std::string::npos; };

    Result<ui::ServerMapSource> bare = read_made({{"made_yard", yard}});
    check(bare.has_value(), "a made level is read");
    if (!bare.has_value()) return save({}, std::vector<Diagnostic>(bare.diagnostics().begin(), bare.diagnostics().end()));
    check(has(written(bare.value(), "scripts"), "\"streams\":[]") && bare.value().map.notes.size() >= 3, "no variable table: no list, and the maker hears what players won't get");

    yard.components("CR15NetVarCRWin10", {"rules", "wall", "crate"});
    Result<ui::ServerMapSource> three = read_made({{"made_yard", yard}});
    if (!three.has_value()) return check(false, "a made level with variable tables is read");
    const std::string json = written(three.value(), "scripts");
    check(three.value().map.streams.size() == 3 && three.value().map.streams[1].empty(), "three variable tables: three lists, two of them empty");
    check(has(json, "\"target\":\"object_001b\",\"set\":{\"points\":{\"i\":5}}"), "the script runs on its object with its start value");
    char key[64];
    std::snprintf(key, sizeof key, "\"key\":\"%016llx\"", static_cast<unsigned long long>(sm::instanced_key(hash_of("made_yard"), 0x1B, hash_of("open"))));
    check(has(json, key), "a variable of the script's own object is shared under that object's key");
    // Bug: a player who took the lobby's disc didn't have it in the others' games; its script is the disc's second one.
    ui::ServerScriptOnObject second = on_rules;
    second.component = hash_of("mp_arena_disc");
    Result<ui::ServerMapSource> more = read_made({{"made_yard", yard}});
    if (!more.has_value()) return check(false, "a made level is read again");
    ui::add_scripts(more.value(), {&second, 1}, {});
    const std::vector<sm::Var>& shared = more.value().map.streams.front();
    const auto open = std::ranges::find(shared, hash_of("open"), &sm::Var::var);
    check(open != shared.end() && open->component == second.component, "a variable of an object's second script is shared under that script's name");
    check(sm::instanced_key(0x6DAA00A6D33D44B7ull, 0x2F, 0x5EE32903DB5A78BAull, second.component) == 0xA22D90EF70F6FA83ull, "the recorded key of the lobby court's disc");
    check(three.value().map.loose.size() == 1 && has(json, "\"id\":\"loose_0\",\"level\":\"main\",\"entry\":0,\"target\":") && has(json, "\"places\":[{\"at\":[1,2,3]"), "a loose object with its name and home");
    check(has(json, "\"team_size\":4") && has(json, "echo_arena_private") && has(json, "no paths for computer players"), "kinds of match: private too, computer players refused without paths");

    MadeLevel annex;
    annex.objects({"lamp"});
    Result<ui::ServerMapSource> two = read_made({{"made_yard", yard}, {"made_annex", annex}}, {"made_annex", "r14_glb_global_mp"});
    check(two.has_value() && two.value().map.levels.size() == 3 && two.value().map.levels[1].name == "made_annex" && two.value().map.levels[1].objects.empty(),
          "a level the map brings in is listed without being asked for, also with no ids");
    check(!read_made({{"made_yard", yard}}, {"made_annex"}).has_value(), "one whose files are missing is refused");

    std::vector<sm::Level>       numbered{{"main", "made_yard", {}, {{1, 1, {}}, {2, 1, {}}}}};
    const std::vector<sm::Level> before{{"main", "", {}, {{1, 1, {0xA02F}}}}};
    check(sm::number_handles(numbered, before).ok() && numbered[0].objects[1].handles == std::vector<u16>{0xA030}, "a new object counts on from the arena's a02f");
    sm::ServerMap clash;
    clash.name = "made_yard";
    clash.levels = {{"main", "made_yard", {}, {{1, 1, {0xA01B}}, {2, 1, {0x001B}}}}};
    clash.modes = {{{"echo_arena"}, "relay", {}, {}, {}, {}, 0}};
    check(!sm::write(clash).has_value(), "a01b and 001b are the same number to the game: refused");
    clash.levels = {{"main", "made_yard", {}, {{1, 1, {0xA01A}}}}, {"players", "r14_glb_global_mp", "r14_glb_global_mp", {}}};
    check(!sm::write(clash).has_value(), "a number of the players' level is refused");
}

// Requirement: a map from nothing has its combat objects found by their scripts, and one without a network id isn't one of them. Its guns can be taken.
void made_combat() {
    MadeLevel yard;
    yard.objects({"spawner_b", "rules", "state", "spawner_a", "guns", "picture_of_guns"});
    yard.components("CR15NetIdCRWin10", {"spawner_b", "rules", "spawner_a", "guns"});
    yard.components("CR15NetVarCRWin10", {"rules"});
    Result<ui::ServerMapSource> s = read_made({{"made_yard", yard}});
    if (!s.has_value()) return check(false, "a made combat level is read");
    const std::vector<ui::ScriptedObject> scripted{{ui::kCombatSpawnerScript, hash_of("spawner_a")}, {0xD15781BBAA4A767Full, hash_of("state")},
                                                   {ui::kCombatRules, hash_of("rules")}, {ui::kCombatSpawnerScript, hash_of("spawner_b")},
                                                   {0x31791321CEB2B274ull, hash_of("guns")}, {0x31791321CEB2B274ull, hash_of("picture_of_guns")}};
    check(ui::name_for_rules(s.value(), "combat_capture", scripted) == std::vector<std::string_view>{"capture"}, "of the combat objects a made map lacks only what decides the match counts");
    auto& targets = s.value().map.targets;
    check(targets["match"].size() == 1 && targets["match"][0].entry == 1 && targets["gear"].size() == 2 && targets["gear"][0].entry == 0, "the ones it has, in the order of its ids");
    ui::add_gun_stations(s.value(), scripted);
    ui::add_gun_stations(s.value(), scripted);
    const auto& map = s.value().map;
    check(map.stations.size() == 1 && map.stations[0].target == "object_001e" && map.streams[0].size() == 2 && map.streams[0][0].raw == 0x3F800000 &&
              map.stations[0].keys[0] == sm::instanced_key(hash_of("made_yard"), 0x1E, map.streams[0][0].var),
          "a stand for guns with a network id has its two variables, once");
}

// Requirement: a wall too many costs only itself, and the maker hears whose it is.
void too_many_walls() {
    const auto sheet = [](std::size_t triangles, const char* target, f32 x, u64 object) {
        sm::Body b;
        b.target = target;
        b.object = object;
        b.on = true;
        for (std::size_t i = 0; i < triangles; ++i) {
            const auto n = static_cast<u32>(b.vertices.size());
            const f32  y = 0.01f * static_cast<f32>(i % 100), z = 0.01f * static_cast<f32>(i / 100);
            b.vertices.insert(b.vertices.end(), {{x, y, z}, {x + 0.01f, y, z}, {x, y + 0.01f, z + 0.01f}});
            b.triangles.insert(b.triangles.end(), {n, n + 1, n + 2});
        }
        return b;
    };
    const auto written = [](std::vector<sm::Body> walls) {
        sm::ServerMap map;
        map.name = "walls_yard";
        map.levels = {{"main", "walls_yard", {}, {{hash_of("door"), 1, {0x1B}}}}};
        map.targets = {{"door", {{"main", 0, {}}}}};
        map.modes = {{{"echo_arena"}, "relay", {}, {}, {}, {}}};
        map.collision = std::move(walls);
        return sm::write(map);
    };
    const auto says = [](const Result<sm::Written>& w, u64 object, const char* why) {
        return w.has_value() && w.value().notes.size() == 1 && w.value().notes[0].object == object && w.value().notes[0].text.find(why) != std::string::npos;
    };
    std::vector<sm::Body> doors;
    for (u32 i = 0; i < 17; ++i) doors.push_back(sheet(4096, "door", 4.f * static_cast<f32>(i), i + 1));
    const Result<sm::Written> many = written(doors);
    check(says(many, 17, "65536 triangles together") && many.value().json.find("\"triangles\":65536") != std::string::npos, "65,536 triangles of doors fit; the next door is named and left out");

    const Result<sm::Written> full = written({sheet(8000, "", 0.f, 0), sheet(300, "door", 0.f, 7), sheet(100, "door", 0.f, 8)});
    check(says(full, 7, "8192 triangles") && full.value().json.find("\"triangles\":8100") != std::string::npos, "a door where walls are too fine is left out alone; walls and the next door stay");
}

// Requirement: a server refuses a file with more on the disc than this, so the export says it first.
void hanging_on_the_disc() {
    const auto writes = [](u64 count) {
        sm::ServerMap map;
        map.name = "disc_yard";
        map.levels = {{"main", "disc_yard", {}, {{hash_of("rules"), 1, {0x1B}}}}};
        map.modes = {{{"echo_arena"}, "relay", {}, {}, {}, {}}};
        map.disc = sm::EntryRef{};
        map.disc_name = 1;
        for (u64 name = 1; name <= count + 1; ++name) map.others.push_back({name, "main", {{}, {0, 0, 0, 1}, {1, 1, 1}, name / 2}});
        return sm::write(map).has_value();
    };
    check(writes(1024) && !writes(1025), "1,024 objects may hang on the disc, at any depth");
}

// Requirement: a maker's map can have any number of discs, and each scores in every goal; the game's own maps stay as they are.
void more_discs() {
    MadeLevel yard;
    yard.objects({"rules", "disc", "gold", "old", "crate"});
    yard.components("CR15NetIdCRWin10", {"rules", "disc"});
    yard.components("CR15NetVarCRWin10", {"rules"});
    yard.components("CR15NetPhysicsCRWin10", {"disc", "gold", "old", "crate"});
    yard.components("CR15FrisbeeCRWin10", {"disc", "gold", "old"});
    script::ServerProgram rules;   // a match built the game's way
    for (const char* state : {"main_loop_update", "pre_match_wait_for_ready_update"}) rules.json += "{\"s\":\"" + hex16(hash_of(state)) + "\"}";
    for (const char* event : {"nevt_increment_score_blue", "nevt_increment_score_red"}) rules.json += "\"event\":\"" + hex16(hash_of(event)) + "\"";
    for (const char* variable : {"game_state", "blue_score", "red_score"}) rules.shared.push_back({hash_of(variable), script::VarKind::Int, true});
    const auto file = [&](const std::unordered_set<u64>& of_the_game, std::size_t goals) {
        Result<ui::ServerMapSource> s = read_made({{"made_yard", yard}});
        if (!s.has_value()) return std::string("no level");
        sm::ServerMap& map = s.value().map;
        check(std::ranges::count(map.notes, hash_of("gold"), &sm::Note::object) == 0 && std::ranges::count(map.notes, hash_of("crate"), &sm::Note::object) == 1,
              "no word on a disc without a shape: a server knows it");
        for (std::size_t i = 0; i < goals; ++i) map.goals.push_back({"goal_" + std::to_string(i), "blue", {{0, 0, 9}, {0, 0, 0, 1}, {1, 1, 1}}, {}, {}});
        const ui::ServerScriptOnObject on{hash_of("mine"), hash_of("rules"), "mine", &rules, {}};
        map.programs = {{"mine", R"({"program":1,"name":"mine","threads":1,"vars":[],"starts":[],"functions":[],"steps":[],"values":[]})", {}, false}};
        ui::add_scripts(s.value(), {&on, 1}, {});
        ui::let_discs_score(s.value(), of_the_game);
        ui::fill_modes(s.value(), {"echo_arena", "scripts", 4});
        ui::fill_matches(s.value(), {&on, 1});
        const Result<sm::Written> w = sm::write(map);
        return w.has_value() ? w.value().json : w.diagnostics().front().message;
    };
    // Requirement: a kind of its own, because the server's rules never count a disc the maker added.
    const auto kind = [&](std::size_t goals, const std::unordered_set<u64>& of_the_game, std::vector<std::string_view> kinds) {
        ui::ServerMapSource s = read_made({{"made_yard", yard}}).value();
        s.map.goals.resize(goals);
        return ui::kind_by_scripts(s, "arena", kinds, of_the_game);
    };
    const std::unordered_set<u64> games_own{hash_of("disc"), hash_of("gold"), hash_of("old")};
    check(kind(1, {}, ui::kRunByScripts) == "several_discs" && kind(0, {}, ui::kRunByScripts).empty() && kind(1, games_own, ui::kRunByScripts).empty() &&
              kind(1, games_own, {"arena"}) == "arena", "goals and a disc of the maker's: without a choice the map's scripts run the match");
    const auto        has = [](const std::string& json, const std::string& part) { return json.find(part) != std::string::npos; };
    const auto        actor = [](const char* object) { return "\"actor/" + hex16(hash_of(object)) + "\""; };
    const std::string all = file({}, 1);
    check(has(all, "\"entry\":1,\"disc\":true,\"target\":" + actor("gold")) && has(all, "\"entry\":3,\"target\":" + actor("crate")), "a further disc and a box, each by its name");
    check(has(all, "\"scored_by\":\"any\""), "discs of the maker: any scores");
    const auto locked = [&](const std::string& json, const char* object) { return has(json, "{\"object\":\"" + std::string(object) + "\",\"when\""); };
    check(locked(all, "disc") && locked(all, "loose_0") && locked(all, "loose_1") && !locked(all, "loose_2"), "nobody takes any disc between rounds, whatever its name; a box is free");
    const std::string some = file({hash_of("disc"), hash_of("old")}, 1);
    const std::size_t from = some.find("\"scored_by\":[");
    const std::string who = from == std::string::npos ? std::string() : some.substr(from, some.find(']', from) - from);
    check(has(who, actor("gold")) && !has(who, actor("old")) && std::ranges::count(who, ',') == 1, "only the disc the maker added scores beside the main one");
    check(locked(some, "loose_0") && !locked(some, "loose_1"), "a disc that can't score has no lock");
    const std::string none = file({hash_of("disc"), hash_of("gold"), hash_of("old")}, 1);
    check(has(none, "\"goal_0\"") && locked(none, "disc") && !has(none, "scored_by") && !locked(none, "loose_0"), "the game's own discs stay as they are");
    check(has(file({}, 64), "\"goal_63\"") && has(file({}, 65), "at most 64"), "64 goals, not 65");
}

// Requirement: a server knows where every object stands that a script can ask about, and what it hangs on.
void starting_places(const fs::path& out) {
    MadeLevel yard;
    yard.objects({"rules", "door", "disc", "frame", "post", "sign", "spare"}, {{"door", "frame"}, {"frame", "post"}});
    yard.components("CR15NetIdCRWin10", {"rules", "door", "disc"});
    yard.components("CR15NetVarCRWin10", {"rules"});
    yard.components("CR15NetPhysicsCRWin10", {"disc"});
    yard.components("CR15FrisbeeCRWin10", {"disc"});
    Result<ui::ServerMapSource> s = read_made({{"made_yard", yard}});
    if (!s.has_value()) return check(false, "a level with a disc is read");
    const auto name = [](const char* object) { return "{\"name\":\"" + hex16(hash_of(object)) + "\""; };
    const auto parent = [](const char* object) { return ",\"parent\":\"" + hex16(hash_of(object)) + "\"}"; };
    script::ServerProgram asks;
    asks.json = "{\"a\":\"" + hex16(hash_of("sign")) + "\"}";
    const ui::ServerScriptOnObject on_rules{hash_of("asks"), hash_of("rules"), "asks", &asks, {}};
    s.value().map.programs = {{"asks", R"({"program":1,"name":"asks","threads":1,"vars":[],"starts":[],"functions":[],"steps":[],"values":[]})", {}, false}};
    ui::add_scripts(s.value(), {&on_rules, 1}, {});
    ui::fill_modes(s.value(), {"echo_arena", "scripts", 4});
    const Result<sm::Written> w = sm::write(s.value().map);
    save(out / "made_yard.server.json", w);
    if (!w.has_value()) return check(false, "a level with a disc is written");
    const std::string& json = w.value().json;
    const auto         has = [&](const std::string& part) { return json.find(part) != std::string::npos; };
    check(has(name("door") + ",\"handles\":[\"001c\"],\"position\":[1,2,3]" + parent("frame")), "a networked object with its place and what it hangs on");
    const std::string in_main = ",\"level\":\"main\",\"position\":[1,2,3]";
    check(has(name("frame") + in_main + parent("post")) && has(name("post") + in_main + "}"), "all it hangs on is listed too");
    check(has(name("sign") + in_main + "}") && !has(name("spare")), "an object a script names is listed, one nobody asks about isn't");
    check(has("\"disc\":{\"level\":\"main\",\"entry\":0,\"name\":\"" + hex16(hash_of("disc")) + "\"}"), "the disc's name");

    // Bug: a script that moved the arena's disc or switched it off did nothing on a server: the file has the disc's second name.
    yard.second_names = {{"disc", "game_disc"}, {"spare", "game_spare"}};
    yard.objects({"rules", "door", "disc", "frame", "post", "sign", "spare"});
    Result<ui::ServerMapSource> named = read_made({{"made_yard", yard}});
    if (!named.has_value()) return check(false, "a level with second names is read");
    const auto input = [](const char* object, const char* kind) { return "{\"" + std::string(kind) + "\":\"" + hex16(hash_of(object)) + "\"}"; };
    named.value().map.programs = {{"asks", "[" + input("disc", "a") + "," + input("spare", "s") + "," + input("sign", "a") + ",\"" + hex16(hash_of("disc")) + "\"]", {}, false}};
    const ui::ServerScriptOnObject with_disc{hash_of("asks"), hash_of("rules"), "asks", &asks, {{"thing", input("disc", "a")}}};
    ui::add_scripts(named.value(), {&with_disc, 1}, {});
    const sm::ServerMap& map = named.value().map;
    check(map.disc_name == hash_of("game_disc") && map.programs.front().json == "[" + input("game_disc", "a") + "," + input("game_spare", "s") + "," + input("sign", "a") + ",\"" + hex16(hash_of("disc")) + "\"]",
          "scripts name the disc and a loose object as the file does; what isn't an object stays");
    check(map.run.front().set.front().second == input("game_disc", "a"), "also in the values they begin with");
}

// Requirement: a server that lacks what the maker's own script needs refuses the map; what only the game's scripts use it may lack.
void what_a_server_must_have() {
    MadeLevel yard;
    yard.objects({"rules", "hill", "gate", "crate"});
    yard.components("CR15NetIdCRWin10", {"rules", "crate"});
    yard.components("CR15NetVarCRWin10", {"rules"});
    yard.components("CR15NetPhysicsCRWin10", {"crate"});
    const auto line = [&](bool game_script, const std::string& json, std::vector<std::string> needs, bool switches_any = false, const char* flow = "scripts") {
        Result<ui::ServerMapSource> s = read_made({{"made_yard", yard}});
        if (!s.has_value()) return std::string("no level");
        sm::ServerMap& map = s.value().map;
        map.zones = {{"hill", true, {true, {{0, 0, 0}, {0, 0, 0, 1}, {}}, 5.f}, s.value().target.at(hash_of("hill")), hash_of("hill_enter"), hash_of("hill_leave")}};
        map.collision = {{{{-1, 0, 5}, {1, 0, 5}, {1, 3, 5}}, {0, 1, 2}, false, s.value().target.at(hash_of("gate")), true, 0}};
        map.reflexes = {{hash_of("open_gate"), 1, "global", {}, hash_of("gate_state"), 1}};
        map.streams.front().push_back({hash_of("gate_state"), sm::VarType::Int, sm::Writer::Mode, {}, 0, false, {}, 0, "gate_state"});
        map.balance = {{"mp_arena_rules", "{}"}};
        script::ServerProgram half;
        half.json = json;
        half.needs = std::move(needs);
        half.switches_any = switches_any;
        half.shared = {{hash_of("gate_state"), script::VarKind::Int, true, false, {}, 0}};
        if (json.find("reads gate_state") == std::string::npos) half.shared.clear();
        const ui::ServerScriptOnObject on{hash_of("it"), hash_of("rules"), "it", &half, {}};
        map.programs = {{"it", json, game_script ? std::optional<u64>(0xF1) : std::nullopt, false}};
        script::ServerContext heard;
        heard.events = {hash_of("hill_enter")};
        ui::add_scripts(s.value(), {&on, 1}, heard);
        ui::require_for_own_scripts(s.value(), {&on, 1}, flow);
        ui::fill_modes(s.value(), {"echo_arena", "relay"});
        const Result<sm::Written> w = sm::write(map);
        if (!w.has_value()) return save({}, w), std::string("not written");
        const std::string& text = w.value().json;
        const std::size_t  at = text.find("\"requires\":");
        return text.substr(at, text.find(']', at) - at);
    };
    const auto name = [](const char* text) { return "\"" + hex16(hash_of(text)) + "\""; };
    struct Case { const char* what; std::string json; std::vector<std::string> needs; std::vector<std::string> wants; bool any{}; };
    const Case cases[] = {
        {"a zone's event", "{\"event\":" + name("hill_enter") + "}", {}, {"places/1"}},
        {"a zone it asks about", "{\"a\":" + name("hill") + "}", {}, {"places/1"}},
        {"a wall it switches", "{\"a\":" + name("gate") + "}", {}, {"collision/1"}},
        {"an object it picks while it runs", "{}", {}, {"places/1", "collision/1"}, true},
        {"an event with a row", "{\"s\":" + name("open_gate") + "}", {}, {}},   // no server takes events/1
        {"a variable a row writes", "{\"note\":\"reads gate_state\"}", {}, {}},
        {"a loose object", "{\"a\":" + name("crate") + "}", {}, {"objects/1"}},
        {"the settings", "{}", {"R15NetBalanceQueryExpression.value"}, {"balance/1"}},
        {"nothing of the map", "{\"event\":" + name("round_start") + "}", {}, {}},
    };
    for (const Case& c : cases) {
        const std::string own = line(false, c.json, c.needs, c.any), games = line(true, c.json, c.needs, c.any);
        bool ok = own.find("\"scripts/1\"") != std::string::npos && games.find("scripts/1") == std::string::npos;
        for (const char* part : {"places/1", "collision/1", "events/1", "objects/1", "balance/1"}) {
            ok &= (own.find(part) != std::string::npos) == (std::ranges::find(c.wants, part) != c.wants.end());
            ok &= games.find(part) == std::string::npos;
        }
        if (!ok) std::printf("     own: %s   the game's: %s\n", own.c_str(), games.c_str());
        check(ok, (std::string("a server must have what the maker's script needs, not what the game's does: ") + c.what).c_str());
    }
    for (const char* flow : {"arena", "combat_capture", "social"})
        check(line(false, "{\"a\":" + name("crate") + "}", {}, false, flow).find("objects/1") == std::string::npos, "beside its own rules no server takes objects/1 as required");
}

// Bug: Echo-RS refused whole maps for one part it can't use. The rows are what its reader and its map_file.rs refuse.
void what_no_server_takes() {
    const auto made = [](const char* flow, const auto& change) {
        ui::ServerMapSource s;
        sm::ServerMap&      map = s.map;
        map.name = "made_yard";
        map.levels = {{"main", "made_yard", {}, {{1, 1, {0x1b}, 1, {}}, {2, 1, {0x1c}, 2, {}}}}};
        map.targets = {{"object_001b", {{"main", 0, {}}}}, {"object_001c", {{"main", 1, {}}}}};
        map.disc = sm::EntryRef{"main", 0, {}};
        const sm::Box box{{0, 1, 0}, {0, 0, 0, 1}, {1, 1, 1}};
        map.goals = {{.id = "goal_0", .defended_by = "blue", .box = box}};
        map.zones = {{"zone_0", true, {false, box}, "object_001b", 1, 2}};
        map.capture = {{false, box}};
        map.breakables = {{.id = "breakable_0", .target = "object_001b", .health = 100, .box = box}};
        map.loose = {{.id = "loose_0", .entry = 1, .target = "object_001c"}};
        map.programs = {{"it", "{}", {}, false}};
        map.run = {{"it", 1, "object_001b", {}, {}}};
        change(map);
        if (std::string_view(flow) == "relay") map.programs.clear(), map.run.clear();
        ui::fill_modes(s, {"echo_combat", flow, 40});
        const Result<sm::Written> w = sm::write(map);
        return w.has_value() ? w.value().json : "refused: " + w.diagnostics().front().message;
    };
    const auto has = [](const std::string& json, const char* part) { return json.find(part) != std::string::npos; };
    const auto as_is = [](sm::ServerMap&) {};
    const std::string fine = made("scripts", as_is), relay = made("relay", as_is);
    check(has(fine, R"("parts":["disc","goals","gear","breakables","loose_objects"])") && has(fine, R"("team_size":16)"), "what a server takes stays, with at most 16 in a team");
    check(has(relay, R"("flow":"relay")") && !has(relay, R"("capture")") && !has(relay, R"("breakables")"), "without rules and scripts: no capture point and no breakables");
    const std::string far = made("scripts", [](sm::ServerMap& m) { m.loose.front().at = {300, 0, 0}; });
    check(!has(far, "loose_objects") && !has(far, R"("objects":)"), "the only loose object is too far away: the match doesn't ask for loose objects");
    const std::string flat = made("scripts", [](sm::ServerMap& m) {
        m.goals.front().box.half.x = 0;
        m.zones.front().at.box.centre.x = 20'000;
        m.breakables.front().health = 0;
        m.capture.assign(17, m.capture.front());
    });
    check(!has(flat, R"("goals")") && !has(flat, R"("zones")") && !has(flat, R"("breakables")") && has(flat, R"("capture")"), "a flat goal, a zone far out and an object without health go, the map stays");
    const std::string late = made("scripts", [](sm::ServerMap& m) {
        m.disc->entry = 128;
        m.disc_spawns = {{2, {0, 0, 0}}};
    });
    check(!late.starts_with("refused") && !has(late, R"("disc")") && !has(late, R"("goals")") && !has(late, R"("disc_spawns")"), "a disc after 128 networked objects goes with its goals, the map stays");
    const std::string bare = made("scripts", [](sm::ServerMap& m) {
        m.matches = {{.gametypes = {"echo_combat"}, .plays = {{5, "is", "1"}}, .state = 5, .score = {6, 7}, .locks = {{"disc", {{5, "is", "1"}}, {}}}}};
    });
    check(!bare.starts_with("refused") && !has(bare, R"("plays")") && !has(bare, R"("state")") && !has(bare, R"("score")") && !has(bare, R"("locks")"), "without the match's variables nothing names them");
    std::size_t shapes = 0;
    for (std::size_t i = flat.find(R"("shapes")"); (i = flat.find(R"({"box")", i)) != std::string::npos; ++i) ++shapes;
    check(shapes == 16, "the first 16 shapes of a capture point");
    const std::string many = made("scripts", [](sm::ServerMap& m) {
        for (u32 i = 2; i < 1100; ++i) {
            m.levels.front().objects.push_back({i + 1, 1, {static_cast<u16>(0x1b + i)}, i + 1, {}});
            m.targets["object_" + hex16(0x1b + i).substr(12)] = {{"main", i, {}}};
        }
    });
    check(!many.starts_with("refused") && has(many, R"("object_001b":"main/0")") && !has(many, R"("object_0030":)"), "1100 networked objects: names nobody uses go, the objects stay");
    check(made("combat_capture", [](sm::ServerMap& m) { m.capture.clear(); }).starts_with("refused: The capture point"), "a capture point without an area is told, not written");
}

// Requirement: a server that can't run some script of the game yet still takes the map, unless a script that must run uses it.
void scripts_a_server_may_leave_out() {
    const auto    hash = [](const char* text) { return "\"" + hex16(hash_of(text)) + "\""; };
    const auto    has = [&](const char* what) { return "{\"vars\":[{\"name\":\"n\",\"hash\":" + hash(what) + "}]}"; };
    sm::ServerMap map;
    const auto    call = [&](const char* what) { return "{\"do\":\"CallExternalFunction\",\"in\":{\"actor\":{\"x\":1},\"function\":{\"s\":" + hash(what) + "}}}"; };
    const auto    read = [&](const char* what) { return "[\"ask\",\"ExternalScriptRealExpression\",\"output\",{\"variablename\":{\"s\":" + hash(what) + "}}]"; };
    const auto    offers = [&](const char* what) { return "\"functions\":[{\"name\":\"f\",\"hash\":" + hash(what) + ",\"alias\":\"0000000000000000\"}]"; };
    map.programs = {{"own", "{\"vars\":[{\"name\":\"n\",\"hash\":" + hash("lamp") + "}],\"steps\":[" + call("open") + ",{\"do\":\"Show\",\"in\":{\"name\":{\"s\":" + hash("panel") + "}}}]," + offers("start") + "}", {}, false},
                    {"called", "{" + offers("open") + ",\"values\":[" + read("speed") + "]}", 1, false},
                    {"called_reads", has("speed"), 2, false},
                    {"alone", has("lamp"), 3, false},
                    {"mentioned", has("panel"), 6, false},
                    {"changed", "{\"values\":[" + read("sign") + "]}", 4, true},
                    {"changed_reads", has("sign"), 7, false},
                    {"rules", has("score"), 5, false}};
    for (const sm::Program& p : map.programs) map.run.push_back({p.id, 1, "actor/0000000000000001", {}, {}});
    ui::mark_optional(map, std::array{u64{5}});
    std::set<std::string> left;
    for (const sm::Run& r : map.run)
        if (r.optional) left.insert(r.program);
    check(left == std::set<std::string>{"alone", "mentioned", "called_reads"}, "a server may leave out the game's scripts that no script of the maker calls, reads or writes");
}

// Requirement: "how many players are in it" works in a zone that sends no event; zones nobody names stay out of the file.
void zones_without_events() {
    MadeLevel yard;
    yard.objects({"door_zone", "given_zone", "own_zone", "spare_zone"});
    yard.zones({"door_zone", "given_zone", "own_zone", "spare_zone"}, {4, 5, 6});
    Result<ui::ServerMapSource> s = read_made({{"made_yard", yard}});
    if (!s.has_value()) return check(false, "a level with trigger zones is read");
    script::ServerProgram names, own;
    names.json = "{\"a\":\"" + hex16(hash_of("door_zone")) + "\"}";
    own.json = "{}";
    const ui::ServerScriptOnObject on[] = {{hash_of("names"), hash_of("door_zone"), "names", &names, {{"zone", "{\"a\":\"" + hex16(hash_of("given_zone")) + "\"}"}}},
                                           {hash_of("own"), hash_of("own_zone"), "own", &own, {}}};
    script::ServerContext heard;
    heard.watched_own = {hash_of("own")};
    ui::add_scripts(s.value(), on, heard);
    std::set<std::string> kept;
    bool                  in_place = true;
    for (const sm::Zone& z : s.value().map.zones) {
        kept.insert(z.target);
        in_place &= z.at.box.centre.x == 4 && z.at.box.centre.z == 6 && z.component != 0;
    }
    const auto actor = [](const char* name) { return "actor/" + hex16(hash_of(name)); };
    check(kept == std::set{actor("door_zone"), actor("given_zone"), actor("own_zone")}, "zones without events: those a script names, is given or stands on");
    check(in_place && s.value().map.zones.size() == 3, "a zone stands where the exported map has it and names its component");
    const auto unheard = [](const sm::Note& n) { return n.text == ui::kUnheardZone; };
    check(std::ranges::count_if(s.value().map.notes, unheard) == 1 && std::ranges::find_if(s.value().map.notes, unheard)->object == hash_of("spare_zone"), "the maker hears of a zone that is left out");
}

// Bug: a trigger zone that starts switched off was on at the server, and one for discs noticed players only.
void what_zones_notice() {
    const auto read = [](u32 flags) -> sm::Zone {
        MadeLevel yard;
        yard.objects({"door_zone"});
        yard.zones({"door_zone"}, {4, 5, 6}, flags);
        Result<ui::ServerMapSource> s = read_made({{"made_yard", yard}});
        if (s.has_value() && s.value().map.zones.size() == 1) return s.value().map.zones[0];
        check(false, "a level with a trigger zone is read");
        return {};
    };
    const auto is = [&](u32 flags, bool on, bool players, bool discs) {
        const sm::Zone z = read(flags);
        return z.on == on && z.players == players && z.discs == discs;
    };
    check(is(0x10, true, true, false) && is(0x30, true, true, false) && is(0x20, true, true, false), "a trigger zone notices players");
    check(is(0x40, true, true, true) && is(0x51, false, true, true), "0x40 notices discs too, 0x1 starts off");
    check(is(0, true, false, false), "without any of the three bits it notices nobody");
}

// Bug: nobody could punch in the lobby's brawler room on a server that ran the level's scripts, because the file lacked its zone.
void zones_for_players() {
    MadeLevel yard;
    yard.objects({"ring"});
    std::vector<u8> table(56 + 88);
    const auto      put = [&](std::size_t offset, auto v) { std::memcpy(table.data() + 56 + offset, &v, sizeof v); };
    put(0, hash_of("R14NetRemoteVolumeQuery"));
    put(8, hash_of("ring"));
    put(32, Vec3{4, 5, 6});
    put(44, 7.5f);
    yard.files[hash_of("CR15NetRemoteVolumeQueryCRWin10")] = table;
    Result<ui::ServerMapSource> s = read_made({{"made_yard", yard}});
    if (!s.has_value()) return check(false, "a level with a zone for players is read");
    script::ServerContext heard;
    heard.events = {hash_of("delegate_PlayerEntered")};
    ui::add_scripts(s.value(), {}, heard);
    const std::vector<sm::Zone>& zones = s.value().map.zones;
    check(zones.size() == 1 && zones[0].at.sphere && zones[0].at.radius == 7.5f && zones[0].at.box.centre.z == 6 && zones[0].leave == hash_of("delegate_PlayerExited") &&
              zones[0].component == hash_of("R14NetRemoteVolumeQuery"),
          "a zone made for players is in the file, with the events its scripts wait for");
}

// Requirement: a server knows the parts of an object a script asks about and what a setting begins with, never a made-up value.
// A map whose scripts ask neither has neither in its file.
void what_scripts_ask(const fs::path& out) {
    MadeLevel yard;
    yard.objects({"rules", "board", "crate"});
    yard.components("CR15NetIdCRWin10", {"rules", "crate"});
    yard.components("CR15NetVarCRWin10", {"rules", "board"});
    model::FieldValue letter;
    letter.kind = registry::ValueKind::U32;
    model::NestedTable page;
    page.name = "filename";
    for (const char c : std::string_view("yard_rules", 11)) {
        letter.v = static_cast<u32>(c);
        page.rows.emplace_back().leaves = {{"c", letter}};
    }
    yard.components("CR15NetUISettingsCRWin10", {"board"}, &page);
    const auto file = [&](const script::ServerProgram& asks, const char* name) {
        ui::ServerMapRequest ask = made_request({{"made_yard", yard}});
        ask.settings = [](std::string_view page) {
            return page == "yard_rules" ? R"({"pages":[{"rows":[{"path":"MINUTES","value":7},{"path":"LEAD","value":"2"},{"path":"SIDE","idx":1},{"path":"MERCY","value":true}]}]})" : "";
        };
        ui::ServerMapSource            s = ui::server_map_source(ask).value();
        const ui::ServerScriptOnObject on{hash_of("asks"), hash_of("rules"), "asks", &asks, {{"thing", "{\"a\":\"" + hex16(hash_of("crate")) + "\"}"}}};
        s.map.programs = {{"asks", R"({"program":1,"name":"asks","threads":1,"vars":[{"name":"thing","hash":"00000000000000a1","type":"actor"}],"starts":[],"functions":[],"steps":[],"values":[]})", {}, false}};
        ui::add_scripts(s, {&on, 1}, {});
        ui::add_answers(s, ask, {&on, 1});
        ui::fill_modes(s, {"echo_arena", "scripts", 4});
        const Result<sm::Written> w = sm::write(s.map);
        save(out / name, w);
        return std::pair(w.has_value() ? w.value().json : std::string{}, s.map.notes.size());
    };
    script::ServerProgram none, asks;
    asks.asked_parts = {{0, {}}, {0, "thing"}, {hash_of("nowhere"), {}}};
    const script::AskedObject board{hash_of("board"), {}};
    asks.locals = {{hash_of("minutes"), script::VarKind::Int, board}, {hash_of("lead"), script::VarKind::Int, board}, {hash_of("side"), script::VarKind::Int, board},
                   {hash_of("mercy"), script::VarKind::Flag, board}, {hash_of("seconds"), script::VarKind::Int, board}};
    const auto [plain, before] = file(none, "made_silent.server.json");
    const auto [json, after] = file(asks, "made_asks.server.json");
    check(!plain.empty() && plain.find("\"parts\"") == std::string::npos && plain.find("\"locals\"") == std::string::npos, "no question, no answer in the file");
    const auto part = [](const char* type, const char* row) { return "{\"type\":\"" + hex16(hash_of(type)) + "\",\"name\":\"" + hex16(hash_of(row)) + "\"}"; };
    const auto has = [&](const std::string& text) { return json.find(text) != std::string::npos; };
    const auto row = [](const char* object) { return "{\"object\":\"" + hex16(hash_of(object)) + "\","; };
    check(has(row("crate") + "\"has\":[" + part("R15NetId", "crateCR15NetIdCRWin10") + "]}"), "all parts of an object in a script's variable");
    check(has(row("rules") + "\"has\":[") && !has(row("nowhere") + "\"has\""), "the script's own object, and no row for one the map lacks");
    const auto starts = [&](const char* name, const char* value) { return has(row("board") + "\"name\":\"" + hex16(hash_of(name)) + "\",\"start\":" + value + "}"); };
    check(starts("MINUTES", "{\"i\":7}") && starts("LEAD", "{\"i\":2}") && starts("SIDE", "{\"i\":1}") && starts("MERCY", "{\"b\":true}"), "settings begin as the object's page says");
    check(!has(hex16(hash_of("seconds"))) && after == before + 1, "a setting the page lacks is left out, and the export says so");

    model::NestedTable ints;
    ints.name = "ints";
    const auto symbol = [](const char* name) {
        model::FieldValue v;
        v.kind = registry::ValueKind::Sym;
        v.v = Symbol64{hash_of(name)};
        return v;
    };
    const auto whole = [](u64 number) {
        model::FieldValue v;
        v.kind = registry::ValueKind::U64;
        v.v = number;
        return v;
    };
    ints.rows.emplace_back().leaves = {{"value", whole(7)}};
    yard.components("CListCRWin10", {"board"}, &ints, 0, [&](const std::string&, std::map<std::string, model::FieldValue>& values) {
        values["listtype"] = symbol("int");
        values["maxsize"] = whole(5);
    });
    model::NestedTable names;
    names.name = "names";
    for (const char* bit : {"lit", "locked"}) names.rows.emplace_back().leaves = {{"value", symbol(bit)}};
    yard.components("CR15NetBitFieldCRWin10", {"crate"}, &names);
    none.json = R"({"steps":[{"do":"AddToListNode"},{"do":"BitFieldSetBitNode"}]})";
    const std::string kept = file(none, "made_lists.server.json").first;
    const std::string list = "\"type\":\"" + hex16(hash_of("int")) + "\",\"most\":5,\"start\":[{\"i\":7}]}";
    check(kept.find(list) != std::string::npos, "a list begins with the level's values and has its greatest length");
    check(kept.find("\"names\":[\"" + hex16(hash_of("lit")) + "\",\"" + hex16(hash_of("locked")) + "\"]") != std::string::npos, "a bit field has the names of its bits in their order");
    check(plain.find("\"lists\"") == std::string::npos && file(asks, "made_no_lists.server.json").first.find("\"lists\"") == std::string::npos, "a map whose scripts use no list has none in its file");
}

// Requirement: a server knows the values of the components a script asks for, those of every object when it picks one while it runs.
std::vector<u8> square_wall();
void values_of_components() {
    MadeLevel yard;
    yard.objects({"rules", "bomb", "mine", "crate"});
    yard.components("CR15NetIdCRWin10", {"rules", "bomb"});
    yard.components("CR15NetVarCRWin10", {"rules"});
    yard.components("CR15NetExplosionCRWin10", {"bomb", "mine"}, nullptr, 0, [](const std::string& owner, auto& values) {
        values["neardamageradius"] = stored(registry::ValueKind::F32, owner == "bomb" ? 3.5f : 2.f);
        values["component_flags"] = stored(registry::ValueKind::U32, 0x200u);
    });
    model::NestedTable tags;
    tags.name = "tags";
    for (const char* tag : {"red", "heavy"}) tags.rows.emplace_back().leaves = {{"value", stored(registry::ValueKind::Sym, Symbol64{hash_of(tag)})}};
    yard.components("CR15TagCRWin10", {"crate"}, &tags);
    yard.components("CPhysicsCRWin10", {"crate"}, nullptr, 0, [](const std::string&, auto& values) {
        values["component_flags"] = stored(registry::ValueKind::U32, 0u);
        values["initmass"] = stored(registry::ValueKind::F32, 9.f);
    });
    const auto value = [](std::string_view step, std::string_view field) {
        return &*std::ranges::find_if(script::component_values(), [&](const script::ComponentValue& v) { return v.step == step && v.field == field; });
    };
    const auto* radius = value("R15NetActivateExplosionNode", "neardamageradius");
    const auto  file = [&](std::vector<script::AskedValue> asked) {
        script::ServerProgram asks;
        asks.asked_values = std::move(asked);
        const ui::ServerMapRequest     ask = made_request({{"made_yard", yard}});
        ui::ServerMapSource            s = ui::server_map_source(ask).value();
        const ui::ServerScriptOnObject on{hash_of("asks"), hash_of("rules"), "asks", &asks, {}};
        s.map.programs = {{"asks", "{}", {}, false}};
        ui::add_scripts(s, {&on, 1}, {});
        ui::add_answers(s, ask, {&on, 1});
        ui::fill_modes(s, {"echo_arena", "scripts", 4});
        const Result<sm::Written> w = sm::write(s.map);
        return w.has_value() ? w.value().json : std::string("not written");
    };
    const auto rows = [](const std::string& json) { return json.find("\"values\":") == std::string::npos ? std::string() : json.substr(json.find("\"values\":")); };
    const auto object = [](const char* name) { return "\"object\":\"" + hex16(hash_of(name)) + "\""; };
    const std::string one = rows(file({{radius, script::AskedObject{hash_of("bomb"), {}}}, {value("R15NetActivateExplosionNode", "component_flags"), script::AskedObject{hash_of("bomb"), {}}}}));
    check(one.find(object("bomb") + ",\"type\":\"b30a3d5c7e4e35dc\"") != std::string::npos && one.find("\"fields\":{\"component_flags\":{\"i\":512},\"neardamageradius\":{\"r\":3.5}}") != std::string::npos &&
              one.find(object("mine")) == std::string::npos,
          "the values of the object a script names, and of no other");
    const std::string any = rows(file({{radius, {}}, {value("ActorHasTagExpression", "tags"), {}}, {value("PhysicsExpression", "initmass"), {}}}));
    check(any.find(object("mine")) != std::string::npos && any.find("\"tags\":[{\"s\":\"" + hex16(hash_of("red")) + "\"},{\"s\":\"" + hex16(hash_of("heavy")) + "\"}]") != std::string::npos, "those of every object when the script picks one, lists too");
    check(any.find("initmass") == std::string::npos && rows(file({})).empty(), "a value its component switches off isn't written, and no question, no list");
}

// Requirement: a server knows the constraints, spawn points and bodies that scripts ask about (tools/server-map/FORMAT.md).
void constraints_spawns_and_bodies() {
    MadeLevel yard;
    yard.objects({"rules", "frame", "post", "slider", "rod", "door", "spawn_a", "spawn_b", "gate", "shelf"}, {{"slider", "frame"}, {"rod", "frame"}});
    yard.components("CR15NetIdCRWin10", {"rules"});
    yard.components("CR15NetVarCRWin10", {"rules"});
    const auto put = [](std::vector<u8>& to, std::size_t at, const auto& v) { std::memcpy(to.data() + at, &v, sizeof v); };
    // A table as the PC levels have it: 56 bytes of header, then rows that begin with the component's name and its object.
    const auto table = [&](const char* type, std::size_t row, const std::vector<const char*>& owners, const std::function<void(const std::string&, std::vector<u8>&, std::size_t)>& fill) {
        std::vector<u8> bytes(56 + row * owners.size());
        put(bytes, 8, static_cast<u64>(row * owners.size())), put(bytes, 40, static_cast<u64>(owners.size())), put(bytes, 48, static_cast<u64>(owners.size()));
        for (std::size_t i = 0; i < owners.size(); ++i) {
            const std::size_t from = 56 + i * row;
            put(bytes, from, hash_of("part")), put(bytes, from + 8, hash_of(owners[i]));
            fill(owners[i], bytes, from);
        }
        yard.files[hash_of(type)] = std::move(bytes);
    };
    table("CR15LinearPositionConstraintCRWin10", 136, {"slider", "door"}, [&](const std::string& owner, std::vector<u8>& bytes, std::size_t from) {
        put(bytes, from + 24, u32{1}), put(bytes, from + 32, u64{owner == "slider"});
        put(bytes, from + 40, Vec3{1, 0, 0}), put(bytes, from + 52, Vec3{2, 0, 0});
        put(bytes, from + 64, hash_of("post")), put(bytes, from + 80, hash_of("ncaTransform"));
        put(bytes, from + 88, hash_of("rod")), put(bytes, from + 104, ~u64{0});
        put(bytes, from + 112, 0.25f);
    });
    table("CR15SpawnPointCRWin10", 48, {"spawn_a", "spawn_b"}, [&](const std::string& owner, std::vector<u8>& bytes, std::size_t from) {
        put(bytes, from + 24, u32{0x20}), put(bytes, from + 40, owner == "spawn_a" ? u16{200} : u16{0xFFFF});
    });
    const u64 square = hash_of("square");
    yard.solid({"gate", "shelf"}, square);

    ui::ServerMapRequest ask = made_request({{"made_yard", yard}});
    codecs::PhysicsResource heavy = codecs::decode_physics_resource(square_wall()).value();
    put(heavy.bodies.front().tail, 0x38, 12.5f);
    const std::vector<u8> heavy_wall = codecs::author_physics_resource(heavy).value();
    ask.file = [&, level = ask.file](u64 type, u64 name) { return type == hash_of("CPhysicsResourceWin10") && name == square ? heavy_wall : level(type, name); };
    script::ServerProgram asks;
    const auto            wants = [&](std::string_view step, const char* object) {
        for (const script::ComponentValue& v : script::component_values())
            if (v.step == step) asks.asked_values.push_back({&v, object != nullptr ? std::optional(script::AskedObject{hash_of(object), {}}) : std::nullopt});
    };
    wants("R15LinearPositionConstraintLockToPosNode", nullptr);
    wants("R15NetSpawnpointExpression", nullptr);
    wants("R15PhysicsEnableExclusionMaskNode", "gate");
    wants("PhysicsBoundingBoxExpression", "shelf");
    wants("ApplyRigidImpulseNode", "shelf");
    ui::ServerMapSource            s = ui::server_map_source(ask).value();
    const ui::ServerScriptOnObject on{hash_of("asks"), hash_of("rules"), "asks", &asks, {}};
    s.map.programs = {{"asks", "{}", {}, false}};
    ui::add_scripts(s, {&on, 1}, {});
    ui::add_object_walls(s, {&on, 1}, {}, ask.file);
    ui::add_answers(s, ask, {&on, 1});

    const auto fields = [&](const char* object) {
        std::string out;
        for (const sm::ComponentFields& c : s.map.values)
            if (c.object == hash_of(object))
                for (const auto& [name, value] : c.fields) out += name + value + " ";
        return out;
    };
    const auto listed = [&](const char* object) { return std::ranges::find(s.map.others, hash_of(object), &sm::Other::name) != s.map.others.end(); };
    std::printf("  %s| %s| %s| %s| %s\n", fields("door").c_str(), fields("slider").c_str(), fields("spawn_a").c_str(), fields("gate").c_str(), fields("shelf").c_str());
    check(fields("door") == R"(component_flags{"i":1} endposition{"v":[2,0,0]} startposition{"v":[1,0,0]} startprogress{"r":0.25} )", "a slider between two places the level gives");
    check(fields("slider") == R"(component_flags{"i":1} endposition{"v":[1,2,3]} startposition{"v":[0,0,0]} startprogress{"r":0.25} )", "one between two objects: their places in the space it stands in");
    check(fields("spawn_a") == R"(component_flags{"i":32} id{"i":200} )" && fields("spawn_b").empty(), "a spawn point with its number, and none without a number");
    check(listed("door") && listed("slider") && listed("frame") && listed("spawn_a") && !listed("shelf"), "a server knows where these stand, and what they hang on");
    const codecs::PhysicsBody body = codecs::decode_physics_resource(square_wall()).value().bodies.front();
    const auto                whole = [](u32 v) { return "{\"i\":" + std::to_string(static_cast<i32>(v)) + "} "; };
    check(fields("gate") == "bodyflags" + whole(body.channel()) + "bodytype" + whole(body.body_type()) + "exclusionflags" + whole(body.exclusion()), "what a body is and shuts out");
    check(std::ranges::any_of(s.map.collision, [&](const sm::Body& b) { return b.target == s.target.at(hash_of("gate")); }), "an object whose body a step changes has its wall in the file, as doors have");
    check(fields("shelf") == R"(boxhigh{"v":[1,1,0]} boxlow{"v":[-1,-1,0]} initmass{"r":12.5} )", "the box of a body whose wall isn't in the file, and the body's own mass where the component has none");
}

// Requirement: a server learns what works without a script asking for it: turrets, objects on a track, objects that come loose
// (tools/server-map/FORMAT.md), and what is on a blackboard.
void what_runs_by_itself() {
    using VK = registry::ValueKind;
    MadeLevel yard;
    yard.pooled = {"bullet", "drone"};
    yard.objects({"rules", "turret", "drone", "bullet", "cart", "payload", "first", "second", "board", "shelf", "gun"}, {{"shelf", "board"}});
    yard.components("CR15NetGunCRWin10", {"rules", "gun"}, nullptr, 0, [](const std::string&, auto& v) {
        v["ownerslot"] = stored(VK::U64, u64{3}), v["attachgunonplayerjoin"] = stored(VK::U32, 1u);
        v["type"] = stored(VK::Sym, Symbol64{hash_of("smg")}), v["bulletinstance_nodeid"] = stored(VK::Sym, Symbol64{hash_of("bullet")});
    });
    yard.components("CR15NetIdCRWin10", {"rules", "cart", "payload", "first", "second"});
    yard.components("CR15NetVarCRWin10", {"rules"});
    yard.components("CR15NetPhysicsCRWin10", {"cart"});
    yard.solid({"turret"}, hash_of("square"));
    yard.components("CR15NetAutoTargetCRWin10", {"turret", "drone"}, nullptr, 0, [](const std::string&, auto& v) {
        v["maxtargetdistance"] = stored(VK::F32, 20.f), v["firerate"] = stored(VK::F32, 0.5f), v["damage"] = stored(VK::F32, 7.f);
        v["bulletinstance_nodeid"] = stored(VK::Sym, Symbol64{hash_of("bullet")});
    });
    yard.components("CR15NetBulletCRWin10", {"bullet"}, nullptr, 0, [](const std::string&, auto& v) { v["distance"] = stored(VK::F32, 60.f), v["lifetime"] = stored(VK::F32, 3.f); });
    yard.components("CR15NetPayloadCRWin10", {"payload"});
    yard.components("CR15NetTrackMoverCRWin10", {"cart", "payload"}, nullptr, 0, [](const std::string&, auto& v) { v["starttrackpoint.nodeid"] = stored(VK::Sym, Symbol64{hash_of("first")}); });
    yard.components("CR15TrackPointCRWin10", {"first", "second"}, nullptr, 0, [](const std::string& owner, auto& v) {
        v["nexttrack.nodeid"] = stored(VK::Sym, Symbol64{owner == "first" ? hash_of("second") : ~u64{0}});
        v["component_flags"] = stored(VK::U32, owner == "first" ? 32u : 16u);
    });
    yard.components("CTransformCRWin10", {"board", "shelf"}, nullptr, 0, [](const std::string&, auto& v) { v["component_flags"] = stored(VK::U32, 0x1Cu); });
    model::NestedTable reals;
    reals.name = "reals";
    reals.rows.emplace_back().leaves = {{"SBlackboardReal_0", stored(VK::Sym, Symbol64{hash_of("heat")})}, {"SBlackboardReal_8", stored(VK::F32, 2.5f)}, {"SBlackboardReal_12", stored(VK::U32, 1u)}};
    yard.components("CBlackboardCRWin10", {"board"}, &reals);
    std::vector<u8> stand_in(56 + 48);   // a header, then a row: its name, its object, the one it stands for
    const auto      put = [&](std::size_t at, u64 v) { std::memcpy(stand_in.data() + at, &v, sizeof v); };
    put(8, 48), put(40, 1), put(48, 1), put(56, hash_of("part")), put(64, hash_of("rules")), put(88, hash_of("cart"));
    yard.files[hash_of("CActorAliasCRWin10")] = stand_in;

    const auto file = [&](const char* step) {
        ui::ServerMapRequest ask = made_request({{"made_yard", yard}});
        ask.file = [level = ask.file, square = square_wall()](u64 type, u64 name) { return name == hash_of("square") ? square : level(type, name); };
        script::ServerProgram own;
        own.json = std::string("{\"steps\":[{\"do\":\"") + step + "\"}]}";
        Result<ui::ServerMapSource> read = ui::server_map_source(ask);
        if (!read.has_value()) return "not read: " + std::string(read.diagnostics().front().message.c_str());
        ui::ServerMapSource&           s = read.value();
        const ui::ServerScriptOnObject on{hash_of("own"), hash_of("rules"), "own", &own, {}, hash_of("second_script")};
        s.map.programs = {{"own", own.json, {}, false}};
        ui::add_scripts(s, {&on, 1}, {});
        ui::add_object_walls(s, {&on, 1}, {}, ask.file);
        ui::add_answers(s, ask, {&on, 1});
        ui::fill_modes(s, {"echo_arena", "scripts", 4});
        const Result<sm::Written> w = sm::write(s.map);
        return w.has_value() ? w.value().json : "not written: " + std::string(w.diagnostics().front().message.c_str());
    };
    const auto row = [](const char* object, const char* type) { return "{\"object\":\"" + hex16(hash_of(object)) + "\",\"type\":\"" + hex16(hash_of(type)) + "\",\"name\":\""; };
    const auto symbol = [](const char* name) { return "{\"s\":\"" + hex16(hash_of(name)) + "\"}"; };
    const std::string plain = file("EditBlackboardValueNode"), moving = file("R15NetTrackMoverSetSpeedNode");
    if (!moving.starts_with("{")) return check(false, moving.c_str());
    check(plain.find(row("turret", "R15NetAutoTarget")) != std::string::npos && plain.find("\"fields\":{\"bulletinstance\":" + symbol("bullet") + ",\"damage\":{\"r\":7},\"firerate\":{\"r\":0.5},\"maxtargetdistance\":{\"r\":20}}") != std::string::npos &&
              plain.find("\"fields\":{\"distance\":{\"r\":60},\"lifetime\":{\"r\":3}}") != std::string::npos,
          "a turret that stands in the map, and what it shoots");
    check(plain.find(row("drone", "R15NetAutoTarget")) == std::string::npos, "no turret that is only a pattern for copies");
    check(plain.find("\"fields\":{\"type\":" + symbol("smg") + ",\"ownerslot\":{\"i\":3},\"attachgunonplayerjoin\":{\"i\":1},\"bulletinstance\":" + symbol("bullet") + "}") != std::string::npos &&
              plain.find(row("gun", "R14NetGun")) == std::string::npos,
          "the slot of a gun that has a script, and what it shoots");
    check(plain.find("\"target\":\"actor/" + hex16(hash_of("turret")) + "\"") != std::string::npos, "the turret's own wall belongs to it");
    check(plain.find(row("shelf", "ncaTransform")) != std::string::npos && plain.find(row("board", "ncaTransform")) == std::string::npos, "an object that comes loose from what it hangs on");
    check(plain.find("\"values\":[{\"name\":\"" + hex16(hash_of("heat")) + "\",\"type\":\"" + hex16(hash_of("REAL")) + "\",\"start\":{\"r\":2.5}}]") != std::string::npos && moving.find("blackboards") == std::string::npos,
          "what is on a blackboard, if a script uses one");
    check(plain.find(row("rules", "ncaActorAlias") + hex16(hash_of("part")) + "\",\"fields\":{\"aliasedactor\":" + symbol("cart") + "}}") != std::string::npos, "the object that a name of the level stands for");
    check(plain.find("\"component\":\"" + hex16(hash_of("second_script")) + "\"") != std::string::npos, "which of its object's scripts a script is");
    check(plain.find(row("cart", "R15NetTrackMover")) == std::string::npos && moving.find(row("cart", "R15NetTrackMover")) != std::string::npos && moving.find(row("payload", "R15NetTrackMover")) == std::string::npos,
          "an object on a track whose speed a script sets, but not the payload");
    check(moving.find("\"fields\":{\"flags\":{\"i\":32},\"nexttrack\":" + symbol("second") + "}") != std::string::npos && moving.find("\"fields\":{\"flags\":{\"i\":16},\"nexttrack\":{\"s\":\"ffffffffffffffff\"}}") != std::string::npos,
          "and the points of its track");
}

// Guards against a map being refused for a track of its own: only the payload's points must be networked.
void a_track_without_payload() {
    MadeLevel yard;
    yard.objects({"rules", "first", "second"});
    yard.components("CR15NetIdCRWin10", {"rules"});
    yard.components("CR15NetVarCRWin10", {"rules"});
    yard.components("CR15TrackPointCRWin10", {"first", "second"});
    const Result<ui::ServerMapSource> s = ui::server_map_source(made_request({{"made_yard", yard}}));
    check(s.has_value() && !s.value().map.track, "a map with a track but no payload is read, and its track isn't the payload's");
}

// Requirement: a script the maker took over from one of the game's with states has them in the exported file.
void a_map_with_states(const fs::path& game, const fs::path& out) {
    dist::use_registry_dir("registry");
    ui::NameTable names;
    names.add_roster("recon/name_recovery/level_names.json");
    u64                              stateful = 0;
    std::vector<script::ScriptState> states;
    for (const auto& file : fs::directory_iterator(game / "StreamingScriptWin10")) {
        const Result<script::ScriptModule> module = script::ScriptModule::open(slurp(file.path()), file.path().stem().string());
        if (!module.has_value()) continue;
        const auto found = script::script_states(module.value());
        if (!found.has_value() || found.value().empty()) continue;
        states   = found.value();
        stateful = std::strtoull(file.path().stem().string().c_str(), nullptr, 16);
        break;
    }
    check(stateful != 0, "one of the game's scripts has states");
    if (states.empty()) return;
    const std::string text = "emk2-graph 2\nnode\t1\tFunctionEntry\t0\t0\nnode\t2\tR15NetSetInt\t0\t0\nlit\t2\tname\t2\t00000000000000c1\t\\0\nlit\t2\tvalue\t0\t1\t\\0\nfunc\ton_open\t1\t" +
                             hex16(rad_hash_seeded(states.front().prefix, "enter")) + "\t0\t1\t0\nlink\t1\t0\t2\nnode\t3\tOnStart\t0\t0\nnode\t4\tTransitionStateNode\t0\t0\nlit\t4\tstatename\t2\t" +
                             hex16(states.front().name) + "\t\\0\nlink\t3\t0\t4\n";
    const auto graph = std::make_shared<const script::AuthoredGraph>(script::parse_graph(text).value());
    const auto program_size = [&](u64 from, const char* folder) {
        ui::ServerFileRequest r = ui::stock_server_request(game, "mpl_arena_a", names, true).value();
        r.server_rules = false;
        r.levels.front().scripts[ui::kArenaRules] = {.name = "with_states", .graph = graph, .stock = from};
        fs::create_directories(out / folder);
        const std::vector<u8>          bytes = slurp(ui::write_server_file(r, out / folder, false).path);
        const std::optional<mcp::Json> json = mcp::Json::parse(std::string(bytes.begin(), bytes.end()));
        if (json)
            for (const mcp::Json& p : (*json)["scripts"]["programs"].items())
                if (p["id"].as_string().starts_with("s_with_states")) return static_cast<std::size_t>(p["size"].as_number());
        return std::size_t{0};
    };
    std::string list;
    for (const script::ScriptState& s : states)
        list += (list.empty() ? "\"states\":[" : ",") + ("{\"stack\":\"" + hex16(s.stack)) + "\",\"name\":\"" + hex16(s.name) + (list.empty() ? "\",\"enter\":0}" : "\"}");
    const std::size_t with = program_size(stateful, "with_states"), without = program_size(0, "without_states");
    std::printf("  %zu bytes with %zu states, %zu without\n", with, states.size(), without);
    check(without != 0 && with == without + list.size() + 2, "the exported program holds the list of the script's states and nothing else more");
}

// Requirement: the game's patterns for copies aren't objects lying in the level, but they count in the object message.
void pooled_objects() {
    MadeLevel yard;
    yard.pooled = {"wall_pattern"};
    yard.objects({"wall_pattern", "crate"});
    yard.components("CR15NetPhysicsCRWin10", {"wall_pattern", "crate"});
    const Result<ui::ServerMapSource> s = read_made({{"made_yard", yard}});
    check(s.has_value() && s.value().map.loose.size() == 1 && s.value().map.loose[0].object == hash_of("crate") && s.value().map.loose[0].entry == 15,
          "a pooled object isn't a loose one, and the next counts on after its 15 copies");
    yard.components("CR15FrisbeeCRWin10", {"wall_pattern"});
    const Result<ui::ServerMapSource> grenade = read_made({{"made_yard", yard}});
    check(grenade.has_value() && !grenade.value().map.disc, "a pattern for grenades isn't the disc");
}
// A physics file with one wall: a square of 2 m around the middle, across z.
std::vector<u8> square_wall() {
    codecs::PhysicsBody b;
    b.geo_header.resize(648);
    b.tail.resize(880);
    const auto put = [](std::vector<u8>& to, std::size_t at, const auto& v) { std::memcpy(to.data() + at, &v, sizeof v); };
    for (const codecs::PhysicsArraySpec& s : codecs::physics_array_specs()) {
        const u64 count = s.desc_offset == 0 ? 4 : s.desc_offset == 16 ? 2 : 0;
        b.arrays.push_back({s.desc_offset, s.stride, count, std::vector<u8>(count * s.stride)});
        put(b.geo_header, s.desc_offset + 8, count);
    }
    std::ranges::find(b.arrays, 0u, &codecs::PhysicsArray::desc_offset)->bytes = [&] {
        std::vector<u8> out(48);
        put(out, 0, std::array<f32, 12>{-1, -1, 0, 1, -1, 0, 1, 1, 0, -1, 1, 0});
        return out;
    }();
    std::vector<u8>& faces = std::ranges::find(b.arrays, 16u, &codecs::PhysicsArray::desc_offset)->bytes;
    put(faces, 0, std::array<u32, 3>{0, 1, 2});
    put(faces, 52, std::array<u32, 3>{0, 2, 3});
    put(b.tail, 800, std::array<f32, 10>{0, 0, 0, 1, 0, 0, 0, 1, 1, 1});
    b.set_channel(codecs::kChannelBlockAll);
    codecs::PhysicsResource file;
    file.header.resize(36);
    file.bodies = {b};
    file.trailer.resize(36);
    const Result<std::vector<u8>> bytes = codecs::author_physics_resource(file);
    return bytes.has_value() ? bytes.value() : std::vector<u8>{};
}

// Requirement: a loose object flies on a server after a player lets go of it, and its maker hears when it can't.
void shape_of_loose_objects() {
    MadeLevel yard;
    yard.objects({"crate", "ghost"});
    yard.components("CR15NetPhysicsCRWin10", {"crate", "ghost"});
    yard.solid({"crate"}, hash_of("square"));
    ui::ServerMapRequest ask = made_request({{"made_yard", yard}});
    ask.file = [level = ask.file, square = square_wall()](u64 type, u64 name) { return name == hash_of("square") ? square : level(type, name); };
    const Result<ui::ServerMapSource> s = ui::server_map_source(ask);
    if (!s.has_value() || s.value().map.loose.size() != 2) return check(false, "a level with two loose objects is read");
    const sm::Loose& crate = s.value().map.loose[0];
    check(crate.hull.size() == 4 && std::ranges::all_of(crate.hull, [](const Vec3& p) { return std::abs(p.x) == 1 && std::abs(p.y) == 1 && p.z == 0; }),
          "a loose object's hull has the corners of its collision, around the object");
    check(s.value().map.loose[1].hull.empty() && std::ranges::count(s.value().map.notes, hash_of("ghost"), &sm::Note::object) == 1, "one without collision: no hull, and the maker hears it");
}

// Requirement: a loose object left lying goes home after the time in the map, or never when the maker switched that off.
void idle_loose_objects() {
    MadeLevel yard;
    yard.objects({"crate", "ball", "torch"});
    yard.components("CR15NetPhysicsCRWin10", {"crate", "ball", "torch"});
    yard.components("CR15NetTouchInteractCRWin10", {"crate", "ball", "torch"}, nullptr, 0, [](const std::string& owner, auto& values) {
        values["component_flags"] = stored(registry::ValueKind::U32, owner == "ball" ? 0u : 0x40u);
        values["resetonidletime"] = stored(registry::ValueKind::F32, owner == "crate" ? 12.5f : 300.f);
    });
    const Result<ui::ServerMapSource> s = read_made({{"made_yard", yard}});
    if (!s.has_value() || s.value().map.loose.size() != 3) return check(false, "a level with three loose objects is read");
    const std::vector<sm::Loose>& loose = s.value().map.loose;
    check(loose[0].home_after_ms == 12500u && loose[1].home_after_ms == 0u && !loose[2].home_after_ms, "each goes home after its own time, never, or after the usual five minutes");
}

// Requirement: a grab reaches the server's object though the game counts touchable objects apart from moving ones.
void touch_numbers() {
    MadeLevel yard;
    yard.objects({"lever", "crate", "ball"});
    yard.components("CR15NetPhysicsCRWin10", {"crate", "ball"});
    yard.components("CR15NetTouchInteractCRWin10", {"crate", "lever", "ball"});
    const Result<ui::ServerMapSource> s = read_made({{"made_yard", yard}});
    if (!s.has_value() || s.value().map.loose.size() != 2) return check(false, "a level with a lever and two loose objects is read");
    const std::vector<sm::Loose>& loose = s.value().map.loose;
    check(loose[0].entry == 0 && !loose[0].touch_entry && loose[1].entry == 1 && loose[1].touch_entry == 2u, "the second touch number stands in the file only where it is another one");
}

// Requirement: each score zone of a goal counts where it is and by its own number; plain ones leave the file as it was.
void zones_of_a_goal() {
    const auto read = [](std::array<f32, 3> radius, f32 second_z) -> sm::Goal {
        MadeLevel yard;
        yard.objects({"goal"});
        yard.components("CR15FlagBaseCRWin10", {"goal"}, nullptr, 0, [&](const std::string&, auto& values) {
            values["goalbox.half"] = stored(registry::ValueKind::Vec3, Vec3{1, 1, 1});
            for (std::size_t n = 0; n < 3; ++n) {
                values["scorezone" + std::to_string(n) + ".centre"] = stored(registry::ValueKind::Vec3, Vec3{0, 0, n == 1 ? second_z : 4.f});
                values["scorezone" + std::to_string(n) + ".radius"] = stored(registry::ValueKind::F32, radius[n]);
            }
        });
        const Result<ui::ServerMapSource> s = read_made({{"made_yard", yard}});
        if (s.has_value() && s.value().map.goals.size() == 1) return s.value().map.goals[0];
        check(false, "a level with a goal is read");
        return {};
    };
    check(read({8, 250, 0}, 5).zones.empty() && read({8, 30, 250}, 4).zones.empty(), "zones around one centre need no list");
    check(read({8, 30, 0}, 4).zones.size() == 2, "zones that leave a part of the arena out are listed, so a throw from there isn't the third zone's");
    const std::vector<sm::GoalZone> moved = read({8, 30, 0}, 9).zones, gap = read({0, 30, 60}, 4).zones;
    check(moved.size() == 2 && moved[1].n == 1 && moved[1].centre.z == 9 && moved[1].radius == 30, "a moved second zone keeps its own centre");
    check(gap.size() == 2 && gap[0].n == 1 && gap[1].n == 2 && gap[1].radius == 60, "an unused first zone doesn't shift the others");
}

// Bug: a server took every breakable wall for one of two sizes, so shots passed the edges of a scaled one.
void size_of_breakables() {
    MadeLevel yard;
    yard.scale = {2, 0.5f, 1};
    yard.objects({"rules", "pane", "ghost"});
    yard.components("CR15NetIdCRWin10", {"rules", "pane", "ghost"});
    yard.components("CR15NetVarCRWin10", {"rules"});
    yard.components("CR15NetDamageableCRWin10", {"pane", "ghost"});
    yard.components("CPhysicsCRWin10", {"pane", "ghost"}, nullptr, 0, [](const std::string&, auto& values) { values["assetname"] = stored(registry::ValueKind::Sym, Symbol64{~0ull}); });
    yard.components("CModelCRWin10", {"pane"}, nullptr, 0, [](const std::string&, auto& values) { values["init.modelasset"] = stored(registry::ValueKind::Sym, Symbol64{hash_of("square")}); });
    ui::ServerMapRequest ask = made_request({{"made_yard", yard}});
    ask.file = [level = ask.file, square = square_wall()](u64 type, u64 name) { return name == hash_of("square") ? square : level(type, name); };
    const Result<ui::ServerMapSource> s = ui::server_map_source(ask);
    if (!s.has_value() || s.value().map.breakables.size() != 2) return check(false, "a level with two breakable walls is read");
    const Vec3 pane = s.value().map.breakables[0].box.half, ghost = s.value().map.breakables[1].box.half;
    check(pane.x == 2 && pane.y == 0.5f && pane.z == 0.005f, "a breakable wall is as big as its model's collision, times its scale");
    check(ghost.x == 3 && std::ranges::count(s.value().map.notes, hash_of("ghost"), &sm::Note::object) == 1, "one without collision has the usual size, and the maker hears it");
}

// Bug: a movable's body had a level wall's static bit, so the game left the collision and the grab where the object had stood.
void a_movable_body_can_move() {
    Result<codecs::PhysicsResource> file = codecs::decode_physics_resource(square_wall());
    if (!file.has_value() || file.value().bodies.empty()) return check(false, "the made wall is read");
    const auto made = [&](const codecs::BodyFilter& chosen) {
        codecs::PhysicsBody body = file.value().bodies.front();
        body.set_filter(chosen);
        let_move(body);
        return body.filter();
    };
    check(made({codecs::kChannelBlockAll, 0, 0}) == codecs::BodyFilter{codecs::kChannelPropAsset, 0x40, 0x40}, "a solid movable has the filter of the game's sliding doors");
    check(made({codecs::kChannelBlockAll, 0, codecs::kExclusionDiscOnly}) == codecs::BodyFilter{codecs::kChannelPropAsset, 0x40, codecs::kExclusionDiscOnly}, "one that stops only discs still does");
    check(made({codecs::kChannelQueriesOnly, 0, 0}).flags == codecs::kChannelPropAssetNoSolver, "one that bodies pass still lets them through");
    using enum codecs::CollisionPreset;
    const auto spec = [](codecs::CollisionPreset p) { return *codecs::collision_preset_spec(static_cast<u32>(p)); };
    struct Choice { codecs::CollisionPreset preset; codecs::BodyFilter fixed, movable; codecs::CollisionMatrix stops; };   // players blue, orange, no team; disc; rays
    for (const Choice& c : {Choice{PlayersPass, {0x800EF0C4, 0, 5}, {0x900AF080, 0x40, 0x8000C002}, {false, false, false, true, true}},
                            Choice{DiscOnly, {0x800EF0C4, 0, 0x80000002}, {0x900AF080, 0x40, 0x80000002}, {false, false, false, true, false}},
                            Choice{TeamedPlayersOnly, {0x800EF0C4, 0, 0x80001800}, {0x900AF080, 0x40, 0x8000D800}, {true, true, false, false, true}},
                            Choice{BlueTeamPasses, {0x8006F0C4, 0, 0x80000802}, {0x9002F080, 0x40, 0x80000802}, {false, true, false, true, false}},
                            Choice{OrangeTeamPasses, {0x8006F0C4, 0, 0x80001002}, {0x9002F080, 0x40, 0x80001002}, {true, false, false, true, false}},
                            Choice{ShotsOnly, {0x800EF0C4, 0x20000, 0x80028000}, {0x900AF080, 0x20000, 0x80028000}, {false, false, false, false, true}}}) {
        check(spec(c.preset).filter == c.fixed && made(c.fixed) == c.movable, "a choice of what a wall stops writes the values of the game's own objects, fixed and movable");
        check(codecs::collision_matrix(spec(c.preset)) == c.stops, "each choice stops the groups its name says");
        check(c.preset == ShotsOnly || codecs::collision_spec_of(c.stops).preset == c.preset, "the switches of a named choice lead back to it");
    }
    check(codecs::custom_collision_spec({codecs::kChannelOldPlayersPass, 0, 0}).filter == spec(PlayersPass).filter, "what older projects stored for \"players pass\" now lets them pass");
    const codecs::CollisionMatrix all_players{true, true, true, false, false};
    check(codecs::collision_matrix(codecs::collision_spec_of(all_players)) == all_players, "switches without a named choice do what they say");
    check(made({0x900BF9B0u, 2, 0}) == codecs::BodyFilter{0x900BF9B0u, 2, 0}, "flags for a loose body stay as the maker typed them");
}

// Requirement: scripts on a server hear who enters a checkpoint or a kill zone, and the maker learns that the latter kills nobody online.
void checkpoints_and_kill_zones() {
    MadeLevel yard;
    yard.objects({"gate", "pit"});
    model::NestedTable balls;
    balls.name = "spheres";
    balls.rows.emplace_back().leaves = {{"Position", stored(registry::ValueKind::Vec3, Vec3{4, 5, 6})}, {"Radius", stored(registry::ValueKind::F32, 7.f)}};
    const auto sends = [](const std::string& owner, auto& values) {
        values["component_flags"] = stored(registry::ValueKind::U32, 0x10u);
        values["enterevent"] = stored(registry::ValueKind::Sym, Symbol64{hash_of(owner + "_entered")});
    };
    yard.components("CCheckpointCRWin10", {"gate"}, &balls, 0, sends);
    yard.components("CR15KillVolCRWin10", {"pit"}, &balls, 0, sends);
    Result<ui::ServerMapSource> s = read_made({{"made_yard", yard}});
    if (!s.has_value()) return check(false, "a level with a checkpoint and a kill zone is read");
    script::ServerContext heard;
    heard.events = {hash_of("gate_entered"), hash_of("pit_entered")};
    ui::add_scripts(s.value(), {}, heard);
    const std::vector<sm::Zone>& zones = s.value().map.zones;
    check(zones.size() == 2 && zones[0].enter == hash_of("gate_entered") && zones[1].enter == hash_of("pit_entered") && zones[1].at.radius == 7 && zones[1].players, "both send their events like an ordinary zone");
    check(std::ranges::count(s.value().map.notes, hash_of("pit"), &sm::Note::object) == 1 && std::ranges::count(s.value().map.notes, hash_of("gate"), &sm::Note::object) == 0, "the maker hears that a kill zone knocks out nobody online");
}

// Requirement: a wall that a script opens, moves or creates stops shots only while and where it stands.
void walls_of_objects(const fs::path& out) {
    MadeLevel yard;
    yard.pooled = {"pattern", "idle_pattern"};
    yard.objects({"rules", "door", "window", "lid", "lift", "pattern", "idle_pattern", "crate", "game_door", "still", "baked", "baked_still", "gate"}, {{"window", "door"}});
    yard.components("CR15NetIdCRWin10", {"rules"});
    yard.components("CR15NetVarCRWin10", {"rules"});
    yard.components("CR15NetPhysicsCRWin10", {"crate"});
    const u64 square = hash_of("square");
    yard.solid({"door", "window", "lid", "lift", "pattern", "idle_pattern", "crate", "game_door", "still", "gate"}, square);
    Result<ui::ServerMapSource> s = read_made({{"made_yard", yard}});
    if (!s.has_value()) return check(false, "a level with solid objects is read");
    s.value().fixed = {hash_of("baked"), hash_of("baked_still")};
    sm::ServerMap&        map = s.value().map;
    const std::string     text = "{\"program\":1,\"name\":\"p\",\"threads\":1,\"vars\":[],\"starts\":[],\"functions\":[],\"steps\":[],\"values\":[]}";
    script::ServerProgram own, games;
    own.walls = {{hash_of("door"), script::kMovesWalls}, {0, script::kSwitchesWalls}, {hash_of("crate"), script::kMovesWalls}};
    own.switched = {hash_of("door"), hash_of("lift"), hash_of("crate")};
    own.json = "{\"a\":\"" + hex16(hash_of("pattern")) + "\"}";
    own.needs = {"R15NetPooledActorCreateNode"};
    games.walls = {{hash_of("game_door"), script::kSwitchesWalls}};
    games.json = text;
    const ui::ServerScriptOnObject on[] = {{hash_of("own"), hash_of("lid"), "own", &own, {}}, {hash_of("games"), hash_of("rules"), "games", &games, {}}};
    map.programs = {{"own", text, {}, false}, {"games", text, 0xF1, false}};
    ui::add_scripts(s.value(), on, {});
    ui::mark_optional(map, {});
    const std::vector<u8> bytes = square_wall();
    ui::add_object_walls(s.value(), on, {{hash_of("baked"), script::kSwitchesWalls}, {hash_of("gate"), script::kPlayersOnly}}, [&](u64, u64 name) { return name == square ? bytes : std::vector<u8>{}; });
    ui::require_for_own_scripts(s.value(), on, "scripts");
    ui::fill_modes(s.value(), {"echo_arena", "scripts", 4});

    const auto            actor = [](const char* name) { return "actor/" + hex16(hash_of(name)); };
    std::set<std::string> moving, off;
    std::size_t           fixed = 0;
    bool                  in_place = true;
    for (const sm::Body& b : map.collision) {
        if (b.target.empty()) ++fixed;
        else (b.on ? moving : off).insert(b.target);
        in_place &= b.vertices.size() == 4 && b.vertices[0].x == 0 && b.vertices[0].y == 1 && b.vertices[0].z == 3;
    }
    check(moving == std::set{actor("door"), actor("window"), actor("lid")}, "a wall a script moves or switches belongs to its object, and so does one that hangs on it");
    check(off == std::set{actor("pattern")}, "a wall a script makes copies of: its pattern's, off; not the walls of other patterns");
    check(fixed == 1, "one whose collision no script touches stays; not those of loose objects or of scripts a server may leave out");
    check(in_place && map.collision.size() == 5, "walls stand where their objects stand");
    check(map.required.contains("collision/1"), "a server without such walls doesn't take the map");
    std::size_t told = 0;
    for (const sm::Note& n : map.notes) told += (n.object == hash_of("game_door") && n.text.find("isn't in the server file") != std::string::npos) || n.object == hash_of("lift");
    check(told == 2, "the maker hears of the walls a server doesn't open");
    std::set<u64> also;
    for (const sm::Note& n : map.notes)
        if (n.object == hash_of("baked") || n.object == hash_of("baked_still") || n.object == hash_of("gate")) also.insert(n.object);
    check(also == std::set{hash_of("baked"), hash_of("gate")}, "and of a wall that is part of the level, and of one that only the players' games open");
    const Result<sm::Written> w = sm::write(map);
    save(out / "made_walls.server.json", w);
    check(w.has_value() && w.value().json.find("{\"name\":\"" + hex16(hash_of("window")) + "\",\"level\":\"main\",\"position\":[1,2,3],\"parent\":\"" + hex16(hash_of("door")) + "\"}") != std::string::npos,
          "what hangs on a moved object is listed with it");
}

// Requirement: a server hears of every way an object goes by itself that it can follow, and the maker of the others.
void ways_of_objects(const fs::path& out) {
    MadeLevel yard;
    yard.objects({"rules", "lift", "fan", "curved", "idle", "child", "wheel", "returner", "launcher"}, {{"child", "rules"}, {"launcher", "rules"}});
    yard.components("CR15NetIdCRWin10", {"rules"});
    yard.components("CR15NetVarCRWin10", {"rules"});
    const u64 square = hash_of("square");
    yard.solid({"lift", "fan", "curved", "idle", "child", "wheel"}, square);
    using VK = registry::ValueKind;
    yard.components("CPlatformCRWin10", {"lift", "fan", "curved", "idle", "child", "wheel", "returner"}, nullptr, 0, [](const std::string& owner, auto& v) {
        v["component_flags"] = {VK::U32, owner == "fan" ? 0u : 1u};
        v["init.speed"] = {VK::F32, 2.f};
        v["init.initialdirection"] = {VK::U32, owner == "returner" ? 1u : 0u};
        v["init.initialpercent"] = {VK::F32, owner == "returner" ? 1.f : 0.f};
        v["update.beginpoint"] = {VK::Vec3, Vec3{1, 2, 3}};
        v["update.endpoint"] = {VK::Vec3, Vec3{owner == "wheel" ? 1.f : 5.f, 2, 3}};
        v["update.cyclemode"] = {VK::U32, owner == "fan" ? 0u : 2u};
        v["update.disableonend"] = {VK::U32, owner == "returner" ? 0u : 1u};
        v["update.onendevent"] = {VK::Sym, Symbol64{hash_of("arrived")}};
        v["update.pathtype"] = {VK::U32, owner == "curved" ? 1u : 0u};
        v["update.rotationy"] = {VK::F32, owner == "fan" || owner == "wheel" ? 90.f : 0.f};
        v["update.delaystart"] = {VK::F32, owner == "fan" ? 0.5f : 0.f};
    });
    yard.components("CR15PlatformCRWin10", {"launcher"}, nullptr, 0, [](const std::string&, auto& v) {
        v["component_flags"] = {VK::U32, 1u};
        v["init.initialdirection"] = {VK::Sym, Symbol64{hash_of("Forwards")}};
        v["update.speed"] = {VK::F32, 6.f};
        v["update.beginpoint"] = {VK::Vec3, Vec3{1, 2, 3}};
        v["update.endpoint"] = {VK::Vec3, Vec3{5, 2, 3}};
        v["update.cyclemode"] = {VK::Sym, Symbol64{hash_of("One Way")}};
        v["update.disableonend"] = {VK::U32, 1u};
        v["update.onendevent"] = {VK::Sym, Symbol64{hash_of("arrived")}};
        v["update.pathtype"] = {VK::Sym, Symbol64{hash_of("point")}};
    });
    Result<ui::ServerMapSource> s = read_made({{"made_yard", yard}});
    if (!s.has_value()) return check(false, "a level with moving objects is read");
    script::ServerProgram own;
    for (const char* name : {"lift", "curved", "child", "wheel", "returner"}) own.walls[hash_of(name)] = script::wall_use("EnablePlatformNode", {});
    own.held[{~0ull, "pad"}] = script::wall_use("EnablePlatformNode", {});   // the object gives each pad its launcher, as in the arena
    own.json = "{\"program\":1,\"name\":\"p\",\"threads\":1,\"vars\":[],\"starts\":[],\"functions\":[],\"steps\":[],\"values\":[]}";
    const ui::ServerScriptOnObject on[] = {{hash_of("own"), hash_of("rules"), "own", &own, {{"pad", "{\"a\":\"" + hex16(hash_of("launcher")) + "\"}"}}}};
    s.value().map.programs = {{"own", own.json, {}, false}};
    ui::add_scripts(s.value(), on, {});
    const std::vector<u8> bytes = square_wall();
    ui::add_object_walls(s.value(), on, {}, [&](u64, u64 name) { return name == square ? bytes : std::vector<u8>{}; });
    ui::require_for_own_scripts(s.value(), on, "scripts");
    ui::fill_modes(s.value(), {"echo_arena", "scripts", 4});
    const Result<sm::Written> w = sm::write(s.value().map);
    save(out / "made_ways.server.json", w);
    if (!w.has_value()) return check(false, "the file with moving objects is written");
    const std::string& json = w.value().json;
    const auto         part = [](const char* name, const char* type = "CPlatformCRWin10") {
        return "{\"target\":\"actor/" + hex16(hash_of(name)) + "\",\"part\":\"" + hex16(hash_of(std::string(name) + type)) + "\",\"from\":";
    };
    const auto        way = [&](const char* name) { return part(name) + "[1,2,3],\"to\":[5,2,3],\"speed_mps\":2"; };
    const std::string says = ",\"says\":\"" + hex16(hash_of("arrived")) + "\"";
    check(json.find(way("lift") + ",\"says\":\"" + hex16(hash_of("arrived")) + "\"}") != std::string::npos, "a way a script switches on, with its wall and what it says at the end");
    check(json.find(way("fan") + ",\"repeat\":\"back_and_forth\",\"wait_ms\":500,\"spin\":[0,90,0],\"on\":true}") != std::string::npos, "one that goes from the start, with all it does");
    check(json.find(way("child") + says + ",\"with_parent\":true}") != std::string::npos, "one on an object that hangs on another, and goes along with it");
    check(json.find(part("launcher", "CR15PlatformCRWin10") + "[1,2,3],\"to\":[5,2,3],\"speed_mps\":6" + says + "}") != std::string::npos, "one of the game's launchers, whose way stays where it is");
    check(json.find(part("returner") + "[5,2,3],\"to\":[1,2,3],\"speed_mps\":2" + says + ",\"stays_on\":true}") != std::string::npos, "one that goes back from the end and isn't switched off there");
    const std::size_t wheel = json.find(part("wheel") + "[1,2,3],\"to\":[1,3,3]");
    check(wheel != std::string::npos && json.find("\"spin\":[0,90,0],\"turns_only\":true}", wheel) < json.find('}', wheel), "one that only turns");
    check(s.value().map.motions.size() == 6, "none for one no script switches on, or along a curve");
    check(json.find("\"motions/1\"") > json.find("\"uses\""), "a server that can't move objects still takes the map");
    std::set<u64> told;
    for (const sm::Note& n : s.value().map.notes)
        if (n.text.find("can't follow") != std::string::npos) told.insert(n.object);
    check(told == std::set{hash_of("curved")}, "the maker hears which objects stand still on a server");
}

// Requirement: the server file of an earlier export never looks as if it fitted the new map, wherever that export put it.
void earlier_files(const fs::path& out) {
    const std::atomic<bool> go_on{false};
    ui::ServerFileRequest   ask;
    ask.levels = {{"made_yard", "", {}, {}}};
    ask.other_folder = out / "earlier" / "quest";
    const fs::path folder = out / "earlier" / "pc", name = "made_yard.server.json", aside = "made_yard.server.json.old";
    for (const fs::path& f : {folder, ask.other_folder}) {
        fs::create_directories(f);
        std::ofstream(f / name) << "{}";
    }
    const ui::ServerFile failed = ui::write_server_file(ask, folder, go_on);   // the level has no files
    check(failed.path.empty() && failed.why.find(aside.string()) != std::string::npos, "a failed export says what became of the earlier file");
    for (const fs::path& f : {folder, ask.other_folder}) check(!fs::exists(f / name) && fs::exists(f / aside), "no server takes the earlier file any more");
}

// Requirement: no server file that lacks a room without a word (HOSTBTN1, open point 1).
void rooms_without_a_name(const fs::path& out) {
    dist::use_registry_dir("registry");
    ui::NameTable all, one;
    all.add_roster("recon/name_recovery/level_names.json");
    const std::map<std::string, std::size_t> rooms{{"mpl_arena_a", 0}, {"mpl_combat_dyson", 2}, {"mpl_combat_combustion", 2}, {"mpl_combat_fission", 6}, {"mpl_combat_gauss", 6}, {"mpl_lobby_b2", 2}};
    for (const auto& [level, count] : rooms) {
        const std::optional<ui::ServerFileRequest> request = ui::stock_server_request({}, level, all, true);
        check(request && request->cannot.empty() && request->levels.size() == count + 1, ("every room has its name: " + level).c_str());
    }
    std::ofstream(out / "one_name.json") << "{\"0x" + hex16(hash_of("mpl_combat_fission")) + "\": {\"name\": \"mpl_combat_fission\"}}";
    one.add_roster(out / "one_name.json");
    const auto refused = [&](const ui::NameTable& names, const char* says) {
        const std::optional<ui::ServerFileRequest> request = ui::stock_server_request({}, "mpl_combat_fission", names, true);
        const ui::ServerFile file = request ? ui::write_server_file(*request, out, false) : ui::ServerFile{};
        std::printf("  %s\n", file.why.c_str());
        return file.path.empty() && file.why.find(says) != std::string::npos;
    };
    check(refused({}, "isn't loaded"), "no list of names: no file, and the reason");
    check(refused(one, "lacks 6 rooms of mpl_combat_fission"), "rooms without a name: no file, and the reason");
}

// Requirement: the server gets the match rules the maker changed and nothing else, and knows which level's rules a combat map has.
void rules_of_the_map(const fs::path& out) {
    dist::use_registry_dir("registry");
    const u64  json = hash_of(codecs::kJsonResourceType), arena = hash_of("mp_arena_rules");
    const auto file = [](const std::string& name, const char* body) { return codecs::encode_json_resource({"rad15\\json\\balance\\" + name + ".json", body}).value(); };
    const auto ship = [&](const std::string& name, const char* body) {
        const fs::path path = data_file(out / "rules", codecs::kJsonResourceType, {}, hash_of(name));
        fs::create_directories(path.parent_path());
        const std::vector<u8> bytes = file(name, body);
        std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    };
    const char* round = R"({"round_timers":{"start":180.0,"overtime":4.0}})";
    ship("mp_arena_rules", R"({"mercy_win_point_spread":12,"round_rules":{"round_time":300.0,"round_count":1}})");
    ship("mpl_combat_gauss_map_settings", round);
    ship("my_map_map_settings", round);
    const auto written = [&](const std::string& name, const char* body, u64 replaces, u64 answers_for, const std::string& level) {
        const ui::RulesRow row{json, hash_of(name), file(name, body), dist::RowRole::Add, replaces, answers_for};
        std::vector<std::string> left_out;
        const auto               docs = ui::server_settings({&row, 1}, out / "rules", {}, level, left_out);
        if (!left_out.empty()) return "left out: " + std::to_string(docs.size());
        return docs.size() == 1 ? docs[0].name + " " + docs[0].json : std::to_string(docs.size());
    };
    ship("no_known_name", round);
    check(written("no_known_name", R"({"round_timers":{"start":60.0,"overtime":4.0}})", 0, 0, "my_map") == "left out: 0" && written("no_known_name", round, 0, 0, "my_map") == "0",
          "a changed settings file without a known name is told, an unchanged one isn't");
    check(written("my_map_arena_rules", R"({"mercy_win_point_spread":5,"round_rules":{"round_time":420.0,"round_count":1}})", 0, arena, "mpl_arena_a") ==
              R"(mp_arena_rules {"mercy_win_point_spread":5,"round_rules":{"round_time":420}})", "only the arena rules that were changed");
    check(written("my_map_arena_rules", R"({"mercy_win_point_spread":12,"round_rules":{"round_time":300.0,"round_count":1}})", 0, arena, "mpl_arena_a") == "0", "unchanged arena rules aren't in the file");
    ship("mp_weapon_settings", R"({"weapon_properties":{"assault":{"projectile_damage":9,"fire_delay":0.125}}})");
    ship("mp_equipment", R"({"gear_table":{"weapons":[{"name":"assault"}]}})");
    const auto weapons = [&](const char* name, const char* body) {
        const ui::RulesRow       row{json, hash_of("own"), file("own", body), dist::RowRole::Add, 0, hash_of(name)};
        std::vector<std::string> told;
        std::string              all;
        for (const ui::ServerSettings& s : ui::server_settings({&row, 1}, out / "rules", {}, "my_map", told)) all += s.name + " " + s.json;
        for (const std::string& t : told) all += "|" + t;
        return all;
    };
    check(weapons("mp_weapon_settings", R"({"weapon_properties":{"assault":{"projectile_damage":28,"fire_delay":0.125}}})") ==
              R"(mp_weapon_settings {"weapon_properties":{"assault":{"projectile_damage":28}}})", "only the weapon settings that were changed");
    check(weapons("mp_weapon_settings", R"({"weapon_properties":{"assault":{"projectile_damage":5000,"fire_delay":0.125}}})").ends_with(
              "|A server keeps weapons within limits: projectile_damage of assault is 1000 there, not 5000."), "a weapon stronger than a server allows is told");
    check(weapons("mp_equipment", R"({"gear_table":{"weapons":[]}})").starts_with("|A server doesn't take along the map's own list of weapons"), "a changed list of equipment is told, not sent");
    const u64 gauss = hash_of("mpl_combat_gauss_map_settings"), own = hash_of("my_map_map_settings");
    check(written("my_map_map_settings", round, gauss, 0, "mpl_combat_gauss") == "mpl_combat_gauss_map_settings {}", "an unchanged combat map says whose rules it has");
    ship("mpl_combat_fission_map_settings", round);
    const u64 fission = hash_of("mpl_combat_fission_map_settings");
    check(written("my_map_map_settings", round, fission, 0, "mpl_combat_dyson") == "mpl_combat_fission_map_settings {}", "a map with another level's rules names that level's");
    check(written("my_map_map_settings", R"({"round_timers":{"start":60.0,"overtime":4.0}})", fission, 0, "mpl_combat_dyson") == R"(mpl_combat_fission_map_settings {"round_timers":{"start":60}})",
          "and has only what the maker changed in them");
    const std::string whole = R"(my_map_map_settings {"round_timers":{"start":180,"overtime":4}})";
    check(written("my_map_map_settings", round, 0, 0, "my_map") == whole && written("next_map_settings", round, own, 0, "my_map") == whole, "a map opened again from its export keeps its rules");
}

// Requirement: the disc of the map starts where the maker put it; the stock arena's three places stay the server's own.
void disc_places() {
    const auto spawns = [](Vec3 disc, f32 goal, const char* flow) {
        ui::ServerMapSource s;
        s.disc_at = disc;
        s.map.disc = sm::EntryRef{"main", 0, {}};
        s.map.goals = {{"goal_0", "blue", {{0, 0.04f, -goal}, {0, 0, 0, 1}, {1, 1, 0.04f}}, {}, {}}, {"goal_1", "orange", {{0, 0, goal}, {0, 0, 0, 1}, {1, 1, 0.04f}}, {}, {}}};
        ui::fill_modes(s, {"echo_arena", flow, 4});
        return std::pair(s.map.disc_spawns.size(), s.map.required.contains("places/1"));
    };
    check(spawns({}, 36.05f, "arena") == std::pair(std::size_t{0}, false), "a stock arena keeps the server's places");
    check(spawns({0, 3, 0}, 36.05f, "arena").first == 1 && spawns({}, 20, "arena").first == 1, "a moved disc or goal: the disc's own place");
    check(spawns({}, 36.05f, "scripts") == std::pair(std::size_t{1}, true), "scripts alone: the disc's place, and no server without places/1");
    ui::ServerMapSource no_disc;
    no_disc.map.goals = {{"goal_0", "blue", {{0, 0, -20}, {0, 0, 0, 1}, {1, 1, 0.04f}}, {}, {}}};
    ui::fill_modes(no_disc, {"echo_arena", "scripts", 4});
    check(no_disc.map.goals.empty() && no_disc.map.notes.size() == 1 && !no_disc.map.required.contains("places/1"), "goals without a disc stay out, and the maker is told");
}

// Requirement: the maker hears of an event that a script of the game would miss on a server, and only then.
void sends_to_left_out_scripts() {
    std::string               why;
    const script::NodeCatalog* catalog = ui::script_catalog(&why);
    if (catalog == nullptr) return check(false, why.c_str());
    const auto graph = [](const std::string& text) { return script::parse_graph("emk2-graph 2\n" + text).value(); };
    const auto sender = graph("node\t1\tOnStart\t0\t0\nnode\t7\tSendEventGlobalNode\t0\t0\nlit\t7\tname\t2\t00000000000000e1\t\\0\nlink\t1\t0\t7\n");
    const auto receiver = [&](const std::string& event, const std::string& step) {
        return graph("node\t1\tOnEvent\t0\t0\nlit\t1\tevent\t2\t00000000000000" + event + "\t\\0\nnode\t2\t" + step + "\t0\t0\nlink\t1\t0\t2\n");
    };
    const auto sends = [&](const script::AuthoredGraph& to) { return ui::server_sends_to({1, &sender}, {2, &to}, *catalog, {}); };
    check(sends(receiver("e1", "R15NetSetInt")) == std::vector<u32>{7}, "a send the other script's server half waits for is found, with its step");
    check(sends(receiver("e2", "R15NetSetInt")).empty() && sends(receiver("e1", "PlaySoundNode")).empty(), "not another event, and not one that only plays a sound");
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) return std::puts("server_map_tests <game files> <out folder> [<Echo-RS data>]"), 2;
    const fs::path game = argv[1], out = argv[2], data = argc > 3 ? argv[3] : "";
    fs::create_directories(out);
    if (data == "levels") {   // <installed game> [<files made before>]: about 10 minutes
        all_levels(game, out, argc > 4 ? argv[4] : "", argc > 5 ? argv[5] : "");
        std::printf("%d failed\n", g_failed);
        return g_failed == 0 ? 0 : 1;
    }
    small_map(out);
    made_level();
    made_combat();
    too_many_walls();
    hanging_on_the_disc();
    more_discs();
    starting_places(out);
    a_mode_without_an_end();
    values_of_the_match();
    what_a_server_must_have();
    what_no_server_takes();
    scripts_a_server_may_leave_out();
    zones_without_events();
    zones_for_players();
    what_zones_notice();
    what_scripts_ask(out);
    values_of_components();
    constraints_spawns_and_bodies();
    what_runs_by_itself();
    a_track_without_payload();
    pooled_objects();
    shape_of_loose_objects();
    idle_loose_objects();
    touch_numbers();
    zones_of_a_goal();
    size_of_breakables();
    a_movable_body_can_move();
    checkpoints_and_kill_zones();
    walls_of_objects(out);
    ways_of_objects(out);
    earlier_files(out);
    rooms_without_a_name(out);
    rules_of_the_map(out);
    disc_places();
    sends_to_left_out_scripts();
    if (fs::exists(game)) {
        arena(game, out, data);
        combat(game, out, data);
        cart_values(game);
        own_track(game);
        lobby(game);
        unchanged_level(game, out);
        private_start_values(game, out);
        scripts_by_default(game, out);
        scripts_all_maps_share(game, out);
        a_map_with_states(game, out);
    } else std::printf("skip the stock maps: no game files\n");
    std::printf("%d failed\n", g_failed);
    return g_failed == 0 ? 0 : 1;
}
