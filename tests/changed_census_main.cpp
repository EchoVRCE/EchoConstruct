// changed_census_tests <corpus> <scratch> [only <script id in hex>...]
//
// Each kind of change the editor offers for a game script, made in every script that has a place for it: the changed
// script has to become a program that holds the change. Leaves <scratch>/changed_census.tsv, one row per change.
#include <echo/document-model/document.hpp>
#include <echo/foundation/hex_key.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/scripting/client_program.hpp>
#include <echo/scripting/lift.hpp>
#include <echo/scripting/screen_buttons.hpp>
#include <echo/scripting/script_const_export.hpp>
#include <echo/scripting/script_module.hpp>
#include <echo/scripting/script_rekey.hpp>
#include <echo/scripting/stock_structure.hpp>
#include <echo/scripting/view_graph.hpp>
#include <ui/map_programs.hpp>
#include <ui/stock_scripts.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>

using namespace echo;
namespace fs = std::filesystem;
using Kind = script::StockEditKind;
using Edits = std::vector<script::StockEdit>;

namespace {

constexpr u64 kNumberedPins = 0x10000;   // below: the exit's number; above: its name
constexpr u64 kNewName = 0x6563686f5f746573ull;
constexpr u32 kNewValue = std::bit_cast<u32>(7.25f);

struct Row {
    u64         asset{};
    std::string kind, change, why;   // `why` is empty when the program holds the change
};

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

template <class T>
std::string why(const T& r) { return r.diagnostics().front().message; }

bool is_stub(u64 node) { return node >> 32 == 1; }

bool reaches(std::span<const script::LiftedExitEntry> rows, u64 from, u64 to) {
    std::vector<u64> open{from};
    std::set<u64>    seen{from};
    while (!open.empty()) {
        const u64 at = open.back();
        open.pop_back();
        if (at == to) return true;
        for (const auto& e : rows)
            if (e.from == at && seen.insert(e.to).second) open.push_back(e.to);
    }
    return false;
}

// The same edit on both rows of a wire, as the canvas makes it.
std::optional<Edits> exit_edit(const script::StockStructure& s, Kind kind, const script::LiftedExitEntry& numbered, u64 to) {
    std::vector<u64> names;
    for (const auto& e : s.stock)
        if (e.from == numbered.from && e.to == numbered.to && e.pin_key >= kNumberedPins) names.push_back(e.pin_key);
    if (names.size() != 1) return std::nullopt;   // two exits to one step: the numbers don't say which name is whose
    Edits made;
    for (const u64 pin : {numbered.pin_key, names.front()}) {
        auto next = script::add_stock_edit(s, made, {kind, numbered.from, pin, to});
        if (!next.has_value()) return std::nullopt;
        made = std::move(next.value());
    }
    return made;
}

// Empty when every exit of the program's steps leads where the edited table says; an exit stub ends the thread.
std::string wrong_exit(const script::ClientProgram& p, std::span<const script::LiftedExitEntry> table) {
    const auto step = [](u64 id) { return is_stub(id) ? 0 : id; };
    std::map<std::pair<u64, u64>, u64> goes, wanted;
    std::set<u64>                      steps;
    for (const auto& s : p.steps) steps.insert(s.id);
    for (const auto& e : p.exits) goes[{p.steps[e.from].id, e.pin}] = step(p.steps[e.to].id);
    for (const auto& e : table)
        if (steps.contains(e.from)) wanted[{e.from, e.pin_key}] = step(e.to);
    const auto differs = [](const auto& all, const auto& from) -> std::string {
        for (const auto& [exit, to] : all) {
            const auto at = from.find(exit);
            const u64  other = at == from.end() ? 0 : at->second;
            if (other != to && !is_stub(exit.first))
                return "wrong exit: " + script::hex64(exit.first) + " pin " + script::hex64(exit.second) + ", " + script::hex64(to) + " and " + script::hex64(other);
        }
        return {};
    };
    const std::string first = differs(goes, wanted);
    return first.empty() ? differs(wanted, goes) : first;
}

std::optional<script::ClientProgram> program_of(std::span<const u8> bytes) {
    auto read = script::read_client_program({reinterpret_cast<const char*>(bytes.data()), bytes.size()});
    return read.has_value() ? std::optional(std::move(read.value())) : std::nullopt;
}

struct Census {
    fs::path               corpus;
    script::NodeClassTable classes;
    std::mutex             lock;
    std::vector<Row>       rows;

    void add(u64 asset, std::string kind, std::string change, std::string reason) {
        const std::scoped_lock held(lock);
        rows.push_back({asset, std::move(kind), std::move(change), std::move(reason)});
    }

    void steps(u64 asset, const script::StockStructure& s, const std::string& kind, const Edits& edits) {
        const auto patch = script::export_stock_edits(*s.module, s.stock, edits);
        if (!patch.has_value()) return;   // the editor never exported it
        model::Document doc;
        doc.stock_graph_edits.push_back({asset, script::stored_stock_edits(edits)});
        const std::string change = script::hex64(edits.front().node) + " " + script::hex64(edits.front().pin_key) + " " + script::hex64(edits.front().to);
        const auto        made = ui::changed_script_program(doc, corpus, asset, patch.value().image);
        if (!made.has_value()) return add(asset, kind, change, why(made));
        const auto p = program_of(made.value());
        add(asset, kind, change, p ? wrong_exit(*p, script::apply_stock_edits(s.stock, edits).value()) : "the program does not read back");
    }

    void step_changes(u64 asset, const script::StockStructure& s) {
        std::vector<script::LiftedExitEntry> wires;
        std::vector<u64>                     targets;
        for (const auto& e : s.stock) {
            if (is_stub(e.to)) continue;
            if (e.pin_key < kNumberedPins) wires.push_back(e);
            if (std::ranges::find(targets, e.to) == targets.end()) targets.push_back(e.to);
        }
        // The first, the middle and the last place that takes the change.
        const auto thrice = [&](const std::string& kind, std::size_t count, const auto& edits_at) {
            std::set<std::size_t> done;
            for (const std::size_t from : {std::size_t{0}, count / 2, count - 1})
                for (std::size_t i = from; i < count; ++i)
                    if (const std::optional<Edits> edits = edits_at(i)) {
                        if (done.insert(i).second) steps(asset, s, kind, *edits);
                        break;
                    }
        };
        const auto on_node = [&](Kind kind) {
            return [&, kind](std::size_t i) -> std::optional<Edits> {
                auto made = script::add_stock_edit(s, {}, {kind, targets[i], 0, 0});
                return made.has_value() ? std::optional(std::move(made.value())) : std::nullopt;
            };
        };
        if (!wires.empty()) {
            thrice("cut", wires.size(), [&](std::size_t i) { return exit_edit(s, Kind::DisableBranch, wires[i], 0); });
            thrice("rewire", wires.size(), [&](std::size_t i) -> std::optional<Edits> {
                // Not into a loop: one without a wait would hang the game, and is refused for that.
                for (std::size_t k = 1; k < targets.size(); ++k)
                    if (const u64 to = targets[(i * 7 + k) % targets.size()]; to != wires[i].to && !reaches(s.stock, to, wires[i].from))
                        return exit_edit(s, Kind::Rewire, wires[i], to);
                return std::nullopt;
            });
        }
        if (!targets.empty()) {
            thrice("skip", targets.size(), on_node(Kind::Bypass));
            thrice("delete", targets.size(), on_node(Kind::DeleteNode));
        }
    }

    template <class T>
    void bytes(u64 asset, const std::string& kind, const std::string& change, std::span<const u8> dll, T wanted) {
        const auto made = ui::changed_script_program({}, corpus, asset, dll);
        add(asset, kind, change, !made.has_value() ? why(made) : holds(std::span<const u8>(made.value()), wanted) ? "" : "the change is not in the program");
    }

    void value_change(u64 asset, const script::ScriptModule& m) {
        const script::LiftFacts facts = script::lift_constants(m);
        for (const script::LiftedConstant& c : facts.constants) {
            const float was = std::bit_cast<float>(static_cast<u32>(c.bits));
            if (c.is_rdata || c.bits > 0xffffffffu || !(was > 0.01f && was < 10000.0f)) continue;   // a number with a point
            const auto edit = script::script_const_edit(facts, asset, c.dst_node, c.dst_port, kNewValue);
            if (!edit.has_value()) continue;
            std::vector<script::ShippedScript> shipped;
            const std::array                   edits{edit.value()};
            const std::array                   running{asset};
            if (!script::apply_script_const_edits(edits, running, corpus, "census", shipped).ok()) continue;
            return bytes(asset, "value", c.dst_node + "." + c.dst_port, shipped.front().dll, kNewValue);
        }
    }

    // A script that names its level, of a map with a new name.
    void level_change(u64 asset, const script::ScriptModule& m) {
        for (const char* level : {"mpl_combat_dyson", "mpl_combat_fission", "mpl_combat_gauss", "mpl_combat_combustion", "mpl_arena_a", "mpl_lobby_b2"}) {
            const u64  hash = static_cast<u64>(rad_hash(level));
            const auto scan = script::scan_level_hash(m.dll(), hash, "stock");
            if (!scan.has_value() || scan.value().immediates.empty() || !scan.value().elsewhere.empty()) continue;
            std::vector<u8> dll(m.dll().begin(), m.dll().end());
            for (const std::size_t at : scan.value().immediates) std::memcpy(dll.data() + at, &kNewName, sizeof kNewName);
            return bytes(asset, "level name", level, dll, kNewName);
        }
    }

    void button_changes(u64 asset, const script::ScriptModule& m) {
        std::set<u64> names;
        for (const script::FlowListener& l : script::lift_flow_facts(m).listeners)
            if (l.gate == "shouldexecute" && !script::button_state_name(l.event).empty())
                for (const u64 name : script::gate_element_names(m, l.gate_node.value_or(l.node))) names.insert(name);
        bool muted = false, copied = false;
        for (const u64 name : names) {
            if (!muted)
                if (const auto dll = script::mute_button(m, name); dll.has_value()) {
                    muted = true;
                    bytes(asset, "mute button", script::hex64(name), dll.value(), script::kMutedButton);
                }
            if (!copied)
                if (const auto copy = script::button_script_copy(m, name, kNewName); copy.has_value()) {
                    copied = true;
                    bytes(asset, "copy button", script::hex64(name), copy.value().dll, kNewName);
                }
        }
        if (names.empty()) return;
        // A redirect renames the sent event the way a copy renames its button.
        for (const u64 event : script::button_sent_events(m))
            if (const auto dll = script::retarget_button_element({m.dll().begin(), m.dll().end()}, event, kNewName); dll.has_value())
                return bytes(asset, "redirect button", script::hex64(event), dll.value(), kNewName);
    }

    void changes_of(u64 asset) {
        const auto opened = script::open_stock_structure(corpus, asset, classes);
        if (!opened.has_value()) return add(asset, "open", "", why(opened));
        if (!opened.value().not_editable.empty()) add(asset, "open", "", "steps are read only in the editor: " + opened.value().not_editable);
        else step_changes(asset, opened.value());
        const auto m = script::ScriptModule::open(read_file(corpus / "StreamingScriptWin10" / foundation::HexKey(asset, foundation::kStemBin)), "stock");
        if (!m.has_value()) return;
        value_change(asset, m.value());
        level_change(asset, m.value());
        button_changes(asset, m.value());
    }
};

}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 3) return std::printf("usage: changed_census_tests <corpus> <scratch> [only <script id>...]\n"), 2;
    Census census;
    census.corpus = argv[1];
    const fs::path scratch = argv[2];
    fs::create_directories(scratch);

    std::vector<u64> assets;
    if (argc > 4)
        for (int i = 4; i < argc; ++i) assets.push_back(std::strtoull(argv[i], nullptr, 16));
    else
        for (const auto& file : fs::directory_iterator(census.corpus / "StreamingScriptWin10")) {
            assets.push_back(std::strtoull(file.path().stem().string().c_str(), nullptr, 16));
            if (!ui::game_has_script(assets.back())) std::printf("      %s is not in the loader's list\n", script::hex64(assets.back()).c_str());
        }

    std::atomic<std::size_t> next = 0;
    {
        std::vector<std::jthread> workers;
        for (int i = 0; i < 6; ++i)
            workers.emplace_back([&] {
                for (std::size_t at = next++; at < assets.size(); at = next++) {
                    census.changes_of(assets[at]);
                    if ((at + 1) % 100 == 0) std::printf("      %zu of %zu scripts\n", at + 1, assets.size());
                }
            });
    }

    std::ranges::sort(census.rows, {}, [](const Row& r) { return std::tie(r.kind, r.asset, r.change); });
    std::ofstream                                              out(scratch / "changed_census.tsv");
    std::map<std::string, std::pair<std::size_t, std::size_t>> counts;   // kind: made, in a program
    for (const Row& r : census.rows) {
        out << r.kind << '\t' << script::hex64(r.asset) << '\t' << r.change << '\t' << r.why << '\n';
        ++counts[r.kind].first;
        counts[r.kind].second += r.why.empty();
    }
    // Refused with a message: most start at an On Event or On Initialize, or lead to a value the step's function doesn't have.
    // Another number means that a change is lost or won: look at changed_census.tsv.
    static const std::map<std::string, std::size_t> kKnownRefusals{{"copy button", 2}, {"cut", 29}, {"delete", 33}, {"rewire", 90}, {"skip", 33}};
    bool                                            ok = true;
    std::printf("%zu scripts\n", assets.size());
    for (const auto& [kind, n] : counts) {
        if (kind == "open") {
            std::printf("      %zu scripts have no steps to change in the editor\n", n.first);
            continue;
        }
        const auto        known = kKnownRefusals.find(kind);
        const std::size_t refused = n.first - n.second, expected = known == kKnownRefusals.end() ? 0 : known->second;
        std::printf("%s  %s: %zu of %zu changes are in a program, %zu refused (%zu known)\n", refused == expected ? "PASS" : "FAIL", kind.c_str(),
                    n.second, n.first, refused, expected);
        ok &= refused == expected;
    }
    return ok && !census.rows.empty() ? 0 : 1;
}
