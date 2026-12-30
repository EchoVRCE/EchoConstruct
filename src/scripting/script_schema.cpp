#include <echo/scripting/script_schema.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/scripting/flow_facts.hpp>
#include <echo/scripting/graph_commands.hpp>

#include "codegen_internal.hpp"

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <unordered_map>

namespace echo::script {
namespace {

constexpr std::string_view kUsageNames[] = {"plain",    "event_listen", "event_send",   "position",
                                            "rotation", "color",        "actor_target", "text_ui"};

// Higher wins when one variable feeds several ports.
int usage_rank(ParamUsage u) {
    switch (u) {
        case ParamUsage::Plain: return 0;
        case ParamUsage::ActorTarget: return 1;
        case ParamUsage::EventListen: return 2;
        case ParamUsage::EventSend: return 3;
        case ParamUsage::Color: return 4;
        case ParamUsage::TextUi: return 5;
        case ParamUsage::Position: return 6;
        case ParamUsage::Rotation: return 7;
    }
    return 0;
}

bool contains(std::string_view s, std::string_view part) { return s.find(part) != std::string_view::npos; }

ParamUsage usage_of_read(VarKind kind, std::string_view cls, std::string_view port) {
    if (kind == VarKind::Rotation) return ParamUsage::Rotation;
    if (cls == "SETTEXT2NODE" && port == "text") return ParamUsage::TextUi;
    if (kind == VarKind::Real3 && (port.ends_with("pos") || contains(port, "position"))) return ParamUsage::Position;
    if ((kind == VarKind::Real4 || kind == VarKind::Real3) && (contains(port, "color") || contains(port, "colour")))
        return ParamUsage::Color;
    if (kind == VarKind::Symbol && contains(port, "event"))
        return contains(cls, "SEND") ? ParamUsage::EventSend : ParamUsage::EventListen;
    if (kind == VarKind::Actor && contains(port, "actor")) return ParamUsage::ActorTarget;
    return ParamUsage::Plain;
}

ParamUnit unit_of_read(VarKind kind, std::string_view cls, std::string_view port) {
    struct Known {
        VarKind          kind;
        std::string_view cls, port;
        ParamUnit        unit;
    };
    static constexpr Known kKnown[] = {
        {VarKind::Real, "DELAYNODE", "time", ParamUnit::Seconds},
        {VarKind::Real, "RANDOMDELAYNODE", "time.l", ParamUnit::Seconds},
        {VarKind::Real, "RANDOMDELAYNODE", "time.h", ParamUnit::Seconds},
        {VarKind::Real, "R15NETEXPLOSIONSETNEARDAMAGERADIUSNODE", "arg1", ParamUnit::Metres},
        {VarKind::Real, "R15NETEXPLOSIONSETFARDAMAGERADIUSNODE", "arg1", ParamUnit::Metres},
        {VarKind::Real3, "TRANSFORMSETPOSITIONNODE", "position", ParamUnit::Metres},
        {VarKind::Real3, "TELEPORTNODE", "targetpos", ParamUnit::Metres},
    };
    const auto at = std::ranges::find_if(kKnown, [&](const Known& k) { return k.kind == kind && k.cls == cls && k.port == port; });
    return at != std::end(kKnown) ? at->unit : ParamUnit::None;
}

void note_read(SchemaVar& v, std::string_view cls, std::string_view port) {
    if (const ParamUsage u = usage_of_read(v.kind, cls, port); usage_rank(u) > usage_rank(v.usage)) v.usage = u;
    if (v.unit == ParamUnit::None) v.unit = unit_of_read(v.kind, cls, port);
}

std::string known_name(u64 symbol) {
    const char* name = detail::stock_debug_name(symbol);
    return name != nullptr ? name : "";
}

// An imported variable is called after its kind and hash until the user renames it.
std::string own_variable_name(const GraphVariable& v) {
    if (v.hash == 0) return v.name;
    const std::size_t cut = v.name.rfind('_');
    const bool        imported = cut != std::string::npos && v.name.size() > cut + 1
                       && hex64(v.hash).substr(2).starts_with(std::string_view(v.name).substr(cut + 1));
    return imported ? known_name(v.hash) : v.name;
}

std::vector<u8> bytes_of(u64 bits) {
    std::vector<u8> out(8);
    std::memcpy(out.data(), &bits, 8);
    return out;
}

Diagnostic refusal(std::string code, std::string message, u64 asset) {
    return Diagnostic{Severity::Blocking, std::move(code), std::move(message), hex64(asset), {}};
}

std::string hex16(u64 v) {
    char b[20];
    std::snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(v));
    return b;
}

std::optional<u64> parse_hex(std::string_view s) {
    if (s.starts_with("0x")) s.remove_prefix(2);
    u64 v{};
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), v, 16);
    if (ec != std::errc{} || end != s.data() + s.size() || s.empty()) return std::nullopt;
    return v;
}

std::vector<std::string_view> split_tabs(std::string_view line) {
    std::vector<std::string_view> out;
    for (std::size_t start = 0;;) {
        const std::size_t tab = line.find('\t', start);
        out.push_back(line.substr(start, tab == std::string_view::npos ? std::string_view::npos : tab - start));
        if (tab == std::string_view::npos) return out;
        start = tab + 1;
    }
}

// Schemas arrive on the UI thread while a job may be reading one.
struct KnownSchemas {
    std::mutex                                         lock;
    std::map<u64, std::shared_ptr<const ScriptSchema>> by_asset;
};
KnownSchemas& schema_table() {
    static KnownSchemas table;
    return table;
}

}  // namespace

std::string_view param_usage_name(ParamUsage u) noexcept { return kUsageNames[static_cast<std::size_t>(u)]; }

std::optional<ParamUsage> param_usage_from_name(std::string_view s) noexcept {
    for (std::size_t i = 0; i < std::size(kUsageNames); ++i) {
        if (kUsageNames[i] == s) return static_cast<ParamUsage>(i);
    }
    return std::nullopt;
}

Result<ScriptSchema> schema_from_facts(u64 asset, const LiftFacts& facts) {
    std::unordered_map<std::string, std::string> node_class;
    for (const LiftedBody& b : facts.bodies) {
        for (const LiftedLocal& l : b.locals) node_class.emplace(l.name, l.type_class);
    }

    std::map<std::pair<u64, VarKind>, SchemaVar> vars;
    std::vector<Diagnostic> problems;
    const auto note = [&](const std::string& spelling) -> SchemaVar* {
        if (!spelling.starts_with("variable_")) return nullptr;   // the corpus's non-variable referents
        const auto ref = parse_referent(spelling);
        const auto hash = parse_hex(std::string_view(spelling).substr(spelling.rfind('_') + 1));
        if (!ref || !ref->var_kind || !hash) {
            problems.push_back(refusal("SCR.SCHEMA.BAD_VARIABLE", "variable spelling `" + spelling + "` does not parse", asset));
            return nullptr;
        }
        // stock reuses one name hash under two kinds (174355825c63dd94); the engine keys on both
        const auto [it, fresh] = vars.try_emplace({*hash, *ref->var_kind}, SchemaVar{.name_hash = *hash, .kind = *ref->var_kind, .debug_name = display_name(*hash)});
        return &it->second;
    };

    for (const LiftedVariableWrite& w : facts.variable_writes) note(w.var);
    for (const LiftedVariableEdge& e : facts.variable_edges) {
        SchemaVar* v = note(e.var);
        if (!v) continue;
        const auto cls = node_class.find(e.dst_node);
        const ParamUsage u = usage_of_read(v->kind, cls == node_class.end() ? "" : cls->second, e.dst_port);
        if (usage_rank(u) > usage_rank(v->usage)) v->usage = u;
    }
    for (auto& [key, v] : vars) {
        if (v.kind == VarKind::Rotation) v.usage = ParamUsage::Rotation;
    }
    if (!problems.empty()) return problems;

    ScriptSchema s;
    s.asset = asset;
    s.vars.reserve(vars.size());
    for (auto& [key, v] : vars) s.vars.push_back(std::move(v));
    return s;
}

ScriptSchema schema_from_module(u64 asset, const ModuleVariables& module) {
    ScriptSchema s{.asset = asset, .whole = module.residue.empty()};
    for (const ModuleVariable& m : module.rows) {
        const auto ref = parse_referent(m.member);
        const auto hash = parse_hex(std::string_view(m.member).substr(m.member.rfind('_') + 1));
        if (!ref || !ref->var_kind || !hash) continue;
        SchemaVar v{.name_hash = *hash, .kind = *ref->var_kind, .debug_name = known_name(*hash)};
        for (const auto& [cls, port] : m.reads) note_read(v, cls, port);
        // No row table holds a rotation, no stock level stores an asset element, and how a sound's start value
        // reads as a row is not known. Key 0 would also take any row stored without an id.
        const bool storable = v.kind != VarKind::Rotation && v.kind != VarKind::AssetElement && v.kind != VarKind::SoundSymbol;
        if (storable && m.id) {
            v.row = *m.id != 0 ? SchemaVar::Row::ById : SchemaVar::Row::ByName;
            v.id = *m.id;
        }
        if (v.kind == VarKind::Rotation) v.usage = ParamUsage::Rotation;
        v.start = m.start;
        // An object nobody set points at an object called like the variable, which no level has.
        if (v.kind == VarKind::Actor) {
            u64 target = 0;
            if (m.start.size() == 24) std::memcpy(&target, m.start.data() + 16, 8);
            v.start = bytes_of(target == *hash ? 0 : target);
        }
        v.written = m.written;
        s.vars.push_back(std::move(v));
    }
    std::ranges::stable_sort(s.vars, {}, &SchemaVar::name_hash);
    return s;
}

ScriptSchema schema_from_graph(u64 asset, const AuthoredGraph& g) {
    ScriptSchema s{.asset = asset, .whole = true};
    for (const GraphVariable& g_var : g.variables) {
        SchemaVar v{.name_hash = g_var.hash != 0 ? g_var.hash : static_cast<u64>(rad_hash(g_var.name)), .kind = g_var.kind,
                    .debug_name = own_variable_name(g_var)};
        if (v.kind == VarKind::Rotation) v.usage = ParamUsage::Rotation;
        for (const VariableRead& r : g.reads) {
            const GraphNode* node = r.variable == g_var.name ? g.node(r.node) : nullptr;
            if (node == nullptr) continue;
            std::string cls = node->type;
            std::ranges::transform(cls, cls.begin(), [](char c) { return c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c; });
            note_read(v, cls, r.port);
        }
        if (v.kind != VarKind::Rotation && v.kind != VarKind::AssetElement && v.kind != VarKind::SoundSymbol) {
            const bool by_id = g_var.id_key.value_or(0) != 0;
            v.row = by_id ? SchemaVar::Row::ById : SchemaVar::Row::ByName;
            v.id = by_id ? *g_var.id_key : 0;
        }
        if (g_var.initial_vector) v.start = *g_var.initial_vector;
        else if (g_var.initial_text) v.start.assign(g_var.initial_text->begin(), g_var.initial_text->end());
        else if (g_var.initial) v.start = bytes_of(*g_var.initial);
        else if (v.kind == VarKind::Symbol) v.start = bytes_of(~u64{0});
        s.vars.push_back(std::move(v));
    }
    std::ranges::stable_sort(s.vars, {}, &SchemaVar::name_hash);
    return s;
}

std::string schemas_tsv(const std::vector<ScriptSchema>& schemas) {
    std::string out = "asset\tvar_name_hash\tkind\tdebug_name\tusage\tdefault_bits\n";
    for (const ScriptSchema& s : schemas) {
        if (s.vars.empty()) out += hex16(s.asset) + "\t\t\t\t\t\n";   // keeps a script with no variables present
        for (const SchemaVar& v : s.vars) {
            const bool named = v.debug_name.rfind("0x", 0) != 0;
            out += hex16(s.asset) + '\t' + hex16(v.name_hash) + '\t' + std::string(var_kind_name(v.kind)) + '\t' +
                   (named ? v.debug_name : std::string()) + '\t' + std::string(param_usage_name(v.usage)) + '\t' +
                   (v.default_bits ? hex16(*v.default_bits) : std::string()) + '\n';
        }
    }
    return out;
}

Result<std::vector<ScriptSchema>> parse_schemas_tsv(std::string_view text) {
    std::map<u64, ScriptSchema> by_asset;
    std::size_t line_no = 0;
    for (std::size_t start = 0; start < text.size();) {
        std::size_t end = text.find('\n', start);
        if (end == std::string_view::npos) end = text.size();
        std::string_view line = text.substr(start, end - start);
        start = end + 1;
        ++line_no;
        if (line.ends_with('\r')) line.remove_suffix(1);
        if (line.empty() || line.starts_with('#') || line.starts_with("asset\t")) continue;
        const auto cols = split_tabs(line);
        const auto bad = [&](const std::string& why) {
            return std::vector<Diagnostic>{refusal("SCR.SCHEMA.BAD_ROW", "schemas.tsv line " + std::to_string(line_no) + ": " + why, 0)};
        };
        if (cols.size() != 6) return bad("expected 6 columns");
        const auto asset = parse_hex(cols[0]);
        if (asset && cols[1].empty() && cols[2].empty() && cols[4].empty()) {
            by_asset[*asset].asset = *asset;
            continue;
        }
        const auto hash = parse_hex(cols[1]);
        const auto kind = var_kind_from_name(cols[2]);
        const auto usage = param_usage_from_name(cols[4]);
        if (!asset || !hash || !kind || !usage) return bad("asset, hash, kind or usage does not parse");
        std::optional<u64> bits;
        if (!cols[5].empty()) {
            bits = parse_hex(cols[5]);
            if (!bits) return bad("default_bits does not parse");
        }
        ScriptSchema& s = by_asset[*asset];
        s.asset = *asset;
        s.vars.push_back({.name_hash = *hash, .kind = *kind, .debug_name = cols[3].empty() ? display_name(*hash) : std::string(cols[3]),
                          .usage = *usage, .default_bits = bits});
    }
    std::vector<ScriptSchema> out;
    out.reserve(by_asset.size());
    for (auto& [asset, s] : by_asset) out.push_back(std::move(s));
    return out;
}

Status load_schemas(const std::filesystem::path& tsv) {
    std::ifstream in(tsv, std::ios::binary);
    if (!in) return Status(std::vector<Diagnostic>{refusal("SCR.SCHEMA.NO_FILE", "cannot read " + echo::path_utf8(tsv), 0)});
    std::ostringstream text;
    text << in.rdbuf();
    auto parsed = parse_schemas_tsv(text.str());
    if (!parsed.ok()) return Status(std::vector<Diagnostic>(parsed.diagnostics().begin(), parsed.diagnostics().end()));
    std::map<u64, std::shared_ptr<const ScriptSchema>> table;
    for (ScriptSchema& s : parsed.value()) table.emplace(s.asset, std::make_shared<const ScriptSchema>(std::move(s)));
    const std::scoped_lock held(schema_table().lock);
    schema_table().by_asset = std::move(table);
    return {};
}

std::shared_ptr<const ScriptSchema> schema_for(u64 asset) {
    KnownSchemas&          table = schema_table();
    const std::scoped_lock held(table.lock);
    const auto            at = table.by_asset.find(asset);
    return at == table.by_asset.end() ? nullptr : at->second;
}

void publish_schema(ScriptSchema schema) {
    const u64              asset = schema.asset;
    auto                   ready = std::make_shared<const ScriptSchema>(std::move(schema));
    KnownSchemas&          table = schema_table();
    const std::scoped_lock held(table.lock);
    table.by_asset.insert_or_assign(asset, std::move(ready));
}

std::string display_name(u64 symbol) {
    if (const char* name = detail::stock_debug_name(symbol)) return name;
    return hex64(symbol);
}

}  // namespace echo::script
