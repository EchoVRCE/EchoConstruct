#include <ui/mode_templates.hpp>

#include <ui/controller.hpp>

#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <optional>

namespace echo::ui {
namespace {

namespace md = model::mode;
namespace rules = model::rules;

// starters.tsv gives a minimum but no maximum; validate_mode checks a range only when max > min.
constexpr double kNoMaximum = 1e9;

bool is_template(const script::Starter& starter) {
    if (!starter.ends_round || starter.params.empty()) return false;
    return std::all_of(starter.params.begin(), starter.params.end(), [](const script::StarterParam& p) {
        return (p.type == script::PinType::Int || p.type == script::PinType::Real) && p.fallback.has_value();
    });
}

std::string literal_text(const script::Literal& value) {
    if (value.type == script::PinType::Int) return std::to_string(static_cast<i64>(value.bits));
    char text[32];
    const auto written = std::to_chars(text, text + sizeof text, std::bit_cast<float>(static_cast<u32>(value.bits)));
    return std::string(text, written.ptr);
}

std::optional<script::Literal> literal_of(script::PinType type, std::string_view text) {
    const std::optional<double> number = rules::parse_literal(text);
    if (!number || !std::isfinite(*number)) return std::nullopt;
    if (type == script::PinType::Int) return script::Literal{type, static_cast<u64>(static_cast<i64>(std::llround(*number)))};
    return script::Literal{type, std::bit_cast<u32>(static_cast<float>(*number))};
}

std::string label_of(std::string_view key) {
    std::string label(key);
    std::replace(label.begin(), label.end(), '_', ' ');
    if (!label.empty() && label[0] >= 'a' && label[0] <= 'z') label[0] = static_cast<char>(label[0] - 'a' + 'A');
    return label;
}

md::ModeSetting setting_of(const script::StarterParam& param) {
    md::ModeSetting setting;
    setting.key = param.name;
    setting.label = label_of(param.name);
    setting.kind = param.type == script::PinType::Int ? rules::Kind::Int : rules::Kind::Real;
    setting.default_literal = literal_text(*param.fallback);
    setting.min = param.minimum.value_or(0.0);
    setting.max = param.minimum ? kNoMaximum : setting.min;
    return setting;
}

Diagnostic refusal(std::string code, std::string message) {
    return Diagnostic{Severity::Blocking, std::move(code), std::move(message), {}, {}};
}

}  // namespace

std::vector<ModeTemplate> mode_templates(const script::StarterLibrary& library, std::string_view family) {
    std::vector<ModeTemplate> out;
    for (const script::StarterOffer& offer : script::starters_for(library, family)) {
        if (offer.starter != nullptr && is_template(*offer.starter)) out.push_back({offer.starter, offer.available, offer.sentence});
    }
    return out;
}

Result<ModeFromTemplate> mode_from_template(const md::ModeSpec& current, const rules::Edits& current_rules,
                                            const script::StarterLibrary& library, std::string_view key) {
    Result<ModeFromTemplate> refused;
    const std::vector<ModeTemplate> offered = mode_templates(library, current.family);
    const auto found = std::find_if(offered.begin(), offered.end(), [&](const ModeTemplate& t) { return t.starter->key == key; });
    if (found == offered.end()) {
        refused.add(refusal("GM.TEMPLATE.UNKNOWN", "'" + std::string(key) + "' is not a mode template: those are the starter graphs that end the round."));
        return refused;
    }
    if (!found->available) {
        refused.add(refusal("GM.TEMPLATE.FAMILY", found->starter->title + " cannot run on a " + current.family + " map: " + found->sentence));
        return refused;
    }
    const script::Starter& starter = *found->starter;

    ModeFromTemplate made{current, current_rules};
    md::ModeSpec& spec = made.spec;
    spec.kind = md::ModeKind::Custom;
    if (spec.name.empty()) spec.name = starter.key;
    if (current.template_key != starter.key) {
        spec.template_key = starter.key;
        spec.rules_graph = 0;   // a graph built for another template or for authored settings does not fit
        spec.settings.clear();
        spec.template_built = {};
        for (const script::StarterParam& p : starter.params) spec.settings.push_back(setting_of(p));
    }
    if (spec.family == "arena") {
        for (const std::string_view path : {std::string_view("round_rules|round_count"), std::string_view("round_rules|round_count_private")}) {
            if (rules::field_for(rules::File::ArenaRules, path) != nullptr) made.rules[{rules::File::ArenaRules, std::string(path)}] = "1";
        }
    }
    return Result<ModeFromTemplate>(std::move(made));
}

std::vector<script::StarterArg> template_args(const md::ModeSpec& spec, const script::Starter& starter) {
    std::vector<script::StarterArg> args;
    for (const md::ModeSetting& s : spec.settings) {
        const auto param = std::find_if(starter.params.begin(), starter.params.end(), [&](const script::StarterParam& p) { return p.name == s.key; });
        if (param == starter.params.end()) continue;
        if (std::optional<script::Literal> value = literal_of(param->type, s.value_literal.empty() ? s.default_literal : s.value_literal)) {
            args.push_back({s.key, std::move(*value)});
        }
    }
    return args;
}

Status apply_mode_template(EditorController& controller, const script::StarterLibrary& library, std::string_view key) {
    Result<ModeFromTemplate> made = mode_from_template(controller.mode(), controller.session().rule_edits(), library, key);
    if (!made.has_value()) {
        Status status;
        for (const Diagnostic& d : made.diagnostics()) status.add(d);
        return status;
    }
    // The stored spec keeps its own family and rules copy; the preset and the rule edits stay their truth.
    const md::ModeSpec& stored = controller.session().mode_spec();
    md::ModeSpec next = std::move(made.value().spec);
    next.family = stored.family;
    next.rules = stored.rules;
    const script::Starter* starter = library.find(key);
    return controller.set_mode(std::move(next), std::move(made.value().rules), "Use mode template " + (starter ? starter->title : std::string(key)));
}

}  // namespace echo::ui
