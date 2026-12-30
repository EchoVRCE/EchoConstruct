#include <echo/codecs/wwise_bank_write.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>

namespace echo::codecs::wwise {
namespace {

constexpr u16 kWavPcm = 1;
constexpr u16 kWavFloat = 3;
constexpr u16 kWavExtensible = 0xFFFE;
constexpr std::size_t kFmtMinBytes = 16;
constexpr std::size_t kFmtExtensibleBytes = 40;
constexpr std::size_t kFmtSubFormatOff = 24;

Result<Pcm> refuse(std::string message) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = "SND.WAV.UNREADABLE";
    d.message = std::move(message);
    d.subject = "WAV";
    return Result<Pcm>(std::vector<Diagnostic>{std::move(d)});
}

u16 read_u16(std::span<const u8> b, std::size_t at) { return static_cast<u16>(b[at] | (b[at + 1] << 8)); }
u32 read_u32(std::span<const u8> b, std::size_t at) {
    return static_cast<u32>(b[at]) | (static_cast<u32>(b[at + 1]) << 8) | (static_cast<u32>(b[at + 2]) << 16) |
           (static_cast<u32>(b[at + 3]) << 24);
}

bool tag_is(std::span<const u8> b, std::size_t at, const char (&tag)[5]) { return std::memcmp(b.data() + at, tag, 4) == 0; }

i16 float_to_s16(float v) {
    if (!(v == v)) return 0;
    const float clamped = std::clamp(v, -1.0f, 1.0f);
    return static_cast<i16>(std::lround(clamped * 32767.0f));
}

i16 sample_to_s16(const u8* p, u16 format, u16 bits) {
    if (format == kWavFloat) {
        float v;
        std::memcpy(&v, p, sizeof v);
        return float_to_s16(v);
    }
    switch (bits) {
        case 8: return static_cast<i16>((static_cast<int>(p[0]) - 128) * 256);
        case 16: return static_cast<i16>(p[0] | (p[1] << 8));
        case 24: return static_cast<i16>(p[1] | (p[2] << 8));
        default: return static_cast<i16>(p[2] | (p[3] << 8));
    }
}

}  // namespace

Result<Pcm> read_wav(std::span<const u8> file) {
    if (file.size() < 12 || !tag_is(file, 0, "RIFF") || !tag_is(file, 8, "WAVE"))
        return refuse("The file is not a WAV file (no RIFF/WAVE header).");

    std::span<const u8> fmt;
    std::span<const u8> data;
    bool has_data = false;
    for (std::size_t at = 12; at + 8 <= file.size();) {
        const u32 size = read_u32(file, at + 4);
        const std::size_t body = at + 8;
        if (size > file.size() - body) {
            if (tag_is(file, at, "data"))
                return refuse("The WAV file is cut short: its audio declares " + std::to_string(size) + " bytes, " +
                              std::to_string(file.size() - body) + " remain.");
            return refuse("The WAV file is cut short inside a chunk.");
        }
        if (tag_is(file, at, "fmt ")) fmt = file.subspan(body, size);
        if (tag_is(file, at, "data") && !has_data) {
            data = file.subspan(body, size);
            has_data = true;
        }
        at = body + size + (size & 1);
    }
    if (fmt.size() < kFmtMinBytes) return refuse("The WAV file has no format chunk.");
    if (!has_data) return refuse("The WAV file has no audio data chunk.");

    u16 format = read_u16(fmt, 0);
    const u16 channels = read_u16(fmt, 2);
    const u32 rate = read_u32(fmt, 4);
    const u16 block_align = read_u16(fmt, 12);
    const u16 bits = read_u16(fmt, 14);
    if (format == kWavExtensible) {
        if (fmt.size() < kFmtExtensibleBytes) return refuse("The WAV file's extensible format chunk is cut short.");
        format = read_u16(fmt, kFmtSubFormatOff);
    }
    if (format != kWavPcm && format != kWavFloat)
        return refuse("The WAV file is compressed (format " + std::to_string(format) +
                      "). Save it as uncompressed PCM or 32-bit float.");
    const bool bits_ok = format == kWavFloat ? bits == 32 : (bits == 8 || bits == 16 || bits == 24 || bits == 32);
    if (!bits_ok)
        return refuse("The WAV file uses " + std::to_string(bits) + "-bit " + (format == kWavFloat ? "float" : "integer") +
                      " samples. Use 8, 16, 24 or 32-bit integer, or 32-bit float.");
    if (channels != 1 && channels != 2)
        return refuse("The WAV file has " + std::to_string(channels) + " channels. Use mono or stereo.");
    if (rate == 0) return refuse("The WAV file's sample rate is 0.");
    const u32 sample_bytes = bits / 8u;
    if (block_align != channels * sample_bytes)
        return refuse("The WAV file's block size " + std::to_string(block_align) + " does not match " +
                      std::to_string(channels) + " channels of " + std::to_string(bits) + "-bit samples.");
    if (data.empty()) return refuse("The WAV file holds no audio.");
    if (data.size() % block_align != 0)
        return refuse("The WAV file's audio holds " + std::to_string(data.size()) + " bytes, not whole frames of " +
                      std::to_string(block_align) + ".");

    Pcm pcm;
    pcm.sample_rate = rate;
    pcm.channels = channels;
    pcm.samples.resize(data.size() / sample_bytes);
    for (std::size_t i = 0; i < pcm.samples.size(); ++i)
        pcm.samples[i] = sample_to_s16(data.data() + i * sample_bytes, format, bits);
    return pcm;
}

Pcm to_mono_48k(const Pcm& in) {
    std::vector<i16> mono;
    if (in.channels == 2) {
        mono.resize(in.samples.size() / 2);
        for (std::size_t i = 0; i < mono.size(); ++i)
            mono[i] = static_cast<i16>((static_cast<int>(in.samples[2 * i]) + in.samples[2 * i + 1]) / 2);
    } else {
        mono = in.samples;
    }

    Pcm out;
    out.sample_rate = kWemSampleRate;
    out.channels = 1;
    if (in.sample_rate == kWemSampleRate || mono.empty() || in.sample_rate == 0) {
        out.samples = std::move(mono);
        return out;
    }
    const u64 frames_in = mono.size();
    const u64 frames_out = std::max<u64>(1, (frames_in * kWemSampleRate + in.sample_rate / 2) / in.sample_rate);
    out.samples.resize(frames_out);
    for (u64 i = 0; i < frames_out; ++i) {
        const u64 pos = i * in.sample_rate;
        const u64 at = std::min(pos / kWemSampleRate, frames_in - 1);
        const u64 next = std::min(at + 1, frames_in - 1);
        const double frac = static_cast<double>(pos % kWemSampleRate) / kWemSampleRate;
        const double v = mono[at] + (mono[next] - mono[at]) * frac;
        out.samples[i] = static_cast<i16>(std::lround(v));
    }
    return out;
}

}  // namespace echo::codecs::wwise
