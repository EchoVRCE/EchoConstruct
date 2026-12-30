#pragma once
// A level plays a sound only from a bank its load list names. The picker offers every bank's events, so at export
// each bank a newly picked sound lives in joins the load list: a reference to the player's own game file, never
// bank bytes. No ImGui.
#include <echo/document-model/carried.hpp>
#include <echo/document-model/document.hpp>
#include <echo/foundation/primitives.hpp>
#include <ui/views.hpp>

#include <filesystem>
#include <functional>
#include <iosfwd>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace echo::script {
class GraphStore;
}

namespace echo::ui {

struct SoundBank {
    u64              name{};     // the resource name the load list holds
    u64              bytes{};    // the file's size: what loading it costs in game
    std::vector<u32> events;     // sorted, unique

    friend bool operator==(const SoundBank&, const SoundBank&) = default;
};

// Which banks define an event. Made from the user's own game files; nothing game-derived ships.
class SoundBankIndex {
public:
    static SoundBankIndex         from_banks(std::vector<SoundBank>);
    static Result<SoundBankIndex> parse(std::string_view tsv);
    void                          write_tsv(std::ostream&) const;

    std::span<const SoundBank> banks() const noexcept { return banks_; }   // sorted by name
    bool                       empty() const noexcept { return banks_.empty(); }
    const SoundBank*           bank(u64 name) const noexcept;
    // The banks defining `event`, smallest file first (then by name). Empty: no bank of the install has it.
    std::vector<const SoundBank*> banks_of(u32 event) const;

    friend bool operator==(const SoundBankIndex&, const SoundBankIndex&) = default;

private:
    std::vector<SoundBank>             banks_;
    std::vector<std::pair<u32, u32>>   by_event_;   // (event, index into banks_), sorted
};

// The index of `corpus`'s banks. The first call for a data root reads it from <cache root>/sound_banks/<key>.tsv
// (keyed on every bank file's path, size and write time) or reads the banks and writes that file; later calls
// return the same index after one directory listing. Empty when the data root holds no banks. `cache_root`
// empty = <app data>/generated.
std::shared_ptr<const SoundBankIndex> sound_bank_index(const std::filesystem::path& corpus,
                                                       const std::filesystem::path& cache_root = {});
// Makes the index ready in the background, so the first export does not read the banks. Returns at once.
void request_sound_bank_index(const std::filesystem::path& corpus);

// One place the level names a sound event.
struct SoundUse {
    u32         event{};
    std::string where;   // "the ambient sound 'Fan hum'", "the script 'door_open'"

    friend bool operator==(const SoundUse&, const SoundUse&) = default;
};
// Every typed sound reference: ambient sounds' events, script components' sound variables, and the sound pins and
// sound variables of the graphs the level attaches. Document order, then graphs by name. `graphs` may be null.
std::vector<SoundUse> sound_uses(const model::Document&, const script::GraphStore* graphs, std::string_view map,
                                 const NameTable& names);
// The events of sound_uses' component references, sorted and unique: what a level already played as opened.
std::vector<u32> component_sound_events(const model::Document&);

// One place that holds a custom sound's event id, by kind: an ambient sound component's event, a script component's
// sound setting, a graph literal of a SoundSymbol pin, or a graph variable's SoundSymbol initial value.
enum class SoundHolderKind : u8 { AmbientEvent, ScriptSetting, GraphLiteral, GraphVariable };
struct SoundHolder {
    SoundHolderKind                 kind{};
    const model::Actor*             actor{};       // AmbientEvent, ScriptSetting
    const model::ComponentInstance* component{};   // AmbientEvent, ScriptSetting
    std::size_t                     nested{};      // ScriptSetting: index among the row's sound settings
    std::string_view                graph;         // GraphLiteral, GraphVariable
    u32                             node{};        // GraphLiteral
    std::string_view                port;          // GraphLiteral: the pin's wire name
    std::string_view                variable;      // GraphVariable
    u64                             bits{};        // the stored symbol; event_of(bits) is the event id
};
// Every holder in the document, then every graph in the store by name (attached or not). `graphs` may be null.
void for_each_sound_holder(const model::Document&, const script::GraphStore* graphs, const std::function<void(const SoundHolder&)>& visit);

struct SoundBankPlan {
    std::vector<u64>      add;      // banks to list, sorted, each once
    std::vector<SoundUse> silent;   // uses of an event no bank defines, one per event
};
// For each use whose event the level did not play as opened (`opened_events`, sorted) and no bank it `loads`
// defines: the smallest bank that does, unless a bank already picked covers it.
SoundBankPlan plan_sound_banks(std::span<const SoundUse> uses, std::span<const u32> opened_events,
                               const SoundBankIndex&, const std::function<bool(u64 bank)>& loads);

// The export's step: appends (bank type, bank) to `shipped` for every bank plan_sound_banks adds against what the
// level's load list among `blobs`, its dependency archives and its `parent` level's list load. Returns one
// warning per silent event.
// Nothing happens for a level without a load list, a data root without banks, or a document that names no
// new sound.
std::vector<Diagnostic> list_picked_sound_banks(const model::Document&, const script::GraphStore* graphs,
                                                std::string_view map, std::string_view parent, const NameTable& names,
                                                std::span<const u32> opened_events, const std::filesystem::path& corpus,
                                                std::span<const model::CarriedBlob> blobs,
                                                std::vector<std::pair<u64, u64>>& shipped);

// What the agent's describe says of a sound reference.
struct SoundBankFacts {
    std::string bank;            // the bank's name where `names` has one, else "sound bank <n> of <count>"; empty: in no bank
    bool        level_loads{};   // a bank the level's load list (or a dependency's) names defines the event
};
SoundBankFacts sound_bank_facts(u32 event, const SoundBankIndex&, const NameTable& names,
                                const std::function<bool(u64 bank)>& loads);

// Must-fail levers for sound_banks_tests. Production never sets them.
enum class SoundBankMutant : u8 { None, SkipHeal, Duplicates };
void set_sound_bank_mutant_for_test(SoundBankMutant) noexcept;

}  // namespace echo::ui
