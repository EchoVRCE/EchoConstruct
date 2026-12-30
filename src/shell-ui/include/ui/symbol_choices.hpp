#pragma once
// What a script graph's symbol inputs offer: the level's events (its own minted ones and the game's), the game's
// sounds, and the other symbols its graphs use, each by a name a user reads. No label shows a raw hash: a symbol
// with no known name reads as "Unnamed event 3", told apart by where it is used. Same shape as ObjectRefIndex
// (object_ref.hpp): labels and their folded copies are made once per edit, never per frame.
#include <echo/scripting/event_registry.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <ui/audio_parts.hpp>

#include <array>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace echo::ui {

class NameTable;

enum class SymbolKind : u8 { Event, Sound, Other };
std::string_view symbol_kind_noun(SymbolKind) noexcept;   // "event", "sound", "symbol"

// Stock's "no symbol": an unset symbol input holds ~0.
inline constexpr u64 kNoSymbol = ~u64{0};

// The inputs that name an event: On Event's and Send Event's "event" (and an On Event's further "event.<k>"), and
// every send port in script::kEventSendPorts, the table the event registry and the script references also count
// sends by, so all three agree on which values are events.
bool       names_an_event(std::string_view node_type, std::string_view port) noexcept;
SymbolKind symbol_kind_of(std::string_view node_type, std::string_view port, script::PinType) noexcept;

struct SymbolChoice {
    u64         value{};
    std::string label;
    std::string folded;        // the label in lower case
    std::string usage;         // where the level uses it (a sound: the stock tables that play it); empty when nowhere
    bool        offered{};     // listed for picking; an unnamed event is kept only to label a value already set
    bool        named{};
    bool        own{};         // an event this project minted
    bool        keeps_name{};  // a pick writes the label into the literal too, so the name outlives its other uses
    std::string plain;         // what a person reads: an event in words (plain_event_name), any other its label
    std::string sought;        // what search looks in: `plain` and the label, in lower case
};

class SymbolChoiceIndex {
public:
    struct Sources {
        const script::EventRegistry*             events = nullptr;
        std::shared_ptr<const SoundEventCatalog> sounds;
        const script::GraphStore*                graphs = nullptr;
        const NameTable*                         names = nullptr;
    };
    // Once per edit (the host calls it when the document publishes or the sound list arrives). The sound labels are
    // made again only when the catalog itself changes.
    void rebuild(const Sources&);

    u64                           generation() const noexcept { return generation_; }
    std::span<const SymbolChoice> choices(SymbolKind k) const noexcept { return lists_[index(k)].choices; }
    const SymbolChoice*           find(SymbolKind, u64 value) const;
    // The offered choices whose plain name or label holds every space-separated word of `query`, ignoring case, in list
    // order.
    void search(SymbolKind, std::string_view query, std::vector<u32>& out) const;
    // The one offered choice whose label equals `label` ignoring case; nullptr for none, or for several.
    const SymbolChoice* by_label(SymbolKind, std::string_view label) const;
    // How a value set on an input reads: "None" for 0 and ~0, its choice's label, the literal's own name, else
    // "Unnamed <noun>".
    std::string label_of(SymbolKind, u64 value, std::string_view literal_text = {}) const;
    std::string plain_of(SymbolKind, u64 value, std::string_view literal_text = {}) const;   // the same in plain words
    // The hover text: the choice's usage, for a sound with the level's graphs that play it in front.
    std::string where_used(SymbolKind, const SymbolChoice&) const;

private:
    struct List {
        std::vector<SymbolChoice>     choices;
        std::unordered_map<u64, u32>  by_value;
    };
    static constexpr std::size_t index(SymbolKind k) noexcept { return static_cast<std::size_t>(k); }
    void rebuild_sounds(const SoundEventCatalog*);

    std::array<List, 3>                      lists_;
    std::shared_ptr<const SoundEventCatalog> sounds_;       // the sound list is made again only when this changes
    std::unordered_map<u64, std::string>     sound_uses_;   // per edit: the level's graphs that play each sound
    u64                                      generation_ = 0;
};

// "event_enter_vol_ambient" -> "Enters the volume: ambient", "delegate_OnTetherFail" -> "Tether fail". A map's own event
// reads by the name it was given.
std::string plain_event_name(std::string_view raw);

// The literal a choice writes, the literal a typed name writes (an Other input: rad_hash of the name, which the
// literal keeps so it reads back), and the literal Clear writes (~0).
script::Literal picked_symbol(script::PinType, const SymbolChoice&);
script::Literal named_symbol(script::PinType, std::string_view name);
script::Literal cleared_symbol(script::PinType);

// True when `text` shows a raw hash: "0x" and four or more hex digits, or a bare run of eight or more.
bool shows_raw_hash(std::string_view text) noexcept;

// The index the editor shell publishes after each rebuild of its event registry, read by the graph panel.
const SymbolChoiceIndex& symbol_choices();
void                     publish_symbol_choices(const SymbolChoiceIndex::Sources&);

// For must-fail mutants only. HexLabel: a named symbol reads as its hash. FirstWordSearch: search keeps the labels
// holding the query's first word, case-sensitively. ClearZero: Clear writes 0. PickLabelHash: a pick writes the hash
// of the choice's label (what the old typed-text input wrote), not its value. SendPortsByPrefix: only the SendEvent*
// "name" ports name an event (the rule that read a Net Send Event's relay as "Unnamed symbol").
enum class SymbolChoiceMutant : u8 { None, HexLabel, FirstWordSearch, ClearZero, PickLabelHash, SendPortsByPrefix };
void set_symbol_choice_mutant(SymbolChoiceMutant);

}  // namespace echo::ui
