// F9 G6 (F9_FULL_DESIGN 4.9): the gamemode ops (mode.create, .rule, .basics, .part.add/.set/.remove, .build,
// .unbuild, .fix) and the gamemode read's mode fields. Each op is controller calls inside the batch's BatchScope,
// so one ec_edit is one undo step and the batch engine gives the dry run and $refs.

#include <algorithm>
#include <echo/persistence/minted_name.hpp>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <map>
#include <set>
#include <tuple>

#include <echo/distribution/kfclvl_format.hpp>
#include <echo/document-model/gameplay.hpp>
#include <echo/scripting/screen_nodes.hpp>
#include <ui/game_rules.hpp>
#include <ui/gamemode_build.hpp>
#include <ui/gamemode_checks.hpp>
#include <ui/gamemode_display.hpp>
#include <ui/gamemode_presets.hpp>
#include <ui/gamemode_ready.hpp>
#include <ui/gated_insert.hpp>
#include <ui/gamemode_screen.hpp>
#include <ui/gamemode_view.hpp>
#include <ui/screen_edits.hpp>
#include <ui/screen_kinds.hpp>
#include <ui/object_names.hpp>

#include "content.hpp"
#include "json_util.hpp"
#include "op_registry.hpp"
#include "script_graphs.hpp"

namespace echo::agent {
Json values_json(const model::mode::ModeSpec&);   // ops_values.cpp: the `values` read (FW 2.4)
}  // namespace echo::agent

namespace echo::agent {
namespace {

namespace gm = ui::gamemode;
namespace md = model::mode;

const char* gametype_of(std::string_view family) {
    return family == "arena" ? "echo_arena" : family == "combat" ? "echo_combat" : family == "social" ? "Social_2.0" : nullptr;
}

std::optional<model::rules::File> rules_file_of(std::string_view family) {
    if (family == "arena") return model::rules::File::ArenaRules;
    if (family == "combat") return model::rules::File::MapSettings;
    return std::nullopt;
}

// Read from the level files on each call: an agent read is rare, and the panels' cache lives in the app.
Result<ui::StockRules> level_stock_rules(const ui::EditorController& c) {
    return ui::stock_rules(ui::read_balance_list(c.session().document()), c.session().corpus(), c.session().settings().level_name);
}

std::vector<ui::RuleRow> level_rule_rows(const ui::StockRules& stock, model::rules::File file, const model::rules::Edits& edits) {
    const ui::StockRulesFile* listed = stock.file(file);
    if (listed == nullptr) return {};
    Result<std::vector<ui::RuleRow>> rows = ui::rule_rows(*listed, edits);
    return rows.has_value() ? std::move(rows.value()) : std::vector<ui::RuleRow>{};
}

bool plain_name(std::string_view s) {
    return !s.empty() && s.size() <= 63 && std::ranges::all_of(s, [](unsigned char c) { return std::isalnum(c) || c == '_'; });
}

bool is_mode_code(std::string_view code) { return code.starts_with("MODE.") || code.starts_with("GM."); }

const Diagnostic* find_code(const Status& status, std::string_view code) {
    for (const Diagnostic& d : status.diagnostics()) {
        if (d.code == code) return &d;
    }
    return nullptr;
}

std::string first_message(std::span<const Diagnostic> diags) { return diags.empty() ? std::string() : diags.front().message; }

struct ModeTools {
    const script::StarterLibrary* library{};
    const script::NodeCatalog*    catalog{};
    std::string                   why;
};

// The same starter library the template card, the checks and Build read.
ModeTools mode_tools() {
    ModeTools t;
    t.library = gm::mode_starter_library(&t.why);
    t.catalog = script_node_catalog();
    if (t.catalog == nullptr && t.why.empty()) t.why = "the node catalogue is not loaded";
    return t;
}

std::string param_kind(const script::StarterParam& p) {
    if (p.screen) return "screen";
    if (p.team) return "team";
    if (p.own_value) return "own_value";
    if (p.request) return "request";
    if (!p.choices.empty()) return "choice";
    if (!p.value_class.empty()) return "value";
    switch (p.type) {
        case script::PinType::Int: return "int";
        case script::PinType::Real: return "real";
        case script::PinType::Symbol: return "event";
        case script::PinType::Bool: return "bool";
        case script::PinType::Text:
        case script::PinType::FixedText: return "text";
        case script::PinType::Actor: return "actor";
        default: return std::string(script::pin_type_name(p.type));
    }
}

std::string choice_label(const script::StarterParam& p, const script::Literal& l) {
    const auto c = std::ranges::find_if(p.choices, [&](const script::StarterChoice& x) { return x.value.bits == l.bits; });
    return c == p.choices.end() ? std::string() : c->label;
}

Json literal_text(const script::StarterParam& p, const script::Literal& l) {
    if (p.team) return l.bits == 0 ? "blue" : "orange";
    if (!p.choices.empty()) return choice_label(p, l);
    char buf[32];
    switch (l.type) {
        case script::PinType::Int: std::snprintf(buf, sizeof buf, "%lld", static_cast<long long>(l.bits)); return buf;
        case script::PinType::Real: std::snprintf(buf, sizeof buf, "%g", static_cast<double>(std::bit_cast<float>(static_cast<u32>(l.bits)))); return buf;
        case script::PinType::Bool: return l.bits ? "true" : "false";
        case script::PinType::Text:
        case script::PinType::FixedText: return l.text;
        default: return id_json(HexKey(l.bits, foundation::k0xHex16));
    }
}

struct PatternFacts {
    std::string tier, sentence;
    bool        server{};   // its sends are family requests, so Build gates them behind the server test
};

// Pattern proof and authority depend only on the shipped pattern, the catalogue and the ledger, so the cache lives
// until the ledger changes; main thread.
const PatternFacts& pattern_facts(const script::Starter& pattern, std::string_view family, const script::NodeCatalog& catalog) {
    static std::map<std::string, PatternFacts, std::less<>> cache;
    static const script::ProofLedger* judged_by{};
    if (judged_by != &agent_proof_ledger()) {
        cache.clear();
        judged_by = &agent_proof_ledger();
    }
    const std::string key = pattern.key + "|" + std::string(family);
    if (const auto it = cache.find(key); it != cache.end()) return it->second;
    const script::PatternStatus status = script::pattern_status(pattern, catalog, agent_proof_ledger());
    script::AuthoredGraph gated = pattern.graph;
    PatternFacts facts{std::string(script::proof_name(status.tier)), status.sentence,
                       !gm::server_gate(gated, family, gm::event_roles_text(), catalog).empty()};
    return cache.emplace(key, std::move(facts)).first->second;
}

Json proof_value(const script::PatternStatus& status, std::size_t nodes) {
    Json gaps = Json::array();
    std::set<u64> nodes_with_gaps;   // a node can have several unproven keys; node 0 is the module, not a node
    for (const script::ProofGap& g : status.gaps) {
        Json row = Json::array();
        row.push(static_cast<u64>(g.node));
        row.push(g.key);
        row.push(g.why);
        gaps.push(std::move(row));
        if (g.node != 0) nodes_with_gaps.insert(static_cast<u64>(g.node));
    }
    Json out = Json::object();
    out.set("tier", std::string(script::proof_name(status.tier)));
    out.set("proven_nodes", static_cast<u64>(nodes - std::min(nodes, nodes_with_gaps.size())));
    out.set("columns", "[node, key, why]");
    out.set("unchecked", std::move(gaps));
    if (status.tier != script::Proof::Proven) out.set("warning", status.sentence);
    return out;
}

Result<foundation::KeyText> string_failed(std::string code, std::string message) {
    return Result<foundation::KeyText>(std::vector<Diagnostic>{agent_error(std::move(code), std::move(message))});
}

// An actor or screen arg named by a $ref, handle or name becomes actor:<nodeid>; a screen's |component|element tail stays.
Result<foundation::KeyText> actor_literal(const OpContext& ctx, const std::string& value) {
    if (value.starts_with("actor:")) return Result<foundation::KeyText>(value);
    const std::size_t bar = value.find('|');
    const Result<std::vector<std::string>> targets = resolve_targets(ctx, Json(value.substr(0, bar)), 1);
    if (!targets.ok()) return Result<foundation::KeyText>(std::vector<Diagnostic>(targets.diagnostics().begin(), targets.diagnostics().end()));
    if (targets.value().size() != 1) return string_failed("E_PART_ARGS", "'" + value + "' names " + std::to_string(targets.value().size()) + " objects; an actor arg names one");
    const Result<std::vector<ActorId>> live = live_actors(ctx, targets.value());
    if (!live.ok()) return Result<foundation::KeyText>(std::vector<Diagnostic>(live.diagnostics().begin(), live.diagnostics().end()));
    const model::Actor* actor = model::find_actor(ctx.shell.document(), live.value().front());
    if (actor == nullptr) return string_failed("E_TARGET_GONE", "'" + value + "' is gone");
    foundation::KeyText literal({}, HexKey(static_cast<u64>(actor->nodeid), foundation::kActor16), IdKind::Actor);
    if (bar != std::string::npos) literal.text(std::string_view(value).substr(bar));
    return Result<foundation::KeyText>(std::move(literal));
}

Result<foundation::KeyText> arg_literal(const OpContext& ctx, const script::Starter& pattern, const script::StarterParam& p, const Json& v) {
    const std::string where = "mode.part: " + pattern.key + "." + p.name;
    if (p.screen || p.type == script::PinType::Actor) {
        if (!v.is_string()) return string_failed("E_PART_ARGS", where + " is an object: a $ref, an id or actor:<nodeid>");
        Result<foundation::KeyText> literal = actor_literal(ctx, v.as_string());
        if (!literal.ok() || !p.screen) return literal;
        const Result<script::ScreenBinding> bound = gm::resolve_screen_arg(ctx.shell.document(), literal.value());
        if (!bound.ok()) return string_failed("E_PART_SCREEN", where + ": " + first_message(bound.diagnostics()));
        return literal;
    }
    if (!p.value_class.empty()) {
        if (!v.is_string() || v.as_string().empty()) return string_failed("E_PART_ARGS", where + " is a value key or own:<name>; ec_read gamemode lists `values`");
        return Result<foundation::KeyText>(v.as_string());
    }
    if (p.own_value) {
        if (!v.is_string() || !script::valid_own_name(v.as_string())) {
            return string_failed("E_PART_ARGS", where + " is an own value name (no own: prefix): 1 to 40 lower-case letters, digits or _, starting with a letter");
        }
        return Result<foundation::KeyText>(v.as_string());
    }
    if (!p.choices.empty() && !p.trigger) {
        std::string labels;
        for (const script::StarterChoice& c : p.choices) labels += (labels.empty() ? "" : ", ") + c.label;
        if (!v.is_string() || std::ranges::none_of(p.choices, [&](const script::StarterChoice& c) { return c.label == v.as_string(); })) {
            return string_failed("E_PART_ARGS", where + " is one of " + labels);
        }
        return Result<foundation::KeyText>(v.as_string());
    }
    if (p.team) {
        if (v.as_string() != "blue" && v.as_string() != "orange") return string_failed("E_PART_ARGS", where + " is blue or orange");
        return Result<foundation::KeyText>(v.as_string());
    }
    switch (p.type) {
        case script::PinType::Int:
        case script::PinType::Real: {
            if (!v.is_number()) return string_failed("E_PART_ARGS", where + " takes a number");
            const double n = v.as_number();
            if (p.type == script::PinType::Int && n != std::floor(n)) return string_failed("E_PART_ARGS", where + " takes a whole number");
            if (p.minimum && n < *p.minimum) {
                char text[96];
                std::snprintf(text, sizeof text, " is at least %g", *p.minimum);
                return string_failed("E_PART_ARGS", where + text);
            }
            return Result<foundation::KeyText>(*json_literal(v));
        }
        case script::PinType::Bool:
            if (!v.is_bool()) return string_failed("E_PART_ARGS", where + " takes true or false");
            return Result<foundation::KeyText>(*json_literal(v));
        case script::PinType::Symbol:
            if (!v.is_string() || v.as_string().empty()) return string_failed("E_PART_ARGS", where + " is an event name or 0x<hash>; ec_read script events lists them");
            return Result<foundation::KeyText>(v.as_string());
        case script::PinType::SoundSymbol:
            if (!v.is_string() || v.as_string().empty() || v.as_string().starts_with("0x"))
                return string_failed("E_PART_ARGS", where + " is a sound event's name; ec_read catalog sounds lists them");
            if (const std::optional<Diagnostic> unknown = gm::sound_name_refusal(v.as_string())) return string_failed("E_PART_SOUND", where + ": " + unknown->message);
            return Result<foundation::KeyText>(v.as_string());
        default:
            if (!v.is_string()) return string_failed("E_PART_ARGS", where + " takes a string");
            return Result<foundation::KeyText>(v.as_string());
    }
}

std::string param_list(const script::Starter& pattern) {
    std::string out;
    for (const script::StarterParam& p : pattern.params) out += (out.empty() ? "" : ", ") + p.name;
    return out.empty() ? "none" : out;
}

// `base` with `args` applied (null removes an arg), sorted by name, every required param present, then planned
// alone so the builder's own refusals (an unknown event, a mixed chain) surface on this op, not at Build.
Result<std::vector<md::PartArg>> merged_args(const OpContext& ctx, const ModeTools& tools, const md::ModeSpec& spec, const script::Starter& pattern,
                                             const Json& args, std::vector<md::PartArg> base) {
    using R = Result<std::vector<md::PartArg>>;
    const auto refuse = [](std::string code, std::string message) { return R(std::vector<Diagnostic>{agent_error(std::move(code), std::move(message))}); };
    if (!args.is_null() && !args.is_object()) return refuse("E_PART_ARGS", "mode.part: `args` is an object of param names");
    for (std::size_t i = 0; i < args.keys().size(); ++i) {
        const std::string& name = args.keys()[i];
        const auto param = std::ranges::find(pattern.params, name, &script::StarterParam::name);
        if (param == pattern.params.end()) return refuse("E_PART_ARGS", "mode.part: " + pattern.key + " has no param '" + name + "'; its params: " + param_list(pattern));
        const auto at = std::ranges::find(base, name, &md::PartArg::name);
        if (args.items()[i].is_null()) {
            if (at != base.end()) base.erase(at);
            continue;
        }
        Result<foundation::KeyText> literal = arg_literal(ctx, pattern, *param, args.items()[i]);
        if (!literal.ok()) return R(std::vector<Diagnostic>(literal.diagnostics().begin(), literal.diagnostics().end()));
        if (at != base.end()) at->literal = literal.value();
        else base.push_back({name, literal.value()});
    }
    std::ranges::sort(base, {}, &md::PartArg::name);
    if (const std::optional<Diagnostic> event = gm::name_event_args(ctx.shell, pattern, base)) return refuse("E_PART_ARGS", "mode.part: " + event->message);
    std::string missing;
    for (const script::StarterParam& p : pattern.params) {
        if (!p.fallback && !script::param_optional(pattern, p) && std::ranges::find(base, p.name, &md::PartArg::name) == base.end()) {
            missing += (missing.empty() ? "" : ", ") + p.name;
        }
    }
    if (!missing.empty()) return refuse("E_PART_ARGS", "mode.part: " + pattern.key + " needs " + missing);

    md::ModeSpec alone = spec;
    alone.template_key.clear();
    alone.parts = {md::ModePart{1, pattern.key, base}};
    alone.next_part_id = 2;
    const Result<gm::BuildPlan> plan = gm::plan_mode_graph(alone, ctx.shell.document(), *tools.library, *tools.catalog);
    if (!plan.ok()) {
        const Diagnostic& d = plan.diagnostics().front();
        return refuse(d.code.starts_with("GM.SCREEN") ? "E_PART_SCREEN" : "E_PART_ARGS", "mode.part: " + d.code + ": " + d.message);
    }
    return R(std::move(base));
}

Result<const script::Starter*> offered_pattern(const ModeTools& tools, const md::ModeSpec& spec, const Json& key) {
    using R = Result<const script::Starter*>;
    const auto refuse = [](std::string code, std::string message) { return R(std::vector<Diagnostic>{agent_error(std::move(code), std::move(message))}); };
    if (!key.is_string()) return refuse("E_ARGS", "mode.part.add: `pattern` names a pattern; ec_read gamemode lists `patterns`");
    const gm::PartOffer offer = gm::part_offer(*tools.library, spec.family, key.as_string());
    if (offer.pattern == nullptr) return refuse("E_PART_UNKNOWN", "mode.part.add: no pattern '" + key.as_string() + "'; ec_read gamemode lists `patterns`");
    const bool gate_skipped = gm::detail::parts_mutant() == gm::detail::PartsMutant::AgentFamilyOnly && offer.code == "GM.PART.NOT_OFFERED";
    if (!offer.offered && !gate_skipped) {
        return refuse(offer.code == "GM.PART.FAMILY" ? "E_PART_FAMILY" : "E_PART_NOT_OFFERED",
                      "mode.part.add: " + key.as_string() + " is not offered on " + spec.family + ": " + offer.why);
    }
    if (const std::optional<Diagnostic> one = gm::one_per_mode_refusal(spec, key.as_string())) {
        return refuse("E_PART_ONE_PER_MODE", "mode.part.add: " + one->message);
    }
    return R(offer.pattern);
}

std::optional<u32> part_id_of(const Json& v) {
    if (!v.is_number() || v.as_number() < 1 || v.as_number() != std::floor(v.as_number())) return std::nullopt;
    return static_cast<u32>(v.as_number());
}

Result<OpResult> tools_failed(const char* op, const ModeTools& tools) {
    return failed("E_UNAVAILABLE", std::string(op) + ": the patterns are not loaded in this editor (" + tools.why + ")");
}

// The part as Build places it (its args, its server gate), judged with the level's document as add_pattern is
// (S3-M3): args change source forms, so the template's tier is not the part's.
Json part_proof(const ui::EditorController& c, const ModeTools& tools, const md::ModeSpec& spec, const md::ModePart& part) {
    const script::Starter* pattern = tools.library->find_pattern(part.pattern);
    md::ModeSpec alone = spec;
    alone.template_key.clear();
    alone.parts = {part};
    const Result<gm::BuildPlan> plan = gm::plan_mode_graph(alone, c.document(), *tools.library, *tools.catalog);
    if (pattern == nullptr || !plan.ok()) {
        Json pending = Json::object();
        pending.set("tier", "pending");
        pending.set("warning", "Judged once the part builds: " + first_message(plan.diagnostics()));
        return pending;
    }
    if (g_mutant_part_proof_from_template) {
        return proof_value(script::pattern_status(*pattern, *tools.catalog, agent_proof_ledger()), pattern->graph.nodes.size());
    }
    std::vector<u32> nodes;
    nodes.reserve(plan.value().graph.nodes.size());
    for (const script::GraphNode& n : plan.value().graph.nodes) nodes.push_back(n.id);
    const script::PatternStatus status =
        script::inserted_status(*pattern, plan.value().graph, nodes, *tools.catalog, c.document(), agent_proof_ledger(),
                                &c.session().project_events());
    return proof_value(status, nodes.size());
}

OpResult part_result(const md::ModePart& part, Json proof) {
    OpResult result;
    Json v = Json::object();
    v.set("part", static_cast<u64>(part.id));
    v.set("pattern", part.pattern);
    v.set("proof", std::move(proof));
    result.value_json = v.dump();
    return result;
}

Result<OpResult> run_mode_create(OpContext& ctx, const Json& args) {
    const ModeTools tools = mode_tools();
    if (!tools.library || !tools.catalog) return tools_failed("mode.create", tools);
    std::string why;
    const gm::Presets* presets = gm::mode_presets(&why);
    if (presets == nullptr) return failed("E_UNAVAILABLE", "mode.create: the presets are not loaded (" + why + ")");
    const std::string family = args["family"].is_string() ? args["family"].as_string() : gm::request_family(ctx.shell);
    std::string key = args["preset"].is_string() ? args["preset"].as_string() : std::string();
    if (key.empty() && args["intent"].is_string()) {
        const gm::Intents* intents = gm::mode_intents(&why);
        if (intents == nullptr) return failed("E_UNAVAILABLE", "mode.create: the intents are not loaded (" + why + ")");
        const Result<const gm::Preset*> offered = gm::intent_preset(*intents, *presets, args["intent"].as_string(), family);
        if (!offered.has_value()) {
            const Diagnostic& d = offered.diagnostics().front();
            return failed(d.code == "E_INTENT_UNAVAILABLE" ? "E_INTENT_UNAVAILABLE" : "E_NOT_FOUND",
                          "mode.create: " + d.message + (d.code == "E_INTENT_UNAVAILABLE" ? "" : "; ec_read gamemode lists `intents`"));
        }
        key = offered.value()->key;
    }
    const gm::Preset* preset = presets->find(key);
    if (preset == nullptr) {
        return failed("E_NOT_FOUND", "mode.create: no preset \"" + key + "\"; {\"k\":\"catalog\",\"domain\":\"gamemode_presets\"} lists them, and `intents` in ec_read gamemode");
    }
    if (preset->family != "*" && preset->family != family) {
        return failed("E_PRESET_FAMILY", "mode.create: " + preset->title + " is a " + preset->family + " preset; this level plays " + family);
    }
    // A level with no stored mode reads as social until its family is set, as mode.template sets it.
    if (ctx.shell.mode().family != family) {
        const Status set = ctx.shell.set_mode(md::mode_from_preset(family, gametype_of(family), {}), std::nullopt, "Mode family");
        if (!set.ok()) return settle(set, {});
    }
    const bool rules_only = args["rules_only"].as_bool();
    const Status status = g_mutant_mode_create_unapplied ? Status{}
                          : rules_only ? gm::apply_preset(ctx.shell, *presets, *tools.library, *tools.catalog, key, args["discard_edits"].as_bool(), args["replace_own"].as_bool())
                                       : gm::use_ready_mode(ctx.shell, ctx.shell.session().graphs().get(), key,
                                                            {.discard_edits = args["discard_edits"].as_bool(), .replace_own = args["replace_own"].as_bool()});
    if (const Diagnostic* edited = find_code(status, "MODE.GRAPH.EDITED")) {
        return failed("E_GRAPH_EDITED", edited->message + " mode.create {discard_edits:true} replaces the edits.");
    }
    if (const Diagnostic* own = find_code(status, "GM.BUILD.OWN_GRAPH")) {
        return failed("E_OWN_GRAPH", own->message + " mode.create {replace_own:true} builds beside it.");
    }
    if (!status.ok()) return settle(status, {});
    const md::ModeSpec   made = ctx.shell.mode();
    const gm::GraphState state = gm::graph_state(made, ctx.shell.session().graphs().get(), *tools.library, ctx.shell);
    Json v = Json::object();
    v.set("preset", key);
    if (args["intent"].is_string()) v.set("intent", args["intent"].as_string());
    v.set("parts", static_cast<u64>(made.parts.size()));
    v.set("graph_state", std::string(gm::graph_state_name(state)));
    if (state != gm::GraphState::Current && !made.parts.empty()) {
        v.set("next", "set each part's picks with mode.part.set (ec_read gamemode lists the findings), then mode.build");
    }
    OpResult result;
    result.value_json = v.dump();
    return settle(status, std::move(result));
}

Result<OpResult> run_mode_rule(OpContext& ctx, const Json& args) {
    md::ModeSpec spec = ctx.shell.mode();
    const std::optional<model::rules::File> file = rules_file_of(spec.family);
    if (!file) return failed("E_RULE_UNKNOWN", "mode.rule: " + spec.family + " has no rules file");
    const bool reset = args["reset"].is_string();
    const std::string& key = reset ? args["reset"].as_string() : args["key"].as_string();
    // A "spawn_timers|*" field takes the body's own keys, as `rule_fields` lists them.
    const model::rules::Field* field = model::rules::field_for(*file, key);
    if (field != nullptr && field->path != key) {
        const Result<ui::StockRules>   stock = level_stock_rules(ctx.shell);
        const std::vector<ui::RuleRow> rows = stock.has_value() ? level_rule_rows(stock.value(), *file, spec.rules) : std::vector<ui::RuleRow>{};
        if (std::ranges::find(rows, key, &ui::RuleRow::path) == rows.end()) field = nullptr;
    }
    if (field == nullptr) {
        return failed("E_RULE_UNKNOWN", "mode.rule: \"" + key + "\" is not a rule of " + spec.family + " (" + std::string(model::rules::file_key(*file)) +
                                            "); ec_read gamemode lists `rule_fields`");
    }
    model::rules::Edits edits = spec.rules;
    if (reset) {
        edits.erase({*file, key});
    } else if (field->kind == model::rules::Kind::Bool) {
        if (!args["value"].is_bool()) return failed("E_RULE_RANGE", "mode.rule: " + key + " takes true or false");
        edits[{*file, key}] = args["value"].as_bool() ? "true" : "false";
    } else {
        if (!args["value"].is_number()) return failed("E_RULE_RANGE", "mode.rule: " + key + " takes a number");
        const double value = args["value"].as_number();
        const std::vector<Diagnostic> range = model::rules::check_value(*field, key, value);
        if (!range.empty()) return failed("E_RULE_RANGE", "mode.rule: " + range.front().message);
        edits[{*file, key}] = model::rules::format_literal(*field, value, field->kind == model::rules::Kind::Int ? "0" : "0.0");
    }
    spec.rules = edits;
    return settle(ctx.shell.set_mode(std::move(spec), std::move(edits), "Set " + std::string(field->label)), {});
}

Result<OpResult> run_mode_rules_source(OpContext& ctx, const Json& args) {
    if (!args["level"].is_string()) {
        return failed("E_ARGS", "mode.rules_source: level is the level whose settings file the rules come from; ec_read gamemode lists rules_file.sources");
    }
    const std::string& level = args["level"].as_string();
    const Status       done = ui::set_rules_source(ctx.shell, level, args["drop_lost"].as_bool());
    OpResult result;
    if (done.ok()) {
        Json v = Json::object();
        v.set("source", level);
        result.value_json = v.dump();
    }
    return settle(done, std::move(result));
}

Result<OpResult> run_mode_basics(OpContext& ctx, const Json& args) {
    md::ModeSpec spec = ctx.shell.mode();
    if (args["family"].is_string() && args["family"].as_string() != spec.family) {
        const std::string& family = args["family"].as_string();
        const char* gametype = gametype_of(family);
        if (gametype == nullptr) return failed("E_ARGS", "mode.basics: family is arena, combat or social");
        spec.family = family;
        spec.gametypes = {gametype};
        spec.combat_mode.clear();
    }
    if (args.find("submode")) {
        const std::string submode = args["submode"].as_string() == "deathmatch" ? std::string() : args["submode"].as_string();
        if (spec.family != "combat" && !submode.empty()) return failed("E_ARGS", "mode.basics: only combat has sub-modes");
        const std::vector<std::string>& keys = ui::combat_submode_keys();
        if (!submode.empty() && std::ranges::find(keys, submode) == keys.end()) {
            std::string list;
            for (const std::string& k : keys) list += ", " + k;
            return failed("E_ARGS", "mode.basics: sub-mode is deathmatch" + list);
        }
        spec.combat_mode = submode;
    }
    if (args.find("variant")) {
        if (!plain_name(args["variant"].as_string())) return failed("E_ARGS", "mode.basics: variant is the gametype Play starts, letters, digits and _");
        if (spec.gametypes.empty()) spec.gametypes.push_back(args["variant"].as_string());
        else spec.gametypes.front() = args["variant"].as_string();
    }
    if (args.find("gametype")) {
        const std::string& gametype = args["gametype"].as_string();
        if (!kfclvl::is_valid_gametype(gametype)) return failed("E_ARGS", "mode.basics: gametype is 1-63 of A-Z, a-z, 0-9, _ and .");
        if (spec.gametypes.empty()) spec.gametypes.push_back(gametype);
        else spec.gametypes.front() = gametype;
    }
    if (args.find("name")) {
        spec.name = gm::legal_mode_name(args["name"].as_string(), false);   // "Zone Points" is Zone_Points, as on the page
        if (spec.name.empty()) return failed("E_ARGS", "mode.basics: name needs a letter or a digit");
    }
    if (args.find("team_size")) {
        const u32 most = g_mutant_team_cap_16 ? md::kMaxPlayers : md::kMaxPlayers / md::kTeamCount;
        const std::optional<u32> size = part_id_of(args["team_size"]);
        if (!size && args["team_size"].as_number(-1) != 0) return failed("E_ARGS", "mode.basics: team_size is a whole number 0.." + std::to_string(most));
        if (size && *size > most) {
            return failed("E_RANGE", "mode.basics: a match has " + std::to_string(md::kMaxPlayers) + " player slots for two teams, so team_size is at most " +
                                         std::to_string(most));
        }
        spec.team_size = size.value_or(0);
    }
    const Status status = ctx.shell.set_mode(std::move(spec), std::nullopt, "Mode basics");
    if (!status.ok()) return settle(status, {});
    Json v = Json::object();
    v.set("runs_as", gm::runs_as(ctx.shell.mode(), gm::identity_table().rows));
    OpResult result;
    result.value_json = v.dump();
    return settle(status, std::move(result));
}

Result<OpResult> run_part_add(OpContext& ctx, const Json& args) {
    const ModeTools tools = mode_tools();
    if (!tools.library || !tools.catalog) return tools_failed("mode.part.add", tools);
    md::ModeSpec spec = ctx.shell.mode();
    if (spec.family == "social") return failed("E_PART_FAMILY", "mode.part.add: social levels run no mode logic");
    const Result<const script::Starter*> pattern = offered_pattern(tools, spec, args["pattern"]);
    if (!pattern.ok()) return failed_from(pattern);
    Result<std::vector<md::PartArg>> merged = merged_args(ctx, tools, spec, *pattern.value(), args["args"], {});
    if (!merged.ok()) return failed_from(merged);
    const md::ModePart part{spec.next_part_id, pattern.value()->key, std::move(merged.value())};
    if (!g_mutant_mode_part_not_applied) {
        spec.parts.push_back(part);
        ++spec.next_part_id;
    }
    if (spec.name.empty()) spec.name = "custom_" + spec.family;
    spec.kind = md::derived_kind(spec);
    const Status status = ctx.shell.set_mode(std::move(spec), std::nullopt, "Add " + pattern.value()->title);
    return settle(status, part_result(part, part_proof(ctx.shell, tools, ctx.shell.mode(), part)));
}

Result<OpResult> run_part_set(OpContext& ctx, const Json& args) {
    const ModeTools tools = mode_tools();
    if (!tools.library || !tools.catalog) return tools_failed("mode.part.set", tools);
    md::ModeSpec spec = ctx.shell.mode();
    const std::optional<u32> id = part_id_of(args["id"]);
    const auto part = id ? std::ranges::find(spec.parts, *id, &md::ModePart::id) : spec.parts.end();
    if (part == spec.parts.end()) return failed("E_NOT_FOUND", "mode.part.set: the mode has no part " + args["id"].dump() + "; ec_read gamemode lists `parts`");
    const script::Starter* pattern = tools.library->find_pattern(part->pattern);
    if (pattern == nullptr) return failed("E_PART_UNKNOWN", "mode.part.set: part " + std::to_string(*id) + "'s pattern '" + part->pattern + "' is not shipped; remove it");
    Result<std::vector<md::PartArg>> merged = merged_args(ctx, tools, spec, *pattern, args["args"], part->args);
    if (!merged.ok()) return failed_from(merged);
    // The Gamemode page writes a part one arg at a time through gm::set_part_arg; the agent writes each changed arg
    // the same way, so both paths leave the same args under the same "Set <arg>" undo label.
    std::vector<md::PartArg> writes;
    for (const md::PartArg& old : part->args)
        if (std::ranges::find(merged.value(), old.name, &md::PartArg::name) == merged.value().end()) writes.push_back({old.name, {}});
    for (const md::PartArg& now : merged.value()) {
        const auto old = std::ranges::find(part->args, now.name, &md::PartArg::name);
        if (old == part->args.end() || !(old->literal == now.literal)) writes.push_back(now);
    }
    Status status;
    for (const md::PartArg& arg : writes)
        if (status = gm::set_part_arg(ctx.shell, *id, arg.name, arg.literal); !status.ok()) break;
    md::ModePart changed = *part;
    changed.args = std::move(merged.value());
    return settle(status, part_result(changed, part_proof(ctx.shell, tools, ctx.shell.mode(), changed)));
}

Result<OpResult> run_part_remove(OpContext& ctx, const Json& args) {
    const md::ModeSpec spec = ctx.shell.mode();
    const std::optional<u32> id = part_id_of(args["id"]);
    if (!id || std::ranges::find(spec.parts, *id, &md::ModePart::id) == spec.parts.end()) {
        return failed("E_NOT_FOUND", "mode.part.remove: the mode has no part " + args["id"].dump());
    }
    return settle(gm::remove_part(ctx.shell, *id), {});
}

script::GraphStore* graph_store(OpContext& ctx) { return ctx.shell.session().graphs().get(); }

Result<OpResult> run_mode_build(OpContext& ctx, const Json& args) {
    const ModeTools tools = mode_tools();
    if (!tools.library || !tools.catalog) return tools_failed("mode.build", tools);
    script::GraphStore* store = graph_store(ctx);
    if (store == nullptr) return failed("E_NO_LEVEL", "mode.build: no level is open");
    const Result<gm::BuildPlan> plan = gm::plan_mode_graph(ctx.shell.mode(), ctx.shell.document(), *tools.library, *tools.catalog);
    if (!plan.ok()) return failed_from(plan);
    const Status status = gm::build_mode_graph(ctx.shell, *store, plan.value(), args["discard_edits"].as_bool(), args["replace_own"].as_bool());
    if (const Diagnostic* edited = find_code(status, "MODE.GRAPH.EDITED")) {
        return failed("E_GRAPH_EDITED", edited->message + " mode.build {discard_edits:true} rebuilds over the edits.");
    }
    if (const Diagnostic* own = find_code(status, "GM.BUILD.OWN_GRAPH")) {
        return failed("E_OWN_GRAPH", own->message + " mode.build {replace_own:true} builds beside it.");
    }
    if (!status.ok()) return settle(status, {});
    const md::ModeSpec built = ctx.shell.mode();
    Json v = Json::object();
    v.set("graph", gm::mode_graph_name(built, *store, script_map_name(ctx.shell)).value_or(plan.value().graph_name));
    v.set("state", std::string(gm::graph_state_name(gm::graph_state(built, store, *tools.library, ctx.shell))));
    v.set("gates", static_cast<u64>(plan.value().gates.size()));
    v.set("proof", proof_value(gm::mode_graph_status(plan.value().graph, *tools.catalog, ctx.shell.document(), agent_proof_ledger(), &ctx.shell.session().project_events()), plan.value().graph.nodes.size()));
    OpResult result;
    result.value_json = v.dump();
    return settle(status, std::move(result));
}

Result<OpResult> run_mode_unbuild(OpContext& ctx, const Json& args) {
    script::GraphStore* store = graph_store(ctx);
    if (store == nullptr) return failed("E_NO_LEVEL", "mode.unbuild: no level is open");
    return settle(gm::unbuild_mode_graph(ctx.shell, *store, args["delete_graph"].as_bool()), {});
}

// The Gamemode page's Reset to Stock: the family's stock mode, one undo step.
Result<OpResult> run_mode_reset(OpContext& ctx, const Json&) {
    script::GraphStore* store = graph_store(ctx);
    if (store == nullptr) return failed("E_NO_LEVEL", "mode.reset: no level is open");
    return settle(gm::reset_to_stock(ctx.shell, store), {});
}

// Building is always the explicit mode.build (m5): the build and unbuild arms are left for it.
Result<OpResult> run_mode_fix(OpContext& ctx, const Json& args) {
    std::set<std::string, std::less<>> wanted;
    for (const Json& code : args["codes"].items()) wanted.insert(code.as_string());
    const auto fixable = [&](const ui::PreflightFinding& f) {
        if (!is_mode_code(f.code) || f.fix == ui::PreflightFix::None) return false;
        if (!g_mutant_mode_fix_builds && (f.fix == ui::PreflightFix::BuildModeGraph || f.fix == ui::PreflightFix::UnbuildModeGraph)) return false;
        return wanted.empty() || wanted.contains(f.code);
    };
    Json applied = Json::array();
    // A graph finding's subject is its graph: two ungated graphs are two fixes.
    const auto subject = [](const ui::PreflightFinding& f) {
        return std::tuple(f.code, f.part, g_mutant_mode_fix_per_code ? std::string() : f.graph);
    };
    std::set<std::tuple<std::string, u32, std::string>> tried;
    // Each fix can change the list (a removed part renumbers nothing but drops its findings), so it is re-read.
    for (;;) {
        const std::vector<ui::PreflightFinding> findings = preflight_findings(ctx.shell, ui::PreflightIntent::Play);
        const auto next = std::ranges::find_if(findings, [&](const ui::PreflightFinding& f) { return fixable(f) && !tried.contains(subject(f)); });
        if (next == findings.end()) break;
        tried.insert(subject(*next));
        const Status status = ui::apply_fix(ctx.shell, *next, {});
        if (!status.ok()) return settle(status, {});
        Json row = Json::object();
        row.set("code", next->code);
        row.set("fix", std::string(ui::preflight_fix_id(next->fix)));
        if (next->part != 0) row.set("part", static_cast<u64>(next->part));
        if (!next->graph.empty()) row.set("graph", next->graph);
        applied.push(std::move(row));
    }
    Json left = Json::array();
    for (const ui::PreflightFinding& f : preflight_findings(ctx.shell, ui::PreflightIntent::Play)) {
        if (!is_mode_code(f.code) || f.severity == Severity::Info) continue;
        Json row = Json::object();
        row.set("code", f.code);
        if (f.fix == ui::PreflightFix::BuildModeGraph) row.set("next", "mode.build");
        else if (f.fix == ui::PreflightFix::UnbuildModeGraph) row.set("next", "mode.unbuild");
        left.push(std::move(row));
    }
    Json v = Json::object();
    v.set("applied", std::move(applied));
    v.set("left", std::move(left));
    OpResult result;
    result.value_json = v.dump();
    return result;
}

// Make scoreboard, the Gamemode page's button: one implementation, so the op refuses what the page refuses.
Result<OpResult> run_mode_scoreboard(OpContext& ctx, const Json& args) {
    const ContentServices& content = content_services();
    if (!content.text_donor || !content.stock_canvas_bytes) return failed("E_UNAVAILABLE", "mode.scoreboard: the stock canvases cannot be read here");
    if (!args["screen"].is_string()) return failed("E_PART_SCREEN", "mode.scoreboard: screen is a screens[].actor, a $ref or an id");
    // Only the screen object is needed: resolve_screen_arg would refuse a page with no text yet, which is what this op fills.
    const std::string named = args["screen"].as_string();
    const Result<foundation::KeyText> literal = actor_literal(ctx, named.substr(0, named.find('|')));
    if (!literal.ok()) return failed_from(literal);
    u64 nodeid = 0;
    bool parsed = !literal.value().text_form().has_value();
    if (const auto text = literal.value().text_form()) {
        const std::string_view hex = text->substr(6);
        parsed = std::from_chars(hex.data(), hex.data() + hex.size(), nodeid, 16).ec == std::errc{};
    } else {
        nodeid = literal.value().key_value(0);
    }
    const model::Actor* screen = parsed ? model::find_actor_by_nodeid(ctx.shell.document(), static_cast<ActorNameHash>(nodeid)) : nullptr;
    if (screen == nullptr) return failed("E_PART_SCREEN", "mode.scoreboard: '" + named + "' names no object on this level");
    const Result<gm::ScoreboardMade> made = gm::make_scoreboard(ctx.shell, screen->id, content.text_donor, content.stock_canvas_bytes);
    if (!made.ok()) return failed_from(made);
    Json v = Json::object();
    v.set("added", static_cast<u64>(made.value().added));
    v.set("stacked", made.value().stacked);
    OpResult result;
    result.value_json = v.dump();
    return result;
}

// Make menu, the Gamemode page's button: the pages in the order given, linked by Next and Back buttons.
Result<OpResult> run_mode_menu(OpContext& ctx, const Json& args) {
    const Json& listed = args["screens"];
    if (!listed.is_array()) return failed("E_ARGS", "mode.menu: screens is an array of screen objects ($refs, ids or names), in page order");
    std::vector<ActorId> screens;
    for (std::size_t i = 0; i < listed.size(); ++i) {
        const Result<std::vector<std::string>> target = resolve_targets(ctx, listed[i], 1);
        if (!target.ok()) return failed_from(target);
        if (target.value().size() != 1) return failed("E_SELECTOR_NOT_SINGLE", "mode.menu: each screens entry names exactly one screen object");
        const Result<std::vector<ActorId>> live = live_actors(ctx, target.value());
        if (!live.ok()) return failed_from(live);
        screens.push_back(live.value().front());
    }
    gm::MenuButtons named;
    for (const auto& [key, field] : {std::pair{"next", &gm::MenuButtons::next}, std::pair{"back", &gm::MenuButtons::back}}) {
        if (args[key].is_null()) continue;
        if (!args[key].is_string()) return failed("E_ARGS", std::string("mode.menu: ") + key + " is the name of a button on every page");
        named.*field = args[key].as_string();
    }
    const Result<gm::MenuMade> made = gm::make_menu(ctx.shell, screens, named);
    if (!made.ok()) return failed_from(made);
    Json parts = Json::array();
    for (const u32 id : made.value().parts) parts.push(static_cast<u64>(id));
    Json v = Json::object();
    v.set("added", static_cast<u64>(made.value().added));
    v.set("parts", std::move(parts));
    OpResult result;
    result.value_json = v.dump();
    return result;
}

std::string status_text(u64 blocking) { return blocking == 0 ? "complete" : std::to_string(blocking) + " to fix"; }

void add_op(std::string name, std::string signature, std::string summary, std::string example, std::function<Result<OpResult>(OpContext&, const Json&)> run) {
    OpDef op;
    op.name      = std::move(name);
    op.signature = std::move(signature);
    op.summary   = std::move(summary);
    op.examples  = {std::move(example)};
    op.run       = std::move(run);
    register_op(std::move(op));
}

const bool registered = [] {
    add_op("mode.create", "mode.create {preset|intent,family?,discard_edits?,replace_own?,rules_only?}", "Sets a ready-made mode up: zones, a screen and the script, one undo step. E_BUSY: its screen still loads, call again. rules_only:true leaves the picks to you. Starts from a gamemodes.tsv preset, or the first one an intent (read gamemode `intents`) offers on the family: its parts, rules and, when nothing needs a pick, Build; one undo step. An intent the family cannot make is E_INTENT_UNAVAILABLE with the reason.",
           R"({"op":"mode.create","preset":"timed_round"})", run_mode_create);
    add_op("mode.rule", "mode.rule {key,value}|{reset}", "Sets or resets one balance rule of the family (`rule_fields` in the gamemode read), its range checked.",
           R"({"op":"mode.rule","key":"capture_point|points_to_win","value":150})", run_mode_rule);
    add_op("mode.rules_source", "mode.rules_source {level,drop_lost?}",
           "Combat: the level whose settings file the map's rules start from (`rules_file.sources`); kept edits move with it, one undo step.",
           R"({"op":"mode.rules_source","level":"<rules_file.sources[0]>"})", run_mode_rules_source);
    add_op("mode.basics", "mode.basics {family?,submode?,variant?,gametype?,name?,team_size?}", "Family, combat sub-mode, the gametype Play starts (gametype: any legal name, exact case; a novel one is kept with MODE.GAMETYPE.NOVEL), name, team size; returns runs_as. A rename never touches the graph.",
           R"({"op":"mode.basics","name":"goal_rush","team_size":4})", run_mode_basics);
    add_op("mode.part.add", "mode.part.add {pattern,args?}", "Adds a pattern part (scoring, round end, a score or clock on a screen); actor and screen args take $refs.",
           R"({"op":"mode.part.add","pattern":"score_text","args":{"screen":"$scr","team":"blue"},"as":"$p"})", run_part_add);
    add_op("mode.part.set", "mode.part.set {id,args}", "Changes a part's args (null removes one), checked as part.add checks them.",
           R"({"op":"mode.part.set","id":1,"args":{"team":"orange"}})", run_part_set);
    add_op("mode.part.remove", "mode.part.remove {id}", "Removes a part from the mode; mode.build updates its script (Play and Export do it too).", R"({"op":"mode.part.remove","id":1})",
           run_part_remove);
    add_op("mode.build", "mode.build {discard_edits?,replace_own?}", "Builds the mode graph (base, parts, server gates) and returns its proof: proven or unchecked with the P10 warning. replace_own builds beside an own Rules graph, which stays attached.",
           R"({"op":"mode.build"})", run_mode_build);
    add_op("mode.unbuild", "mode.unbuild {delete_graph?}", "Detaches the mode graph; it stays in the project unless delete_graph.", R"({"op":"mode.unbuild"})",
           run_mode_unbuild);
    add_op("mode.reset", "mode.reset {}", "Reset to Stock: drops the preset, parts, rule changes and the mode graph's attachment; one undo step.",
           R"({"op":"mode.reset"})", run_mode_reset);
    add_op("mode.fix", "mode.fix {codes?}", "Applies the mode findings' fixes (remove a bad part...), never Build: value.left says when mode.build is next.",
           R"({"op":"mode.fix"})", run_mode_fix);
    add_op("mode.scoreboard", "mode.scoreboard {screen}", "Make scoreboard: a label and a value text per score and clock part on the screen's canvas, each part's screen arg set to its value.",
           R"({"op":"mode.scoreboard","screen":"$scr"})", run_mode_scoreboard);
    add_op("mode.menu", "mode.menu {screens,next?,back?}", "Make menu: the screens become pages in order, linked by Next and Back buttons (copies of an unscripted stock button, or the named buttons) and button_show_screen parts; one undo step, re-runs add nothing.",
           R"({"op":"mode.menu","screens":["$page1","$page2"]})", run_mode_menu);
    return true;
}();

}  // namespace

Json preset_row(const ui::gamemode::Preset& p, std::string_view family) {
    static std::map<std::string, std::string, std::less<>> tiers;   // preset key -> tier; the ledger keys the cache
    static const script::ProofLedger* judged_by{};
    if (judged_by != &agent_proof_ledger()) {
        tiers.clear();
        judged_by = &agent_proof_ledger();
    }
    Json row = Json::object();
    row.set("key", p.key);
    row.set("title", p.title);
    row.set("family", p.family);
    row.set("sentence", p.sentence);
    row.set("available", p.family == family);
    Json parts = Json::array();
    for (const md::ModePart& part : p.parts) parts.push(part.pattern);
    row.set("parts", std::move(parts));
    const ModeTools tools = mode_tools();
    if (tools.library && tools.catalog) {
        auto tier = tiers.find(p.key);
        if (tier == tiers.end()) {
            const script::PatternStatus status = gm::preset_status(p, *tools.library, *tools.catalog, agent_proof_ledger());
            tier = tiers.emplace(p.key, std::string(script::proof_name(status.tier))).first;
        }
        row.set("proof", tier->second);
    }
    return row;
}

void add_gamemode_fields(Json& out, const ui::EditorController& c) {
    const md::ModeSpec spec = c.mode();
    const ModeTools    tools = mode_tools();
    out.set("preset", spec.preset);
    out.set("submode", spec.combat_mode);
    out.set("team_size", static_cast<u64>(spec.team_size));
    const model::gameplay::Gameplay play = model::gameplay::read_gameplay(c.document());
    Json spawns = Json::object();
    spawns.set("blue", static_cast<u64>(play.count(model::gameplay::Team::Blue)));
    spawns.set("orange", static_cast<u64>(play.count(model::gameplay::Team::Orange)));
    out.set("spawns", std::move(spawns));

    Json rule_edits = Json::array(), rule_fields = Json::array();
    for (const auto& [key, literal] : spec.rules) {
        Json row = Json::object();
        row.set("key", key.second);
        row.set("value", literal);
        rule_edits.push(std::move(row));
    }
    const auto field_row = [&](const model::rules::Field& f, std::string_view key, std::string_view label) {
        Json row = Json::object();
        row.set("key", std::string(key));
        row.set("label", std::string(label));
        row.set("group", std::string(f.group));
        if (f.kind != model::rules::Kind::Bool) {
            row.set("min", f.min);
            row.set("max", f.max);
        }
        rule_fields.push(std::move(row));
    };
    if (const std::optional<model::rules::File> file = rules_file_of(spec.family)) {
        const Result<ui::StockRules>   stock = level_stock_rules(c);
        const ui::StockRulesFile*      listed = stock.has_value() ? stock.value().file(*file) : nullptr;
        const std::vector<ui::RuleRow> rows = listed != nullptr ? level_rule_rows(stock.value(), *file, spec.rules) : std::vector<ui::RuleRow>{};
        if (!rows.empty()) {
            for (const ui::RuleRow& r : rows) field_row(*r.field, r.path, r.label);
        } else {
            for (const model::rules::Field& f : model::rules::fields()) {
                if (f.file == *file && f.path.find('*') == std::string_view::npos) field_row(f, f.path, f.label);
            }
        }
        if (listed != nullptr) {
            Json rules_file = Json::object();
            const std::string& map = c.session().map_name().empty() ? c.session().settings().level_name : c.session().map_name();
            rules_file.set("name", map + (*file == model::rules::File::MapSettings ? "_map_settings" : "_arena_rules"));
            rules_file.set("source", listed->name);
            Json sources = Json::array();
            if (*file == model::rules::File::MapSettings) {
                for (const ui::RulesSource& s : ui::rules_sources(c.session().corpus())) sources.push(s.level);
            }
            rules_file.set("sources", std::move(sources));
            out.set("rules_file", std::move(rules_file));
        }
    }
    out.set("rule_edits", std::move(rule_edits));
    out.set("rule_fields", std::move(rule_fields));
    Json teams = Json::object();
    teams.set("count", static_cast<u64>(md::kTeamCount));
    teams.set("max_players", static_cast<u64>(md::kMaxPlayers));
    teams.set("spectators_share", "unknown");   // U19 is not settled
    out.set("teams", std::move(teams));

    if (tools.library && tools.catalog) {
        Json parts = Json::array();
        std::string part_names;
        std::optional<script::EventRegistry> events;
        for (const md::ModePart& part : spec.parts) {
            Json row = Json::object();
            row.set("id", static_cast<u64>(part.id));
            row.set("pattern", part.pattern);
            Json args = Json::object();
            for (const md::PartArg& a : part.args) args.set(a.name, id_json(a.literal));
            row.set("args", std::move(args));
            if (const script::Starter* pattern = tools.library->find_pattern(part.pattern)) {
                row.set("authority", pattern_facts(*pattern, spec.family, *tools.catalog).server ? "server" : "every machine");
                row.set("proof", part_proof(c, tools, spec, part)["tier"].as_string());
                if (!part.args.empty() && !events) events = gm::mode_events(c.document(), c.session().graphs().get(), c.session().export_map_name(), &c.session().project_events());
                Json notes = Json::array();
                bool noted = false;
                for (const std::string& arg : gm::unsent_event_args(*pattern, part, events ? *events : script::EventRegistry{})) {
                    notes.push(arg + ": " + std::string(gm::kNoSender));
                    noted = true;
                }
                if (noted) row.set("notes", std::move(notes));
            } else {
                row.set("proof", "unavailable");
            }
            part_names += (part_names.empty() ? "" : ", ") + part.pattern;
            parts.push(std::move(row));
        }
        out.set("parts", std::move(parts));

        Json patterns = Json::array();
        for (const script::StarterOffer& offer : script::patterns_for(*tools.library, spec.family)) {
            const script::Starter& p = *offer.starter;
            Json row = Json::object();
            row.set("key", p.key);
            row.set("title", p.title);
            const gm::PartOffer gate = gm::part_offer(*tools.library, spec.family, p.key);
            const bool available = gm::detail::parts_mutant() == gm::detail::PartsMutant::ReadFamilyOnly ? offer.available : gate.offered;
            row.set("available", available);
            row.set("sentence", available || gate.why.empty() ? offer.sentence : gate.why);
            if (available) {
                const PatternFacts& facts = pattern_facts(p, spec.family, *tools.catalog);
                row.set("authority", facts.server ? "server" : "every machine");
                row.set("tier", facts.tier);
            }
            Json params = Json::array();
            for (const script::StarterParam& param : p.params) {
                Json pr = Json::object();
                pr.set("name", param.name);
                pr.set("kind", param_kind(param));
                if (param.fallback) pr.set("default", literal_text(param, *param.fallback));
                else if (!script::param_optional(p, param)) pr.set("required", true);
                if (!param.choices.empty() && !param.trigger) {
                    Json choices = Json::array();
                    for (const script::StarterChoice& choice : param.choices) choices.push(choice.label);
                    pr.set("choices", std::move(choices));
                }
                if (param.minimum) pr.set("min", *param.minimum);
                params.push(std::move(pr));
            }
            row.set("params", std::move(params));
            patterns.push(std::move(row));
        }
        out.set("patterns", std::move(patterns));
        out.set("values", values_json(spec));

        const gm::GraphState state = gm::graph_state(spec, c.session().graphs().get(), *tools.library, c);
        out.set("graph_state", std::string(gm::graph_state_name(state)));
        const std::string win = gm::win_sentence(spec, spec.rules, *tools.library);
        out.set("win_sentence", win);

        Json findings = Json::array();
        u64  blocking = 0;
        for (const ui::PreflightFinding& f : preflight_findings(c, ui::PreflightIntent::Play)) {
            if (!is_mode_code(f.code)) continue;
            Json row = Json::object();
            row.set("code", f.code);
            row.set("severity", f.severity == Severity::Blocking ? "blocking" : f.severity == Severity::Warning ? "warning" : "note");
            row.set("message", f.message);
            if (f.fix != ui::PreflightFix::None) row.set("fix", std::string(ui::preflight_fix_id(f.fix)));
            blocking += f.severity == Severity::Blocking;
            findings.push(std::move(row));
        }
        out.set("findings", std::move(findings));
        out.set("status", status_text(blocking));

        std::string summary = std::string(md::kind_label(spec.kind)) + (spec.name.empty() ? "" : " \"" + spec.name + "\"") + " on " + spec.family;
        if (!spec.combat_mode.empty()) summary += " (" + spec.combat_mode + ")";
        if (!spec.template_key.empty()) summary += "; base " + spec.template_key;
        summary += "; " + std::to_string(spec.parts.size()) + (spec.parts.size() == 1 ? " part" : " parts") + (part_names.empty() ? "" : " (" + part_names + ")");
        summary += "; mode graph " + std::string(gm::graph_state_name(state)) + "; " + status_text(blocking) + ".";
        out.set("summary", summary);
    } else {
        out.set("status", "the patterns are not loaded in this editor (" + tools.why + ")");
    }

    std::string presets_error;
    Json        presets = Json::array();
    if (const gm::Presets* loaded = gm::mode_presets(&presets_error)) {
        const std::string family = gm::request_family(c);
        for (const gm::Preset& p : loaded->rows) presets.push(preset_row(p, family));
    } else {
        out.set("presets_status", "the presets are not loaded (" + presets_error + ")");
    }
    out.set("presets", std::move(presets));

    std::string intents_error;
    Json        intents = Json::array();
    if (const gm::Intents* loaded = gm::mode_intents(&intents_error)) {
        const std::string family = gm::request_family(c);
        for (const gm::Intent& intent : loaded->rows) {
            Json row = Json::object();
            row.set("key", intent.key);
            row.set("title", intent.title);
            row.set("sentence", intent.sentence);
            Json offers = Json::array();
            std::string reason;
            bool        available = false;
            for (const gm::IntentOffer& o : intent.offers) {
                if (o.family != family) continue;
                if (o.preset.empty()) reason = o.reason;
                else offers.push(o.preset);
                available = available || !o.preset.empty();
            }
            row.set("available", available);
            row.set("presets", std::move(offers));
            if (!reason.empty()) row.set("reason", reason);
            intents.push(std::move(row));
        }
    } else {
        out.set("intents_status", "the intents are not loaded (" + intents_error + ")");
    }
    out.set("intents", std::move(intents));

    const std::optional<std::string_view> canvas = script::screen_friendly_name("CCanvasUICR");
    const TemplateServices&               templates = template_services();
    if (canvas && templates.find_kind && templates.find_kind(*canvas)) out.set("screen_kind", std::string(*canvas));
    else out.set("screen_kind_status", "no canvas screen object kind can be created here; pass a screens[].elements literal");
    Json screens = Json::array();
    for (const model::Actor& actor : c.document().actors) {
        if (!ui::is_screen_actor(actor)) continue;
        Json row = Json::object();
        row.set("actor", id_json(HexKey(static_cast<u64>(actor.nodeid), foundation::kActor16)));
        row.set("name", ui::shown_object_name(actor));
        Json elements = Json::array(), element_names = Json::array();
        const ui::screen_edits::ElementNames names(c.document(), actor);
        for (const gm::ScreenText& t : gm::screen_text_elements(c.document(), actor)) {
            elements.push(id_json(gm::full_screen_literal(actor, t.component.symbol, t.element)));
            element_names.push(names.of(t.component.symbol, t.element.symbol).shown());
        }
        row.set("elements", std::move(elements));
        row.set("element_names", std::move(element_names));
        screens.push(std::move(row));
    }
    out.set("screens", std::move(screens));
}

}  // namespace echo::agent
