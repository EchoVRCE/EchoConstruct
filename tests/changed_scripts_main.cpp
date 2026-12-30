// changed_scripts_tests <corpus> <level_names.json> <scratch>
//
// Every kind of change a map can make to the game's scripts, on the lobby under a new name: each changed script goes into
// the PC map as a program that holds the change, the file holds no DLL, and the opened file exports the same programs again.
#include <echo/codecs/ui_canvas.hpp>
#include <echo/codecs/ui_canvas_add.hpp>
#include <echo/distribution/map_file_reader.hpp>
#include <echo/distribution/stock_index.hpp>
#include <echo/document-model/command_stack.hpp>
#include <echo/foundation/hex_key.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/persistence/canvas_edits.hpp>
#include <echo/persistence/project.hpp>
#include <echo/scripting/client_program.hpp>
#include <echo/scripting/data_edges.hpp>
#include <echo/scripting/lift.hpp>
#include <echo/scripting/screen_buttons.hpp>
#include <echo/scripting/script_const_export.hpp>
#include <echo/scripting/script_module.hpp>
#include <echo/scripting/script_rekey.hpp>
#include <echo/scripting/stock_edits.hpp>
#include <ui/controller.hpp>
#include <ui/map_builder.hpp>
#include <ui/map_file_open.hpp>
#include <ui/map_programs.hpp>
#include <ui/preflight.hpp>
#include <ui/server_file.hpp>
#include <ui/stock_lift_service.hpp>
#include <ui/stock_scripts.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <string>

using namespace echo;
namespace fs = std::filesystem;

namespace {

constexpr const char* kLevel = "mpl_lobby_b2";
constexpr const char* kMap = "changed_lobby";
constexpr u32         kNewValue = std::bit_cast<u32>(7.25f);

int g_failed = 0;

bool check(bool ok, const std::string& what) {
    if (!ok) ++g_failed;
    std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what.c_str());
    return ok;
}

template <class T>
std::string why(const T& r) { return r.diagnostics().empty() ? std::string() : " (" + r.diagnostics().front().code + ": " + r.diagnostics().front().message + ")"; }

u64 hash_of(std::string_view name) { return static_cast<u64>(rad_hash(name)); }

std::vector<u8> read_file(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

template <class T>
bool holds(std::span<const u8> bytes, T value) {
    std::array<u8, sizeof value> wanted{};
    std::memcpy(wanted.data(), &value, sizeof value);
    return !std::ranges::search(bytes, wanted).empty();
}

struct StockScript {
    u64                                  asset{};
    script::ScriptModule                 module;
    std::vector<script::LiftedExitEntry> exits;
};

std::optional<StockScript> stock_script(const fs::path& corpus, u64 asset) {
    auto module = script::ScriptModule::open(read_file(corpus / "StreamingScriptWin10" / foundation::HexKey(asset, foundation::kStemBin)), "stock");
    if (!module.has_value()) return std::nullopt;
    script::LiftFacts facts;
    facts.asset = script::hex64(asset);
    if (!script::lift_next_node(module.value(), facts).ok()) return std::nullopt;
    return StockScript{asset, std::move(module.value()), std::move(facts.exit_table)};
}

std::optional<script::ClientProgram> program_of(std::span<const u8> bytes) {
    auto read = script::read_client_program({reinterpret_cast<const char*>(bytes.data()), bytes.size()});
    return read.has_value() ? std::optional(std::move(read.value())) : std::nullopt;
}

// Where the exit (node, pin) goes; 0 when it ends, also at an exit stub.
u64 goes_to(const script::ClientProgram& p, u64 node, u64 pin) {
    for (const auto& e : p.exits)
        if (const u64 to = p.steps[e.to].id; p.steps[e.from].id == node && e.pin == pin) return to >> 32 == 1 ? 0 : to;
    return 0;
}

// The first change of this kind whose exit the game's script keeps in its program.
std::vector<script::StockEdit> step_edit(const StockScript& s, const script::ClientProgram& stock, script::StockEditKind kind) {
    using Kind = script::StockEditKind;
    for (const script::LiftedExitEntry& row : s.exits) {
        const u64 next = goes_to(stock, row.from, row.pin_key);
        if (next == 0) continue;
        std::vector<u64> targets{0};
        if (kind == Kind::Rewire) {
            targets.clear();
            for (const auto& e : stock.exits)
                if (const u64 other = stock.steps[e.to].id; other != next && other != row.from && other >> 32 != 1) targets.push_back(other);
        }
        for (const u64 to : targets) {
            std::vector<script::StockEdit> edits{{kind, next, 0, 0}};
            if (kind != Kind::DeleteNode) {
                // The game's table has a wire twice, by the exit's number and by its name; the editor changes both.
                edits = {{kind, row.from, row.pin_key, to}};
                for (const script::LiftedExitEntry& twin : s.exits)
                    if (twin.from == row.from && twin.to == row.to && twin.pin_key != row.pin_key) edits.push_back({kind, twin.from, twin.pin_key, to});
                if (edits.size() != 2) continue;
            }
            if (script::export_stock_edits(s.module, s.exits, edits).has_value()) return edits;
        }
    }
    return {};
}

bool made(const script::ClientProgram& p, const script::StockEdit& e) {
    using Kind = script::StockEditKind;
    if (e.kind == Kind::DisableBranch) return goes_to(p, e.node, e.pin_key) == 0;
    if (e.kind == Kind::Rewire) return goes_to(p, e.node, e.pin_key) == e.to;
    return std::ranges::none_of(p.exits, [&](const auto& exit) { return p.steps[exit.to].id == e.node; });
}

std::optional<model::ScriptConstEdit> value_edit(const StockScript& s) {
    const script::LiftFacts facts = script::lift_constants(s.module);
    for (const script::LiftedConstant& c : facts.constants) {
        const float was = std::bit_cast<float>(static_cast<u32>(c.bits));
        if (c.is_rdata || c.bits > 0xffffffffu || !(was > 0.01f && was < 10000.0f)) continue;   // a number with a point
        auto edit = script::script_const_edit(facts, s.asset, c.dst_node, c.dst_port, kNewValue);
        if (edit.has_value()) return edit.value();
    }
    return std::nullopt;
}

struct Button {
    ActorId screen{};
    u64     canvas{};
    u32     prim{};
    u64     name{};
    u64     source{};   // the first script that answers it
};

std::vector<Button> pressable_buttons(const model::Document& doc, const fs::path& corpus) {
    const std::vector<u64> assets = script::script_assets(doc);
    std::vector<Button>    out;
    std::set<u64>          seen;
    for (const model::Actor& actor : doc.actors) {
        const u64 canvas = persist::actor_shown_canvas(actor);
        if (canvas == 0 || !seen.insert(canvas).second) continue;
        const auto decoded = codecs::decode_ui_canvas(read_file(corpus / "CUICanvasResourceWin10" / foundation::HexKey(canvas, foundation::kStemBin)));
        if (!decoded.has_value()) continue;
        for (const codecs::UiBehaviour& b : decoded.value().behaviours) {
            const u64 name = decoded.value().prims.at(b.prim).name;
            if (!seen.insert(name).second) continue;
            const auto branches = script::stock_button_branches(corpus, assets, name);
            if (branches.has_value() && !branches.value().empty()) out.push_back({actor.id, canvas, b.prim, name, branches.value().front().asset});
        }
    }
    return out;
}

// The document with the button's edit, when the screen and the script both take it.
std::optional<model::Document> with_button(const model::Document& doc, const fs::path& corpus, const Button& b, u64 element, const char* path, std::vector<u8> value) {
    auto command = persist::author_actor_canvas_edits(doc, b.screen, {{element, path, std::move(value)}}, "button");
    if (!command.has_value()) return std::nullopt;
    model::Document      changed = doc;
    model::CommandStack  stack(changed);
    stack.apply(std::move(command.value().command));
    std::vector<script::ShippedScript> shipped;
    const auto actions = script::apply_button_actions(changed, corpus, kMap, shipped);
    const auto copies = script::button_copy_scripts(changed, corpus, kMap, shipped);
    if (!actions.has_value() || !copies.has_value()) return std::nullopt;
    return changed;
}

// A muted or copied button of a script with rewired steps: both are in what ships.
void both_edits_ship(const fs::path& corpus, const model::Document& doc, u64 source) {
    std::vector<script::ShippedScript> shipped;
    const auto steps = script::ship_stock_graph_edits(doc, corpus, kMap, shipped);
    const auto before = std::ranges::find(shipped, source, &script::ShippedScript::source_asset);
    if (!check(steps.has_value() && before != shipped.end(), "the script with the buttons has rewired steps" + why(steps))) return;
    const std::size_t rewired = before->dll.size();
    const auto        actions = script::apply_button_actions(doc, corpus, kMap, shipped);
    const auto        after = std::ranges::find(shipped, source, &script::ShippedScript::source_asset);
    check(actions.has_value() && after != shipped.end() && after->dll.size() == rewired, "a muted button keeps the script's rewired steps");
    const auto copies = script::button_copy_scripts(doc, corpus, kMap, shipped);
    bool       kept = copies.has_value() && !copies.value().empty();
    for (const auto* list : {&actions, &copies})
        if (list->has_value())
            for (const script::ButtonCopyScript& c : list->value()) kept = kept && (c.source_asset != source || c.dll.size() == rewired);
    check(kept, "a copied button keeps them too");
}

const CompiledScript* script_from(const ui::BuiltMap& built, u64 source) {
    const auto at = std::ranges::find_if(built.scripts, [&](const CompiledScript& s) { return s.origin.source_asset == source; });
    return at == built.scripts.end() ? nullptr : &*at;
}

bool only_data(const ui::BuiltMap& built) {
    return !built.map.scripts.empty() && std::ranges::all_of(built.map.scripts, [](const dist::MapScript& s) { return s.game_script != 0 || !s.program.empty(); });
}

std::vector<std::vector<u8>> programs_in(const ui::BuiltMap& built) {
    std::vector<std::vector<u8>> out;
    for (const CompiledScript& s : built.scripts)
        if (!s.program.empty()) out.push_back(s.program);
    std::ranges::sort(out);
    return out;
}

bool refused_as_old(const Result<ui::BuiltMap>& built) {
    return !built.has_value() && std::ranges::any_of(built.diagnostics(), [](const Diagnostic& d) { return d.code == "SCR.OLD.DLL"; });
}

}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc != 4) return std::printf("usage: changed_scripts_tests <corpus> <level_names.json> <scratch>\n"), 2;
    const fs::path corpus = argv[1], scratch = argv[3];
    fs::create_directories(scratch);
    _wputenv_s(L"ECHO_APP_DATA", (fs::absolute(scratch) / "app_data").c_str());   // opened maps are unpacked there

    if (auto levels = persist::read_level_roster(fs::path(ECHO_SOURCE_DIR) / "registry" / "level_roster.tsv"); levels.has_value())
        persist::install_level_roster(std::move(levels.value()));

    ui::EditorController c;
    (void)c.session().add_level_roster(argv[2]);
    c.session().set_corpus(corpus);
    if (const Status opened = c.open_stock_level(corpus, kLevel); !check(opened.ok(), "the lobby opens" + why(opened))) return 1;
    const model::Document original = c.document();

    model::Document                                doc = original;
    const std::vector<Button>                      buttons = pressable_buttons(doc, corpus);
    std::printf("      %zu buttons the lobby's scripts answer\n", buttons.size());
    if (!check(!buttons.empty(), "the lobby has buttons")) return 1;

    // The script with most buttons takes a muted, a redirected and a copied one, and rewired steps on top.
    std::map<u64, std::size_t> answered;
    for (const Button& b : buttons) ++answered[b.source];
    const u64 busy = std::ranges::max_element(answered, {}, [](const auto& e) { return e.second; })->first;

    constexpr u64 kSent = 0x6563686f5f746573ull;
    const u64     copy_name = hash_of("changed_scripts_copy");
    std::optional<Button> muted, redirected, replaced;
    bool                  copied = false;
    std::ptrdiff_t        tried = 0;
    for (const Button& b : buttons) {
        using Action = codecs::ButtonActionKind;
        const auto act = [&](std::optional<Button>& slot, codecs::ButtonAction action) {
            auto with = with_button(doc, corpus, b, b.name, codecs::kButtonActionPath.data(), codecs::encode_button_action(action));
            if (with) doc = std::move(*with), slot = b;
            return with.has_value();
        };
        if (!muted && b.source == busy && act(muted, {Action::Disable, 0, 0})) continue;
        if (!redirected) {
            const auto s = stock_script(corpus, b.source);
            const auto events = s ? script::button_sent_events(s->module) : std::vector<u64>{};
            if (!events.empty() && act(redirected, {Action::Redirect, events.front(), kSent})) continue;
        }
        if (!replaced && muted) {
            // Another script's button; each try takes the next one.
            const auto next = std::find_if(buttons.begin() + tried, buttons.end(), [&](const Button& o) { return o.name != b.name && o.source != b.source; });
            tried = next == buttons.end() ? 0 : next - buttons.begin() + 1;
            if (next != buttons.end() && act(replaced, {Action::Replace, next->name, 0})) continue;
        }
        if (!copied && b.source == busy) {
            codecs::CanvasElementAdd add;
            const auto canvas = codecs::decode_ui_canvas(read_file(corpus / "CUICanvasResourceWin10" / foundation::HexKey(b.canvas, foundation::kStemBin)));
            add.kind = canvas.value().prims[b.prim].type;
            add.donor_canvas = b.canvas;
            add.donor_prim = b.prim;
            std::ranges::copy(canvas.value().prims[b.prim].rect, add.rect.begin());
            add.button = true;
            if (auto with = with_button(doc, corpus, b, copy_name, codecs::kCanvasAddPath.data(), codecs::encode_element_add(add))) doc = std::move(*with), copied = true;
        }
    }
    check(muted && redirected && replaced && copied, "buttons are muted, redirected, replaced and copied: " + std::to_string(muted.has_value()) +
                                                         std::to_string(redirected.has_value()) + std::to_string(replaced.has_value()) + std::to_string(copied));

    // Steps and values: the busy script first, then others, one kind each.
    std::map<u64, std::vector<script::StockEdit>> steps;
    std::optional<u64>                            valued;
    std::vector<script::StockEditKind>            kinds{script::StockEditKind::Rewire, script::StockEditKind::DisableBranch, script::StockEditKind::DeleteNode};
    std::vector<u64>                              assets = script::script_assets(doc);
    std::ranges::stable_partition(assets, [&](u64 a) { return a == busy; });
    for (const u64 asset : assets) {
        const auto s = stock_script(corpus, asset);
        if (!s || (kinds.empty() && valued)) continue;
        const auto unchanged = ui::changed_script_program(original, corpus, asset, s->module.dll());
        const auto stock = unchanged.has_value() ? program_of(unchanged.value()) : std::nullopt;
        if (!stock) continue;
        if (!valued && !holds(unchanged.value(), kNewValue)) {
            if (const auto edit = value_edit(*s)) {
                doc.script_const_edits.push_back(*edit);
                valued = asset;
            }
        }
        if (kinds.empty()) continue;
        const auto edits = step_edit(*s, *stock, kinds.front());
        if (edits.empty()) continue;
        steps[asset] = edits;
        doc.stock_graph_edits.push_back({asset, script::stored_stock_edits(edits)});
        kinds.erase(kinds.begin());
    }
    const auto by_asset = [](const auto& edit) { return edit.asset; };
    std::ranges::sort(doc.stock_graph_edits, {}, by_asset);
    std::ranges::stable_sort(doc.script_const_edits, {}, by_asset);
    check(kinds.empty() && valued && steps.contains(busy), "steps are rewired, cut and deleted, and a value changed");

    both_edits_ship(corpus, doc, busy);

    ui::ExportSnapshot snapshot = ui::snapshot_for_export(c.session());
    snapshot.document = doc;
    ui::ExportOptions options;
    options.map_name = kMap;
    options.level_renames = ui::stock_copy_renames(kLevel, kMap);
    const Result<ui::BuiltMap> built = ui::build_map_file(snapshot, options, "test");
    if (!check(built.has_value(), "the PC map builds with every kind of change" + why(built))) return 1;
    check(only_data(built.value()), "each of its scripts is the game's own by name, or a program");

    const auto program = [&](u64 source) -> std::span<const u8> {
        const CompiledScript* s = script_from(built.value(), source);
        return s != nullptr ? std::span<const u8>(s->program) : std::span<const u8>();
    };
    for (const auto& [asset, edits] : steps) {
        const auto p = program_of(program(asset));
        check(p && made(*p, edits.front()), "the changed step is in the program of " + ui::script_display_name(asset));
    }
    check(valued && holds(program(*valued), kNewValue), "the new value is in the program");
    check(muted && holds(program(muted->source), script::kMutedButton), "the muted button is in the program");
    const auto copy_with = [&](u64 name) {
        return std::ranges::any_of(built.value().scripts, [&](const CompiledScript& s) { return s.graph.starts_with("button/") && holds(std::span<const u8>(s.program), name); });
    };
    check(copy_with(kSent) && copied && copy_with(copy_name) && replaced && copy_with(replaced->name), "the redirected, copied and replaced buttons have programs of their own");

    // The server file reads the changes from the project, so it is the same as with compiled scripts.
    {
        ui::ExportOptions compiled = options;
        compiled.compiled_scripts = true;
        const Result<ui::BuiltMap> dlls = ui::build_map_file(snapshot, compiled, "test");
        std::vector<std::string>   files;
        if (check(dlls.has_value(), "the same map builds for the Quest half" + why(dlls)))
            for (const ui::BuiltMap* map : {&built.value(), &dlls.value()}) {
                ui::ServerFileRequest request;
                request.corpus = corpus;
                request.gametype = "echo_arena";
                request.levels.push_back(ui::server_level(*map, snapshot, kMap));
                const fs::path folder = scratch / ("server" + std::to_string(files.size()));
                fs::create_directories(folder);
                const ui::ServerFile wrote = ui::write_server_file(request, folder, false);
                check(!wrote.path.empty(), "its server file is written " + wrote.why);
                const std::vector<u8> bytes = read_file(wrote.path);
                files.emplace_back(bytes.begin(), bytes.end());
            }
        check(files.size() == 2 && !files[0].empty() && files[0] == files[1], "the server file is byte for byte the same with programs and with compiled scripts");
    }

    // Written, opened, saved as a project and exported again.
    const fs::path registry = fs::path(ECHO_SOURCE_DIR) / "registry", file = scratch / "changed_lobby.kfclvl";
    const auto     stock = dist::StockIndex::load({}, corpus, registry);
    if (!check(stock.has_value(), "the game's files are listed" + why(stock))) return 1;
    if (const Status wrote = dist::write_map_file(built.value().map, stock.value(), file); !check(wrote.ok(), "the map file is written" + why(wrote))) return 1;
    const auto parts = dist::read_map_file_parts(file);
    check(parts.has_value() && parts.value().scripts.empty() && parts.value().programs.size() == programs_in(built.value()).size(), "it holds the programs and no DLL");

    const fs::path project = scratch / "changed_lobby.emk2";
    Status         saved;
    {   // closed again before the project opens: both answer for the same game files
        ui::EditorController opened;
        (void)opened.session().add_level_roster(argv[2]);
        opened.session().set_corpus(corpus);
        if (const Status ok = ui::open_map_file(opened, file, corpus); !check(ok.ok(), "the map file opens" + why(ok))) return 1;
        saved = opened.save_project(project);
    }
    ui::EditorController again;
    (void)again.session().add_level_roster(argv[2]);
    again.session().set_corpus(corpus);
    const Status loaded = saved.ok() ? again.open_project(project) : saved;
    if (!check(loaded.ok(), "it is saved as a project and opened" + why(loaded))) return 1;
    const auto export_again = [&] { return ui::build_map_file(ui::snapshot_for_export(again.session()), options, "test"); };
    {
        const Result<ui::BuiltMap> second = export_again();
        check(second.has_value() && only_data(second.value()) && programs_in(second.value()) == programs_in(built.value()),
              "the project exports the same programs again" + why(second));
    }

    // One of its scripts as an older EchoConstruct left it: a DLL. Export names it, the button removes it, undo brings it back.
    const fs::path files = again.session().quest_stage();
    const auto     running = script::script_assets(again.document());
    const auto     old = std::ranges::find_if(running, [&](u64 a) { return fs::exists(ui::opened_program_path(files, a)); });
    if (check(old != running.end(), "an opened program lies in the project's files")) {
        fs::remove(ui::opened_program_path(files, *old));
        fs::remove(ui::opened_source_path(files, *old));   // an older map doesn't say which script its DLL was made from
        const auto script_of_the_game = stock_script(corpus, busy);
        std::vector<u8> dll(script_of_the_game->module.dll().begin(), script_of_the_game->module.dll().end());
        dll[0x4e] ^= 1;   // in the DOS text, so that it isn't the game's own file
        std::ofstream(script::carried_script_path(files, *old), std::ios::binary).write(reinterpret_cast<const char*>(dll.data()), static_cast<std::streamsize>(dll.size()));
        const Result<ui::BuiltMap> with_dll = export_again();
        check(refused_as_old(with_dll), "a map with a DLL of its own is not exported" + why(with_dll));
        ui::PreflightFinding finding;
        finding.code = "SCR.OLD.DLL";
        finding.fix = ui::PreflightFix::RemoveOldScripts;
        const Status removed = ui::apply_fix(again, finding, {});
        check(removed.ok() && export_again().has_value(), "with the old script removed it is" + why(removed));
        check(again.undo() && refused_as_old(export_again()), "one undo brings the script back");
    }
    std::printf("%d failed\n", g_failed);
    return g_failed == 0 ? 0 : 1;
}
