#include <algorithm>
#include <array>
#include <cctype>
#include "script_graphs.hpp"
#include "json_util.hpp"

#include <charconv>
#include <cmath>
#include <cstdio>

#include <echo/foundation/keys.hpp>
#include <echo/scripting/event_registry.hpp>
#include <ui/session.hpp>
#include <ui/audio_parts.hpp>
#include <ui/stock_scripts.hpp>
#include <ui/level_layers.hpp>
#include <ui/script_export.hpp>
#include <ui/finding_producers.hpp>

namespace echo::agent {

namespace {

ScriptServices& services() {
    static ScriptServices s;
    return s;
}

constexpr std::string_view kDifferPrefix = "rebuilt, it does not work the same";

// Bumped on every level_events rebuild, so level_symbols never shows a registry older than its own.
u64 g_events_generation = 0;

}  // namespace

void set_script_services(ScriptServices s) { services() = std::move(s); }
const ScriptServices& script_services() { return services(); }

std::string spec_binding(std::size_t entry, std::string_view key) { return "spec" + std::to_string(entry) + "_" + std::string(key); }

script::EventRegistry& level_events(const ui::EditorController& c) {
    static const script::EventTables tables = [] {
        const std::optional<std::filesystem::path> scripts = ui::find_stock_script_data();
        if (!scripts) return script::EventTables{};
        Result<script::EventTables> loaded = script::load_event_tables(scripts->parent_path());
        return loaded.has_value() ? std::move(loaded.value()) : script::EventTables{};
    }();
    static script::EventRegistry      registry;
    static const ui::EditorController* built_for = nullptr;
    static std::array<u64, 2>         built_at{};
    static u64                        built_graphs = 0;
    static std::size_t                built_project_events = 0;
    static std::string                built_map;
    const std::string                 map = script_map_name(c);
    // A graph-only edit (an OnEvent listener added) moves no document publish, so the graphs are keyed on their own.
    const script::GraphStore* const   store = c.session().graphs().get();
    const u64                         graphs = store && !ui::detail::g_mutant_events_key_ignores_graphs ? store->revision() : 0;
    const std::size_t                 project_events = c.session().project_events().all().size();
    const std::array<u64, 2>          content{c.document_generation(), c.content_revision()};   // a move changes no event
    if (built_for == &c && built_at == content && built_graphs == graphs && built_project_events == project_events &&
        built_map == map) {
        return registry;
    }
    registry.rebuild(c.document(), g_mutant_events_skip_graphs ? nullptr : c.session().graphs().get(), map, tables);
    for (const script::EventRef& e : c.session().project_events().all()) registry.restore(e.name, e.hash);
    built_for = &c;
    built_at  = content;
    built_graphs = graphs;
    built_project_events = project_events;
    built_map = map;
    ++g_events_generation;
    return registry;
}

const ui::SymbolChoiceIndex& level_symbols(const ui::EditorController& c) {
    static ui::SymbolChoiceIndex                        index;
    static const ui::EditorController*                  built_for = nullptr;
    static u64                                          built_at = 0;
    static std::string                                  built_map;
    static std::shared_ptr<const ui::SoundEventCatalog> built_sounds;
    static u64                                          built_events = 0;
    const script::EventRegistry&                        events = level_events(c);
    std::shared_ptr<const ui::SoundEventCatalog>        sounds = ui::sound_events();
    const std::string                                   map = script_map_name(c);
    if (built_for == &c && built_at == c.content_revision() && built_map == map && built_sounds == sounds &&
        built_events == g_events_generation) {
        return index;
    }
    index.rebuild({&events, sounds, c.session().graphs().get(), &c.session().names()});
    built_for    = &c;
    built_at     = c.content_revision();
    built_map    = map;
    built_sounds = std::move(sounds);
    built_events = g_events_generation;
    return index;
}

std::string script_map_name(const ui::EditorController& c) {
    if (services().map_name) return services().map_name(c);
    return c.session().map_name();
}

const script::NodeCatalog* script_node_catalog() {
    return services().node_catalog ? services().node_catalog() : ui::script_catalog();
}

const script::ProofLedger& agent_proof_ledger() {
    return services().proof_ledger ? services().proof_ledger() : ui::script_proof_ledger();
}


std::optional<u64> script_asset_of(std::string_view name) {
    int base = 10;
    if (name.starts_with("0x") || name.starts_with("0X")) {
        name.remove_prefix(2);
        base = 16;
    }
    u64 v{};
    const auto [end, ec] = std::from_chars(name.data(), name.data() + name.size(), v, base);
    if (name.empty() || ec != std::errc{} || end != name.data() + name.size()) return std::nullopt;
    return v;
}

std::optional<u64> event_of(const ui::EditorController& c, std::string_view text) {
    if (text.starts_with("0x") || text.starts_with("0X")) {
        const std::optional<u64> hash = text.size() <= 18 ? script_asset_of(text) : std::nullopt;
        return hash && *hash != 0 ? hash : std::nullopt;
    }
    const auto same = [text](std::string_view name) {
        return name.size() == text.size() && std::equal(name.begin(), name.end(), text.begin(), [](char x, char y) {
                   return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y));
               });
    };
    std::optional<u64> found;
    for (const auto& e : level_events(c).all()) {
        if (!same(e.name)) continue;
        if (found) return std::nullopt;   // only the hash says which of the two
        found = static_cast<u64>(e.hash);
    }
    return found;
}

std::vector<ScriptVerdict> script_verdicts(const ui::EditorController& c) {
    std::vector<ScriptVerdict> out;
    const ScriptServices&          sv      = services();
    const ui::StockScriptCatalog*  catalog = sv.stock_catalog ? sv.stock_catalog() : ui::shared_stock_script_catalog();
    if (catalog == nullptr || !c.session().is_open()) return out;

    const std::string map = script_map_name(c);
    std::vector<u64>  authored;
    if (const auto& store = c.session().graphs()) {
        for (const std::string& g : store->names()) {
            if (Result<keys::MapScopedKey> key = keys::map_scoped(map, g); key.has_value()) authored.push_back(static_cast<u64>(key.value().hash));
        }
    }
    const ui::StockLifts      lifts = sv.lifts ? sv.lifts() : ui::stock_lift_results();
    const ui::StockScriptsModel model = ui::stock_scripts_model(c.document(), *catalog, authored, &lifts);
    const bool host_copy = ui::host_copy_plan(c.session().settings(), map).ok();

    for (const ui::StockScriptEntry& e : model.scripts) {
        if (e.lifting) {
            if (sv.request_lift) sv.request_lift(e.asset);
            else ui::request_stock_lift(e.asset);
        }
        ScriptVerdict v;
        v.asset    = e.asset;
        v.role     = e.role;
        v.category = std::string(ui::category_label(e.category));
        v.on       = e.on();
        v.editable = e.editable_as_graph;
        v.why      = e.editable_as_graph ? std::string{} : e.not_editable;
        v.lift     = e.lifted;
        if (e.lifted && e.lifted->complete()) v.verdict = "equivalent";
        else if (e.lifted && e.lifted->reason.starts_with(kDifferPrefix)) v.verdict = "differ";
        else if (e.lifted) v.verdict = "refused";
        else v.verdict = "pending";
        // host_copy_script_refusal's outcomes (map_builder.hpp), from the same verdict.
        if (host_copy) {
            v.host_copy = v.verdict == "equivalent"                         ? "verified"
                          : v.verdict == "pending"                          ? "UI.EXPORT.HOST_COPY_CHECKING"
                          : e.lifted && ui::stock_lift_needs_compiler(*e.lifted) ? "UI.EXPORT.HOST_COPY_NEEDS_COMPILER"
                                                                            : "UI.EXPORT.HOST_COPY_STOCK_REF";
        }
        out.push_back(std::move(v));
    }
    return out;
}


namespace {

// `v[key]` into `out`, `fallback` when it is absent or null: false with `why` set when it is not a number, or absent
// with no fallback.
bool clip_number(const mcp::Json& v, std::string_view key, std::optional<double> fallback, double& out, std::string& why) {
    const mcp::Json* field = v.find(key);
    if (field == nullptr || field->is_null()) {
        if (!fallback) why = "`" + std::string(key) + "` is missing";
        out = fallback.value_or(0.0);
        return fallback.has_value();
    }
    if (!field->is_number()) {
        why = "`" + std::string(key) + "` is not a number";
        return false;
    }
    out = field->as_number();
    return true;
}

bool clip_micros(const mcp::Json& v, std::string_view key, std::optional<i64> fallback, i64& out, std::string& why) {
    double us = 0.0;
    if (!clip_number(v, key, fallback ? std::optional<double>(static_cast<double>(*fallback)) : std::nullopt, us, why)) return false;
    if (us != std::floor(us) || std::abs(us) > 9.0e15) {
        why = "`" + std::string(key) + "` is whole microseconds";
        return false;
    }
    out = static_cast<i64>(us);
    return true;
}

}  // namespace

mcp::Json clip_json(const script::NodeClip& clip) {
    using mcp::Json;
    Json curves = Json::array();
    for (const script::ClipCurve& cv : clip.curves) {
        Json keys = Json::array();
        for (const script::CurveKey& k : cv.keys) {
            Json key = Json::object();
            key.set("frame", static_cast<double>(k.frame));
            key.set("value", static_cast<double>(k.value));
            key.set("in_value", static_cast<double>(k.in_value));
            key.set("out_value", static_cast<double>(k.out_value));
            if (k.in_frame != k.frame) key.set("in_frame", static_cast<double>(k.in_frame));
            if (k.out_frame != k.frame) key.set("out_frame", static_cast<double>(k.out_frame));
            keys.push(std::move(key));
        }
        Json curve = Json::object();
        curve.set("port", cv.port);
        curve.set("lo", static_cast<double>(cv.lo));
        curve.set("hi", static_cast<double>(cv.hi));
        curve.set("keys", std::move(keys));
        curves.push(std::move(curve));
    }
    Json out = Json::object();
    out.set("start_us", static_cast<std::int64_t>(clip.start_us));
    out.set("end_us", static_cast<std::int64_t>(clip.end_us));
    out.set("length_us", static_cast<std::int64_t>(clip.length_us));
    out.set("fps", static_cast<double>(clip.fps));
    out.set("curves", std::move(curves));
    return out;
}

std::optional<script::NodeClip> clip_from_json(const mcp::Json& v, std::string& why) {
    if (!v.is_object()) {
        why = "`clip` is {start_us, end_us, length_us?, fps?, curves?:[{port, lo?, hi?, keys:[{frame, value, in_value?, out_value?}]}]}, or null";
        return std::nullopt;
    }
    script::NodeClip clip;
    double fps = 0.0;
    if (!clip_micros(v, "start_us", std::nullopt, clip.start_us, why) || !clip_micros(v, "end_us", std::nullopt, clip.end_us, why) ||
        !clip_micros(v, "length_us", clip.end_us, clip.length_us, why) || !clip_number(v, "fps", 30.0, fps, why)) {
        return std::nullopt;
    }
    clip.fps = static_cast<float>(fps);
    const mcp::Json& curves = v["curves"];
    if (!curves.is_null() && !curves.is_array()) {
        why = "`curves` is a list";
        return std::nullopt;
    }
    for (const mcp::Json& c : curves.items()) {
        const mcp::Json& keys = c["keys"];
        if (!c.is_object() || !c["port"].is_string() || !keys.is_array() || keys.size() == 0) {
            why = "each curve is {port, lo?, hi?, keys:[{frame, value, in_value?, out_value?}]} with at least one key";
            return std::nullopt;
        }
        script::ClipCurve curve;
        curve.port = c["port"].as_string();
        for (const mcp::Json& k : keys.items()) {
            double frame = 0.0, value = 0.0, in_value = 0.0, out_value = 0.0, in_frame = 0.0, out_frame = 0.0;
            if (!k.is_object() || !clip_number(k, "frame", std::nullopt, frame, why) || !clip_number(k, "value", std::nullopt, value, why) ||
                !clip_number(k, "in_value", value, in_value, why) || !clip_number(k, "out_value", value, out_value, why) ||
                !clip_number(k, "in_frame", frame, in_frame, why) || !clip_number(k, "out_frame", frame, out_frame, why)) {
                why = "'" + curve.port + "' key: " + (why.empty() ? std::string("each key is {frame, value, in_value?, out_value?}") : why);
                return std::nullopt;
            }
            curve.keys.push_back({static_cast<float>(frame), static_cast<float>(value), static_cast<float>(in_frame),
                                  static_cast<float>(in_value), static_cast<float>(out_frame), static_cast<float>(out_value)});
        }
        double lo = 0.0, hi = 0.0;
        if (!clip_number(c, "lo", curve.keys.front().frame, lo, why) || !clip_number(c, "hi", curve.keys.back().frame, hi, why)) {
            why = "'" + curve.port + "': " + why;
            return std::nullopt;
        }
        curve.lo = static_cast<float>(lo);
        curve.hi = static_cast<float>(hi);
        clip.curves.push_back(std::move(curve));
    }
    return clip;
}

}  // namespace echo::agent
