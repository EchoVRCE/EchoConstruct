// client_program_tests <corpus> <scratch> [<folder with more graphs> | only <script or graph>...]
//
// The examples of docs/formats/client_script.md, every script of the game and creators' graphs as program files: written,
// read back and compared. Every line the generator can write has to turn up in one of them. Leaves <scratch>/<script>.ecsp, <scratch>/creators/*.ecsp and census.tsv, the counts behind the docs.
// `only` exports just the named ones and leaves the generated text beside each file.
#include <echo/document-model/document.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/scripting/client_program.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/stock_lift.hpp>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "../loader/script-check/client_script.h"
#include "client_program_calls.hpp"
#include "client_program_graphs.hpp"
#include "client_program_lines.hpp"

namespace fs = std::filesystem;
namespace es = echo::script;
using echo::u64;
using echo::u8;

namespace {

std::string read_file(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return in ? std::string(std::istreambuf_iterator<char>(in), {}) : std::string();
}

void write_file(const fs::path& p, const std::string& bytes) {
    std::ofstream(p, std::ios::binary | std::ios::trunc).write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

using Program = es::ClientProgram;

es::ClientInstruction op(std::string_view name, std::vector<u64> args = {}, std::string bytes = {}) {
    const auto ops = es::client_ops();
    const auto at = std::ranges::find(ops, name, &es::ClientOp::name);
    return {static_cast<u8>(at - ops.begin()), std::move(args), std::move(bytes)};
}
u64 hash(const char* name) { return static_cast<u64>(echo::rad_hash(name)); }

std::vector<std::pair<std::string, Program>> examples() {
    constexpr u64 kWhole = es::kWholePart, kNone = ~u64{0};
    Program empty, count, events, function, game;

    count.threads = count.thread_data = 4;
    count.variables = {{1, hash("rounds"), false, 0, std::string("\x05\0\0\0", 4)}};
    count.steps = {{1, {op("var", {0}), op("const.i", {1}), op("i.add", {0, 1}), op("store", {0, kWhole, 2}), op("leave", {0})}}};
    count.entries = {{Program::When::Autorun, 0, 0}};

    events.threads = events.thread_data = 8;
    events.variables = {{6, hash("door"), false, 0, {}}};
    events.steps = {{1, {op("wait.event")}},
                    {2, {op("const.q", {hash("opened")}), op("var", {0}), op("const.q", {kNone}), op("send", {0, 1, 2, kNone}), op("leave", {0})}},
                    {3, {op("leave", {0})}}};
    events.exits = {{0, 0, 2}};
    events.entries = {{Program::When::Initialize, 0, 0}};
    events.listeners = {{hash("open"), 1, 1, false, false, {Program::Match::Variable, 0}, {}, {}}};
    events.waits = {{hash("opened"), 0, {}}};
    events.saved = {{Program::SavedCounter::Of::Listener, 0, Program::SavedCounter::In::Events, 0, 2}};

    function.threads = function.thread_data = 4;
    function.variables = {{2, hash("speed"), false, 0, {}}};
    function.functions = {{{hash("double")}, "double", {{2, hash("amount"), false}}, 1, 1, 0, 0}};
    function.steps = {{1, {op("call", {0}), op("var", {0}), op("arg", {0, kWhole, 0}), op("call.run"), op("result", {0, 0, kWhole}), op("store", {0, kWhole, 1}), op("leave", {0})}},
                      {2, {op("param", {0, 0}), op("f.add", {0, 0}), op("store.param", {0, 0, kWhole, 1}), op("leave", {0})}}};
    function.entries = {{Program::When::Autorun, 0, 0}};

    game.threads = game.thread_data = 4;
    game.step_types = {hash("examplestep")};
    game.expression_types = {{hash("exampleexpression"), {{hash("object"), 7, 24}, {hash("offset"), 1, 12}}}};
    game.texts = {"lamp"};
    game.curves = {{0x41f00000, 0, 0x41f00000, std::vector<echo::u32>(12)}};
    game.curves[0].keys[6] = 0x41f00000;
    game.curves[0].keys[7] = 0x3f800000;
    game.values = {{op("ask", {0}), op("const.a", {hash("lamp")}), op("in", {0, hash("object"), kWhole, 0}), op("in.bytes", {0, hash("offset"), kWhole}, std::string(12, '\0')),
                    op("ask.run", {0}), op("out", {0, hash("value")}), op("ret", {1})}};
    game.steps = {{1, {op("new", {0}), op("curve", {0}), op("set", {hash("brightness"), kWhole, 0}), op("value", {0}), op("set", {hash("distance"), kWhole, 1}),
                       op("set.text", {hash("label"), 0}), op("run.clip"), op("leave.past", {0}), op("leave", {kNone})}},
                  {2, {op("spawn", {0, 0, 1}), op("spawn.run")}}};
    game.clips = {{0, 0, 1000000, 1000000}};
    game.entries = {{Program::When::Autorun, 0, 1}};
    return {{"empty", empty}, {"count", count}, {"events", events}, {"function", function}, {"game", game}};
}

std::string hex(const std::string& bytes) {
    std::string s;
    for (const char c : bytes) s += "0123456789abcdef"[static_cast<u8>(c) >> 4], s += "0123456789abcdef"[static_cast<u8>(c) & 15];
    return s;
}

// The host's header numbers the instructions; the examples' bytes stand in the docs.
int check_shared_files(const fs::path& src, const fs::path& scratch) {
    int failures = 0;
    constexpr es::ClientOp header[] = {
#define OP(id, name, result, operands, where) {name, result, operands, where},
        CLIENT_SCRIPT_OPS(OP)
#undef OP
    };
    const auto same = [](const es::ClientOp& a, const es::ClientOp& b) { return a.name == b.name && a.result == b.result && a.operands == b.operands && a.where == b.where; };
    if (!std::ranges::equal(header, es::client_ops(), same)) std::printf("FAIL  loader/script-check/client_script.h has other instructions\n"), ++failures;
    std::string text;
    for (const auto& [name, program] : examples()) {
        const auto bytes = es::write_client_program(program);
        const auto again = es::read_client_program(bytes.has_value() ? bytes.value() : std::string());
        if (!again.has_value() || again.value() != program) {
            std::printf("FAIL  example %s\n", name.c_str()), ++failures;
            continue;
        }
        text += name + "\t" + hex(bytes.value()) + "\n";
        for (std::size_t n = 0; n < bytes.value().size(); ++n)
            if (es::read_client_program(std::string_view(bytes.value()).substr(0, n)).has_value()) std::printf("FAIL  example %s cut to %zu bytes is read\n", name.c_str(), n), ++failures;
    }
    write_file(scratch / "client_script_examples.txt", text);
    std::string kept = read_file(src / "docs" / "formats" / "client_script_examples.txt");
    std::erase(kept, '\r');
    if (kept != text) std::printf("FAIL  docs/formats/client_script_examples.txt differs from the examples\n"), ++failures;
    return failures;
}

struct Census {
    std::map<std::string, std::pair<u64, u64>> uses;   // instruction or table -> how many, in how many scripts
    std::map<std::string, u64>                 most;   // the most of it in one script

    void add(const es::ClientProgram& p, u64 file_size) {
        std::map<std::string, u64> here;
        std::size_t longest_step = 0, longest_value = 0, name_count = 0;
        const auto code = [&](const es::ClientCode& c) {
            for (const auto& i : c) ++here["op " + std::string(es::client_ops()[i.op].name)];
        };
        for (const auto& c : p.values) code(c), longest_value = std::max(longest_value, c.size());
        for (const auto& s : p.steps) code(s.code), longest_step = std::max(longest_step, s.code.size());
        for (const auto& l : p.name_lists) name_count += l.names.size();
        here["threads"] = p.threads;
        here["thread data"] = p.thread_data;
        here["step types"] = p.step_types.size();
        here["expression types"] = p.expression_types.size();
        here["texts"] = p.texts.size();
        here["name lists"] = p.name_lists.size();
        here["names"] = name_count;
        here["variables"] = p.variables.size();
        here["functions"] = p.functions.size();
        here["curves"] = p.curves.size();
        here["values"] = p.values.size();
        here["steps"] = p.steps.size();
        here["exits"] = p.exits.size();
        here["clips"] = p.clips.size();
        here["entries"] = p.entries.size();
        here["listeners"] = p.listeners.size();
        here["waits"] = p.waits.size();
        here["watches"] = p.watches.size();
        here["saved"] = p.saved.size();
        for (const auto& v : p.variables) ++here["kind " + std::string(es::client_kinds()[v.kind].name)];
        for (const auto& [name, count] : here) {
            if (count == 0) continue;
            uses[name].first += count;
            ++uses[name].second;
        }
        const auto top = [&](const char* what, u64 n) { most[what] = std::max(most[what], n); };
        for (const auto& [name, count] : here)
            if (!name.starts_with("op ") && !name.starts_with("kind ")) top(name.c_str(), count);
        top("instructions of a step", longest_step);
        top("instructions of a value", longest_value);
        top("bytes", file_size);
        for (const auto& s : p.texts) top("bytes of a text", s.size());
        for (const auto& c : p.curves) top("numbers of a curve", c.keys.size());
        for (const auto& e : p.expression_types) top("inputs", e.inputs.size());
        for (const auto& f : p.functions) top("parameters", f.params.size()), top("function running", f.running);
        for (const auto& l : p.listeners) top("listener running", l.limit);
    }
};

int check_calls(const std::vector<game_calls::Script>& scripts, const fs::path& src, const fs::path& scratch, Census& census) {
    const game_calls::Calls calls = game_calls::calls(scripts);
    write_file(scratch / "client_calls.tsv", calls.table);
    write_file(scratch / "client_functions.tsv", calls.offers);
    std::string again;
    for (const auto& s : scripts) {
        const int depth = game_calls::Nesting(s.program).deepest();
        if (depth == 0) again += " " + s.name;
        census.most["threads inside each other"] = std::max(census.most["threads inside each other"], static_cast<u64>(depth));
        for (const auto& f : s.program.functions) {
            u64 at = 0;
            for (const auto& p : f.params) at = (at + es::client_kinds()[p.kind].align - 1) / es::client_kinds()[p.kind].align * es::client_kinds()[p.kind].align + es::client_kinds()[p.kind].size;
            census.most["bytes of parameters"] = std::max(census.most["bytes of parameters"], at);
        }
    }
    if (!again.empty()) std::printf("note  scripts whose threads can start themselves again:%s\n", again.c_str());
    std::string kept = read_file(src / "data" / "client_calls.tsv");
    std::erase(kept, '\r');
    if (kept == calls.table) return calls.strange;
    std::printf("FAIL  data/client_calls.tsv differs from what the game's scripts call (client_calls.tsv)\n");
    return calls.strange + 1;
}

struct Subject {
    std::string name, cpp;
};

bool in_word(char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_'; }

// Lines that differ only in their numbers are one kind.
std::string line_kind(std::string_view line) {
    std::string kind;
    for (std::size_t at = 0; at < line.size();) {
        if (!in_word(line[at])) {
            kind += line[at++];
            continue;
        }
        std::size_t end = at;
        while (end < line.size() && in_word(line[end])) ++end;
        for (std::string_view word = line.substr(at, end - at); !word.empty();) {
            const std::string_view part = word.substr(0, std::min(word.find('_'), word.size() - 1) + 1);
            const bool plain = std::ranges::none_of(part, [](char c) { return c >= '0' && c <= '9'; });
            kind += plain ? part : std::string_view(part.ends_with('_') ? "#_" : "#");
            word.remove_prefix(part.size());
        }
        at = end;
    }
    return kind;
}

// tests/data/client_lines_kept.tsv, what was looked at and is right as it is:
//   host   function  line      a line of the host's own part; loader/script-host does what it says
//   never  text      why       a text of the generator that no script of this test has
struct Kept {
    std::string text;

    explicit Kept(const fs::path& src) : text("\n" + read_file(src / "tests" / "data" / "client_lines_kept.tsv")) { std::erase(text, '\r'); }
    bool has(const std::string& row) const { return text.find("\n" + row + "\n") != std::string::npos || text.find("\n" + row + "\t") != std::string::npos; }
};

// The host's own functions aren't in the file, so the player's host has to do what they do. A kind of line there that the
// kept list lacks is something the host doesn't know.
int check_host_lines(const std::vector<Subject>& subjects, const Kept& kept, const fs::path& scratch) {
    std::map<std::string, std::string> kinds;   // function and line -> a script that has it
    for (const Subject& s : subjects) {
        std::string head;
        for (std::size_t from = 0, end = 0; from < s.cpp.size(); from = end + 1) {
            end = std::min(s.cpp.find('\n', from), s.cpp.size());
            const std::string_view line = std::string_view(s.cpp).substr(from, end - from);
            if (line.empty() || line.find("::Bind(") != std::string_view::npos) continue;   // one for each type
            const std::string kind = line_kind(line);
            if (line.front() != ' ' && line.front() != '}') {
                const std::size_t name = kind.find("__declspec(dllexport) ") == std::string::npos ? 0 : kind.find(") ") + 2;
                head = es::client_host_part(line) ? kind.substr(name, kind.find('(', name) - name) : "";
            }
            if (!head.empty()) kinds.emplace(head + "\t" + kind, s.name);
        }
    }
    std::string text;
    for (const auto& [kind, where] : kinds) text += "host\t" + kind + "\n";
    write_file(scratch / "client_host_lines.tsv", text);
    int fresh = 0;
    for (const auto& [kind, where] : kinds)
        if (!kept.has("host\t" + kind) && ++fresh <= 20) std::printf("FAIL  a line the host doesn't know (%s): %s\n", where.c_str(), kind.c_str());
    std::printf("%zu kinds of lines in the host's part, %d new\n", kinds.size(), fresh);
    return fresh;
}

int check_generator_lines(const std::vector<Subject>& subjects, const Kept& kept, const fs::path& src, const fs::path& scratch) {
    std::vector<generator_text::Piece> open = generator_text::pieces(src);
    const std::size_t count = open.size();
    const std::size_t excused = std::erase_if(open, [&](const auto& p) { return kept.has("never\t" + p.text); });
    std::vector<char> found(open.size());
    std::atomic<std::size_t> next = 0;
    std::vector<std::jthread> threads;
    for (int k = 0; k < 8; ++k)
        threads.emplace_back([&] {
            for (std::size_t i; (i = next++) < open.size();)
                found[i] = std::ranges::any_of(subjects, [&](const Subject& s) { return generator_text::stands_in(open[i].text, s.cpp); });
        });
    threads.clear();
    std::string table;
    int missing = 0;
    for (std::size_t i = 0; i < open.size(); ++i)
        if (!found[i]) table += "never\t" + open[i].text + "\t" + open[i].where + "\n", ++missing;
    write_file(scratch / "generator_lines_without_script.tsv", table);
    std::printf("%zu lines in the generator's source, %zu excused, %d in no exported script (generator_lines_without_script.tsv)\n", count, excused, missing);
    if (count < 500) std::printf("FAIL  that is too few: the source was not read\n"), ++missing;
    return missing;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) return std::printf("usage: client_program_tests <corpus> <scratch>\n"), 2;
    std::setvbuf(stdout, nullptr, _IONBF, 0);   // so a crash leaves what was said before it
    const fs::path corpus = fs::path(argv[1]) / "StreamingScriptWin10", scratch = argv[2], src = ECHO_SOURCE_DIR;
    fs::create_directories(scratch);
    std::set<std::string> only;
    if (argc > 4 && std::string_view(argv[3]) == "only") only.insert(argv + 4, argv + argc);
    const auto catalog = es::NodeCatalog::load(src / "tools" / "script-harness" / "catalog", src / "data" / "script_exit_pins.tsv");
    if (!catalog.has_value()) return std::printf("no catalogue\n"), 1;

    std::vector<fs::path> scripts;
    for (const auto& e : fs::directory_iterator(corpus))
        if (e.path().extension() == ".bin" && (only.empty() || only.contains(e.path().stem().string()))) scripts.push_back(e.path());

    std::atomic<std::size_t> next = 0;
    std::atomic<int> failures = check_shared_files(src, scratch);
    std::mutex print;
    Census census;
    std::vector<Subject> subjects;
    std::vector<game_calls::Script> game_scripts;
    // A script's text as a program, there and back.
    const auto export_text = [&](const std::string& name, const std::string& cpp, const fs::path& to, bool of_the_game) {
        const auto fail = [&](const std::string& why) {
            const std::lock_guard lock(print);
            std::printf("FAIL  %s: %s\n", name.c_str(), why.c_str());
            ++failures;
            return false;
        };
        if (!only.empty()) write_file(fs::path(to).replace_extension(".cpp"), cpp);
        const auto program = es::client_program(cpp);
        if (!program.has_value()) return fail(program.diagnostics().front().message);
        const auto bytes = es::write_client_program(program.value());
        if (!bytes.has_value()) return fail(bytes.diagnostics().front().message);
        const auto again = es::read_client_program(bytes.value());
        if (!again.has_value() || again.value() != program.value()) return fail("reads back differently");
        write_file(to, bytes.value());
        const std::lock_guard lock(print);
        if (of_the_game) {
            census.add(program.value(), bytes.value().size());
            game_scripts.push_back({name, cpp, program.value()});
        }
        subjects.push_back({name, cpp});
        return true;
    };
    const auto work = [&] {
        for (std::size_t i; (i = next++) < scripts.size();) {
            const std::string name = scripts[i].stem().string();
            const u64 asset = name.starts_with("0x") ? std::stoull(name, nullptr, 16) : static_cast<u64>(echo::rad_hash(name));
            const auto fail = [&](const std::string& why) {
                const std::lock_guard lock(print);
                std::printf("FAIL  %s: %s\n", name.c_str(), why.c_str());
                ++failures;
            };
            const fs::path kept = scratch / (name + ".graph");
            std::string text = read_file(kept);
            if (text.empty()) {
                const std::string bytes = read_file(scripts[i]);
                const es::StockLift lift = es::lift_stock_script(std::vector<u8>(bytes.begin(), bytes.end()), asset, catalog.value());
                if (!lift.complete()) {
                    fail(lift.reason);
                    continue;
                }
                write_file(kept, text = lift.graph);
            }
            auto graph = es::parse_graph(text);
            if (!graph.has_value()) {
                fail(graph.diagnostics().front().message);
                continue;
            }
            for (es::GraphNode& n : graph.value().nodes)
                for (auto& [port, lit] : n.literals)
                    if (lit.type == es::PinType::Actor && !lit.game_none) lit.external = true;
            const auto made = es::generate(graph.value(), catalog.value(), echo::model::Document{}, name);
            if (!made.has_value()) {
                fail(made.diagnostics().front().message);
                continue;
            }
            export_text(name, made.value().cpp, scratch / (name + ".ecsp"), true);
        }
    };
    std::vector<std::jthread> threads;
    for (int k = 0; k < 6; ++k) threads.emplace_back(work);
    threads.clear();

    std::ranges::sort(game_scripts, {}, &game_calls::Script::name);
    if (only.empty()) failures += check_calls(game_scripts, src, scratch, census);

    int unmade = 0;
    std::vector<creator::Graph> graphs = creator::graphs(src, catalog.value(), argc > 3 && only.empty() ? fs::path(argv[3]) : fs::path(), unmade);
    if (!only.empty()) std::erase_if(graphs, [&](const creator::Graph& g) { return !only.contains(g.name); });
    failures += unmade;
    fs::create_directories(scratch / "creators");
    std::atomic<std::size_t> exported_graphs = 0;
    std::string refused;
    next = 0;
    for (int k = 0; k < 6; ++k)
        threads.emplace_back([&] {
            for (std::size_t i; (i = next++) < graphs.size();) {
                const creator::Graph& one = graphs[i];
                const auto made = es::generate(one.graph, catalog.value(), echo::model::Document{}, "creator");
                if (!made.has_value()) {
                    const std::lock_guard lock(print);
                    const auto& why = made.diagnostics().front();
                    refused += one.name + "\t" + why.code + "\t" + why.message + "\n";
                    if (one.must_compile) std::printf("FAIL  %s: %s\n", one.name.c_str(), why.message.c_str()), ++failures;
                    continue;
                }
                std::string file = one.name + ".ecsp";
                std::ranges::replace(file, '/', '_');
                if (export_text(one.name, made.value().cpp, scratch / "creators" / file, false)) ++exported_graphs;
            }
        });
    threads.clear();
    write_file(scratch / "creators_refused.tsv", refused);
    std::printf("%zu creators' graphs, %zu exported, %d refused by the generator (creators_refused.tsv)\n", graphs.size(), exported_graphs.load(),
                static_cast<int>(std::ranges::count(refused, '\n')));
    if (!only.empty()) return failures != 0;
    std::string table = "what\tcount\tscripts\n";
    for (const auto& [what, n] : census.uses) table += what + "\t" + std::to_string(n.first) + "\t" + std::to_string(n.second) + "\n";
    for (const auto& [what, n] : census.most) table += "most " + what + "\t" + std::to_string(n) + "\t1\n";
    write_file(scratch / "census.tsv", table);
    const Kept kept(src);
    failures += check_host_lines(subjects, kept, scratch);
    failures += check_generator_lines(subjects, kept, src, scratch);
    std::printf("%zu scripts, %d failed\n", scripts.size(), failures.load());
    return failures != 0;
}
