// Wwise bank writer adapted from EchoTools/nevr-runtime tools/internal/wwisebank (Apache-2.0).
// The Sound and Attenuation bodies follow the bank-134 layout that parses every Sound (2233) and
// Attenuation (413) object of the game's stock banks to the last byte.

#include <echo/codecs/wwise_bank_write.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <unordered_set>

namespace echo::codecs::wwise {
namespace {

constexpr u32 kPluginPcm = 0x00010001;
constexpr u16 kActionPlay = 0x0403;
constexpr u8 kPlayFadeCurve = 4;
constexpr std::size_t kMaxEventActions = 255;

// Read from the game's banks: the BKHD language is SFX and the project id is the one every stock bank carries.
constexpr u32 kLanguageSfx = 0x17705D3E;
constexpr u32 kProjectId = 0x920;
constexpr std::size_t kBkhdMinBytes = 20;
constexpr u32 kResourceTrailerFlag = 0;

constexpr u8 kPropVolume = 0x00;
constexpr u8 kPropLoop = 0x3A;   // loop count; 0 loops forever
constexpr u8 kPropAttenuationId = 0x46;
constexpr u8 kPositioning2D = 0;
constexpr u8 kPositioning3D = 3;      // overrides the parent and routes listener-relative (a 3D byte follows)
constexpr u8 kBits3DAttenuated = 10;  // spatialized by position and orientation, attenuation on
constexpr float kVolumeDbLimit = 200.0f;

constexpr std::size_t kWemHeaderBytes = 64;
constexpr std::size_t kMediaAlign = 16;

constexpr u8 kCurveScalingDb = 2;
constexpr u8 kCurveScalingNone = 0;
constexpr u32 kInterpLog1 = 2;
constexpr u32 kInterpLinear = 4;

class Writer {
public:
    void u8_(u8 v) { out.push_back(v); }
    void u16_(u16 v) { for (int i = 0; i < 2; ++i) out.push_back(static_cast<u8>(v >> (8 * i))); }
    void u32_(u32 v) { for (int i = 0; i < 4; ++i) out.push_back(static_cast<u8>(v >> (8 * i))); }
    void u64_(u64 v) { for (int i = 0; i < 8; ++i) out.push_back(static_cast<u8>(v >> (8 * i))); }
    void f32_(float v) {
        u32 bits;
        std::memcpy(&bits, &v, sizeof bits);
        u32_(bits);
    }
    void tag(const char (&t)[5]) { out.insert(out.end(), t, t + 4); }
    void bytes(std::span<const u8> b) { out.insert(out.end(), b.begin(), b.end()); }
    void zeros(std::size_t n) { out.insert(out.end(), n, 0); }
    void chunk(const char (&t)[5], std::span<const u8> payload) {
        tag(t);
        u32_(static_cast<u32>(payload.size()));
        bytes(payload);
    }
    std::vector<u8> out;
};

u32 read_u32(std::span<const u8> b, std::size_t at) {
    return static_cast<u32>(b[at]) | (static_cast<u32>(b[at + 1]) << 8) | (static_cast<u32>(b[at + 2]) << 16) |
           (static_cast<u32>(b[at + 3]) << 24);
}

template <class T>
Result<T> refuse(std::string code, std::string message, std::string subject) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = std::move(code);
    d.message = std::move(message);
    d.subject = std::move(subject);
    return Result<T>(std::vector<Diagnostic>{std::move(d)});
}

std::vector<u8> sound_body(const SoundSpec& s, u32 media_bytes, u32 output_bus) {
    Writer w;
    w.u32_(kPluginPcm);
    w.u8_(0);  // embedded in the bank, not streamed
    w.u32_(s.media_id);
    w.u32_(media_bytes);
    w.u8_(0);  // source bits
    w.u8_(0);  // does not override the parent's FX
    w.u8_(0);  // no FX
    w.u8_(0);  // no attachment override
    w.u32_(output_bus);
    w.u32_(0);  // no parent
    w.u8_(0);

    struct Prop { u8 id; u32 value; };
    std::vector<Prop> props;
    if (s.volume_db != 0.0f) {
        u32 bits;
        std::memcpy(&bits, &s.volume_db, sizeof bits);
        props.push_back({kPropVolume, bits});
    }
    if (s.loop) props.push_back({kPropLoop, 0});
    if (s.positional_3d) props.push_back({kPropAttenuationId, s.attenuation_id});
    w.u8_(static_cast<u8>(props.size()));
    for (const Prop& p : props) w.u8_(p.id);
    for (const Prop& p : props) w.u32_(p.value);
    w.u8_(0);  // no ranged props

    if (s.positional_3d) {
        w.u8_(kPositioning3D);
        w.u8_(kBits3DAttenuated);
    } else {
        w.u8_(kPositioning2D);
    }
    w.u8_(0);  // aux sends: none
    w.u8_(0);  // advanced settings: the most common stock tail
    w.u8_(1);
    w.u16_(0);
    w.u8_(0);
    w.u8_(0);
    w.u8_(0);  // state properties
    w.u8_(0);  // state groups
    w.u16_(0); // RTPCs
    return w.out;
}

// The commonest stock attenuation shape (134 of 413 are this 65-byte layout): no cone, curve 0 drives
// the dry and both aux volumes, curve 1 the low-pass filter. Volume falls from 0 to -1 (silent) at the
// max distance; the filter stays open.
std::vector<u8> attenuation_body(float max_distance) {
    Writer w;
    w.u8_(0);
    constexpr std::int8_t kCurveForSlot[] = {0, 0, 0, 1, -1, -1, -1};
    for (const std::int8_t curve : kCurveForSlot) w.u8_(static_cast<u8>(curve));
    w.u8_(2);
    w.u8_(kCurveScalingDb);
    w.u16_(2);
    w.f32_(0.0f), w.f32_(0.0f), w.u32_(kInterpLog1);
    w.f32_(max_distance), w.f32_(-1.0f), w.u32_(kInterpLinear);
    w.u8_(kCurveScalingNone);
    w.u16_(2);
    w.f32_(0.0f), w.f32_(0.0f), w.u32_(kInterpLinear);
    w.f32_(max_distance), w.f32_(0.0f), w.u32_(kInterpLinear);
    w.u16_(0);
    return w.out;
}

Result<std::vector<u8>> check_spec(const BankSpec& spec) {
    using R = Result<std::vector<u8>>;
    if (spec.bank_id == 0) return refuse<std::vector<u8>>("SND.BANK.ID", "The sound bank's id is 0.", "bank");
    if (spec.sounds.empty()) return refuse<std::vector<u8>>("SND.BANK.EMPTY", "The sound bank holds no sounds.", "bank");
    std::unordered_set<u32> seen;
    for (const SoundSpec& s : spec.sounds) {
        const std::string who = "Sound \"" + s.name + "\"";
        std::vector<std::pair<const char*, u32>> ids = {
            {"sound", s.sound_id}, {"media", s.media_id}, {"event", s.event_id}, {"play action", s.action_id}};
        if (s.positional_3d) ids.push_back({"attenuation", s.attenuation_id});
        for (const auto& [role, id] : ids) {
            if (id == 0) return refuse<std::vector<u8>>("SND.BANK.ID", who + " has no " + role + " id.", s.name);
            if (!seen.insert(id).second)
                return refuse<std::vector<u8>>("SND.BANK.ID", who + "'s " + role + " id is already used in this bank.", s.name);
        }
        if (s.pcm.samples.empty() || s.pcm.sample_rate == 0 || (s.pcm.channels != 1 && s.pcm.channels != 2) ||
            s.pcm.samples.size() % s.pcm.channels != 0)
            return refuse<std::vector<u8>>("SND.BANK.AUDIO", who + " has no usable mono or stereo audio.", s.name);
        if (!std::isfinite(s.volume_db) || std::fabs(s.volume_db) > kVolumeDbLimit)
            return refuse<std::vector<u8>>("SND.BANK.VOLUME", who + "'s volume must be between -200 and 200 dB.", s.name);
        if (s.positional_3d && !(std::isfinite(s.max_distance_m) && s.max_distance_m > 0.0f))
            return refuse<std::vector<u8>>("SND.BANK.DISTANCE", who + " is 3D but has no max distance above 0 m.", s.name);
    }
    return R(std::vector<u8>{});
}

}  // namespace

u32 wwise_id(std::string_view name) {
    u32 h = 2166136261u;
    for (const char c : name) h = (h * 16777619u) ^ static_cast<u8>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    return h;
}

u32 fnv1a32(std::string_view text) {
    u32 h = 2166136261u;
    for (const char c : text) h = (h ^ static_cast<u8>(c)) * 16777619u;
    return h;
}

Result<std::vector<u8>> pcm_wem(std::span<const i16> mono_48k) {
    const u64 pcm_bytes = mono_48k.size() * sizeof(i16);
    if (pcm_bytes == 0 || pcm_bytes > 0xFFFFFFFFull - (kWemHeaderBytes - 8))
        return refuse<std::vector<u8>>("SND.WEM.SIZE", "The audio is empty or longer than a WEM holds.", "WEM");
    Writer w;
    w.out.reserve(kWemHeaderBytes + pcm_bytes);
    w.tag("RIFF");
    w.u32_(static_cast<u32>(kWemHeaderBytes - 8 + pcm_bytes));
    w.tag("WAVE");
    w.tag("fmt ");
    w.u32_(24);
    w.u16_(0xFFFE);  // extensible
    w.u16_(1);       // channels
    w.u32_(kWemSampleRate);
    w.u32_(kWemSampleRate * 2);
    w.u16_(2);       // block align
    w.u16_(16);      // bits
    w.u16_(6);       // extension size
    w.u16_(0);
    w.u32_(0x4101);  // channel config: one channel, front centre
    w.tag("JUNK");
    w.u32_(4);
    w.zeros(4);
    w.tag("data");
    w.u32_(static_cast<u32>(pcm_bytes));
    for (const i16 v : mono_48k) w.u16_(static_cast<u16>(v));
    return std::move(w.out);
}

HircObject play_action(u32 id, u32 target_sound, u32 bank_id) {
    Writer w;
    w.u16_(kActionPlay);
    w.u32_(target_sound);
    w.u8_(0), w.u8_(0), w.u8_(0), w.u8_(kPlayFadeCurve);
    w.u32_(bank_id);
    return {kHircAction, id, std::move(w.out)};
}

Result<HircObject> event_object(u32 id, std::span<const u32> actions) {
    if (actions.size() > kMaxEventActions)
        return refuse<HircObject>("SND.EVENT.ACTIONS", "An event holds at most 255 actions.", "event");
    Writer w;
    w.u8_(static_cast<u8>(actions.size()));
    for (const u32 a : actions) w.u32_(a);
    return HircObject{kHircEvent, id, std::move(w.out)};
}

std::vector<u8> encode_hirc(std::span<const HircObject> objects) {
    Writer w;
    w.u32_(static_cast<u32>(objects.size()));
    for (const HircObject& o : objects) {
        w.u8_(o.type);
        w.u32_(static_cast<u32>(4 + o.body.size()));
        w.u32_(o.id);
        w.bytes(o.body);
    }
    return std::move(w.out);
}

Result<std::vector<HircObject>> parse_hirc(std::span<const u8> payload) {
    using Objects = std::vector<HircObject>;
    if (payload.size() < 4) return refuse<Objects>("SND.HIRC.MALFORMED", "The HIRC chunk has no object count.", "HIRC");
    const u32 count = read_u32(payload, 0);
    std::size_t at = 4;
    Objects out;
    for (u32 i = 0; i < count; ++i) {
        if (payload.size() - at < 5)
            return refuse<Objects>("SND.HIRC.MALFORMED", "HIRC object " + std::to_string(i) + " is cut short.", "HIRC");
        const u32 size = read_u32(payload, at + 1);
        if (size < 4 || size > payload.size() - at - 5)
            return refuse<Objects>("SND.HIRC.MALFORMED", "HIRC object " + std::to_string(i) + " has a bad size.", "HIRC");
        const auto body = payload.subspan(at + 9, size - 4);
        out.push_back({payload[at], read_u32(payload, at + 5), {body.begin(), body.end()}});
        at += 5 + size;
    }
    if (at != payload.size())
        return refuse<Objects>("SND.HIRC.MALFORMED", "The HIRC chunk has bytes after its last object.", "HIRC");
    return out;
}

Result<std::vector<u8>> build_bank(const BankSpec& spec) {
    if (Result<std::vector<u8>> checked = check_spec(spec); !checked.ok()) return checked;

    struct Media { u32 id; std::vector<u8> wem; };
    std::vector<Media> media;
    std::vector<HircObject> attenuations, sounds;
    for (const SoundSpec& s : spec.sounds) {
        const Pcm mono = to_mono_48k(s.pcm);
        Result<std::vector<u8>> wem = pcm_wem(mono.samples);
        if (!wem.ok()) return refuse<std::vector<u8>>("SND.WEM.SIZE", "Sound \"" + s.name + "\" is too long for a WEM.", s.name);
        const u32 wem_bytes = static_cast<u32>(wem.value().size());
        if (s.positional_3d) attenuations.push_back({kHircAttenuation, s.attenuation_id, attenuation_body(s.max_distance_m)});
        sounds.push_back({kHircSound, s.sound_id, sound_body(s, wem_bytes, spec.output_bus_id != 0 ? spec.output_bus_id : s.positional_3d ? kSfxSpatialSoundBus : kSfx2dSoundBus)});
        sounds.push_back(play_action(s.action_id, s.sound_id, spec.bank_id));
        const u32 action = s.action_id;
        sounds.push_back(event_object(s.event_id, std::span<const u32>(&action, 1)).value());
        media.push_back({s.media_id, std::move(wem.value())});
    }
    std::ranges::sort(media, {}, &Media::id);

    Writer didx, data;
    for (const Media& m : media) {
        const std::size_t offset = (data.out.size() + kMediaAlign - 1) / kMediaAlign * kMediaAlign;
        if (offset + m.wem.size() > 0xFFFFFFFFull)
            return refuse<std::vector<u8>>("SND.BANK.SIZE", "The sounds together are too large for one bank.", "bank");
        data.zeros(offset - data.out.size());
        data.bytes(m.wem);
        didx.u32_(m.id);
        didx.u32_(static_cast<u32>(offset));
        didx.u32_(static_cast<u32>(m.wem.size()));
    }

    // BKHD is padded so DATA's payload starts on a 16-byte boundary, as in every stock bank.
    const std::size_t data_payload_at = 8 + kBkhdMinBytes + 8 + didx.out.size() + 8;
    Writer bkhd;
    bkhd.u32_(kBankVersion);
    bkhd.u32_(spec.bank_id);
    bkhd.u32_(kLanguageSfx);
    bkhd.u32_(0);
    bkhd.u32_(kProjectId);
    bkhd.zeros((kMediaAlign - data_payload_at % kMediaAlign) % kMediaAlign);

    std::vector<HircObject> objects = std::move(attenuations);
    objects.insert(objects.end(), std::make_move_iterator(sounds.begin()), std::make_move_iterator(sounds.end()));

    Writer bank;
    bank.chunk("BKHD", bkhd.out);
    bank.chunk("DIDX", didx.out);
    bank.chunk("DATA", data.out);
    bank.chunk("HIRC", encode_hirc(objects));
    return std::move(bank.out);
}

std::vector<u8> wrap_resource(std::span<const u8> bank) {
    u32 bank_id = 0;
    if (bank.size() >= 16 && std::memcmp(bank.data(), "BKHD", 4) == 0 && read_u32(bank, 4) >= 8) bank_id = read_u32(bank, 12);
    Writer w;
    w.out.reserve(bank.size() + 24);
    w.u64_(bank.size());
    w.u64_(0);
    w.bytes(bank);
    w.u32_(kResourceTrailerFlag);
    w.u32_(bank_id);
    return std::move(w.out);
}

std::span<const u8> bank_in_resource(std::span<const u8> record) {
    if (record.size() < 24 + 8) return {};
    const u64 bank_bytes = read_u32(record, 0) | (static_cast<u64>(read_u32(record, 4)) << 32);
    if (bank_bytes != record.size() - 24 || read_u32(record, 8) != 0 || read_u32(record, 12) != 0) return {};
    if (std::memcmp(record.data() + 16, "BKHD", 4) != 0) return {};
    return record.subspan(16, record.size() - 24);
}

std::vector<u32> ids_in_bank(std::span<const u8> bank) {
    std::vector<u32> ids;
    for (std::size_t at = 0; at + 8 <= bank.size();) {
        const u32 size = read_u32(bank, at + 4);
        if (size > bank.size() - at - 8) break;
        const auto payload = bank.subspan(at + 8, size);
        if (std::memcmp(bank.data() + at, "BKHD", 4) == 0 && payload.size() >= 8) {
            ids.push_back(read_u32(payload, 4));
        } else if (std::memcmp(bank.data() + at, "DIDX", 4) == 0) {
            for (std::size_t e = 0; e + 12 <= payload.size(); e += 12) ids.push_back(read_u32(payload, e));
        } else if (std::memcmp(bank.data() + at, "HIRC", 4) == 0 && payload.size() >= 4) {
            const u32 count = read_u32(payload, 0);
            std::size_t o = 4;
            for (u32 i = 0; i < count && payload.size() - o >= 9; ++i) {
                const u32 object_size = read_u32(payload, o + 1);
                if (object_size < 4 || object_size > payload.size() - o - 5) break;
                ids.push_back(read_u32(payload, o + 5));
                constexpr std::size_t kSourceIdEnd = 9 + 5 + 4;   // after the id: plugin u32, stream u8, source u32
                if (payload[o] == kHircSound && object_size + 5 >= kSourceIdEnd) ids.push_back(read_u32(payload, o + 9 + 5));
                o += 5 + object_size;
            }
        }
        at += 8 + size;
    }
    std::ranges::sort(ids);
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    return ids;
}

namespace {

constexpr std::size_t kAndroidResourceHead = 256;
constexpr std::size_t kWin10ResourceHead = 16;
constexpr std::size_t kResourceTrailer = 8;
constexpr std::size_t kSoundBusOffset = 17;   // in a Sound body: plugin, stream, source, size, source bits, 3 override bytes

u32 bkhd_bank_id(std::span<const u8> bank) {
    return bank.size() >= 16 && std::memcmp(bank.data(), "BKHD", 4) == 0 && read_u32(bank, 4) >= 8 ? read_u32(bank, 12) : 0;
}

std::span<const u8> bank_after_head(std::span<const u8> record, std::size_t head) {
    if (record.size() < head + 8 + kResourceTrailer) return {};
    const u64 bank_bytes = read_u32(record, 0) | (static_cast<u64>(read_u32(record, 4)) << 32);
    if (bank_bytes != record.size() - head - kResourceTrailer) return {};
    for (std::size_t at = 8; at < head; at += 4)
        if (read_u32(record, at) != 0) return {};
    if (std::memcmp(record.data() + head, "BKHD", 4) != 0) return {};
    return record.subspan(head, static_cast<std::size_t>(bank_bytes));
}

}  // namespace

std::vector<u8> wrap_resource_android(std::span<const u8> bank) {
    Writer w;
    w.out.reserve(kAndroidResourceHead + bank.size() + kResourceTrailer);
    w.u64_(bank.size());
    w.zeros(kAndroidResourceHead - 8);
    w.bytes(bank);
    w.u32_(kResourceTrailerFlag);
    w.u32_(bkhd_bank_id(bank));
    return std::move(w.out);
}

std::span<const u8> bank_in_any_resource(std::span<const u8> record) {
    const std::span<const u8> win10 = bank_after_head(record, kWin10ResourceHead);
    return win10.empty() ? bank_after_head(record, kAndroidResourceHead) : win10;
}

std::vector<u8> rewrite_sound_output_buses(std::span<const u8> bank, std::span<const std::pair<u32, u32>> from_to) {
    if (bank.size() < 8 || std::memcmp(bank.data(), "BKHD", 4) != 0) return {};
    std::vector<u8> out(bank.begin(), bank.end());
    std::size_t at = 0;
    while (at + 8 <= out.size()) {
        const u32 size = read_u32(out, at + 4);
        if (size > out.size() - at - 8) return {};
        if (std::memcmp(out.data() + at, "HIRC", 4) == 0) {
            if (size < 4) return {};
            const std::size_t end = at + 8 + size;
            const u32 count = read_u32(out, at + 8);
            std::size_t o = at + 12;
            for (u32 i = 0; i < count; ++i) {
                if (end - o < 9) return {};
                const u32 object_size = read_u32(out, o + 1);
                if (object_size < 4 || object_size > end - o - 5) return {};
                if (out[o] == kHircSound) {
                    const std::size_t body = o + 9;
                    if (object_size - 4 < kSoundBusOffset + 4 || read_u32(out, body) != kPluginPcm) return {};
                    const u32 bus = read_u32(out, body + kSoundBusOffset);
                    for (const auto& [from, to] : from_to) {
                        if (bus != from) continue;
                        for (int b = 0; b < 4; ++b) out[body + kSoundBusOffset + b] = static_cast<u8>(to >> (8 * b));
                        break;
                    }
                }
                o += 5 + object_size;
            }
            if (o != end) return {};
        }
        at += 8 + size;
    }
    if (at != out.size()) return {};
    return out;
}

}  // namespace echo::codecs::wwise
