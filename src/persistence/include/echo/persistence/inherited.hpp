#pragma once
// FROMSCRATCH IH (FROMSCRATCH_PLAN §10.7): the sound rows a level carries that none of its kits put there.
// "Inherited" is computed from the Document alone: a row is a kit's when its actor is a member of a kit
// instance in LevelFacts::kits, so a user-made level answers the same way a template does.
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include <echo/document-model/carried.hpp>
#include <echo/document-model/kit.hpp>
#include <echo/persistence/project.hpp>
#include <echo/codecs/sound_volumes.hpp>
#include <echo_contracts.hpp>

namespace echo::persist {

enum class InheritedSound : u8 { Emitters, Ambient };

std::string_view inherited_sound_table(InheritedSound) noexcept;   // "CSoundCRWin10", "CAmbientSoundCRWin10"
std::string_view inherited_sound_words(InheritedSound) noexcept;   // "sound emitters", "ambient sounds"

// Keep members by their kit nodeid, Mint members by the "<map>/kit/<key>/" their name starts with.
// `unresolved`: instance keys with no kit in `kits`, whose Keep members cannot be told from the level's.
struct KitMembership {
    std::unordered_set<u64>  nodeids;
    std::vector<std::string> unresolved;
};
KitMembership kit_membership(const model::Document&, std::span<const kits::Kit>);

struct SoundRow {
    ActorId  actor{};
    Symbol64 instance{};
};
struct SoundRows {
    std::vector<SoundRow> inherited;
    std::size_t           from_kits{};
    std::size_t           needed_by_game{};   // source rows Remove keeps (model::game_needs)
    std::size_t           needed_by_scripts{};   // source rows kept with keep_script_host_sounds: their actor runs a script
};
// Rows on a sound owner (sound_owners), or named by a LOD row, count as needed_by_game (model::game_needs). With
// `keep_script_host_sounds` (a template's strip, never the Level Rules command), rows on an actor running a
// script, or named in a script row's actordata, count as needed_by_scripts: scripts play their host's sounds
// (goals, countdown, team pages) and those of the actors they name (a spawn point's locator).
SoundRows sound_rows(const model::Document&, const KitMembership&, InheritedSound, std::span<const u64> sound_owners,
                     bool keep_script_host_sounds = false);

// The nodeids owning a CR15NetCustomization or CDialogue2 record in the carried files, sorted: both play
// through their actor's own CSound. The game fails the load when a customization actor has none
// (cr15netcustomizationcs.cpp:176); a dialogue actor without one fails every line it speaks ("sound handle
// was invalidated": the announcer of a true blank arena). nullopt when a file does not decode.
std::optional<std::vector<u64>> sound_owners(const model::CarriedSet&, const std::filesystem::path& corpus);

// Removes every inherited row of one table as ONE command; undo puts each row back with its fields and
// slot. Refuses IH.KIT_UNKNOWN while a kit instance cannot be resolved, and IH.NONE when nothing is inherited.
Result<AuthoredCommand> author_remove_inherited_sound(const model::Document&, std::span<const kits::Kit>, InheritedSound,
                                                      std::span<const u64> sound_owners, bool keep_script_host_sounds = false);

// Sound volumes live in the stored scene file (CGSceneResource +2664), not in components, and no kit adds
// one, so every volume is inherited. nullopt when the level carries no readable scene file.
std::optional<u32>      sound_volume_count(const model::Document&);
// Empties the stored scene's sound-volume table as ONE command; undo restores the stored bytes.
Result<AuthoredCommand> author_remove_sound_volumes(const model::Document&);

// B7: sound zones are those volumes, decoded. nullopt when the level carries no readable scene file.
std::optional<codecs::SoundVolumesData> sound_zones(const model::Document&);

struct SoundZoneBox {
    Vec3 center{};
    Vec3 half{};
};
// The Reverb zone template's size: 8 x 5 x 8 m.
inline constexpr Vec3 kReverbZoneHalfExtents{4.f, 2.5f, 4.f};

// The box around all of the zone's hulls; nullopt for a zone without hulls.
std::optional<SoundZoneBox> sound_zone_bounds(const codecs::SoundVolume&);
// One hull of six axis-aligned planes: the zone can be resized, not only moved.
bool sound_zone_is_box(const codecs::SoundVolume&);

struct SoundZoneEdit {
    std::optional<Vec3> center;         // moves every hull
    std::optional<Vec3> half_extents;   // box zones only; rebuilds the hull around the (new) centre
    std::optional<u32>  bus;            // the first aux send's Wwise AuxiliaryBus
    std::optional<f32>  level;          // the first aux send's level, 0..1
};
// A Reverb zone: one box hull and one aux send, ids no zone of `existing` holds, no events, portals or links
// (5 of the 28 stock zones have no links either).
codecs::SoundVolume new_sound_zone(const codecs::SoundVolumesData& existing, const SoundZoneBox&, u32 bus, f32 level);
// Writes `edit` into zone `index`. Empty when it applied, else why it did not (and `zones` is unchanged).
std::string apply_sound_zone_edit(codecs::SoundVolumesData& zones, u32 index, const SoundZoneEdit&);
// The stored scene's sound volumes replaced by `zones` as ONE command; undo restores the stored bytes.
// Refuses IH.NO_SCENE, IH.ZONE_SHAPE for a hull that breaks the hull laws and IH.UNCHANGED.
Result<AuthoredCommand> author_sound_zones(const model::Document&, const codecs::SoundVolumesData& zones, std::string label);

}  // namespace echo::persist
