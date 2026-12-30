#pragma once

// CTableXT<SGSoundVolumeData> -- the scene member at CGSceneData+2664 (`SceneResource::sound_volumes`):
// the level's audio zones. A volume is a union of convex hulls; a listener inside it gets the
// volume's Wwise auxiliary sends (the reverb) and the volume's events.
//
// On disk: u32 volume count, then per volume: two u64 ids, CTable<SoundAuxSend>, a u64, a u32
// event count with (SoundVolumeEvent head, CTable<u32>) per event, CTable<u64>, a u32 hull count
// with (CTable<SoundPlane>, SoundVolumeBox, CTable<Vec3>) per hull, CTable<SoundVolumeLink>.
//
// What the stock data shows (tests/sound_volume_codec_main.cpp checks each on all 626 scenes):
//   aux_sends[].bus  is the Wwise id of an AuxiliaryBus (HIRC type 18, bank version 134) in the
//                    Init bank; level is the send value. This is the reverb.
//   events[].event   is a Wwise Event id (HIRC type 4) in a level bank.
//   hulls            each plane is a unit outward normal and a distance, inside is n.p <= d; the
//                    box is the hull's bounds, stored max first; the point table is empty.
//   reserved, portal_ids and every event's members are empty / zero in stock.
//   links            a u64 shared by the volumes of one level and a running u32 index; the role
//                    is not established, so it is carried as stored.

#include <array>
#include <span>
#include <string>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::codecs {

using SoundPlane = std::array<f32, 4>;   // n.x, n.y, n.z, d: inside is n.p <= d

struct SoundVolumeBox {
    Vec3 max;
    Vec3 min;
};
static_assert(sizeof(SoundVolumeBox) == 24);

struct SoundAuxSend {
    u32 bus{};      // Wwise AuxiliaryBus id
    f32 level{};    // send value, 0..1
};
static_assert(sizeof(SoundAuxSend) == 8);

struct SoundVolumeEvent {
    u32              event{};   // Wwise Event id
    f32              value{};
    std::vector<u32> members;
};

struct SoundVolumeHull {
    std::vector<SoundPlane> planes;
    SoundVolumeBox          bounds;
    std::vector<Vec3>       points;
};

struct SoundVolumeLink {
    u64 key{};
    u32 index{};
    u32 reserved{};
};
static_assert(sizeof(SoundVolumeLink) == 16);

struct SoundVolume {
    u64                           name{};
    u64                           id{};
    std::vector<SoundAuxSend>     aux_sends;
    u64                           reserved{};
    std::vector<SoundVolumeEvent> events;
    std::vector<u64>              portal_ids;
    std::vector<SoundVolumeHull>  hulls;
    std::vector<SoundVolumeLink>  links;
};

struct SoundVolumesData {
    std::vector<SoundVolume> volumes;
};

Result<SoundVolumesData>  decode_sound_volumes(std::span<const u8>);
Result<std::vector<u8>>   encode_sound_volumes(const SoundVolumesData&);

// Empty when the hull is closed and its box is its bounds; otherwise the first law it breaks.
std::string sound_hull_law(const SoundVolumeHull&);

// An axis-aligned box zone as one hull, laid out like the stock hulls (six planes, no points).
SoundVolumeHull box_hull(const Vec3& center, const Vec3& half_extents);

}  // namespace echo::codecs
