#include <ui/symbol_choices.hpp>
#include <echo/foundation/planted_text.hpp>
#include <ui/names.hpp>
#include <ui/stock_scripts.hpp>

#include <echo/foundation/primitives.hpp>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <map>
#include <utility>

namespace echo::ui {
namespace {

SymbolChoiceMutant g_mutant = SymbolChoiceMutant::None;
SymbolChoiceIndex  g_published;

std::string folded(std::string_view text) {
    std::string out(text);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

bool is_hex_digit(char c) noexcept { return std::isxdigit(static_cast<unsigned char>(c)) != 0; }

std::string shown_name(std::string_view name, u64 value) {
    return g_mutant == SymbolChoiceMutant::HexLabel ? foundation::planted_text("hex-label", {.value = value}) : std::string(name);
}

void finish_names(std::vector<SymbolChoice>& choices) {
    for (SymbolChoice& c : choices) {
        if (c.plain.empty()) c.plain = c.label;
        c.sought = c.plain == c.label ? c.folded : folded(c.plain) + ' ' + c.folded;
    }
}

std::string unnamed_label(SymbolKind kind, std::size_t ordinal) {
    std::string out = "Unnamed ";
    out += symbol_kind_noun(kind);
    out += ' ';
    out += std::to_string(ordinal);
    return out;
}

// "Raised by Trigger enter: Door, Script send: rules and 2 more; heard by 3 listeners"
std::string event_usage(const script::EventRef& e) {
    constexpr std::size_t kSourcesShown = 3;
    std::string out;
    for (std::size_t i = 0; i < e.sources.size() && i < kSourcesShown; ++i) {
        out += i == 0 ? "Raised by " : ", ";
        out += script::event_kind_label(e.sources[i].kind);
        if (!e.sources[i].label.empty()) out += ": " + e.sources[i].label;
    }
    if (e.sources.size() > kSourcesShown) out += " and " + std::to_string(e.sources.size() - kSourcesShown) + " more";
    if (!e.listeners.empty()) {
        out += out.empty() ? "Heard by " : "; heard by ";
        out += std::to_string(e.listeners.size()) + (e.listeners.size() == 1 ? " listener" : " listeners");
    }
    return out;
}

struct GraphUse {
    std::vector<std::string> scripts;   // in store order, each once
    u32                      inputs = 0;
    std::string              name;      // the first name a literal carries for it
};

// "Used in rules, door_a and 2 more (5 inputs)"
std::string graph_usage(const GraphUse& use) {
    constexpr std::size_t kScriptsShown = 3;
    std::string out = "Used in ";
    for (std::size_t i = 0; i < use.scripts.size() && i < kScriptsShown; ++i) out += (i == 0 ? "" : ", ") + use.scripts[i];
    if (use.scripts.size() > kScriptsShown) out += " and " + std::to_string(use.scripts.size() - kScriptsShown) + " more";
    out += " (" + std::to_string(use.inputs) + (use.inputs == 1 ? " input)" : " inputs)");
    return out;
}

// Two events that read alike are told apart: the one sent over the network says so, any other gets a number.
void tell_apart(std::vector<SymbolChoice>& events) {
    std::map<std::string, u32> uses;
    for (const SymbolChoice& c : events) ++uses[c.plain];
    for (SymbolChoice& c : events)
        if (uses[c.plain] > 1 && c.label.starts_with("nevt_")) c.plain += " (over the network)";
    std::map<std::string, u32> seen;
    for (SymbolChoice& c : events)
        if (const u32 nth = ++seen[c.plain]; nth > 1) c.plain += " " + std::to_string(nth);
}

// Named choices by label (the project's own events first), then the unnamed ones, which keep their order.
void order_choices(std::vector<SymbolChoice>& choices) {
    std::stable_sort(choices.begin(), choices.end(), [](const SymbolChoice& a, const SymbolChoice& b) {
        if (a.named != b.named) return a.named;
        if (!a.named) return false;
        if (a.own != b.own) return a.own;
        return a.sought < b.sought;
    });
}

}  // namespace

std::string_view symbol_kind_noun(SymbolKind k) noexcept {
    switch (k) {
        case SymbolKind::Event: return "event";
        case SymbolKind::Sound: return "sound";
        case SymbolKind::Other: return "symbol";
    }
    return "symbol";
}

bool names_an_event(std::string_view node_type, std::string_view port) noexcept {
    if (node_type == script::kSendEventType || node_type == script::kOnEventType) return port == "event" || port.starts_with("event.");
    if (g_mutant == SymbolChoiceMutant::SendPortsByPrefix) return node_type.starts_with("SendEvent") && port == "name";
    return std::ranges::any_of(script::kEventSendPorts, [&](const auto& send) { return send.first == node_type && send.second == port; });
}

SymbolKind symbol_kind_of(std::string_view node_type, std::string_view port, script::PinType type) noexcept {
    if (type == script::PinType::SoundSymbol) return SymbolKind::Sound;
    return names_an_event(node_type, port) ? SymbolKind::Event : SymbolKind::Other;
}

void SymbolChoiceIndex::rebuild(const Sources& src) {
    ++generation_;
    if (src.sounds != sounds_) {
        sounds_ = src.sounds;
        rebuild_sounds(sounds_.get());
    }

    std::array<std::unordered_map<u64, GraphUse>, 3> uses;
    if (src.graphs != nullptr) {
        for (const std::string& script_name : src.graphs->names()) {
            const std::shared_ptr<const script::AuthoredGraph> graph = src.graphs->get(script_name);
            if (!graph) continue;
            for (const script::GraphNode& node : graph->nodes) {
                for (const auto& [port, lit] : node.literals) {
                    if (lit.type != script::PinType::Symbol && lit.type != script::PinType::SoundSymbol) continue;
                    if (lit.bits == 0 || lit.bits == kNoSymbol) continue;
                    GraphUse& use = uses[index(symbol_kind_of(node.type, port, lit.type))][lit.bits];
                    ++use.inputs;
                    if (use.scripts.empty() || use.scripts.back() != script_name) use.scripts.push_back(script_name);
                    if (use.name.empty() && !lit.text.empty()) use.name = lit.text;
                }
            }
        }
    }

    List& events = lists_[index(SymbolKind::Event)];
    events.choices.clear();
    if (src.events != nullptr) {
        std::vector<const script::EventRef*> unnamed;
        for (const script::EventRef& e : src.events->all()) {
            // the registry names a stock event no symbol table names by a placeholder, any other by its hash
            if (e.name.empty() || e.name == script::kUnnamedEventLabel || e.name == script::kUnnamedNetworkEventLabel
                || shows_raw_hash(e.name)) {
                unnamed.push_back(&e);
                continue;
            }
            SymbolChoice c{e.hash, shown_name(e.name, e.hash), {}, event_usage(e), true, true, e.map_scoped, false};
            c.folded = folded(c.label);
            events.choices.push_back(std::move(c));
        }
        std::ranges::sort(unnamed, {}, &script::EventRef::hash);
        // codegen cannot subscribe to an event with no name, so none is offered; each still labels a value set already
        for (std::size_t i = 0; i < unnamed.size(); ++i) {
            SymbolChoice c{unnamed[i]->hash, unnamed_label(SymbolKind::Event, i + 1), {}, event_usage(*unnamed[i]), false, false, false, false};
            c.folded = folded(c.label);
            events.choices.push_back(std::move(c));
        }
    }

    List& others = lists_[index(SymbolKind::Other)];
    others.choices.clear();
    std::vector<std::pair<u64, const GraphUse*>> other_uses;
    for (const auto& [value, use] : uses[index(SymbolKind::Other)]) other_uses.emplace_back(value, &use);
    std::ranges::sort(other_uses, {}, &std::pair<u64, const GraphUse*>::first);
    std::size_t unnamed_others = 0;
    for (const auto& [value, use] : other_uses) {
        std::string name = use->name;
        if (name.empty() && src.names != nullptr) {
            std::string recovered = display_symbol(*src.names, value);
            if (!recovered.starts_with("0x")) name = std::move(recovered);
        }
        const bool named = !name.empty();
        SymbolChoice c{value, named ? shown_name(name, value) : unnamed_label(SymbolKind::Other, ++unnamed_others), {}, graph_usage(*use), true,
                       named, false, named};
        c.folded = folded(c.label);
        others.choices.push_back(std::move(c));
    }

    sound_uses_.clear();
    for (const auto& [value, use] : uses[index(SymbolKind::Sound)]) sound_uses_.emplace(value, graph_usage(use));

    for (SymbolChoice& c : events.choices) c.plain = plain_event_name(c.label);
    tell_apart(events.choices);
    for (const SymbolKind kind : {SymbolKind::Event, SymbolKind::Other}) {
        List& list = lists_[index(kind)];
        finish_names(list.choices);
        order_choices(list.choices);
        list.by_value.clear();
        for (u32 i = 0; i < list.choices.size(); ++i) list.by_value.emplace(list.choices[i].value, i);
    }
}

void SymbolChoiceIndex::rebuild_sounds(const SoundEventCatalog* catalog) {
    List& sounds = lists_[index(SymbolKind::Sound)];
    sounds.choices.clear();
    sounds.by_value.clear();
    if (catalog == nullptr) return;
    sounds.choices.reserve(catalog->events().size());
    std::size_t unnamed = 0;
    for (const SoundEvent& e : catalog->events()) {
        const bool  named = !e.name.empty();
        std::string label = named ? shown_name(e.name, e.id) : unnamed_label(SymbolKind::Sound, ++unnamed);
        // an unnamed bank reads as its resource hash, which no label shows
        if (!named && !e.bank.empty() && !shows_raw_hash(e.bank)) label += " in " + e.bank;
        std::string usage;
        if (e.stock_ambient_tables > 0) {
            usage = "Played by " + std::to_string(e.stock_ambient_tables) + (e.stock_ambient_tables == 1 ? " stock ambient sound" : " stock ambient sounds");
        }
        SymbolChoice c{e.id, std::move(label), {}, std::move(usage), true, named, false, false};
        c.folded = folded(c.label);
        sounds.choices.push_back(std::move(c));
    }
    finish_names(sounds.choices);
    order_choices(sounds.choices);
    for (u32 i = 0; i < sounds.choices.size(); ++i) sounds.by_value.emplace(sounds.choices[i].value, i);
}

const SymbolChoice* SymbolChoiceIndex::find(SymbolKind kind, u64 value) const {
    const List& list = lists_[index(kind)];
    const auto  it = list.by_value.find(value);
    return it == list.by_value.end() ? nullptr : &list.choices[it->second];
}

std::string SymbolChoiceIndex::where_used(SymbolKind kind, const SymbolChoice& choice) const {
    if (kind != SymbolKind::Sound) return choice.usage;
    const auto it = sound_uses_.find(choice.value);
    if (it == sound_uses_.end()) return choice.usage;
    return choice.usage.empty() ? it->second : it->second + "; " + choice.usage;
}

void SymbolChoiceIndex::search(SymbolKind kind, std::string_view query, std::vector<u32>& out) const {
    out.clear();
    const std::vector<SymbolChoice>& choices = lists_[index(kind)].choices;
    if (g_mutant == SymbolChoiceMutant::FirstWordSearch) {
        const std::string_view word = query.substr(0, query.find(' '));
        for (u32 i = 0; i < choices.size(); ++i) {
            if (choices[i].offered && choices[i].label.find(word) != std::string::npos) out.push_back(i);
        }
        return;
    }
    std::vector<std::string> words;
    const std::string        needle = folded(query);
    for (std::size_t at = 0; at < needle.size();) {
        const std::size_t end = std::min(needle.find(' ', at), needle.size());
        if (end > at) words.push_back(needle.substr(at, end - at));
        at = end + 1;
    }
    for (u32 i = 0; i < choices.size(); ++i) {
        if (!choices[i].offered) continue;
        const std::string& label = choices[i].sought;
        if (std::ranges::all_of(words, [&](const std::string& w) { return label.find(w) != std::string::npos; })) out.push_back(i);
    }
}

const SymbolChoice* SymbolChoiceIndex::by_label(SymbolKind kind, std::string_view label) const {
    const std::string   wanted = folded(label);
    const SymbolChoice* found = nullptr;
    for (const SymbolChoice& c : lists_[index(kind)].choices) {
        if (!c.offered || c.folded != wanted) continue;
        if (found != nullptr) return nullptr;
        found = &c;
    }
    return found;
}

std::string SymbolChoiceIndex::label_of(SymbolKind kind, u64 value, std::string_view literal_text) const {
    if (value == 0 || value == kNoSymbol) return "None";
    if (const SymbolChoice* c = find(kind, value)) return c->label;
    if (!literal_text.empty()) return std::string(literal_text);
    return "Unnamed " + std::string(symbol_kind_noun(kind));
}

std::string SymbolChoiceIndex::plain_of(SymbolKind kind, u64 value, std::string_view literal_text) const {
    const SymbolChoice* c = value == 0 || value == kNoSymbol ? nullptr : find(kind, value);
    return c != nullptr ? c->plain : label_of(kind, value, literal_text);
}

std::string plain_event_name(std::string_view raw) {
    if (const std::size_t slash = raw.rfind('/'); slash != std::string_view::npos) return std::string(raw.substr(slash + 1));
    const std::string event = folded(raw);
    if (event == "delegate_onflagbasescore") return "Goal scored";
    if (event == "delegate_onnetvarchanged") return "Network variable changed";
    std::string_view name = raw;
    for (const std::string_view prefix : {"event_", "evt_", "nevt_", "delegate_"}) {
        if (!name.starts_with(prefix)) continue;
        name.remove_prefix(prefix.size());
        if (name.starts_with("fn_")) name.remove_prefix(3);
        if (prefix == "delegate_" && name.size() > 2 && (name.starts_with("on") || (name.starts_with("On") && std::isupper(static_cast<unsigned char>(name[2])) != 0)))
            name.remove_prefix(2);
        break;
    }
    if (name.size() == raw.size() && raw.find('_') == std::string_view::npos) return std::string(raw);

    constexpr std::pair<std::string_view, std::string_view> kWords[] = {
        {"vol", "volume"}, {"mus", "music"},     {"vo", "voice"},      {"anc", "announcer"}, {"wpn", "weapon"}, {"obj", "objective"},
        {"btn", "button"}, {"sfx", "sound"},     {"fsfx", "sound"},    {"anim", "animation"}, {"msg", "message"}, {"req", "request"},
        {"pos", "position"}, {"num", "number"},  {"tut", "tutorial"},  {"mm", "matchmaking"}, {"user", "player"},
    };
    const std::string words = folded(friendly_label(name));
    std::string       out;
    for (std::size_t at = 0; at < words.size();) {
        const std::size_t      end = std::min(words.find(' ', at), words.size());
        const std::string_view word = std::string_view(words).substr(at, end - at);
        const auto             known = std::ranges::find(kWords, word, &std::pair<std::string_view, std::string_view>::first);
        out += (out.empty() ? "" : " ") + std::string(known != std::end(kWords) ? known->second : word);
        at = end + 1;
    }
    for (const auto& [start, reads] : {std::pair<std::string_view, std::string_view>{"enter volume", "enters the volume"}, {"exit volume", "leaves the volume"}}) {
        if (!out.starts_with(start)) continue;
        const std::string rest = out.size() > start.size() ? out.substr(start.size() + 1) : std::string();
        out = std::string(reads) + (rest.empty() ? "" : ": " + rest);
    }
    if (out.empty()) return std::string(raw);
    out[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(out[0])));
    return out;
}

script::Literal picked_symbol(script::PinType type, const SymbolChoice& choice) {
    if (g_mutant == SymbolChoiceMutant::PickLabelHash) return {type, static_cast<u64>(rad_hash(choice.label)), {}};
    return {type, choice.value, choice.keeps_name ? choice.label : std::string()};
}

script::Literal named_symbol(script::PinType type, std::string_view name) {
    return {type, static_cast<u64>(rad_hash(name)), std::string(name)};
}

script::Literal cleared_symbol(script::PinType type) {
    return {type, g_mutant == SymbolChoiceMutant::ClearZero ? u64{0} : kNoSymbol, {}};
}

bool shows_raw_hash(std::string_view text) noexcept {
    for (std::size_t i = 0; i + 1 < text.size(); ++i) {
        if (text[i] != '0' || (text[i + 1] != 'x' && text[i + 1] != 'X')) continue;
        std::size_t digits = 0;
        while (i + 2 + digits < text.size() && is_hex_digit(text[i + 2 + digits])) ++digits;
        if (digits >= 4) return true;
    }
    // a whole word of eight or more hex digits, at least one of them a decimal digit
    for (std::size_t at = 0; at < text.size();) {
        std::size_t end = at;
        while (end < text.size() && std::isalnum(static_cast<unsigned char>(text[end])) != 0) ++end;
        const std::string_view word = text.substr(at, end - at);
        if (word.size() >= 8 && std::ranges::all_of(word, is_hex_digit)
            && std::ranges::any_of(word, [](char c) { return std::isdigit(static_cast<unsigned char>(c)) != 0; })) {
            return true;
        }
        at = end + 1;
    }
    return false;
}

const SymbolChoiceIndex& symbol_choices() { return g_published; }
void publish_symbol_choices(const SymbolChoiceIndex::Sources& sources) { g_published.rebuild(sources); }

void set_symbol_choice_mutant(SymbolChoiceMutant mutant) { g_mutant = mutant; }

}  // namespace echo::ui
