#include <ui/gamemode_ready.hpp>
#include <ui/value_sources.hpp>

#include <echo/scripting/graph_starters.hpp>
#include <ui/controller.hpp>
#include <ui/evidence_gate.hpp>
#include <ui/gamemode_build.hpp>
#include <ui/gamemode_view.hpp>
#include <ui/session.hpp>

#include <algorithm>
#include <optional>

namespace echo::ui::values {
namespace {

namespace md = model::mode;
namespace ev = evidence;

detail::ValuesMutant g_mutant = detail::ValuesMutant::None;

Status refusal(std::string code, std::string message) {
    return Status(std::vector{Diagnostic{Severity::Blocking, std::move(code), std::move(message), {}, {}}});
}

std::string not_offered_why(const script::PublishedValue& row) {
    if (ev::parse(row.evidence) == ev::Evidence::Assumed) return "No stock script writes it, so the game may never set it";
    return "Its evidence is not V, R or A in published_values.tsv, so it is not offered";
}

const script::StarterParam* param_named(const script::Starter& pattern, std::string_view name) {
    const auto found = std::ranges::find(pattern.params, name, &script::StarterParam::name);
    return found != pattern.params.end() ? &*found : nullptr;
}

std::string part_title(const md::ModePart& part, const script::Starter* pattern) {
    return "'" + (pattern != nullptr ? pattern->title : part.pattern) + "' (part " + std::to_string(part.id) + ")";
}

// The published rows a part shows: its value params' literals that are table keys. With no pattern (library missing
// or an unknown part), every arg is looked at, so a use is never missed.
template <class Each>
void published_reads(const md::ModePart& part, const script::Starter* pattern, Each&& each) {
    const std::vector<script::PublishedValue>& table = gamemode::published_values_table();
    for (const md::PartArg& arg : part.args) {
        if (pattern != nullptr) {
            const script::StarterParam* p = param_named(*pattern, arg.name);
            if (p == nullptr || p->value_class.empty()) continue;
        }
        if (const auto text = arg.literal.text_form()) {
            if (const script::PublishedValue* row = script::find_value(table, *text)) each(*row);
        }
    }
}

std::optional<ev::Evidence> published_value_gate(std::string_view key) {
    const script::PublishedValue* row = script::find_value(gamemode::published_values_table(), key);
    return row != nullptr ? ev::parse(row->evidence) : std::nullopt;
}

// 2.5: a value part reading a not-V row is a use of that row's gate.
void scan_published_values(const md::ModeSpec& spec, std::vector<ev::GateUse>& out) {
    const script::StarterLibrary* lib = gamemode::mode_starter_library();
    for (u32 i = 0; i < spec.parts.size(); ++i) {
        const md::ModePart& part = spec.parts[i];
        const script::Starter* pattern = lib != nullptr ? lib->find_pattern(part.pattern) : nullptr;
        published_reads(part, pattern, [&](const script::PublishedValue& row) {
            const std::optional<ev::Evidence> e = ev::parse(row.evidence);
            if (e == ev::Evidence::Verified) return;
            out.push_back({.gate = "published_values:" + row.key,
                           .what = "'" + row.label + "' on a screen, " + part_title(part, pattern),
                           .evidence = e.value_or(ev::Evidence::Assumed),
                           .parts = {i}});
        });
    }
}

const ev::RowGateRegistration         kPublishedValuesGate{"published_values", published_value_gate};
const ev::ModeGateScannerRegistration kPublishedValuesScanner{"published_values", scan_published_values};

}  // namespace

Format format_of(std::string_view cell) noexcept {
    if (cell == "mmss") return Format::MinSec;
    if (cell == "seconds") return Format::Seconds;
    if (cell == "flag") return Format::Flag;
    return Format::Int;
}

bool offered(const script::PublishedValue& row) noexcept {
    const std::optional<ev::Evidence> e = ev::parse(row.evidence);
    return e.has_value() && ev::offered(*e);
}

std::vector<ValueSource> value_sources(const md::ModeSpec& spec) {
    std::vector<ValueSource> out;
    const std::vector<script::PublishedValue>& table = gamemode::published_values_table();
    out.reserve(table.size() + spec.own_values.size());
    for (const script::PublishedValue& row : table) {
        if (std::ranges::find(row.families, spec.family) == row.families.end()) continue;
        ValueSource& s = out.emplace_back(ValueSource{.key = row.key, .label = row.label, .origin = Origin::Published,
                                                      .format = format_of(row.format), .node_class = row.node_class,
                                                      .hash = row.hash, .offered = values::offered(row), .why = {}, .row = &row});
        if (s.offered) s.note = ev::note(*ev::parse(row.evidence));
        else s.why = not_offered_why(row);
    }
    for (const md::OwnValue& own : spec.own_values) {
        out.push_back({.key = "own:" + own.name, .label = own.name, .origin = Origin::Own,
                       .format = own.node_class == "R15NetReal" ? Format::MinSec : Format::Int, .node_class = own.node_class,
                       .hash = script::own_value_hash(own.name, std::nullopt), .offered = true, .why = {}, .row = nullptr});
    }
    return out;
}

std::vector<ValueSource> value_sources(const EditorController& c) { return value_sources(c.mode()); }

std::string_view value_pattern(Format format, std::string_view node_class) noexcept {
    // value_seconds takes an R15NetReal (patterns.tsv); a whole-number seconds count is written as its digits.
    const bool real = node_class == "R15NetReal";
    if (real && format == Format::Seconds && g_mutant != detail::ValuesMutant::SecondsAsMinSec) return "value_seconds";
    return real ? "value_clock" : "value_text";
}

std::string_view value_pattern(const ValueSource& src) noexcept { return value_pattern(src.format, src.node_class); }

std::string_view part_format(std::string_view pattern, std::string_view node_class) noexcept {
    if (pattern == "value_seconds") return "seconds";
    return node_class == "R15NetReal" ? "mmss" : "int";
}

std::string_view own_kind_title(std::string_view node_class) noexcept {
    return node_class == "R15NetReal" ? "Decimal" : "Whole number";
}

std::vector<std::string> own_value_users(const md::ModeSpec& spec, std::string_view name) {
    const script::StarterLibrary* lib = gamemode::mode_starter_library();
    const std::string read = "own:" + std::string(name);
    std::vector<std::string> users;
    for (const md::ModePart& part : spec.parts) {
        const script::Starter* pattern = lib != nullptr ? lib->find_pattern(part.pattern) : nullptr;
        const bool names = std::ranges::any_of(part.args, [&](const md::PartArg& arg) {
            const script::StarterParam* p = pattern != nullptr ? param_named(*pattern, arg.name) : nullptr;
            if (p == nullptr) return arg.literal == read;   // no pattern: any arg reading it counts (fail closed)
            return (!p->value_class.empty() && arg.literal == read) || (p->own_value && arg.literal == name);
        });
        if (names) users.push_back(part_title(part, pattern));
    }
    return users;
}

Status show_value_on_screen(EditorController& c, const ValueSource& src, const foundation::KeyText& screen) {
    if (!src.offered) return refusal("GM.VALUE.NOT_OFFERED", "'" + src.label + "' is not offered: " + src.why + ".");
    return gamemode::change_mode(c, c.session().graphs().get(), "Show a value on a screen", [&] {
        if (src.origin == Origin::Own) return gamemode::add_value_part(c, nullptr, std::string_view(src.key).substr(4), src.node_class, screen);
        return gamemode::add_value_part(c, src.row, {}, {}, screen);
    });
}

Status declare_own_value(EditorController& c, std::string name, std::string node_class) {
    if (!script::valid_own_name(name)) {
        return refusal("GM.OWN.NAME", "'" + name + "' is not an own value name: 1 to 40 lower-case letters, digits or _, starting with a letter.");
    }
    if (node_class != "R15NetInt" && node_class != "R15NetReal") {
        return refusal("GM.OWN.CLASS", "An own value is a whole number (R15NetInt) or a decimal (R15NetReal), not '" + node_class + "'.");
    }
    md::ModeSpec spec = c.session().mode_spec();
    if (std::ranges::find(spec.own_values, name, &md::OwnValue::name) != spec.own_values.end()) {
        return refusal("GM.OWN.DUPLICATE", "This mode already has an own value '" + name + "'.");
    }
    for (const script::PublishedValue& row : gamemode::published_values_table()) {
        for (const std::optional<script::Team> team : {std::optional<script::Team>{}, std::optional(script::Team::Blue), std::optional(script::Team::Orange)}) {
            if (script::own_value_hash(name, team) != row.hash) continue;
            return refusal("GM.OWN.NAME", "'" + name + "' is the game's own name for '" + row.label + "', so a screen would show the game's value. Pick another name.");
        }
    }
    const std::string label = "Declare own value " + name;
    spec.own_values.push_back({std::move(name), std::move(node_class)});
    return c.set_mode(std::move(spec), std::nullopt, label);
}

Status remove_own_value(EditorController& c, std::string_view name) {
    md::ModeSpec spec = c.session().mode_spec();
    const auto own = std::ranges::find(spec.own_values, name, &md::OwnValue::name);
    if (own == spec.own_values.end()) return refusal("GM.OWN.UNKNOWN", "This mode has no own value '" + std::string(name) + "'.");
    const std::vector<std::string> users = own_value_users(spec, name);
    if (!users.empty() && g_mutant != detail::ValuesMutant::RemoveInUse) {
        std::string list;
        for (const std::string& u : users) list += (list.empty() ? "" : ", ") + u;
        return refusal("GM.OWN.IN_USE", "Own value '" + std::string(name) + "' is used by " + list +
                                            ". Remove those parts, or point them at another value, first.");
    }
    spec.own_values.erase(own);
    return c.set_mode(std::move(spec), std::nullopt, "Remove own value " + std::string(name));
}

namespace detail {
void set_values_mutant(ValuesMutant m) noexcept { g_mutant = m; }

LiveValueProbe& live_value_probe() {
    static LiveValueProbe probe;
    return probe;
}
}  // namespace detail

}  // namespace echo::ui::values
