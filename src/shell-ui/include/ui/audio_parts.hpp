#pragma once
// W4-F15a: a level's audio from the components stock levels ship. No ImGui: the controller, the Validation panel,
// the viewport and the agent layer call these.
//   Ambient sound (CAmbientSoundCR): plays one Wwise event from the game's banks, audible within `loddistance`.
//   Sound point (CSoundCR): an emitter with no sound of its own; scripts post events on it (SendSoundEventAtPoint).
//   Sound zones (the scene's SGSoundVolumeData / SGSoundPortalGroupData) are not authorable: undecoded, see F15a.md.
#include <echo/document-model/document.hpp>
#include <echo/foundation/primitives.hpp>

#include <filesystem>
#include <memory>
#include <optional>
#include <iosfwd>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace echo::ui {

// One event of the game's sound banks, as read from the user's own game files (nothing game-derived ships).
struct SoundEvent {
    u32         id{};                        // Wwise short id, as CAmbientSoundCR's soundevent holds it
    std::string name;                        // empty when no known name hashes to it
    std::string bank;                        // the bank's name, or "Sound bank N" when unnamed
    u32         stock_ambient_tables{};      // stock CAmbientSoundCR tables that play it
    f32         stock_audible_distance{};    // median loddistance of those rows; 0 when none
    std::string label;                       // sound_event_label, made once when the catalog is built
    std::string stock_level;                 // the first roster level whose ambient sounds play it; empty when none
    u32         bank_number{};               // 1-based place among its bank's events by id, set by from_events

    friend bool operator==(const SoundEvent&, const SoundEvent&) = default;
};

class SoundEventCatalog {
public:
    // The cache file write_sound_events_tsv writes: event, name, bank, stock tables, stock distance; "aux" rows list the auxiliary buses.
    static Result<SoundEventCatalog> parse(std::string_view tsv);
    static Result<SoundEventCatalog> load(const std::filesystem::path&);
    // Refused when an id repeats.
    static Result<SoundEventCatalog> from_events(std::vector<SoundEvent>, std::vector<u32> aux_buses = {});

    std::span<const SoundEvent> events() const noexcept { return events_; }   // sorted by id
    const SoundEvent*           find(u32 id) const noexcept;
    bool                        empty() const noexcept { return events_.empty(); }
    // The banks' Wwise auxiliary buses (HIRC type 18), sorted: the reverbs a sound zone can send to.
    std::span<const u32>        aux_buses() const noexcept { return aux_buses_; }
    bool                        has_aux_bus(u32 id) const noexcept;
    // Case-insensitive match on name, bank or hex id (empty matches all). Stock-played events first, then named, then id.
    void search(std::string_view query, std::vector<const SoundEvent*>& out) const;
    // The event's stock distance, else the median over every stock-played event; 0 when the table has no stock rows.
    f32 audible_distance_for(u32 id) const noexcept;

private:
    std::vector<SoundEvent> events_;
    f32                     median_stock_distance_{};
    std::vector<u32>        aux_buses_;
};

// Real names for sounds (design 3.11 item 1, sound_labels.cpp). Wwise names almost no event, so an unnamed event
// is named by what uses it: "Ambient sound of Arena (mp_arena_sfx sound 7)", else by its bank and its place
// in that bank: "mp_lobby_sfx sound 7". No label ever shows an id.
std::string sound_event_label(const SoundEvent&);
void write_sound_events_tsv(std::ostream&, const SoundEventCatalog&);
// An auxiliary bus by its place among the banks' buses ("Effect bus 3"): the banks name no bus and do not say which
// buses are reverbs. Words, not a number, while `catalog` is not read yet or when it lacks the bus.
std::string aux_bus_label(const SoundEventCatalog& catalog, u32 bus);
std::string aux_bus_label(u32 bus);   // in the installed catalog
// A roster level as sound labels name it: the editor's level display name, never a hash stem. The editor installs
// its rule (project_menu.cpp level_display_name) at start-up; the ui layer cannot call it. Without it: "a stock level".
using LevelDisplayName = std::string (*)(std::string_view level);
void        install_level_display_name(LevelDisplayName) noexcept;
std::string sound_level_name(std::string_view level);
// The event's label in `catalog`, or words saying the banks do not define it (a stored zone event, a script literal).
std::string sound_event_name(const SoundEventCatalog& catalog, u32 id);
// Events named only by bank and number: no name hashes to them and no stock ambient sound plays them.
u32 numbered_sound_events(const SoundEventCatalog&);

// The catalog is made on the user's PC from their game files: every event (HIRC object type 4) of the
// CWWiseSoundBankResourceWin10 banks, named where an echo_symbols.tsv name hashes to its id (FNV-1 32 of the lower
// case name), and every roster level's CAmbientSoundCR rows decoded through the codec to count and measure stock use.
struct SoundCatalogInputs {
    std::filesystem::path corpus;       // the extracted game files (read only)
    std::filesystem::path roster;       // level_roster.tsv: the levels whose ambient sounds are stock
    std::filesystem::path symbols;      // echo_symbols.tsv
    std::filesystem::path cache_root;   // empty = <app data>/generated

    bool operator==(const SoundCatalogInputs&) const = default;
};

struct SoundCatalogCensus {
    SoundEventCatalog catalog;
    u32               banks{};
    u32               stock_tables{};         // roster levels with a CAmbientSoundCR table
    u32               stock_rows{};           // their rows that play a sound
    std::vector<u32>  stock_outside_banks;    // sorted: ids stock rows play that no bank defines
};
Result<SoundCatalogCensus> census_sound_events(const SoundCatalogInputs&);
// The cached catalog for these inputs (keyed on the version and every input file's path, size and write time),
// else a census written to <cache root>/sound_events/<key>.tsv. Runs on the calling thread.
Result<SoundEventCatalog> load_or_make_sound_events(const SoundCatalogInputs&);

// The editor's catalog: empty until request_sound_events' background pass ends. Never null; a pass that
// finishes later installs a new catalog, so callers holding the old one keep it alive.
std::shared_ptr<const SoundEventCatalog> sound_events();
// Why sound_events() is empty ("being read", a failure); empty once it is ready.
std::string sound_events_unavailable();
// Starts reading the catalog in the background unless it is already read for these inputs. Returns at once.
void request_sound_events(const SoundCatalogInputs&);
// Installs `catalog` as the editor's (the background pass; tests).
void install_sound_events(SoundEventCatalog catalog);
struct CustomSoundSet;
// The rows of this project's own sounds (ui/custom_sounds.hpp): bank "Project sounds", audible to max distance when 3D.
std::vector<SoundEvent> custom_sound_events(const CustomSoundSet&);
// Replaces the project's rows merged into sound_events(); the stock catalog is kept. A row whose id the stock
// catalog already has is left out (logged), never refused.
void install_custom_sound_events(std::vector<SoundEvent> custom);

enum class AudioKind : u8 { AmbientSound, SoundPoint };
CsNameHash               audio_system(AudioKind);
std::optional<AudioKind> audio_kind_of(CsNameHash);
std::string_view         audio_object_name(AudioKind) noexcept;   // the placed object's name base
std::string_view         audio_label(AudioKind) noexcept;         // its undo entry

struct AmbientSoundFields {
    u32 event{};
    f32 audible_distance{};
    friend bool operator==(const AmbientSoundFields&, const AmbientSoundFields&) = default;
};
// A CAmbientSoundCR row with the layout's defaults, playing `event` within `audible_distance` metres.
// Refused for an event outside `catalog` or a distance that is not positive.
Result<model::ComponentInstance> ambient_sound_component(const SoundEventCatalog& catalog, AmbientSoundFields);
std::optional<AmbientSoundFields> ambient_sound_fields(const model::ComponentInstance&);
// `row` with its event and distance replaced; nullopt when `row` is not a CAmbientSoundCR row of this layout.
std::optional<model::ComponentInstance> with_ambient_sound_fields(model::ComponentInstance row, AmbientSoundFields);
// A CSoundCR row with the layout's defaults and emitter size `size`.
Result<model::ComponentInstance> sound_point_component(f32 size);
std::optional<f32>               sound_point_size(const model::ComponentInstance&);

enum class AudioProblem : u8 { NoSound, UnknownSound, NeverAudible };
struct AudioIssue {
    ActorId      actor{};
    AudioProblem problem{};
    u32          event{};
    f32          fixed_distance{};   // NeverAudible: the safe fix's distance; 0 when there is no safe fix
};
std::string_view audio_problem_code(AudioProblem) noexcept;   // "AUDIO.NO_SOUND", ...
// Every ambient sound that plays nothing in game. An empty catalog judges no events (only distances).
std::vector<AudioIssue> audio_issues(const model::Document&, const SoundEventCatalog&);

// The range of every sound object in the map: ambient sounds at their audible distance, sound points at their
// emitter size. `out` is cleared and refilled.
struct AudioRange {
    ActorId   actor{};
    AudioKind kind{};
    f32       radius{};
};
void audio_ranges(const model::Document&, std::vector<AudioRange>& out);
u32  audio_range_colour(AudioKind) noexcept;   // 0xRRGGBBAA
// Point `segment` of `segments` on the range ring around `axis` (0: XY, 1: XZ, 2: YZ); the viewport and the
// audible-distance handle draw the same rings.

// Must-fail lever for audio_parts_tests: ambient rows are made without their event. Production never sets it.
void set_ambient_sound_without_event_for_test(bool) noexcept;
// Must-fail levers for fw_audio_tests; production never sets them. Labels show the event's id (a number, not a
// name); labels name a level by its roster stem; the viewport's audible-distance handle writes on every mouse move
// instead of once on release.
void set_sound_labels_show_ids_for_test(bool) noexcept;
void set_sound_labels_show_level_stems_for_test(bool) noexcept;
void set_audible_handle_writes_per_move_for_test(bool) noexcept;
bool audible_handle_writes_per_move_for_test() noexcept;

}  // namespace echo::ui
