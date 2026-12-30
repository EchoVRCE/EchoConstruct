#pragma once

// Writes a self-contained Wwise sound bank (BKHD version 134, the game's) for custom sounds, and reads
// WAV files into PCM for it.
//
// Adapted from EchoTools/nevr-runtime tools/internal/wwisebank (Apache-2.0, see THIRD_PARTY_NOTICES.txt):
// the chunk and HIRC framing, the PCM WEM header, the Play action and Event bodies, the DIDX/DATA media
// layout and the CWWiseSoundBankResourceWin10 record follow that code byte for byte.
//
// A built bank holds, per sound: its PCM WEM in DATA (indexed by DIDX), one Sound (HIRC type 2) that plays
// it, one Play action (type 3) of that Sound and one Event (type 4) that runs the action. Posting the
// event id plays the sound once the bank is loaded. No stock object or audio is copied into it.

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::codecs::wwise {

inline constexpr u32 kBankVersion = 134;
inline constexpr u32 kWemSampleRate = 48000;   // the rate of the game's own PCM media; build_bank converts to it

inline constexpr u8 kHircSound = 2;
inline constexpr u8 kHircAction = 3;
inline constexpr u8 kHircEvent = 4;
inline constexpr u8 kHircAttenuation = 14;

// Interleaved signed 16-bit samples: samples.size() == frames * channels.
struct Pcm {
    u32              sample_rate{};
    u16              channels{};
    std::vector<i16> samples;
};

// A RIFF/WAVE file: integer PCM of 8, 16, 24 or 32 bits, or 32-bit float, mono or stereo, converted to
// 16-bit. Anything else (compressed formats, more channels, a truncated file) is refused by name.
Result<Pcm> read_wav(std::span<const u8> file);

// Mono 48 kHz, the form build_bank stores: stereo is averaged, other rates are linearly resampled.
Pcm to_mono_48k(const Pcm&);

// One custom sound and the ids it owns. Every id must be non-zero and unique within the bank.
struct SoundSpec {
    u32         sound_id{};
    u32         media_id{};
    u32         event_id{};
    u32         action_id{};
    u32         attenuation_id{};    // used only when positional_3d; the bank's own Attenuation object
    std::string name;                // for diagnostics only; not stored in the bank
    Pcm         pcm;
    float       volume_db{0.0f};     // added to the sound's volume; 0 leaves it as recorded
    bool        positional_3d{false};
    float       max_distance_m{0.0f};  // 3D only: inaudible beyond this distance; must be > 0 when 3D
    bool        loop{false};         // loops until the event is stopped
};

inline constexpr u32 kMasterAudioBus = 3803692087u;   // wwise_id("Master Audio Bus"), the Init bank's root bus
// The stock SFX buses (Init bank), by name: every stock gameplay Sound routes under one of them.
inline constexpr u32 kSfx2dBus = 0xA93C50B3u;        // wwise_id("sfx_2d")
inline constexpr u32 kSfxSpatialBus = 0x2D4D53FFu;   // wwise_id("sfx_spatial")
// No stock Sound outputs to sfx_2d or sfx_spatial itself: each routes, through its parents, to a Bus under one of them.
// A custom Sound outputs to the Bus under each that the most stock Sounds use (33 stock banks, 2233 Sounds), so it is
// mixed as they are. The SFX volume slider is the RTPC r14_mp_slider_sfx on sfx_2d and sfx_spatial themselves, so it
// reaches both. wwise_bank_write_tests S5 re-derives both buses from the stock banks, S6 the slider above them.
inline constexpr u32 kSfxSpatialSoundBus = 0x1433EF17u;   // under sfx_spatial: the output of 715 stock Sounds
inline constexpr u32 kSfx2dSoundBus = 0x00DBD33Bu;        // under sfx_2d: the output of 397 stock Sounds
inline constexpr std::string_view kSfxSliderRtpc = "r14_mp_slider_sfx";

struct BankSpec {
    u32                    bank_id{};         // by ruling SND-1a, wwise_id(bank name) as stock banks do
    u32                    output_bus_id{};   // each Sound's output bus; 0 means kSfxSpatialSoundBus for 3D, else kSfx2dSoundBus
    std::vector<SoundSpec> sounds;
};

// The bank: BKHD, DIDX, DATA, HIRC. Refuses an empty spec, a zero or repeated id, empty audio, or a
// 3D sound with no positive max distance.
Result<std::vector<u8>> build_bank(const BankSpec&);

// The CWWiseSoundBankResourceWin10 record around a bank: u64 bank length, u64 0, the bank, u32 trailer
// flag 0, u32 bank id (read from the bank's BKHD; 0 if it has none).
std::vector<u8> wrap_resource(std::span<const u8> bank);

// The bank inside a CWWiseSoundBankResourceWin10 record (the inverse of wrap_resource): empty when the
// record's length word, reserved word or BKHD tag is wrong.
std::span<const u8> bank_in_resource(std::span<const u8> record);

// CWWiseSoundBankResourceAndroid: u64 bank length, 248 zero bytes, the bank at +256, u32 flag 0, u32 bank id (BKHD; 0 if none).
std::vector<u8> wrap_resource_android(std::span<const u8> bank);

// The bank inside a Win10 (16-byte head) or Android (256-byte head) record: length word == bank size, every other head
// word zero, BKHD at the bank start. Empty otherwise.
std::span<const u8> bank_in_any_resource(std::span<const u8> record);

// A copy of `bank` (one this writer produced) with every Sound whose output bus is a `from` id routed to the paired `to`.
// Byte-identical to writing the bank with the `to` bus directly. Empty on a bank it cannot parse.
std::vector<u8> rewrite_sound_output_buses(std::span<const u8> bank, std::span<const std::pair<u32, u32>> from_to);

// The ids a bank owns, sorted and unique: its BKHD bank id, every HIRC object id, every DIDX media id and
// every Sound's source id (streamed media included). A malformed bank yields the ids read before the damage.
std::vector<u32> ids_in_bank(std::span<const u8> bank);

// FNV-1a 32-bit over the bytes as given (no case folding): the per-sound ids of ruling SND-1.
u32 fnv1a32(std::string_view text);

// Wwise's own short id of a name: FNV-1 32-bit of the lower-cased name (bank ids, bus names).
u32 wwise_id(std::string_view name);

// The building blocks build_bank is made of, exposed for tests and for callers that edit banks.
struct HircObject {
    u8              type{};
    u32             id{};
    std::vector<u8> body;   // everything after the id
};

// A PCM WEM: the game's 64-byte RIFF header (mono, 48 kHz, s16) and the samples. Refuses empty input.
Result<std::vector<u8>> pcm_wem(std::span<const i16> mono_48k);
HircObject play_action(u32 id, u32 target_sound, u32 bank_id);
// Refuses more than 255 actions (the count is a u8).
Result<HircObject> event_object(u32 id, std::span<const u32> actions);
std::vector<u8> encode_hirc(std::span<const HircObject> objects);
Result<std::vector<HircObject>> parse_hirc(std::span<const u8> payload);

}  // namespace echo::codecs::wwise
