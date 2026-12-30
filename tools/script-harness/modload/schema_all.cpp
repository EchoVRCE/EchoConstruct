// mod_load --schema-all <recon-dir> <out.tsv> <node_classes.tsv> [--check <committed.tsv>] [--check-classes <committed.tsv>] [--expect <asset>:<hash>:<kind>]...
//                       [--mutate shuffle-kinds]
// Writes data/scripts/schemas.tsv (SCRIPTING_V3 §5.1): one schema per lifted script, from the lift's
// variable channels. PASS needs a schema for every script with fact files, every rotation variable
// flagged rotation, every --expect kind met, and with --check the committed file equal to this run.
// --mutate shuffle-kinds rotates the kinds across all variables before writing; the run must FAIL.
#include "harness.hpp"

#include <echo/scripting/script_schema.hpp>
#include <scr/ingest.hpp>
#include <scr/json.hpp>

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <map>
#include <optional>
#include <cstring>
#include <fstream>
#include <sstream>

namespace fs = std::filesystem;
namespace es = echo::script;
using echo::u64;

namespace {

struct Expectation {
    u64 asset{};
    u64 hash{};
    es::VarKind kind{};
};

std::optional<Expectation> parse_expectation(const std::string& arg) {
    const std::size_t a = arg.find(':');
    const std::size_t b = arg.find(':', a + 1);
    if (a == std::string::npos || b == std::string::npos) return std::nullopt;
    const auto kind = es::var_kind_from_name(std::string_view(arg).substr(b + 1));
    if (!kind) return std::nullopt;
    return Expectation{std::strtoull(arg.substr(0, a).c_str(), nullptr, 16),
                       std::strtoull(arg.substr(a + 1, b - a - 1).c_str(), nullptr, 16), *kind};
}

std::string first_difference(const std::string& ours, const std::string& theirs) {
    std::istringstream a(ours), b(theirs);
    std::string la, lb;
    for (int line = 1;; ++line) {
        const bool more_a = static_cast<bool>(std::getline(a, la));
        const bool more_b = static_cast<bool>(std::getline(b, lb));
        if (!more_a && !more_b) return {};
        if (!lb.empty() && lb.back() == '\r') lb.pop_back();
        if (la != lb || more_a != more_b) return "line " + std::to_string(line) + ": ours `" + la + "`, committed `" + lb + "`";
    }
}

}  // namespace

namespace {

struct ClassRow {
    u64         asset{};
    u64         node{};
    std::string type_class;
    bool        has_body{};
};

std::optional<u64> parse_hex(std::string_view s) {
    u64 v = 0;
    const char* end = s.data() + s.size();
    const auto r = std::from_chars(s.data(), end, v, 16);
    if (s.empty() || r.ec != std::errc{} || r.ptr != end) return std::nullopt;
    return v;
}

std::optional<u64> parse_asset_hex(std::string_view s) {
    return s.size() == 16 ? parse_hex(s) : std::nullopt;
}

// 18 fact files are named by script name; the corroboration census maps every stock asset to its name.
// The census spells two menu scripts in upper case, the fact files never do, so names match case-blind.
std::string lower_ascii(std::string_view text) {
    std::string out(text);
    for (char& c : out) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return out;
}

std::map<std::string, u64, std::less<>> script_names(const fs::path& recon, std::vector<std::string>& failures) {
    const fs::path census = recon / "opaque" / "script" / "script_cr_corroboration.json";
    std::map<std::string, u64, std::less<>> by_name;
    std::ifstream in(census, std::ios::binary);
    std::ostringstream text;
    text << in.rdbuf();
    scr::Json json;
    std::string error;
    if (!in || !json.parse(text.str(), error)) {
        failures.push_back("cannot read the script name table " + census.string() + " " + error);
        return by_name;
    }
    const auto xref = json.find(json.root(), "script_level_xref");
    if (xref == scr::Json::kNone) {
        failures.push_back(census.string() + " has no script_level_xref");
        return by_name;
    }
    for (std::uint32_t k = 0; k < json.size(xref); ++k) {
        const auto asset = parse_asset_hex(json.key(xref, k));
        const auto name = json.find(json.value_at(xref, k), "name");
        if (asset && name != scr::Json::kNone) by_name.emplace(lower_ascii(json.as_string(name)), *asset);
    }
    return by_name;
}

void collect_node_classes(u64 asset, const es::LiftFacts& facts, std::vector<ClassRow>& rows,
                          std::vector<std::string>& failures) {
    static constexpr std::string_view kExec = "execute_node_";
    std::map<u64, std::pair<std::string, bool>> nodes;
    for (const es::LiftedBody& body : facts.bodies) {
        if (body.proc.compare(0, kExec.size(), kExec) == 0) {
            if (const auto node = parse_hex(std::string_view(body.proc).substr(kExec.size()))) nodes[*node].second = true;
        }
        for (const es::LiftedLocal& local : body.locals) {
            const auto parsed = es::parse_local_name(local.name);
            if (!parsed || parsed->is_lambda_capture || local.type_class.empty()) continue;
            std::string& cls = nodes[parsed->node.raw].first;
            if (cls.empty()) {
                cls = local.type_class;
            } else if (cls != local.type_class) {
                failures.push_back(es::hex64(asset) + " node " + es::node_name(parsed->node) + " is typed `" + cls +
                                   "` and `" + local.type_class + "`");
            }
        }
    }
    for (auto& [node, entry] : nodes) rows.push_back({asset, node, std::move(entry.first), entry.second});
}

// Bare 16-digit hex, the form schemas.tsv uses and NodeClassTable::load parses.
std::string hex16(u64 v) {
    char text[17];
    std::snprintf(text, sizeof text, "%016llx", static_cast<unsigned long long>(v));
    return text;
}

std::string node_classes_tsv(std::vector<ClassRow>& rows) {
    std::sort(rows.begin(), rows.end(), [](const ClassRow& a, const ClassRow& b) {
        return a.asset != b.asset ? a.asset < b.asset : a.node < b.node;
    });
    std::string out =
        "# generated by: mod_load --schema-all <recon> <schemas.tsv> <this file>. PDB node classes, one row per node. "
        "Do not edit by hand.\nasset\tnode\tclass\tbody\n";
    for (const ClassRow& r : rows)
        out += hex16(r.asset) + '\t' + hex16(r.node) + '\t' + r.type_class + '\t' + (r.has_body ? '1' : '0') + '\n';
    return out;
}

std::string committed_difference(const fs::path& committed, const std::string& text) {
    std::ifstream in(committed, std::ios::binary);
    std::ostringstream bytes;
    bytes << in.rdbuf();
    if (!in) return "cannot read " + committed.string();
    const std::string d = first_difference(text, bytes.str());
    return d.empty() ? d : committed.filename().string() + " differs from this run, " + d;
}

}  // namespace

int run_schema_all(int argc, char** argv) {
    if (argc < 4) {
        std::printf("usage: mod_load --schema-all <recon> <out.tsv> <node_classes.tsv> [--check <committed.tsv>] [--check-classes <committed.tsv>] [--expect <asset>:<hash>:<kind>]... "
                    "[--mutate shuffle-kinds]\n");
        return 2;
    }
    const fs::path recon = argv[2];
    const fs::path out_tsv = argv[3];
    if (argc < 5 || argv[4][0] == '-') {
        std::printf("SCHEMA-ALL.FAIL usage: mod_load --schema-all <recon> <schemas.tsv> <node_classes.tsv> [--check f] [--check-classes f] [--expect asset:hash:kind]... [--mutate shuffle-kinds]\n");
        return 1;
    }
    const fs::path classes_tsv = argv[4];
    fs::path check;
    fs::path check_classes;
    bool shuffle = false;
    std::vector<Expectation> expectations;
    for (int i = 5; i < argc; ++i) {
        if (std::strcmp(argv[i], "--check") == 0 && i + 1 < argc) {
            check = argv[++i];
        } else if (std::strcmp(argv[i], "--check-classes") == 0 && i + 1 < argc) {
            check_classes = argv[++i];
        } else if (std::strcmp(argv[i], "--mutate") == 0 && i + 1 < argc && std::strcmp(argv[i + 1], "shuffle-kinds") == 0) {
            shuffle = true;
            ++i;
        } else if (std::strcmp(argv[i], "--expect") == 0 && i + 1 < argc) {
            const auto e = parse_expectation(argv[++i]);
            if (!e) { std::printf("SCHEMA-ALL.FAIL bad --expect `%s`\n", argv[i]); return 1; }
            expectations.push_back(*e);
        } else {
            std::printf("SCHEMA-ALL.FAIL unknown argument `%s`\n", argv[i]);
            return 1;
        }
    }

    const fs::path exec_dir = recon / "script_lift" / "graphs";
    const fs::path data_dir = recon / "script_data_edges" / "graphs";
    std::vector<fs::path> exec_files;
    for (const auto& entry : fs::directory_iterator(exec_dir)) {
        if (entry.path().extension() == ".json") exec_files.push_back(entry.path());
    }
    std::sort(exec_files.begin(), exec_files.end());

    std::vector<es::ScriptSchema> schemas;
    std::vector<std::string> failures;
    std::vector<ClassRow> class_rows;
    const auto asset_by_name = script_names(recon, failures);
    for (const fs::path& exec : exec_files) {
        const std::string stem = exec.stem().string();
        u64 asset = 0;
        if (const auto hex = parse_asset_hex(stem)) {
            asset = *hex;
        } else if (const auto named = asset_by_name.find(lower_ascii(stem)); named != asset_by_name.end()) {
            asset = named->second;
        } else {
            failures.push_back(stem + " is named by script name and the name table has no asset for it");
            continue;
        }
        scr::IngestResult ing = scr::ingest_script(exec, data_dir / exec.filename());
        if (!ing.status.ok()) {
            failures.push_back(stem + " ingest: " + ing.status.diagnostics().front().message);
            continue;
        }
        collect_node_classes(asset, ing.facts, class_rows, failures);
        auto schema = es::schema_from_facts(asset, ing.facts);
        if (!schema.ok()) {
            failures.push_back(stem + " " + schema.diagnostics().front().code + ": " + schema.diagnostics().front().message);
            continue;
        }
        schemas.push_back(std::move(schema.value()));
    }

    if (shuffle) {
        std::vector<es::SchemaVar*> all;
        for (es::ScriptSchema& s : schemas) for (es::SchemaVar& v : s.vars) all.push_back(&v);
        if (!all.empty()) {
            const es::VarKind first = all.front()->kind;
            for (std::size_t i = 0; i + 1 < all.size(); ++i) all[i]->kind = all[i + 1]->kind;
            all.back()->kind = first;
        }
    }

    std::size_t vars = 0, rotation = 0, empty = 0;
    for (const es::ScriptSchema& s : schemas) {
        vars += s.vars.size();
        empty += s.vars.empty();
        for (const es::SchemaVar& v : s.vars) {
            if (v.kind != es::VarKind::Rotation) continue;
            ++rotation;
            if (v.usage != es::ParamUsage::Rotation)
                failures.push_back(es::hex64(s.asset) + " rotation variable " + es::hex64(v.name_hash) + " is not flagged rotation");
        }
    }
    for (const Expectation& e : expectations) {
        const es::SchemaVar* found = nullptr;
        for (const es::ScriptSchema& s : schemas) {
            if (s.asset != e.asset) continue;
            for (const es::SchemaVar& v : s.vars) if (v.name_hash == e.hash) found = &v;
        }
        if (!found) {
            failures.push_back("expected variable " + es::hex64(e.hash) + " of " + es::hex64(e.asset) + " has no schema row");
        } else if (found->kind != e.kind) {
            failures.push_back(found->debug_name + " of " + es::hex64(e.asset) + " has kind " + std::string(es::var_kind_name(found->kind)) +
                               ", expected " + std::string(es::var_kind_name(e.kind)));
        }
    }

    const std::string text = es::schemas_tsv(schemas);
    std::ofstream(out_tsv, std::ios::binary) << text;
    const auto reparsed = es::parse_schemas_tsv(text);
    if (!reparsed.ok()) {
        failures.push_back("written table does not parse: " + reparsed.diagnostics().front().message);
    } else if (reparsed.value().size() != schemas.size()) {
        failures.push_back("written table reparses to " + std::to_string(reparsed.value().size()) + " schemas");
    }
    if (!check.empty()) {
        if (std::string d = committed_difference(check, text); !d.empty()) failures.push_back(std::move(d));
    }

    const std::string classes_text = node_classes_tsv(class_rows);
    std::ofstream(classes_tsv, std::ios::binary) << classes_text;
    if (!check_classes.empty()) {
        if (std::string d = committed_difference(check_classes, classes_text); !d.empty()) failures.push_back(std::move(d));
    }
    std::size_t classed = 0;
    for (const ClassRow& r : class_rows) classed += !r.type_class.empty();
    std::printf("node classes: %zu node rows, %zu with a class\n", class_rows.size(), classed);

    std::printf("schemas %zu of %zu scripts, %zu variables, %zu rotation, %zu with no variables\n", schemas.size(),
                exec_files.size(), vars, rotation, empty);
    if (schemas.size() != exec_files.size() || !failures.empty()) {
        for (std::size_t i = 0; i < failures.size() && i < 10; ++i) std::printf("  %s\n", failures[i].c_str());
        std::printf("SCHEMA-ALL.FAIL %zu problem(s)\n", failures.size());
        return 1;
    }
    std::printf("SCHEMA-ALL.PASS %zu/%zu scripts\n", schemas.size(), exec_files.size());
    return 0;
}
