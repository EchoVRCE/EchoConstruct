#include <ui/server_file.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <exception>
#include <format>
#include <fstream>
#include <iterator>
#include <list>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <unordered_set>

#include <echo/codecs/component_space_keys.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/json_resource.hpp>
#include <echo/codecs/tables.hpp>
#include <echo/distribution/install_detect.hpp>
#include <echo/distribution/kfclvl_format.hpp>
#include <echo/distribution/level_family.hpp>
#include <echo/distribution/server_map_stock.hpp>
#include <echo/distribution/stock_facts.hpp>
#include <echo/distribution/stock_index.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/foundation/worker_pool.hpp>
#include <echo/mcp/json.hpp>
#include <echo/scripting/graph_const_edits.hpp>
#include <ui/map_builder.hpp>
#include <ui/map_templates.hpp>
#include <ui/names.hpp>
#include <ui/object_names.hpp>
#include <ui/own_script_copy.hpp>
#include <ui/script_export.hpp>
#include <ui/script_instances.hpp>
#include <ui/server_map_source.hpp>
#include <ui/session.hpp>
#include <ui/stock_lift_service.hpp>
#include <ui/stock_scripts.hpp>

namespace echo::ui {
namespace {

namespace fs = std::filesystem;
namespace sm = dist::server_map;
using mcp::Json;
using script::ActorRefValue;
using script::ScriptParamValue;
using script::StoredValue;

constexpr const char* kScriptRows = "CScriptCRWin10";
// The settings of a private arena match as every copy of the game has them, for an editor that can't read the game's folder.
constexpr std::string_view kPrivateArena = "arena_private_rules";
constexpr std::string_view kPrivateArenaPage = R"({"pages":[{"rows":[
{"path":"MINUTES","value":10},{"path":"SECONDS","value":0},{"path":"BLUE SCORE","value":0},{"path":"ORANGE SCORE","value":0},
{"path":"DISC LOCATION","idx":1},{"path":"GOAL STOPS TIME","value":false},{"path":"RESPAWN TIME","value":3},{"path":"CATAPULT TIME","value":12},
{"path":"ROUND COUNT","value":3},{"path":"ROUNDS PLAYED","idx":1},{"path":"ROUND WAIT TIME","value":59},{"path":"CARRY POINTS OVER","value":false},
{"path":"BLUE ROUNDS WON","value":0},{"path":"ORANGE ROUNDS WON","value":0},{"path":"OVERTIME","idx":0},{"path":"STANDARD CHASSIS","value":true},
{"path":"MERCY ENABLED","value":true},{"path":"MERCY SCORE DIFF","value":20},{"path":"TEAM ONLY VOICE","value":true},{"path":"DISC CURVE","value":false},
{"path":"SELF-GOALING","value":true},{"path":"GOALIE PING ADV","value":false},{"path":"AI DIFF","idx":0}]}]})";
// What ui::server_map_source and script_rows read of a level.
constexpr std::array kLevelFiles = {"CActorDataResourceWin10", "CR15NetIdCRWin10", "CR15FrisbeeCRWin10", "CR15FlagCRWin10", "CR15NetPhysicsCRWin10", "CPhysicsCRWin10",
                                    "CR15FlagBaseCRWin10", "CEventCRWin10", "CR15NetDamageableCRWin10", "CR15NetCaptureVolumeCRWin10",
                                    "CR15NetRemoteVolumeQueryCRWin10", "CR15TrackPointCRWin10", "CR15NetPayloadCRWin10", "CR15NetVarCRWin10", "CR15NetAIWaypointCRWin10", "CGameLevelResourceWin10", "CPhysicsResourceWin10", "CInstanceModelCRWin10",
                                    "CStaticInstanceModelCRWin10", kScriptRows};

bool is_level_file(u64 type) {
    return std::ranges::find(kLevelFiles, type, [](const char* t) { return static_cast<u64>(rad_hash(t)); }) != kLevelFiles.end() || codecs::component_space_key(static_cast<CsNameHash>(type)) != nullptr;
}

// The game's own rules are scripts too; beside a flow the server has built in they would count everything twice.
constexpr u64 kLobbyRules = 0x38965D90AB25E230ull;
constexpr std::array kRules{kArenaRules, kCombatRules, kLobbyRules};
bool is_rules(u64 script) { return std::ranges::find(kRules, script) != kRules.end(); }
// What the rules lean on: private matches, the match's state, the guns.
bool is_rules_part(u64 script) { return script == 0xFC4CBAAE440E658Cull || script == 0xD15781BBAA4A767Full || script == kCombatSpawnerScript; }

constexpr std::size_t kMostTargets = 1024, kMostSteps = 64, kMostText = 1000;   // FORMAT.md section 2 and 10.8

u64 hash_of(std::string_view name) { return static_cast<u64>(rad_hash(name)); }

std::string counted(std::size_t n, const char* one, const char* many) { return std::to_string(n) + (n == 1 ? one : many); }

std::string first_reason(std::span<const Diagnostic> diagnostics) {
    return diagnostics.empty() ? std::string("No reason was given.") : diagnostics.front().message;
}

std::string hex16(u64 v) {
    std::string out(16, '0');
    for (std::size_t i = 16; i-- > 0; v >>= 4) out[i] = "0123456789abcdef"[v & 15];
    return out;
}

std::string lower_case(std::string text) {
    std::ranges::transform(text, text.begin(), [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; });
    return text;
}

// ---- the settings a map ships

// Objects field by field, anything else whole. Null: nothing differs.
Json changed_fields(const Json& stock, const Json& now) {
    if (!stock.is_object() || !now.is_object()) return stock.dump() == now.dump() ? Json() : now;
    Json out;
    for (const std::string& key : now.keys()) {
        const Json* before = stock.find(key);
        Json        part = before != nullptr ? changed_fields(*before, *now.find(key)) : *now.find(key);
        if (before != nullptr && part.is_null()) continue;
        if (out.is_null()) out = Json::object();
        out.set(key, std::move(part));
    }
    return out;
}

std::optional<Json> settings_json(std::span<const u8> file) {
    const Result<codecs::JsonResource> doc = codecs::decode_json_resource(file);
    return doc.has_value() ? Json::parse(doc.value().body) : std::nullopt;
}

// ---- the scripts of a level

struct ScriptRow {
    u64                      asset{}, object{}, component{};
    bool                     starts_off{};
    std::vector<StoredValue> values;
    std::size_t              script{};   // its place in the export's list
};

Result<std::vector<ScriptRow>> script_rows(std::span<const u8> file) {
    std::vector<ScriptRow> out;
    if (file.empty()) return out;
    const CsNameHash         system = codecs::system_of_type(kScriptRows);
    const codecs::CrEmitter* emitter = codecs::cr_emitter_for_system(system);
    if (emitter == nullptr) return std::vector{Diagnostic{Severity::Blocking, "SERVER_FILE.SCRIPTS", "The editor can't read which scripts the level runs.", {}, {}}};
    Result<codecs::CrTable> table = codecs::decode_cr_table(*emitter, file);
    if (!table.has_value()) return std::vector<Diagnostic>(table.diagnostics().begin(), table.diagnostics().end());
    const std::optional<FieldId> flags = codecs::record_field_id(system, "component_flags");
    for (const codecs::ComponentRecord& r : table.value().records) {
        model::ComponentInstance c;
        c.system = system;
        c.fields = r.fields;
        const auto f = flags ? std::ranges::find(r.fields, *flags, [](const auto& field) { return field.first; }) : r.fields.end();
        const u32* bits = f != r.fields.end() ? std::get_if<u32>(&f->second.v) : nullptr;
        out.push_back({script::script_asset_of(c), static_cast<u64>(r.owner), static_cast<u64>(r.instance_name), bits != nullptr && (*bits & 1) != 0, script::stored_values(c)});
    }
    return out;
}

// One script of the map with every object it is on.
struct Script {
    const ServerLevelScript*                     source{};
    u64                                          asset{};   // the hash the level's rows name
    std::string                                  id;        // of its program
    std::shared_ptr<const script::AuthoredGraph> graph;
    std::string                                  lost;      // why there is none
    std::vector<const ScriptRow*>                rows;
    script::ServerProgram                        half;
    std::shared_ptr<const script::AuthoredGraph> known;     // the game's script as far as the editor can read it, even if `lost`
    std::vector<script::ScriptState>             states;
    bool                                         states_read{};

    bool        own() const { return !source->name.empty(); }
    bool        changed() const { return own() || !source->values.empty() || !source->steps.empty(); }
    std::string title() const { return own() ? graph_display_name(source->name) : script_display_name(source->stock); }

    u32 step(script::NodeId node) const {
        const auto it = std::ranges::find_if(graph->nodes, [&](const script::GraphNode& n) { return script::lowered_id(n) == node; });
        return it != graph->nodes.end() ? it->id : 0;
    }

    ServerFileNote note(std::string text, u32 node = 0) const {
        ServerFileNote out{std::move(text), {}, source->name, node};
        for (const ScriptRow* r : rows) out.objects.push_back(r->object);
        return out;
    }
};

// The steps of a script of the game, with what the maker changed in it. Never builds a script to compare it: that takes
// up to half a minute each. An unchanged one goes by the shipped list, so the same map gives the same file on every PC.
void read_stock_graph(Script& s, const ServerFileRequest& in, const script::NodeCatalog& catalog) {
    std::stop_source        no_check;
    const script::StockLift lift = s.changed() ? lift_stock_script_now(in.corpus, s.source->stock, no_check.get_token(), [&] { no_check.request_stop(); })
                                               : lift_stock_script_shipped(in.corpus, s.source->stock);
    Result<script::AuthoredGraph> graph = script::parse_graph(lift.graph);
    if (graph.has_value()) s.known = std::make_shared<const script::AuthoredGraph>(graph.value());
    if (!lift.complete()) {
        s.lost = no_check.stop_requested()          ? "the editor hasn't checked its copy of this script yet"
                 : lift.reason == kNoShippedVerdict ? std::string(kNoShippedVerdict)
                                                    : "the editor can't read all of this script of the game yet";
        return;
    }
    if (!graph.has_value()) {
        s.lost = "the editor can't read all of this script of the game yet";
        return;
    }
    script::GraphConstEdits edited = script::apply_const_edits(std::move(graph.value()), s.source->values);
    const std::string       left = edited.missing.empty() ? carry_small_edits(edited.graph, catalog, {}, s.source->steps) : "a value you changed in it";
    if (!left.empty()) {
        s.lost = "a server can't take along " + left;
        return;
    }
    std::size_t  renamed = 0;
    script::Edit named = script::rename_symbol_literals(edited.graph, catalog, in.renames, renamed);
    if (named.graph) s.graph = std::make_shared<const script::AuthoredGraph>(std::move(*named.graph));
    else s.lost = "it names its level in a way the editor can't change";
}

std::string program_id(std::string_view name, u64 asset) {
    std::string id;
    for (const char c : lower_case(std::string(name.substr(0, 40)))) id += (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ? c : '_';
    return "s_" + id + (id.empty() ? "" : "_") + hex16(asset);
}

std::string input_json(const ScriptParamValue& value, std::string_view type) {
    const auto of = [](const char* key, Json v) {
        Json out = Json::object();
        out.set(key, std::move(v));
        return out.dump();
    };
    const auto vector = [&](std::span<const f32> lanes) {
        Json v = Json::array();
        for (const f32 lane : lanes) v.push(Json(static_cast<double>(lane)));
        return of("v", std::move(v));
    };
    if (const f32* r = std::get_if<f32>(&value); r != nullptr && type == "real") return of("r", Json(static_cast<double>(*r)));
    if (const i64* i = std::get_if<i64>(&value); i != nullptr && type == "int") return of("i", Json(static_cast<int>(static_cast<i32>(*i))));
    if (const bool* b = std::get_if<bool>(&value); b != nullptr && type == "flag") return of("b", Json(*b));
    if (const u64* s = std::get_if<u64>(&value); s != nullptr && type == "symbol") return of("s", Json(hex16(*s)));
    if (const ActorRefValue* a = std::get_if<ActorRefValue>(&value); a != nullptr && type == "actor") return of("a", Json(hex16(a->actor_name)));
    // A server refuses a file with a longer text.
    if (const std::string* t = std::get_if<std::string>(&value); t != nullptr && type == "string" && t->size() <= 63) return of("t", Json(*t));
    if (const auto* two = std::get_if<std::array<f32, 2>>(&value); two != nullptr && type == "real2") return vector(*two);
    if (const auto* three = std::get_if<std::array<f32, 3>>(&value); three != nullptr && type == "real3") return vector(*three);
    if (const auto* four = std::get_if<std::array<f32, 4>>(&value); four != nullptr && (type == "real4" || type == "rotation")) return vector(*four);
    return {};
}

// The variables a program holds (name, type), by the hashes a level's rows may name them with.
using Settable = std::map<u64, std::pair<std::string, std::string>>;
Settable settable(const Script& s) {
    std::map<std::string, std::string> held;
    if (const std::optional<Json> program = Json::parse(s.half.json))
        for (const Json& v : (*program)["vars"].items()) held.emplace(v["name"].as_string(), v["type"].as_string());
    Settable out;
    for (const script::GraphVariable& v : s.graph->variables) {
        const auto it = held.find(v.name);
        if (it == held.end()) continue;
        out.emplace(script::variable_key(v), *it);
        if (v.id_key) out.emplace(*v.id_key, *it);
    }
    return out;
}

// ---- how a match runs

std::string built_in_flow(const std::string& gametype, const std::string& submode, const sm::ServerMap& map) {
    if (gametype.starts_with("echo_arena")) return "arena";
    if (gametype.starts_with("echo_combat")) {
        const bool payload = submode.empty() ? map.track.has_value() : submode == kfclvl::kSubmodePayload;
        return payload ? "combat_payload" : "combat_capture";
    }
    return lower_case(gametype).starts_with("social") ? "social" : "";
}

// An object the built-in rules need, and how the maker gets it, for a list in a sentence.
std::string what_to_add(std::string_view flow, std::string_view target) {
    const bool arena = flow == "arena";
    if (target == "match") return arena ? "the match's rules (add \"Arena match\" from the Library)" : "the match's rules (add \"Combat match\" from the Library)";
    if (target == "arena_values") return "the shared values of the game's arena, which only a map made from an arena has";
    if (target == "rules_panel") return "the rules of private matches (add \"Arena match\" from the Library)";
    if (target == "disc_fx") return "a disc (add \"Arena match\" from the Library)";
    if (target == "capture") return "a capture point (add \"Capture point\" from the Library)";
    return "a payload (add \"Payload cart and track\")";
}

// ---- the file

std::string step_title(const std::string& need, const script::NodeCatalog& catalog) {
    const std::string           type = need.substr(0, need.find('.'));
    const script::NodeTypeInfo* info = catalog.find(type);
    return info != nullptr && !info->friendly.empty() ? info->friendly : type;
}

std::string read_text(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

// Beside the program, else in the source folder the script lists come from.
ServerSteps newest_server_steps() {
    const fs::path  beside = executable_dir() / "data" / "servers" / "echo-rs.tsv";
    std::error_code ec;
    if (fs::is_regular_file(beside, ec)) return parse_server_steps(read_text(beside));
    const std::optional<ScriptCatalogFiles> files = find_script_catalog_files();
    return files ? parse_server_steps(read_text(files->exit_pins.parent_path() / "servers" / "echo-rs.tsv")) : ServerSteps{};
}

class Export {
public:
    Export(const ServerFileRequest& in, const std::atomic<bool>& cancel, std::atomic<float>* share) : in_(in), cancel_(cancel), share_(share) {}

    // The file's text; empty: `why` says what went wrong.
    std::string run() {
        why = in_.cannot;
        if (!why.empty()) return {};
        for (const std::string& left : in_.left_out) notes.push_back({left});
        catalog_ = script_catalog(&why);
        if (catalog_ == nullptr || !read_level() || !read_scripts()) return {};
        choose_flow();
        // The match's kit brings the game's capture point along; the server would play for it as well as for the payload.
        if (flow_ == "combat_payload") map().capture.clear();
        if (flow_.empty()) take_scripts_all_maps_share();
        if (cancel_) return {};
        run_scripts();
        tell();
        if (!why.empty()) return {};   // level_file and add_requests can't refuse on the spot
        Result<sm::Written> written = sm::write(map());
        if (!written.has_value()) {
            why = first_reason(written.diagnostics());
            return {};
        }
        if (!written.value().pc_only.empty()) notes.insert(notes.begin(), {written.value().pc_only});
        else if (!in_.pc_not_made.empty()) notes.insert(notes.begin(), {in_.pc_not_made});
        about_players = !written.value().pc_only.empty() || !in_.pc_not_made.empty();
        const std::unordered_set<u64> games_own = objects_of_the_game();
        for (const sm::Note& n : written.value().notes)
            if (n.text != kUnheardZone || !games_own.contains(n.object)) add_note(n);
        join_game_notes();
        return std::move(written.value().json);
    }

    std::string                 why;
    std::vector<ServerFileNote> notes;
    std::vector<std::string>    game_notes;
    bool                        about_players{};

private:
    sm::ServerMap& map() { return source_.map; }

    // The game ships these as loose files, the same for every player.
    std::string settings_page(std::string_view name) const {
        if (name.find_first_of("/\\:") != std::string_view::npos) return {};
        std::ifstream file;
        if (!in_.game.empty()) file.open(in_.game / "sourcedb/rad15/json/r14/config/uisettings" / path_from_utf8(std::string(name) + ".json"), std::ios::binary);
        std::string page{std::istreambuf_iterator<char>(file), {}};
        if (!Json::parse(page)) page = name == kPrivateArena ? kPrivateArenaPage : std::string_view();
        lost_page_ = lost_page_ || page.empty();
        return page;
    }

    bool read_level() {
        ServerMapRequest& ask = ask_;
        ask.name = in_.levels.front().name;
        ask.title = in_.title;
        ask.author = in_.author;
        ask.version = in_.version;
        ask.made_with = in_.made_with;
        ask.stock = in_.levels.front().stock;
        for (std::size_t i = 0; i < in_.levels.size(); ++i) ask.levels.push_back({level_id(i), in_.levels[i].name});
        for (const ServerLevel& level : in_.levels) ask.loads.push_back(level.name);
        ask.file = [this](u64 type, u64 name) { return level_file(type, name); };
        ask.settings = [this](std::string_view name) { return settings_page(name); };
        std::string no_quest = in_.no_quest;
        if (!in_.quest.empty() && in_.quest.size() != in_.levels.size()) no_quest = "The Quest map lacks the room " + in_.levels[in_.quest.size()].name + ".";
        if (in_.quest.size() == in_.levels.size()) {
            for (std::size_t i = 0; i < in_.quest.size(); ++i) ask.quest_levels.push_back({level_id(i), in_.quest[i].name});
            ask.quest_file = [this](u64 type, u64 name) -> std::vector<u8> {
                for (const ServerQuestLevel& l : in_.quest)
                    if (const auto it = l.files.find(type); hash_of(l.name) == name && it != l.files.end()) return it->second;
                return {};
            };
        }
        Result<ServerMapSource> source = server_map_source(ask);
        if (!source.has_value() && !ask.quest_levels.empty()) {   // a damaged Quest list costs the Quest players, not the file
            no_quest = "The Quest map's objects can't be compared with the PC map's: " + first_reason(source.diagnostics());
            ask.quest_levels.clear();
            source = server_map_source(ask);
        }
        if (!source.has_value()) {
            why = first_reason(source.diagnostics());
            return false;
        }
        if (!unknown_file_.empty()) {
            why = "The editor didn't keep a level file this needs (" + unknown_file_ + ").";
            return false;
        }
        source_ = std::move(source.value());
        map().no_quest = std::move(no_quest);
        if (const Status counts = sm::check_counts(map()); !counts.ok()) {
            why = first_reason(counts.diagnostics());
            return false;
        }
        return true;
    }

    // The numbers a stock map's objects have go by these ids.
    std::string level_id(std::size_t i) const {
        if (i == 0) return "main";
        const std::string &main = in_.levels.front().stock, &stock = in_.levels[i].stock;
        for (const sm::stock::IdRow& r : sm::stock::ids())
            if (r.map == main && r.level == stock) return std::string(r.id);
        return "level_" + std::to_string(i);
    }

    std::vector<u8> level_file(u64 type, u64 name) {
        if (!is_level_file(type)) unknown_file_ = hex16(type);
        for (const ServerLevel& l : in_.levels) {
            if (hash_of(l.name) != name) continue;
            if (const auto it = l.files.find(type); it != l.files.end()) return it->second;
            if (!l.files.empty()) return {};
            break;
        }
        if (type == hash_of("CPhysicsResourceWin10"))
            for (const ServerLevel& l : in_.levels)
                if (const auto it = l.walls.find(name); it != l.walls.end()) return it->second;
        std::vector<u8> stock;   // a level of the game as it is
        std::error_code ec;
        if (!dist::read_corpus_file(in_.corpus, type, name, stock) && fs::exists(in_.corpus / dist::corpus_bucket_name(type) / dist::corpus_file_name(name), ec))
            why = "Windows didn't let the editor read a file of its copy of the game. Close other programs that use that folder and try again.";
        return stock;
    }

    bool read_scripts() {
        std::unordered_map<const ServerLevelScript*, std::size_t> at;
        for (const ServerLevel& level : in_.levels) {
            Result<std::vector<ScriptRow>> rows = script_rows(level_file(hash_of(kScriptRows), hash_of(level.name)));
            if (!rows.has_value()) {
                why = first_reason(rows.diagnostics());
                return false;
            }
            rows_.push_back(std::move(rows.value()));
            for (ScriptRow& row : rows_.back()) {
                const auto               known = level.scripts.find(row.asset);
                const ServerLevelScript* from = known != level.scripts.end() ? &known->second : nullptr;
                if (from == nullptr) {
                    ServerLevelScript& stock = stock_[row.asset];
                    stock.stock = row.asset;
                    from = &stock;
                }
                const auto [it, fresh] = at.try_emplace(from, scripts_.size());
                if (fresh) scripts_.push_back({from, row.asset, program_id(from->name, row.asset), from->graph, from->lost, {}, {}});
                row.script = it->second;
                scripts_[row.script].rows.push_back(&row);
            }
        }
        read_stock_graphs(scripts_);
        return !cancel_;
    }

    // Several at once, on at most half of the processors. Each script writes only its own entry, so the file doesn't
    // depend on which is read first.
    void read_stock_graphs(std::vector<Script>& scripts) {
        const foundation::IdNamerSources names = foundation::ScopedIdNamer::current();
        std::atomic<std::size_t>         next{0}, read{0};
        const bool                       of_the_map = &scripts == &scripts_;   // the few that follow don't start the count again
        std::mutex                       failing;
        std::exception_ptr               failed;
        run_on_workers(std::max(1u, worker_cap() / 2), [&](unsigned, unsigned) {
            const BelowNormalPriority       quiet;
            const foundation::ScopedIdNamer naming(names);
            try {
                for (std::size_t i; !cancel_ && (i = next++) < scripts.size();) {
                    Script& s = scripts[i];
                    if (!s.graph && s.lost.empty()) read_stock_graph(s, in_, *catalog_);
                    if (share_ != nullptr && of_the_map) *share_ = static_cast<float>(++read) / static_cast<float>(scripts.size());
                }
            } catch (...) {
                const std::lock_guard lock(failing);
                failed = std::current_exception();
            }
        });
        if (failed) std::rethrow_exception(failed);
    }

    // The map's scripts run the match, whatever its kind. The server's own rules do if the maker wants that, or if the game's
    // rules in this map can't run on a server.
    void choose_flow() {
        const std::string built_in = rules_of_the_server();
        std::string_view  kind = kind_by_scripts(source_, built_in, in_.run_by_scripts, objects_of_the_game());
        if (kind.empty() && built_in.starts_with("combat") && std::ranges::find(in_.run_by_scripts, "own_winner") != in_.run_by_scripts.end() && own_script_names_winner())
            kind = "own_winner";
        server_rules_ = in_.server_rules.value_or(kind.empty());
        if (server_rules_) flow_ = built_in;
        cut_scripts();
        // Known only now: the halves say whether a script of the maker's does anything on a server. A lobby has no match to end.
        const bool own_rules = !in_.server_rules && !flow_.empty() && flow_ != "social" && std::ranges::find(in_.run_by_scripts, "own_rules") != in_.run_by_scripts.end() &&
                               !the_games_rules_run() && std::ranges::any_of(scripts_, [](const Script& s) { return s.own() && runs(s) && !s.half.json.empty(); });
        if (own_rules) {
            server_rules_ = false;
            flow_.clear();
            cut_scripts();
        }
        if (server_rules_ || built_in.empty() || cancel_) return;
        const bool  runs = own_rules || scripts_run_a_match();
        std::string why_not = runs ? scripts_fall_short() : std::string();
        if (runs && why_not.empty() && !in_.server_rules) why_not = own_mode_falls_short();
        if (runs && why_not.empty() && (own_rules || kind == "several_discs" || kind == "own_winner"))
            notes.push_back({std::string("The map's scripts run its matches on a server, because ")
                             + (own_rules              ? "its rules are your own."
                                : kind == "own_winner" ? "one of them names the winner when the time is up."
                                                       : "goals count only one disc by the server's own rules.")});
        if (runs && why_not.empty()) return;
        flow_ = built_in;
        cut_scripts();
        if (flow_.empty() || !runs) return;
        map().note = "The server's own rules run this map's matches, because " + why_not + ".";
        std::string means;
        if (own_rules && map().disc) means = " In a public match nobody can take the disc before the server's launch.";
        if (own_rules) means += " To play by your scripts alone, choose \"The map's scripts\" in Map settings > Game mode > Advanced, Match rules on a server, and export again.";
        notes.push_back({map().note + means});
    }

    bool own_script_names_winner() const {
        if (!in_.submode.empty() || !in_.objective.empty()) return false;   // the server's rules know both objectives
        if (std::ranges::any_of(scripts_, [](const Script& s) { return is_combat_objective(s.source->stock) && runs(s); })) return false;
        return std::ranges::any_of(scripts_, [](const Script& s) { return s.own() && runs(s) && s.graph && names_winner_at_time_up(*s.graph); });
    }

    // The game's rules do, or a maker's script where he switched those off. A door in a blank lobby doesn't. (A maker's script
    // that keeps the score or the clock takes the match in cut_scripts.)
    bool scripts_run_a_match() const {
        bool own = false, rules_off = false;
        for (const Script& s : scripts_) {
            const bool off = std::ranges::all_of(s.rows, &ScriptRow::starts_off);
            if (is_rules(s.source->stock)) {
                if (!off) return true;
                rules_off = true;
            } else own = own || (s.own() && !off && !s.half.json.empty());
        }
        return rules_off && own;
    }

    // Why the game's rules in this map can't run on a server, for a sentence; empty: they can.
    std::string scripts_fall_short() const {
        for (const Script& s : scripts_) {
            if (std::ranges::all_of(s.rows, &ScriptRow::starts_off)) continue;
            if ((is_rules(s.source->stock) || is_rules_part(s.source->stock)) && (s.half.json.empty() || !s.half.gaps.empty()))
                return "a server can't run all of the script " + s.title();
        }
        return {};
    }

    static bool runs(const Script& s) { return !std::ranges::all_of(s.rows, &ScriptRow::starts_off); }
    // Those of a match: the lobby that loads with an arena always has its own.
    bool the_games_rules_run() const {
        return std::ranges::any_of(scripts_, [](const Script& s) { return is_rules(s.source->stock) && s.source->stock != kLobbyRules && runs(s); });
    }

    // The same for a mode of the maker's own, and whether anything ends the match. He may still choose his scripts himself.
    std::string own_mode_falls_short() const {
        const bool games_rules = the_games_rules_run();
        for (const Script& s : scripts_)
            if (!games_rules && s.own() && runs(s) && (s.half.json.empty() || !s.half.gaps.empty())) return "a server can't run all of the script " + s.title();
        if (std::ranges::none_of(scripts_, [&](const Script& s) { return runs(s) && (games_rules || s.own()) && can_end_a_match(s.half.json); })) return "none of its scripts ends a match";
        return {};
    }

    // The flow the server has built in for this map. Empty: there is none, or the maker changed the game's rules script, or the
    // map lacks something they need.
    std::string rules_of_the_server() {
        const std::string           flow = built_in_flow(in_.gametype, in_.submode, map());
        std::vector<ScriptedObject> scripted;
        for (const Script& s : scripts_)
            for (const ScriptRow* r : s.rows) scripted.push_back({s.source->stock, r->object});
        add_gun_stations(source_, scripted);
        const std::vector<std::string_view> lacks = name_for_rules(source_, flow, scripted);
        if (std::ranges::any_of(scripts_, [](const Script& s) { return is_rules(s.source->stock) && s.changed(); })) return {};
        if (lacks.empty()) return flow;
        std::string list;
        for (const std::string_view target : lacks) list += (list.empty() ? "" : "; ") + what_to_add(flow, target);
        notes.push_back({"A server's own match rules can't run this map. It lacks: " + list + ". You don't need them if your own scripts run the match."});
        return {};
    }

    bool covered(const Script& s) const { return !flow_.empty() && is_rules(s.source->stock) && !s.changed(); }

    // Only the game's own modules name states; the graphs don't have them. Read if a script of the map uses states at all.
    void read_states() {
        const auto uses_states = [](const Script& s) {
            return s.graph && std::ranges::any_of(s.graph->nodes, [](const script::GraphNode& n) { return script::is_state_step(n.type); });
        };
        if (std::ranges::none_of(scripts_, uses_states)) return;
        for (Script& s : scripts_) {
            if (s.states_read || !s.graph || s.graph->functions.empty() || s.source->stock == 0) continue;
            s.states_read = true;
            std::vector<u8> bytes;
            if (dist::read_corpus_file(in_.corpus, hash_of("StreamingScriptWin10"), s.source->stock, bytes))
                if (const Result<script::ScriptModule> module = script::ScriptModule::open(std::move(bytes), hex16(s.source->stock)); module.has_value())
                    if (Result<std::vector<script::ScriptState>> states = script::script_states(module.value()); states.has_value()) {
                        s.states = std::move(states.value());
                        continue;
                    }
            notes.push_back(s.note("The editor can't read whether the script " + s.title() + " has states. On a server it has none, and steps that change them do nothing."));
        }
    }

    void cut_scripts() {
        read_states();
        for (;;) {
            std::vector<script::ServerScript> all;
            script::ServerContext             start;
            start.objects = source_.objects;
            for (const Script& s : scripts_) {
                if (s.graph && !covered(s)) all.push_back({s.asset, s.graph.get(), s.states});
                if (std::ranges::any_of(s.rows, [&](const ScriptRow* r) {
                        return source_.objects.zones.contains(r->object) || source_.objects.networked.contains(r->object) || source_.objects.solid.contains(r->object);
                    }))
                    start.objects->scripts.insert(s.asset);
            }
            if (!flow_.empty()) add_requests(start.events);
            context_ = script::server_context(all, *catalog_, std::move(start));
            for (Script& s : scripts_) {
                if (cancel_) return;
                s.half = {};
                if (!s.graph || covered(s)) continue;
                Result<script::ServerProgram> half = script::server_program(*s.graph, *catalog_, context_, s.asset);
                if (half.has_value()) {
                    s.half = std::move(half.value());
                } else {
                    s.graph.reset();
                    s.lost = "it has a step this editor doesn't know";
                }
            }
            // The server counts such a variable itself, so the maker's script can only have it if the scripts run the match.
            const auto taker = std::ranges::find_if(scripts_, [&](const Script& s) { return s.changed() && writes_server_row(s); });
            if (flow_.empty() || taker == scripts_.end()) return;
            notes.push_back(taker->note("The script " + taker->title() + " changes the score, the clock or something else the server counts by itself. So on a server "
                                        "this map's matches are run by its scripts alone."));
            flow_.clear();
        }
    }

    // Every map loads the players' level too, whose scripts serve all kinds of play. A match needs those that hear one of its
    // events and then write what all players share. With the server's own rules nobody does: those keep such variables themselves.
    void take_scripts_all_maps_share() {
        const auto players = std::ranges::find_if(map().levels, [](const sm::Level& l) { return !l.use.empty(); });
        if (players == map().levels.end()) return;
        Result<std::vector<ScriptRow>>   rows = script_rows(level_file(hash_of(kScriptRows), hash_of(players->use)));
        const Result<codecs::ActorTable> actors = codecs::decode_actor_table(level_file(hash_of("CActorDataResourceWin10"), hash_of(players->use)));
        if (!rows.has_value() || !actors.has_value()) return;
        std::vector<Script> shared;
        for (const ScriptRow& row : rows.value()) {
            if (row.starts_off || std::ranges::find(scripts_, row.asset, &Script::asset) != scripts_.end()) continue;
            auto s = std::ranges::find(shared, row.asset, &Script::asset);
            if (s == shared.end()) {
                ServerLevelScript& stock = stock_[row.asset];
                stock.stock = row.asset;
                s = shared.insert(s, {&stock, row.asset, program_id(stock.name, row.asset), {}, {}, {}, {}});
            }
            s->rows.push_back(&row);
        }
        read_stock_graphs(shared);
        while (!cancel_) {
            const auto needed = std::stable_partition(shared.begin(), shared.end(), [&](const Script& s) { return !match_needs(s); });
            if (needed == shared.end()) return;
            std::vector<ScriptRow>& taken = rows_.emplace_back();
            for (auto s = needed; s != shared.end(); ++s)
                for (const ScriptRow* row : s->rows) {
                    taken.push_back(*row);
                    taken.back().script = scripts_.size() + static_cast<std::size_t>(s - needed);
                    stand_on(row->object, actors.value().rows, players->id);
                }
            const std::size_t before = scripts_.size();
            std::move(needed, shared.end(), std::back_inserter(scripts_));
            shared.erase(needed, shared.end());
            for (std::size_t i = before; i < scripts_.size(); ++i) scripts_[i].rows.clear();
            for (const ScriptRow& row : taken) scripts_[row.script].rows.push_back(&row);
            cut_scripts();
        }
    }

    bool match_needs(const Script& s) const {
        if (!s.graph) return false;
        const script::ServerScript          one{s.asset, s.graph.get()};
        const Result<script::ServerProgram> half = script::server_program(*s.graph, *catalog_, script::server_context(std::span(&one, 1), *catalog_, context_), s.asset);
        const auto                          sends = [&](const Script& from) { return runs(from) && !from.half.json.empty() && !server_sends_to({from.asset, from.graph.get()}, one, *catalog_, context_).empty(); };
        if (!half.has_value()) return false;
        // What it does to a player or the match, such as changing a team, is for the PC it runs on; a server does that when it's asked.
        if (std::ranges::any_of(half.value().needs, script::acts)) return false;
        return std::ranges::any_of(half.value().shared, &script::SharedVar::written) && std::ranges::any_of(scripts_, sends);
    }

    void stand_on(u64 object, std::span<const codecs::ActorRow> actors, const std::string& level) {
        const auto row = std::ranges::find(actors, object, [](const codecs::ActorRow& r) { return static_cast<u64>(r.nodeid); });
        if (row == actors.end()) return;
        const u64 name = static_cast<u64>(row->name) != ~u64{0} ? static_cast<u64>(row->name) : object;
        source_.placed.try_emplace(object, sm::Other{name, level, {row->pos, row->rot, row->scale, 0}});
        source_.target.try_emplace(object, "actor/" + hex16(name) + "/" + level);
    }

    // Without them the programs would lose the steps that ask the server for something.
    void add_requests(std::set<u64>& events) {
        const std::optional<ScriptCatalogFiles> files = find_script_catalog_files();
        const Result<std::set<u64>> asked = script::server_request_events(files ? files->exit_pins.parent_path() / "scripts" / "event_roles.tsv" : fs::path("event_roles.tsv"));
        if (asked.has_value() && !asked.value().empty()) events.insert(asked.value().begin(), asked.value().end());
        else why = "The editor's list of the game's events (event_roles.tsv) is missing or damaged. Install the editor again.";
    }

    bool writes_server_row(const Script& s) const {
        return std::ranges::any_of(s.half.shared, [&](const script::SharedVar& v) {
            if (!v.written) return false;
            if (!v.instanced && std::ranges::find(source_.map.reflexes, v.name, &sm::Reflex::key) != source_.map.reflexes.end()) return true;
            return std::ranges::any_of(source_.map.streams, [&](const std::vector<sm::Var>& stream) {
                return std::ranges::any_of(stream, [&](const sm::Var& row) {
                    return row.writer == sm::Writer::Core && row.target.empty() != v.instanced && (row.target.empty() ? row.key : row.var) == v.name;
                });
            });
        });
    }

    void run_scripts() {
        std::vector<char>     runs(scripts_.size());
        std::vector<Settable> names(scripts_.size());
        for (std::size_t i = 0; i < scripts_.size(); ++i) {
            const Script& s = scripts_[i];
            // Beside the server's own rules an unchanged script of the game that keeps a variable the server keeps too stays out.
            if (s.half.json.empty() || (!flow_.empty() && !s.changed() && writes_server_row(s))) continue;
            if (std::ranges::all_of(s.rows, &ScriptRow::starts_off)) continue;
            runs[i] = 1;
            names[i] = settable(s);
            map().programs.push_back({s.id, s.half.json, s.source->stock != 0 ? std::optional(s.source->stock) : std::nullopt, s.changed()});
        }
        std::vector<ServerScriptOnObject> run;
        std::vector<std::set<u64>>        unset(scripts_.size());   // objects with a value the file has no form for
        for (const std::vector<ScriptRow>& level : rows_)
            for (const ScriptRow& row : level) {
                if (!runs[row.script] || row.starts_off) continue;
                const Script&         s = scripts_[row.script];
                ServerScriptOnObject  on{s.asset, row.object, s.id, &s.half, {}, row.component};
                std::set<std::string> given;
                for (const StoredValue& v : row.values) {
                    auto name = names[row.script].find(v.key.id);
                    if (name == names[row.script].end()) name = names[row.script].find(v.key.name);
                    if (name == names[row.script].end() || !given.insert(name->second.first).second) continue;
                    if (std::string json = input_json(v.value, name->second.second); !json.empty()) on.set.emplace_back(name->second.first, std::move(json));
                    else unset[row.script].insert(row.object);
                }
                run.push_back(std::move(on));
            }
        for (std::size_t i = 0; i < scripts_.size(); ++i) {
            if (unset[i].empty()) continue;
            ServerFileNote n = scripts_[i].note("The script " + scripts_[i].title() + ": a server can't take along a value set on " + counted(unset[i].size(), " object", " objects") +
                                                ". It uses the script's own value there.");
            n.objects.assign(unset[i].begin(), unset[i].end());
            notes.push_back(std::move(n));
        }
        add_missing();
        add_scripts(source_, run, context_);
        if (flow_.empty()) {
            flow_ = map().run.empty() ? "relay" : "scripts";
            scripts_own_rows(run);
        }
        mark_optional(map(), kRules);
        add_object_walls(source_, run, walls_by_maker(), [this](u64 type, u64 name) { return level_file(type, name); });
        add_answers(source_, ask_, run);
        if (lost_page_) notes.push_back({std::string(kNoStartValues)});
        require_for_own_scripts(source_, run, flow_);
        fill_modes(source_, {.gametype = in_.gametype, .flow = flow_, .team_size = in_.team_size});
        if (std::ranges::any_of(map().loose, &sm::Loose::disc)) let_discs_score(source_, objects_of_the_game());
        if (flow_ != "scripts" && flow_ != "relay" && std::ranges::any_of(map().goals, [](const sm::Goal& g) { return g.any_disc || !g.scored_by.empty(); }))
            notes.push_back({"The server's own rules play with one disc. For goals with the others, let the map's scripts run the match: Map settings > Game mode > Advanced, Match rules on a server."});
        if (in_.gametype.starts_with("echo_combat") || in_.gametype.starts_with("echo_arena")) {
            if (flow_ == "relay")
                notes.push_back({"On a server nobody counts points or time in this map: it has neither the game's rules nor a script that does it. Players can still move around in it."});
            else if (server_rules_ && flow_ == "scripts" && std::ranges::none_of(scripts_, &Script::own) && std::ranges::any_of(scripts_, &Script::changed))
                notes.push_back({"The server's own rules don't fit this map, so its scripts alone run the match there."});
            if (flow_ == "scripts" && std::ranges::none_of(map().programs, [](const sm::Program& p) { return can_end_a_match(p.json); }))
                notes.push_back({"This mode has no end: none of the map's scripts returns the players to the lobby. The server ends a match after 60 minutes, unless its host set another time. "
                                 "For an end of your own, use the step " + step_title("R15NetReturnToLobbyNode", *catalog_) + "."});
        }
        for (const ServerSettings& s : in_.settings) map().balance.push_back({s.name, s.json});
        start_as_the_settings_say(source_, map().balance);
        fill_matches(source_, run);
    }

    std::map<u64, u32> walls_by_maker() const {
        std::map<u64, u32> out;
        for (const Script& s : scripts_)
            for (const auto& [object, use] : s.half.walls) {
                if (!s.changed()) continue;
                if (object != 0) out[object] |= use;
                else for (const ScriptRow* row : s.rows) out[row->object] |= use;
            }
        return out;
    }

    // Without built-in rules nobody but the scripts writes what a script writes.
    void scripts_own_rows(std::span<const ServerScriptOnObject> run) {
        std::set<std::pair<bool, u64>> written;   // of an object?, variable
        for (const ServerScriptOnObject& s : run)
            for (const script::SharedVar& v : s.half->shared)
                if (v.written) written.emplace(v.instanced, v.name);
        for (std::vector<sm::Var>& stream : map().streams)
            for (sm::Var& v : stream)
                if (v.writer == sm::Writer::Core && written.contains({!v.target.empty(), v.target.empty() ? v.key : v.var})) v.writer = sm::Writer::Mode;
        std::erase_if(map().reflexes, [&](const sm::Reflex& x) { return written.contains({false, x.key}); });
    }

    void add_missing() {
        struct Same { ServerFileNote note; std::size_t scripts{}; };
        std::map<std::string, Same> of_the_game;   // by reason: the maker can do nothing about these, so they share a line
        for (const Script& s : scripts_) {
            if (covered(s) || (s.lost.empty() && s.half.gaps.empty())) continue;
            sm::Missing m;
            m.script = s.asset;
            m.no_graph = !s.graph;
            for (const script::ServerGap& g : s.half.gaps)
                if (m.steps.size() < kMostSteps) m.steps.push_back(hex16(g.node.node_hash()).substr(8));
            std::set<std::string> targets;
            for (const ScriptRow* r : s.rows)
                if (const auto it = source_.target.find(r->object); it != source_.target.end() && targets.size() < kMostTargets) targets.insert(it->second);
            m.targets.assign(targets.begin(), targets.end());
            const std::string on = s.rows.size() > 1 ? " on " + std::to_string(s.rows.size()) + " objects" : std::string();
            const std::string reason = s.lost.empty() ? ". " + s.half.gaps.front().why : ": " + s.lost + ".";
            ServerFileNote    n = s.note("The script " + s.title() + on + " can't run on a server yet" + reason, s.half.gaps.empty() ? 0 : s.step(s.half.gaps.front().node));
            m.text = n.text.substr(0, kMostText);
            if (!m.targets.empty()) map().missing.push_back(std::move(m));
            if (s.changed()) {
                missing_.push_back(std::move(n));
                continue;
            }
            Same& same = of_the_game[reason.substr(2)];
            if (same.scripts++ == 0) same.note = std::move(n);
            else same.note.objects.insert(same.note.objects.end(), n.objects.begin(), n.objects.end());
        }
        for (auto& [reason, same] : of_the_game) {
            if (same.scripts > 1) {
                same.note.text = std::to_string(same.scripts) + " of the game's own scripts can't run on a server yet. For each of them: " + reason;
                same.note.graph.clear();
                same.note.node = 0;
            }
            same.note.of_the_game = true;
            missing_.push_back(std::move(same.note));
        }
    }

    // What the maker should know, the most important first.
    void tell() {
        std::vector<ServerFileNote> out;
        const ServerSteps           server = newest_server_steps();
        std::set<std::string_view>  must;   // programs a server may not leave out
        for (const sm::Run& r : map().run)
            if (!r.optional) must.insert(r.program);
        if (server.version.empty() && !map().run.empty()) out.push_back({"The scripts of your map run only on a server that supports custom maps. Try the map there before you invite others."});
        if (!server.version.empty()) tell_of_steps(server, must, out);
        std::ranges::move(missing_, std::back_inserter(out));
        for (const Script& game : scripts_) {
            if (!game.known || game.changed() || covered(game)) continue;
            const bool lacks_step = !server.version.empty() && !must.contains(game.id) &&
                                    std::ranges::any_of(game.half.needs, [&](const std::string& need) { return !server.steps.contains(need); });
            if (game.lost.empty() && game.half.gaps.empty() && !lacks_step) continue;
            for (const Script& s : scripts_) {
                if (!s.changed() || s.half.json.empty()) continue;
                const std::vector<u32> sends = server_sends_to({s.asset, s.graph.get()}, {game.asset, game.known.get()}, *catalog_, context_);
                if (sends.empty()) continue;
                out.push_back(s.note("The script " + s.title() + " sends an event to the game's script " + game.title() + ", which can't run on a server yet. What that script does then won't happen on a server.",
                                     sends.front()));
            }
        }
        const bool     by_server = flow_ != "scripts" && flow_ != "relay";
        std::size_t    beside = 0;   // the game's scripts that stay out although a server could run them
        ServerFileNote stay_out;
        for (const Script& s : scripts_) {
            const auto off = static_cast<std::size_t>(std::ranges::count_if(s.rows, &ScriptRow::starts_off));
            if (off != 0 && !s.half.json.empty() && (s.changed() || flow_ == "scripts"))
                out.push_back(s.note("The script " + s.title() + " is switched off when the map starts, on " + counted(off, " object", " objects") + ". A server can't switch it on yet."));
            else if (!s.half.json.empty() && (off != 0 || (by_server && !s.changed() && writes_server_row(s)))) {
                ++beside;
                for (const ScriptRow* r : s.rows) stay_out.objects.push_back(r->object);
            }
            if (!s.own()) continue;
            for (const script::ServerGap& n : s.half.notes) out.push_back(s.note("The script " + s.title() + ": " + n.why, s.step(n.node)));
        }
        if (beside != 0) {
            stay_out.text = counted(beside, " of the game's own scripts doesn't", " of the game's own scripts don't") +
                            " run on a server, at least not on every object: the map starts with them switched off, or they count what the server counts by itself.";
            stay_out.of_the_game = true;
            out.push_back(std::move(stay_out));
        }
        std::ranges::move(notes, std::back_inserter(out));
        notes = std::move(out);
    }

    // One note about the scripts that stay out for a step the server lacks, and one about questions it can't answer.
    void tell_of_steps(const ServerSteps& server, const std::set<std::string_view>& must, std::vector<ServerFileNote>& out) {
        std::string           stay_out, asked;
        std::size_t           scripts = 0;
        ServerFileNote        first;
        std::set<std::string> told;
        for (const sm::Program& p : map().programs) {
            const Script&         s = *std::ranges::find(scripts_, p.id, &Script::id);
            std::set<std::string> lacks;
            for (const std::string& need : s.half.needs) {
                if (server.steps.contains(need) || !must.contains(p.id)) continue;
                if (scripts == 0 && lacks.empty()) first = s.note({}, node_of(s, need));
                lacks.insert(step_title(need, *catalog_));
            }
            if (!lacks.empty()) {
                std::string steps;
                for (const std::string& step : lacks) steps += (steps.empty() ? "" : ", ") + step;
                stay_out += (scripts++ == 0 ? "" : "; ") + s.title() + " (" + steps + ")";
            }
            if (!s.changed()) continue;
            for (const std::string& question : server.unanswered) {
                const std::size_t dot = question.find('.');
                if (s.half.json.find("[\"ask\",\"" + question.substr(0, dot) + "\",\"" + question.substr(dot + 1) + "\"") == std::string::npos) continue;
                if (told.insert(question).second) asked += (asked.empty() ? "" : ", ") + step_title(question, *catalog_) + " (" + question.substr(dot + 1) + ")";
            }
        }
        if (scripts != 0) {
            first.text = std::string(scripts == 1 ? "A script stays" : "Some scripts stay") + " out on Echo-RS " + server.version + ", because it lacks a step of theirs: " + stay_out +
                         ". The rest of the map runs there. But if one of them keeps the score or ends the match, the map won't start.";
            out.push_back(std::move(first));
        }
        if (!asked.empty())
            out.push_back({"Your scripts ask what only a player's game knows, and a server gets no, 0 or nothing as the answer: " + asked + "."});
    }

    static u32 node_of(const Script& s, const std::string& need) {
        const std::string type = need.substr(0, need.find('.'));
        const auto        it = std::ranges::find(s.graph->nodes, type, &script::GraphNode::type);
        return it != s.graph->nodes.end() ? it->id : 0;
    }

    // The objects that the levels of the game this map was made from have too.
    std::unordered_set<u64> objects_of_the_game() const {
        std::unordered_set<u64> out;
        for (const ServerLevel& level : in_.levels) {
            std::vector<u8> file;
            if (level.stock.empty() || !dist::read_corpus_file(in_.corpus, hash_of("CActorDataResourceWin10"), hash_of(level.stock), file)) continue;
            const Result<codecs::ActorTable> actors = codecs::decode_actor_table(file);
            if (!actors.has_value()) continue;
            for (const codecs::ActorRow& row : actors.value().rows) out.insert(static_cast<u64>(row.nodeid));
        }
        return out;
    }

    void add_note(const sm::Note& n) {
        ServerFileNote out{n.text, {}, {}, 0};
        if (n.object != 0) out.objects.push_back(n.object), out.of_objects = true;
        if (const auto s = std::ranges::find(scripts_, n.script, &Script::asset); n.script != 0 && s != scripts_.end()) {
            out.of_objects = false;
            if (s->changed()) {
                out.text = "The script " + s->title() + ": " + out.text;
                out.graph = s->source->name;
                out.node = n.node;
            } else {
                out.text = "In the game's own scripts: " + out.text;
                out.of_the_game = true;
            }
        }
        const auto same = std::ranges::find_if(notes, [&](const ServerFileNote& n) { return n.text == out.text && n.graph == out.graph && n.node == out.node; });
        if (same == notes.end()) notes.push_back(std::move(out));
        else same->objects.insert(same->objects.end(), out.objects.begin(), out.objects.end());
    }

    void join_game_notes() {
        if (std::ranges::count_if(notes, &ServerFileNote::of_the_game) < 2) return;
        for (const ServerFileNote& n : notes)
            if (n.of_the_game) game_notes.push_back(n.text);
        std::erase_if(notes, [](const ServerFileNote& n) { return n.of_the_game; });
        ServerFileNote all;
        all.text = "The game's own scripts don't do everything on a server that they do in the game: " + std::to_string(game_notes.size()) +
                   " differences. You can't change that in your map. The log lists them.";
        all.of_the_game = true;
        notes.push_back(std::move(all));
    }

    const ServerFileRequest&          in_;
    const std::atomic<bool>&          cancel_;
    std::atomic<float>*               share_{};
    ServerMapRequest                  ask_;
    const script::NodeCatalog*        catalog_{};
    ServerMapSource                   source_;
    std::list<std::vector<ScriptRow>> rows_;    // by level; the scripts point into them
    std::map<u64, ServerLevelScript>  stock_;   // scripts of the game that run as they are
    std::vector<Script>               scripts_;
    script::ServerContext             context_;
    std::vector<ServerFileNote>       missing_;
    std::string                       flow_;   // what the server has built in for this map; empty: its scripts run it alone
    bool                              server_rules_{};   // the maker's choice, or what suits the map
    std::string                       unknown_file_;
    mutable bool                      lost_page_{};   // a settings page a script reads isn't in the game's folder
};

// Whole or not at all: a full disk shows only when the last bytes go out.
bool write_whole(const fs::path& path, std::string_view text) {
    const fs::path  partial = fs::path(path).concat(L".partial");
    std::error_code ec;
    {
        std::ofstream out(partial, std::ios::binary | std::ios::trunc);
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        out.close();
        if (!out) ec = std::make_error_code(std::errc::io_error);
    }
    if (!ec) fs::rename(partial, path, ec);
    if (!ec) return true;
    std::error_code ignored;
    fs::remove(partial, ignored);
    return false;
}

fs::path server_file_path(const ServerFileRequest& request, const fs::path& folder) {
    return folder / path_from_utf8(request.levels.front().name + std::string(kServerFileEnding));
}

std::vector<fs::path> server_file_places(const ServerFileRequest& request, const fs::path& folder) {
    std::vector<fs::path> out{server_file_path(request, folder)};
    if (!request.other_folder.empty() && request.other_folder != folder) out.push_back(server_file_path(request, request.other_folder));
    return out;
}

fs::path set_aside(const fs::path& path) { return fs::path(path).concat(L".old"); }

}  // namespace

std::string server_note_text(const model::Document& doc, const ServerFileNote& note) {
    if (!note.of_objects) return note.text;
    std::string first;
    std::size_t more = 0;
    for (const u64 id : note.objects)
        if (const model::Actor* actor = model::find_actor_by_nodeid(doc, ActorNameHash{id})) first.empty() ? static_cast<void>(first = shown_object_name(*actor)) : static_cast<void>(++more);
    if (first.empty()) return note.text;
    return first + (more == 0 ? std::string() : " and " + counted(more, " other", " others")) + ": " + note.text;
}

std::vector<u64> server_level_types() {
    std::vector<u64> out;
    for (const char* type : kLevelFiles) out.push_back(hash_of(type));
    return out;
}

std::string set_old_server_files_aside(const ServerFileRequest& request, const fs::path& folder) {
    std::string stuck;
    for (const fs::path& path : server_file_places(request, folder)) {
        std::error_code ec;
        if (!fs::exists(path, ec)) continue;
        fs::rename(path, set_aside(path), ec);
        if (ec) stuck = "Delete " + path_utf8(path) + " yourself: it is from an earlier export and doesn't fit this map, and Windows didn't let the editor change it.";
    }
    return stuck;
}

ServerLevel server_level(const BuiltMap& built, const ExportSnapshot& snapshot, const std::string& name) {
    ServerLevel out{name, snapshot.level, {}, {}};
    const u64   level = hash_of(name);
    const u64   walls = hash_of("CPhysicsResourceWin10");
    for (const dist::MapResource& r : built.map.resources) {
        if (r.resource_hash != level && r.type_hash == walls) out.walls.try_emplace(r.resource_hash, r.bytes.begin(), r.bytes.end());
        if (r.resource_hash == level && is_level_file(r.type_hash)) out.files.try_emplace(r.type_hash, r.bytes.begin(), r.bytes.end());
    }

    for (const CompiledScript& c : built.scripts) {
        ServerLevelScript s;
        if (c.origin.scope != ScriptOrigin::Scope::None) {
            s.stock = c.origin.source_asset;
            for (const model::ScriptConstEdit& e : snapshot.document.script_const_edits)
                if (e.asset == s.stock) s.values.push_back(e);
            s.steps = script::stock_edits_of(snapshot.document, s.stock);
        } else if (const std::shared_ptr<const script::AuthoredGraph> graph = snapshot.graphs ? snapshot.graphs->get(c.graph) : nullptr) {
            s.name = c.graph;
            s.stock = stock_graph_asset(c.graph).value_or(0);
            s.graph = std::make_shared<const script::AuthoredGraph>(script::with_kept_state_names(script::actor_refs_to_nodeids(*graph, snapshot.document)));
        } else {
            s.name = c.graph;
            s.lost = "it is the copy a changed button runs, and the editor can't give that to a server yet";
        }
        out.scripts.emplace(c.asset, std::move(s));
    }
    return out;
}

void add_stock_rooms(ServerFileRequest& request, const std::string& level, const NameTable& names) {
    if (names.from_roster() == 0) {
        request.cannot = "The editor's list of level names isn't loaded, so rooms would be missing from the server file. Start the editor again; if that doesn't help, install it again.";
        return;
    }
    const u64                       stock = hash_of(level);
    std::vector<u64>                rooms = dist::stock_script_streams(stock);
    const Result<dist::LevelFamily> family = dist::level_family(stock);
    if (family.has_value()) rooms.insert(rooms.end(), family.value().children.begin(), family.value().children.end());
    else if (family.diagnostics().front().code == dist::family_codes::kTable) request.cannot = first_reason(family.diagnostics());   // else it is a level of the maker's own
    std::set<u64> nameless;
    for (const u64 room : rooms) {
        const std::string name(names.lookup(room));
        if (name.empty()) nameless.insert(room);
        else if (std::ranges::find(request.levels, name, &ServerLevel::name) == request.levels.end()) request.levels.push_back({name, name, {}, {}});
    }
    // Every room of the game's six hosted levels has a name, so one without means a damaged list.
    if (!nameless.empty())
        request.cannot = "The editor's list of level names lacks " + counted(nameless.size(), " room", " rooms") + " of " + level + ", so the server file would lack " +
                         (nameless.size() == 1 ? "it" : "them") + " too. Install the editor again.";
}

std::optional<ServerFileRequest> stock_server_request(const fs::path& corpus, const std::string& level, const NameTable& names, bool by_scripts) {
    const Result<dist::LevelFamily> family = dist::level_family(hash_of(level));
    if (!family.has_value()) return std::nullopt;
    const std::string parent = family.value().parent_chain.empty() ? std::string() : std::string(names.lookup(family.value().parent_chain.front()));
    if (!stock_family_mode(level, parent)) return std::nullopt;
    ServerFileRequest out;
    out.title = level;
    out.author = "Ready At Dawn";
    out.gametype = default_gametype({}, level, parent);
    out.corpus = corpus;
    out.levels.push_back({level, level, {}, {}});
    out.no_quest = "This file is for the PC game's own level.";
    out.server_rules = !by_scripts;
    add_stock_rooms(out, level, names);
    return out;
}

namespace {
// What the server takes of a map's weapon settings (weapon_limits in its map_balance.rs).
struct WeaponLimit {
    std::string_view name;
    double           least, most;
};
constexpr WeaponLimit kWeaponLimits[] = {
    {"fire_count", 1, 20},
    {"fire_delay", 0.03, 10},
    {"fire_delay_start", 0.03, 10},
    {"fire_delay_end", 0.03, 10},
    {"refire_delay", 0, 10},
    {"projectile_velocity", 1, 500},
    {"projectile_velocity_min", 1, 500},
    {"projectile_velocity_max", 1, 500},
    {"bullet_speed", 1, 500},
    {"projectile_damage", 0, 1000},
    {"projectile_damage_min", 0, 1000},
    {"projectile_damage_max", 0, 1000},
    {"explosion_damage", 0, 1000},
    {"min_explosion_damage", 0, 1000},
    {"min_charge_explosion_damage", 0, 1000},
    {"max_charge_explosion_damage", 0, 1000},
    {"damage_per_tick", 0, 1000},
    {"ticks_per_second", 0.5, 20},
    {"heal_amt", 0, 1000},
    {"heal_amount", 0, 1000},
    {"radius", 0, 30},
    {"heal_radius", 0, 30},
    {"explosion_radius_near", 0, 30},
    {"explosion_radius_far", 0, 30},
    {"min_charge_explosion_radius", 0, 30},
    {"target_aoe_radius", 0, 30},
    {"stun_length", 0, 30},
    {"cooldown", 1, 600},
    {"required_charge", 1, 600},
    {"health", 1, 10000},
};

void weapons_out_of_limits(const Json& changed, const std::string& group, std::vector<std::string>& found) {
    for (const std::string& key : changed.keys()) {
        const Json& value = changed[key];
        if (value.is_object()) weapons_out_of_limits(value, key, found);
        if (!value.is_number()) continue;
        const auto limit = std::ranges::find(kWeaponLimits, std::string_view(key), &WeaponLimit::name);
        if (limit == std::end(kWeaponLimits)) continue;
        const double wanted = value.as_number();
        if (const double played = std::clamp(wanted, limit->least, limit->most); played != wanted)
            found.push_back(std::format("{} of {} is {:g} there, not {:g}", key, group, played, wanted));
    }
}
}  // namespace

namespace {
constexpr std::string_view kMapSettings = "_map_settings";

// A level's settings page holds its own name, and lies under that name's hash. Empty: this isn't one.
std::string name_in_page(std::span<const u8> page, u64 hash) {
    const Result<codecs::JsonResource> read = codecs::decode_json_resource(page);
    if (!read.has_value()) return {};
    std::string name = path_utf8(path_from_utf8(read.value().source_path).stem());
    return name.ends_with(kMapSettings) && hash_of(name) == hash ? name : std::string();
}
}  // namespace

std::vector<ServerSettings> server_settings(std::span<const RulesRow> rows, const fs::path& corpus, const NameTable& names, const std::string& level,
                                            std::vector<std::string>& left_out) {
    std::vector<ServerSettings> out;
    std::size_t                 lost = 0;
    const u64                   json_type = hash_of(codecs::kJsonResourceType);
    for (const RulesRow& row : rows) {
        if (row.type != json_type) continue;
        const std::optional<Json> now = settings_json(row.bytes);
        if (!now) {
            ++lost;
            continue;
        }
        const u64       original = row.answers_for != 0 ? row.answers_for : row.replaces != 0 ? row.replaces : row.name;
        std::vector<u8> stock;
        const bool      found = dist::read_corpus_file(corpus, json_type, original, stock);
        std::string     name(names.lookup(original));
        for (const std::string& guess : {std::string(model::rules::kArenaRulesName), std::string("mp_weapon_settings"), std::string("mp_equipment"), level + std::string(kMapSettings)})
            if (name.empty() && hash_of(guess) == original) name = guess;
        if (name.empty() && found) name = name_in_page(stock, original);
        const bool of_a_map = name.ends_with(kMapSettings);
        const bool of_the_game = !of_a_map || dist::stock_parent_chain(hash_of(name.substr(0, name.size() - kMapSettings.size()))).has_value();
        const std::optional<Json> before = found && of_the_game ? settings_json(stock) : std::nullopt;
        Json changed = before ? changed_fields(*before, *now) : *now;
        if (changed.is_null() && of_a_map && row.role == dist::RowRole::Add) changed = Json::object();
        if (changed.is_null()) continue;
        if (name.empty() || (!before && !of_a_map && name != model::rules::kArenaRulesName)) ++lost;
        else if (name == "mp_equipment") left_out.push_back("A server doesn't take along the map's own list of weapons and equipment (mp_equipment). Players have the game's usual gear there.");
        else out.push_back({name, changed.dump()});
        std::vector<std::string> cut;
        if (name == "mp_weapon_settings") weapons_out_of_limits(changed, name, cut);
        for (const std::string& c : cut) left_out.push_back("A server keeps weapons within limits: " + c + ".");
    }
    if (lost != 0) left_out.push_back("A server can't take along " + counted(lost, " settings file", " settings files") + " of this map. It plays by the game's own values there.");
    return out;
}

ServerSteps parse_server_steps(std::string_view tsv) {
    ServerSteps out;
    while (!tsv.empty()) {
        std::string_view line = tsv.substr(0, tsv.find('\n'));
        tsv.remove_prefix(std::min(tsv.size(), line.size() + 1));
        if (line.ends_with('\r')) line.remove_suffix(1);
        if (line.empty() || line.starts_with('#')) continue;
        std::array<std::string_view, 4> cell{};
        for (std::string_view& c : cell) {
            c = line.substr(0, line.find('\t'));
            line.remove_prefix(std::min(line.size(), c.size() + 1));
        }
        if (cell[0] != out.version) out = {std::string(cell[0]), {}, {}};
        out.steps.emplace(cell[1]);   // a program names a step it asks for a value without the output
        if (cell[2].empty()) continue;
        const std::string answer = std::string(cell[1]) + "." + std::string(cell[2]);
        out.steps.insert(answer);
        if (cell[3] == "*") out.unanswered.insert(answer);
    }
    return out;
}

std::vector<u32> server_sends_to(const script::ServerScript& sender, const script::ServerScript& receiver, const script::NodeCatalog& catalog, const script::ServerContext& context) {
    script::ServerContext alone;
    alone.objects = context.objects;
    const std::set<u64> heard = script::server_context(std::span(&receiver, 1), catalog, std::move(alone)).events;
    if (heard.empty()) return {};
    script::ServerContext with = context;   // the server half keeps a send only if somebody waits for it
    with.events.insert(heard.begin(), heard.end());
    const Result<script::ServerProgram> half = script::server_program(*sender.graph, catalog, with, sender.script);
    const std::optional<Json>           program = half.has_value() ? Json::parse(half.value().json) : std::nullopt;
    if (!program) return {};
    std::vector<u32> out;
    for (const Json& step : (*program)["steps"].items()) {
        const std::string what = step["do"].as_string();
        if (what != "SendEventNode" && what != "SendEventGlobalNode") continue;
        u64               event{};
        const std::string name = step["in"]["name"]["s"].as_string();
        if (std::from_chars(name.data(), name.data() + name.size(), event, 16).ec != std::errc{} || !heard.contains(event)) continue;
        u32 id{};
        const std::string text = step["id"].as_string();
        if (std::from_chars(text.data(), text.data() + text.size(), id, 16).ec == std::errc{}) out.push_back(id);
    }
    return out;
}

ServerFile write_server_file(const ServerFileRequest& request, const fs::path& folder, const std::atomic<bool>& cancel, std::atomic<float>* share) {
    ServerFile out;
    if (request.levels.empty()) {
        out.why = "The export has no level.";
        return out;
    }
    const fs::path    path = server_file_path(request, folder);
    const std::string stuck = set_old_server_files_aside(request, folder);
    Export            made(request, cancel, share);
    std::string       text;
    try {
        text = made.run();
    } catch (const std::exception& e) {   // the map file is written already and stays good
        made.why = std::string("The editor stopped on its own mistake (") + e.what() + ").";
    }
    out.notes = std::move(made.notes);
    out.game_notes = std::move(made.game_notes);
    out.about_players = made.about_players;
    if (cancel) out.why = "The export was stopped before this file was written.";
    else if (text.empty()) out.why = made.why;
    else if (!write_whole(path, text)) out.why = "Windows didn't let the editor write " + path_utf8(path) + ". Check that the disk has room and that no program uses the file.";
    else out.path = path;
    for (const fs::path& place : server_file_places(request, folder)) {
        std::error_code ec;
        const fs::path  old = set_aside(place);
        if (!out.path.empty()) fs::remove(old, ec);
        else if (fs::exists(old, ec)) out.why += " The file of an earlier export doesn't fit this map, so it is now called " + path_utf8(old.filename()) + ".";
    }
    if (!stuck.empty()) out.notes.push_back({stuck});
    return out;
}

}  // namespace echo::ui
