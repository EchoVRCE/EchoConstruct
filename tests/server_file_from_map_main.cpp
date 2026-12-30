// Writes the server file of map files that were exported already, the way the export does it, and says how long it took.
// server_file_from_map <game files> <out folder> --gametype <name> <map.kfclvl> [<sublevel.kfclvl> ...]
//   [--submode <name>] [--stock <level>] [--stock-levels <level,...>] [--quest <map.quest.kfclvl> ...]
//   [--graph <script hash>=<file.ecgraph> ...]
//   [--value <script hash>:<step id>:<input>=<number> ...]   a number the maker changed in a script of the game
// The first map file is the one a server loads. A map file holds its own scripts only as built modules, so their graphs come
// as files, with objects by level node id; a script without one is named as missing. Run it from the source root.
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>

#include <echo/distribution/play.hpp>
#include <echo/distribution/stock_index.hpp>
#include <echo/mcp/json.hpp>
#include <echo/quest/export_verify.hpp>
#include <echo/quest/keys.hpp>
#include <echo/quest/row_source.hpp>
#include <ui/server_file.hpp>

using namespace echo;
namespace fs = std::filesystem;

namespace {

constexpr const char* kTypes[] = {"CActorDataResourceWin10", "CR15NetIdCRWin10", "CR15NetVarCRWin10", "CR15FrisbeeCRWin10", "CR15NetPhysicsCRWin10",
                                  "CPhysicsCRWin10", "CR15FlagBaseCRWin10", "CEventCRWin10", "CR15NetDamageableCRWin10", "CR15NetCaptureVolumeCRWin10",
                                  "CR15TrackPointCRWin10", "CR15NetPayloadCRWin10", "CR15NetAIWaypointCRWin10", "CGameLevelResourceWin10",
                                  "CPhysicsResourceWin10", "CScriptCRWin10"};

u64 hash_of(std::string_view s) { return static_cast<u64>(rad_hash(s)); }

template <class T> T need(Result<T> r, const std::string& what) {
    if (r.has_value()) return std::move(r.value());
    std::printf("%s: %s\n", what.c_str(), r.diagnostics().empty() ? "no reason given" : r.diagnostics().front().message.c_str());
    std::exit(1);
}

mcp::Json manifest_of(const fs::path& file) {
    std::optional<mcp::Json> m = mcp::Json::parse(need(dist::read_map_manifest(file), file.string()));
    return m ? std::move(*m) : mcp::Json();
}

ui::ServerLevel pc_level(const fs::path& file, const std::map<u64, ui::ServerLevelScript>& scripts) {
    const mcp::Json     manifest = manifest_of(file);
    const dist::MapRows rows = need(dist::read_map_rows(file), file.string());
    ui::ServerLevel     out;
    out.name = manifest["name"].as_string();
    if (const u64 from = std::strtoull(manifest["clone_source_hash"].as_string().c_str(), nullptr, 16); from != 0) out.stock = dist::stock_level_name(from).value_or("");
    for (const char* type : kTypes)
        if (const auto it = rows.find({hash_of(type), hash_of(out.name)}); it != rows.end()) out.files.emplace(hash_of(type), it->second);
    out.scripts = scripts;
    std::printf("%s: level %s, made from %s, %zu of its files\n", file.filename().string().c_str(), out.name.c_str(), out.stock.empty() ? "nothing" : out.stock.c_str(), out.files.size());
    return out;
}

ui::ServerQuestLevel quest_level(const fs::path& file) {
    const auto                              contents = std::make_shared<const quest::QuestMapContents>(need(quest::read_quest_map_file(file), file.string()));
    const std::unique_ptr<quest::RowSource> rows = quest::map_file_source(nullptr, contents);
    ui::ServerQuestLevel                    out;
    out.name = file.filename().string();
    out.name.resize(out.name.find('.'));
    for (const char* type : kTypes) {
        const std::optional<quest::AndroidKey> key = quest::to_android({hash_of(type), hash_of(out.name)});
        if (key && rows->has(key->type, key->name)) out.files.emplace(hash_of(type), need(rows->read(key->type, key->name), type));
    }
    std::printf("%s: Quest level %s, %zu of its files\n", file.filename().string().c_str(), out.name.c_str(), out.files.size());
    return out;
}

ui::ServerLevelScript own_script(const fs::path& file) {
    std::ifstream                 in(file, std::ios::binary);
    std::string                   text{std::istreambuf_iterator<char>(in), {}};
    if (const std::size_t head = text.find("emk2-graph"); head != std::string::npos) text.erase(0, head);   // a copied script begins with its objects
    ui::ServerLevelScript         out;
    out.name = file.stem().string();
    out.graph = std::make_shared<const script::AuthoredGraph>(need(script::parse_graph(text), file.string()));
    return out;
}

void change_value(std::map<u64, ui::ServerLevelScript>& scripts, const std::string& text) {
    char               node[17]{}, port[64]{};
    unsigned long long script{};
    f32                value{};
    if (std::sscanf(text.c_str(), "%llx:%16[0-9a-f]:%63[^=]=%f", &script, node, port, &value) != 4) {
        std::printf("--value %s isn't <script hash>:<step id>:<input>=<number>\n", text.c_str());
        std::exit(2);
    }
    ui::ServerLevelScript& s = scripts[script];
    s.stock = script;
    s.values.push_back({script, std::string("node_") + node, port, std::bit_cast<u32>(value), {}});
}

std::vector<std::string> split(const std::string& list) {
    std::vector<std::string> out;
    for (std::size_t at = 0; at <= list.size();) {
        const std::size_t end = std::min(list.find(',', at), list.size());
        if (end > at) out.push_back(list.substr(at, end - at));
        at = end + 1;
    }
    return out;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 6) return std::puts("server_file_from_map <game files> <out folder> --gametype <name> <map.kfclvl> ... (see the source)"), 2;
    ui::ServerFileRequest                ask;
    std::vector<fs::path>                maps, quest_maps;
    std::map<u64, ui::ServerLevelScript> scripts;
    std::string                          stock, stock_levels;
    ask.corpus = argv[1];
    ask.made_with = "server_file_from_map";
    for (int i = 3; i < argc; ++i) {
        const std::string arg = argv[i];
        if (!arg.starts_with("--")) {
            maps.emplace_back(arg);
            continue;
        }
        if (++i == argc) return std::printf("%s needs a value\n", arg.c_str()), 2;
        const std::string value = argv[i];
        if (arg == "--gametype") ask.gametype = value;
        else if (arg == "--submode") ask.submode = value;
        else if (arg == "--stock") stock = value;
        else if (arg == "--stock-levels") stock_levels = value;
        else if (arg == "--quest") quest_maps.emplace_back(value);
        else if (arg == "--graph" && value.size() > 17) scripts.emplace(std::strtoull(value.substr(0, 16).c_str(), nullptr, 16), own_script(value.substr(17)));
        else if (arg == "--value") change_value(scripts, value);
        else return std::printf("unknown option %s\n", arg.c_str()), 2;
    }
    if (maps.empty()) return std::puts("no map file given"), 2;
    dist::use_registry_dir("registry");
    for (const fs::path& m : maps) ask.levels.push_back(pc_level(m, scripts));
    if (!stock.empty()) ask.levels.front().stock = stock;
    for (const std::string& name : split(stock_levels)) ask.levels.push_back({name, name, {}, {}});
    for (const fs::path& q : quest_maps) ask.quest.push_back(quest_level(q));

    std::error_code ec;
    fs::create_directories(argv[2], ec);
    const std::atomic<bool> cancel{false};
    const auto              begun = std::chrono::steady_clock::now();
    const ui::ServerFile    file = ui::write_server_file(ask, argv[2], cancel);
    const auto              took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - begun).count();
    for (const ui::ServerFileNote& n : file.notes) std::printf("  note: %s\n", n.text.c_str());
    if (file.path.empty()) return std::printf("not written: %s\n", file.why.c_str()), 1;
    std::printf("%s, %llu bytes, %lld ms\n", file.path.string().c_str(), static_cast<unsigned long long>(fs::file_size(file.path, ec)), static_cast<long long>(took));
    return 0;
}
