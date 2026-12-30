#include <echo/renderer/look_constants.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace echo::render {
namespace {

// Little-endian scalar reads. `codec_bytes` is behind the byte-level firewall (layers.txt forbids
// every module but `codecs` from including it), so these are the price of the renderer reading a
// file at all -- the same three lines shaderset_link.cpp pays.
f32 rdf(std::span<const u8> b, std::size_t at) noexcept {
    f32 v = 0.f;
    std::memcpy(&v, b.data() + at, sizeof v);
    return v;
}
u32 rd32(std::span<const u8> b, std::size_t at) noexcept {
    u32 v = 0;
    std::memcpy(&v, b.data() + at, sizeof v);
    return v;
}
u64 rd64(std::span<const u8> b, std::size_t at) noexcept {
    u64 v = 0;
    std::memcpy(&v, b.data() + at, sizeof v);
    return v;
}

LinearRgb rd_linear(std::span<const u8> b, std::size_t at) noexcept {
    return {rdf(b, at), rdf(b, at + 4), rdf(b, at + 8)};
}

// The same three lines inverted. memcpy both ways, so a float round-trips BIT-exactly: no
// arithmetic touches the value, and a NaN or a denormal comes back as the pattern it went in as.
void wrf(std::vector<u8>& b, std::size_t at, f32 v) noexcept {
    std::memcpy(b.data() + at, &v, sizeof v);
}
void wr32(std::vector<u8>& b, std::size_t at, u32 v) noexcept {
    std::memcpy(b.data() + at, &v, sizeof v);
}
void wr64(std::vector<u8>& b, std::size_t at, u64 v) noexcept {
    std::memcpy(b.data() + at, &v, sizeof v);
}
void wr_linear(std::vector<u8>& b, std::size_t at, const LinearRgb& v) noexcept {
    wrf(b, at, v.r);
    wrf(b, at + 4, v.g);
    wrf(b, at + 8, v.b);
}

}  // namespace

f32 srgb_eotf(f32 encoded) noexcept {
    return encoded <= 0.04045f ? encoded * 0.077399f
                               : std::pow(encoded * 0.94787f + 0.052133f, 2.4f);
}

f32 hable_map(f32 x, const ToneCurve& c) noexcept {
    const f32 numerator   = x * (c.A * x + c.C * c.B) + c.D * kHableE;
    const f32 denominator = x * (c.A * x + c.B) + c.D * kHableF;
    return numerator / denominator - kHableE / kHableF;
}

f32 hable_white_point(const ToneCurve& c) noexcept { return hable_map(c.W, c); }

f32 LookConstants::exposure_scale() const noexcept { return std::exp2(exposure); }

bool decode_look_constants(std::span<const u8> bytes, LookConstants& out, std::string& error) {
    if (bytes.size() != kLookConstantsBytes) {
        error = "CGFullScreenEffectSettings is exactly 1416 bytes; this blob is " +
                std::to_string(bytes.size());
        return false;
    }

    out = LookConstants{};

    out.ambient.tint                 = rd_linear(bytes, 0);
    out.ambient.intensity            = rdf(bytes, 12);
    out.ambient.specular_tint        = rd_linear(bytes, 16);
    out.ambient.specular_intensity   = rdf(bytes, 28);
    out.ambient.irradiance_tint      = rd_linear(bytes, 32);
    out.ambient.irradiance_intensity = rdf(bytes, 44);
    out.ambient.sg_rough_cutoff      = rdf(bytes, 48);
    out.ambient.cubemap_offset       = rdf(bytes, 52);
    out.ambient.sg_sharpness         = rdf(bytes, 56);
    out.ambient.sg_ambient_spec      = rdf(bytes, 60);
    out.ambient.ggx_irradiance       = rdf(bytes, 64);
    out.ambient.cloth_irradiance     = rdf(bytes, 68);
    out.ambient.skin_irradiance      = rdf(bytes, 72);
    out.ambient.hair_irradiance      = rdf(bytes, 76);

    out.tone_type = rd32(bytes, 128);
    out.stored_A  = rdf(bytes, 132);
    out.stored_B  = rdf(bytes, 136);
    out.stored_C  = rdf(bytes, 140);
    out.stored_D  = rdf(bytes, 144);
    out.stored_W  = rdf(bytes, 148);

    out.exposure_gate   = rd32(bytes, 152);
    out.exposure        = rdf(bytes, 156);
    out.exposure_offset = rdf(bytes, 180);

    out.bloom_magnitude = rdf(bytes, 188);
    out.bloom_exposure  = rdf(bytes, 192);
    out.bloom_spread    = rdf(bytes, 200);
    out.bloom_flags     = rd32(bytes, 184);
    out.bloom_blur_iterations = rd32(bytes, 196);

    out.fog.color             = rd_linear(bytes, 208);
    out.fog.color_alpha       = rdf(bytes, 220);
    out.fog.intensity         = rdf(bytes, 224);
    out.fog.start_depth       = rdf(bytes, 228);
    out.fog.end_depth         = rdf(bytes, 232);
    out.fog.start_height      = rdf(bytes, 236);
    out.fog.end_height        = rdf(bytes, 240);
    out.fog.start_color       = rd_linear(bytes, 244);
    out.fog.start_color_alpha = rdf(bytes, 256);
    out.fog.start_intensity   = rdf(bytes, 260);
    out.fog.end_color         = rd_linear(bytes, 264);
    out.fog.end_color_alpha   = rdf(bytes, 276);
    out.fog.end_intensity     = rdf(bytes, 280);
    out.fog.blur_amount       = rdf(bytes, 284);
    out.fog.density           = rdf(bytes, 288);
    out.fog.flags             = rd32(bytes, 292);
    out.fog.ramp_asset        = rd64(bytes, 296);
    out.fog.height_ramp_asset = rd64(bytes, 304);

    out.color_offset_low    = rd_linear(bytes, 400);
    out.color_offset_mid    = rd_linear(bytes, 412);
    out.color_offset_high   = rd_linear(bytes, 424);
    out.color_offset_center = rdf(bytes, 440);

    out.screen_tint_flags     = rd32(bytes, 436);
    out.screen_tint           = rd_linear(bytes, 364);
    out.screen_tint_intensity = rdf(bytes, 376);
    out.saturation            = rdf(bytes, 380);
    for (u32 i = 0; i < 3; ++i) out.saturation_levels[i] = rdf(bytes, 384 + 4 * i);

    for (u32 z = 0; z < kOutlineChannelCount; ++z) {
        const std::size_t at = 668 + kOutlineChannelStride * z;
        out.outline_channels[z]      = {rdf(bytes, at), rdf(bytes, at + 4), rdf(bytes, at + 8)};
        out.outline_channel_alpha[z] = rdf(bytes, at + 12);
    }

    out.permutation_select = rdf(bytes, 1392);
    out.vignette_intensity = rdf(bytes, 1408);
    out.vignette_power     = rdf(bytes, 1412);

    error.clear();
    return true;
}

bool encode_look_constants(const LookConstants& c, std::span<const u8> original,
                           std::vector<u8>& out, std::string& error) {
    if (original.size() != kLookConstantsBytes) {
        error = "encoding CGFullScreenEffectSettings needs the exact 1416-byte original this "
                "struct was decoded from; that blob is " + std::to_string(original.size());
        out.clear();
        return false;
    }

    // ★ EVERY UNMAPPED BYTE IS PRESERVED HERE, ON THIS LINE, AND NOWHERE ELSE. The buffer starts
    //   as an exact copy of the original; the writes below overwrite only the 340 mapped bytes.
    //   There is no branch, no default and no fill that can reach the other 1,076 -- preservation
    //   is the absence of a write rather than the presence of a copy step.
    out.assign(original.begin(), original.end());

    wr_linear(out, 0, c.ambient.tint);
    wrf(out, 12, c.ambient.intensity);
    wr_linear(out, 16, c.ambient.specular_tint);
    wrf(out, 28, c.ambient.specular_intensity);
    wr_linear(out, 32, c.ambient.irradiance_tint);
    wrf(out, 44, c.ambient.irradiance_intensity);
    wrf(out, 48, c.ambient.sg_rough_cutoff);
    wrf(out, 52, c.ambient.cubemap_offset);
    wrf(out, 56, c.ambient.sg_sharpness);
    wrf(out, 60, c.ambient.sg_ambient_spec);
    wrf(out, 64, c.ambient.ggx_irradiance);
    wrf(out, 68, c.ambient.cloth_irradiance);
    wrf(out, 72, c.ambient.skin_irradiance);
    wrf(out, 76, c.ambient.hair_irradiance);

    wr32(out, 128, c.tone_type);
    wrf(out, 132, c.stored_A);
    wrf(out, 136, c.stored_B);
    wrf(out, 140, c.stored_C);
    wrf(out, 144, c.stored_D);
    wrf(out, 148, c.stored_W);

    wr32(out, 152, c.exposure_gate);
    wrf(out, 156, c.exposure);
    wrf(out, 180, c.exposure_offset);

    wrf(out, 188, c.bloom_magnitude);
    wrf(out, 192, c.bloom_exposure);
    wrf(out, 200, c.bloom_spread);
    wr32(out, 184, c.bloom_flags);
    wr32(out, 196, c.bloom_blur_iterations);

    wr_linear(out, 208, c.fog.color);
    wrf(out, 220, c.fog.color_alpha);
    wrf(out, 224, c.fog.intensity);
    wrf(out, 228, c.fog.start_depth);
    wrf(out, 232, c.fog.end_depth);
    wrf(out, 236, c.fog.start_height);
    wrf(out, 240, c.fog.end_height);
    wr_linear(out, 244, c.fog.start_color);
    wrf(out, 256, c.fog.start_color_alpha);
    wrf(out, 260, c.fog.start_intensity);
    wr_linear(out, 264, c.fog.end_color);
    wrf(out, 276, c.fog.end_color_alpha);
    wrf(out, 280, c.fog.end_intensity);
    wrf(out, 284, c.fog.blur_amount);
    wrf(out, 288, c.fog.density);
    wr32(out, 292, c.fog.flags);
    wr64(out, 296, c.fog.ramp_asset);
    wr64(out, 304, c.fog.height_ramp_asset);

    wr_linear(out, 400, c.color_offset_low);
    wr_linear(out, 412, c.color_offset_mid);
    wr_linear(out, 424, c.color_offset_high);
    wrf(out, 440, c.color_offset_center);

    wr32(out, 436, c.screen_tint_flags);
    wr_linear(out, 364, c.screen_tint);
    wrf(out, 376, c.screen_tint_intensity);
    wrf(out, 380, c.saturation);
    for (u32 i = 0; i < 3; ++i) wrf(out, 384 + 4 * i, c.saturation_levels[i]);

    for (u32 z = 0; z < kOutlineChannelCount; ++z) {
        const std::size_t at = 668 + kOutlineChannelStride * z;
        wrf(out, at, c.outline_channels[z].r);
        wrf(out, at + 4, c.outline_channels[z].g);
        wrf(out, at + 8, c.outline_channels[z].b);
        wrf(out, at + 12, c.outline_channel_alpha[z]);
    }

    wrf(out, 1392, c.permutation_select);
    wrf(out, 1408, c.vignette_intensity);
    wrf(out, 1412, c.vignette_power);

    error.clear();
    return true;
}

SourceRange measure_source_range(std::span<const f32> rgba) noexcept {
    SourceRange out;
    out.pixels = rgba.size() / 4;
    for (std::size_t i = 0; i < out.pixels; ++i) {
        const f32 r = rgba[i * 4 + 0], g = rgba[i * 4 + 1], b = rgba[i * 4 + 2];
        const f32 luma = 0.299f * r + 0.587f * g + 0.114f * b;
        const f32 top = r > g ? (r > b ? r : b) : (g > b ? g : b);
        if (luma > out.max_luminance) out.max_luminance = luma;
        if (top > out.max_channel) out.max_channel = top;
        if (luma > 1.0f) ++out.above_one;
        if (top > 1.0f) ++out.channel_above_one;
    }
    return out;
}

ResolvedLook resolve_look(const LookConstants& c) {
    ResolvedLook out;
    out.bloom_magnitude = c.bloom_magnitude;
    out.bloom_exposure = c.bloom_exposure;
    out.bloom_spread = c.bloom_spread;
    out.bloom_flags = c.bloom_flags;
    out.bloom_blur_iterations = c.bloom_blur_iterations;

    // ★ THE NEW GRADE IS REFUSED, NOT APPROXIMATED. It is CLEAR on 32/32 stock levels, so there is
    //   no ground truth to check an implementation against — and it also moves the screen tint to
    //   BEFORE the curve, so grading such a level with the old chain would be confidently wrong
    //   rather than honestly absent.
    if (c.color_grading_enabled()) {
        out.why = "this level sets screentint.enablecolorgrading, and the NEW colour grade's "
                  "arithmetic is unimplemented: it is dead in all 32 shipped levels, so there is "
                  "no ground truth to check it against, and it also moves the screen tint before "
                  "the curve. The preview shows the untonemapped image rather than a wrong one.";
        return out;
    }

    const std::optional<ToneCurve> curve = resolve_tone_curve(c);
    if (!curve.has_value()) {
        out.why = "tone operator " + std::to_string(c.tone_type)
                  + " is not one this build evaluates. A single fallback curve is wrong for 7 of "
                    "the 8 distinct curves the shipped levels carry, so nothing is graded.";
        return out;
    }

    out.apply = true;
    out.curve = *curve;
    out.hable_denominator = hable_white_point(*curve);
    // ★ ONE SIDE ONLY. The stops go here; `screen_tint` below is tint x intensity and carries none
    //   of them. Applying both is the 5.66x.
    out.exposure_ev = c.exposure + c.exposure_offset;
    out.exposure = c.exposure;
    out.saturation = c.saturation;
    for (u32 i = 0; i < 3; ++i) out.saturation_levels[i] = c.saturation_levels[i];
    out.screen_tint = c.shader_screen_tint();
    out.offset_low = c.color_offset_low;
    out.offset_mid = c.color_offset_mid;
    out.offset_high = c.color_offset_high;
    out.offset_center = c.color_offset_center;
    out.preserve_luminance = c.preserve_luminance();
    return out;
}

LinearRgb graded(LinearRgb scene, const ResolvedLook& look) noexcept {
    if (!look.apply) return scene;
    const auto unit = [](f32 v) { return std::clamp(v, 0.f, 1.f); };
    const auto luma = [](f32 r, f32 g, f32 b) { return 0.299f * r + 0.587f * g + 0.114f * b; };
    const auto sqrt_luma = [&](const LinearRgb& c) { return luma(std::sqrt(c.r), std::sqrt(c.g), std::sqrt(c.b)); };
    const f32  exposure = std::exp2(look.exposure_ev);
    const auto curved = [&](f32 v) { return unit(hable_map(std::max(exposure * v, 1e-4f), look.curve) / look.hable_denominator); };
    LinearRgb  c{curved(scene.r), curved(scene.g), curved(scene.b)};

    const f32 grey = luma(c.r, c.g, c.b);
    const f32 sum = std::max(c.r + c.g + c.b, 1e-4f);
    const f32 weight = unit((c.r * look.saturation_levels[0] + c.g * look.saturation_levels[1] + c.b * look.saturation_levels[2]) / sum);
    const f32 saturation = 1.f + weight * (look.saturation - 1.f);
    const auto tinted = [&](f32 v, f32 tint) { return ((v - grey) * saturation + grey) * tint; };
    c = {tinted(c.r, look.screen_tint.r), tinted(c.g, look.screen_tint.g), tinted(c.b, look.screen_tint.b)};

    const f32 level = sqrt_luma(c), split = look.offset_center;
    const f32 low = 1.f - unit(level / split);
    const f32 high = std::min(std::max(level - split, 0.f), 1.f - split) / (1.f - split);
    const f32 mid = unit(level / split) - high;
    const auto moved = [&](f32 v, f32 at_low, f32 at_mid, f32 at_high) { return unit(v + at_low * low + at_mid * mid + at_high * high); };
    c = {moved(c.r, look.offset_low.r, look.offset_mid.r, look.offset_high.r), moved(c.g, look.offset_low.g, look.offset_mid.g, look.offset_high.g),
         moved(c.b, look.offset_low.b, look.offset_mid.b, look.offset_high.b)};
    return look.preserve_luminance ? c.scaled(level / std::max(sqrt_luma(c), 1e-4f)) : c;
}

std::optional<ToneCurve> resolve_tone_curve(const LookConstants& c) noexcept {
    switch (static_cast<ToneOperator>(c.tone_type)) {
    case ToneOperator::HableCustom:
        return ToneCurve{ToneOperator::HableCustom, c.stored_A, c.stored_B, c.stored_C,
                         c.stored_D, c.stored_W, false};
    case ToneOperator::HableLowContrast:
        return ToneCurve{ToneOperator::HableLowContrast, kPresetA, kPresetB,
                         kPresetLowContrastC, kPresetD, kPresetW, true};
    case ToneOperator::HableHiContrast:
        return ToneCurve{ToneOperator::HableHiContrast, kPresetA, kPresetB,
                         kPresetHiContrastC, kPresetD, kPresetW, true};
    default:
        // Duiker, Hejl2015, the unregistered slot and every unknown value. Refused, never guessed.
        return std::nullopt;
    }
}

bool LevelLook::encode(std::vector<u8>& out, std::string& error) const {
    if (!ready_) {
        error = "no look constants are loaded, so there is nothing to encode";
        out.clear();
        return false;
    }
    return encode_look_constants(constants_, bytes_, out, error);
}

bool LevelLook::open() {
    ready_ = absent_ = failed_ = false;
    diagnostics_.clear();
    bytes_.clear();

    std::vector<u8> bytes;
    if (!provider_ || !provider_->fetch_level_full_screen_effects(bytes)) {
        absent_ = true;
        diagnostics_.push_back({Severity::Info, "RENDER.LOOK.ABSENT",
                                "the level ships no CGFSEffectsResource; no look constants loaded",
                                "CGFSEffectsResource", std::nullopt});
        return false;
    }

    std::string error;
    if (!decode_look_constants(bytes, constants_, error)) {
        failed_ = true;
        diagnostics_.push_back({Severity::Blocking, "RENDER.LOOK.MALFORMED", error,
                                "CGFSEffectsResource", std::nullopt});
        return false;
    }

    bytes_ = std::move(bytes);
    tone_ = resolve_tone_curve(constants_);
    if (!tone_) {
        diagnostics_.push_back({Severity::Blocking, "RENDER.LOOK.TONE_UNIMPLEMENTED",
                                "tone operator " + std::to_string(constants_.tone_type) +
                                    " is not one this project can evaluate; refusing to grade "
                                    "rather than substituting a curve",
                                "CGFullScreenEffectSettings.tonemapping.type", std::nullopt});
    }

    ready_ = true;
    return true;
}

std::array<u8, kLookConstantsBytes> engine_default_look_bytes() {
    struct Word {
        u16 offset;
        u32 value;
    };
    // Every non-zero dword the constructor and its callees store.
    static constexpr Word kWords[] = {
    {0, 0x3F800000}, {4, 0x3F800000}, {8, 0x3F800000}, {12, 0x3F800000}, {16, 0x3F800000}, {20, 0x3F800000},
    {24, 0x3F800000}, {28, 0x3F800000}, {32, 0x3F800000}, {36, 0x3F800000}, {40, 0x3F800000}, {44, 0x3F800000},
    {48, 0x3F800000}, {56, 0x3EA8F5C3}, {60, 0x3F800000}, {64, 0x3F800000}, {68, 0x3F800000}, {72, 0x3F800000},
    {76, 0x3F800000}, {84, 0x3F800000}, {88, 0x3F800000}, {92, 0x3F800000}, {96, 0x3F800000}, {100, 0x3F800000},
    {104, 0xFFFFFFFF}, {112, 0x00000002}, {116, 0x00000001}, {120, 0x3F800000}, {124, 0x3D4CCCCD}, {128, 0x00000002},
    {132, 0x41400000}, {136, 0x41200000}, {140, 0x3E178D50}, {144, 0x40CB3333}, {148, 0x40400000}, {152, 0x00001FFC},
    {160, 0x3F000000}, {164, 0xC1200000}, {168, 0x41200000}, {172, 0x3F800000}, {188, 0x3F800000}, {192, 0x40400000},
    {196, 0x00000002}, {200, 0x40A00000}, {208, 0x3F800000}, {212, 0x3F800000}, {216, 0x3F800000}, {224, 0x3F800000},
    {228, 0x42480000}, {232, 0x42C80000}, {240, 0x42480000}, {244, 0x3F800000}, {248, 0x3F800000}, {252, 0x3F800000},
    {256, 0x3F800000}, {260, 0x3F800000}, {264, 0x3F800000}, {268, 0x3F800000}, {272, 0x3F800000}, {276, 0x3F800000},
    {280, 0x3F800000}, {292, 0xFFFFFFFF}, {296, 0xFFFFFFFF}, {300, 0xFFFFFFFF}, {304, 0xFFFFFFFF}, {308, 0xFFFFFFFF},
    {312, 0x00000001}, {320, 0x42000000}, {324, 0x3F800000}, {328, 0x00000002}, {336, 0x3B449BA6}, {340, 0x3F000000},
    {352, 0x42C80000}, {356, 0x41200000}, {360, 0x00000004}, {364, 0x3F800000}, {368, 0x3F800000}, {372, 0x3F800000},
    {376, 0x3F800000}, {380, 0x3F800000}, {384, 0x3F800000}, {388, 0x3F800000}, {392, 0x3F800000}, {440, 0x3F000000},
    {524, 0x3F800000}, {528, 0x3F800000}, {532, 0x3F800000}, {536, 0x3F800000}, {552, 0x3EAA7EFA}, {556, 0x3F0CCCCD},
    {564, 0x43160000}, {568, 0x41A00000}, {572, 0x3D8F5C29}, {576, 0x3E2E147B}, {580, 0x3F000000}, {584, 0x3F800000},
    {588, 0x41200000}, {592, 0x00000004}, {596, 0x00000080}, {600, 0x00000001}, {604, 0xFFFFFFFF}, {608, 0x00000004},
    {612, 0x3EAAA64C}, {616, 0x3DCCCCCD}, {620, 0x41400000}, {624, 0x41A00000}, {628, 0x420C0000}, {632, 0x40F00000},
    {644, 0x40E00000}, {656, 0x3F800000}, {668, 0x3F800000}, {680, 0x3F800000}, {688, 0x3F800000}, {696, 0x3F800000},
    {708, 0x3F800000}, {712, 0x3F800000}, {716, 0x3F800000}, {720, 0x3F800000}, {724, 0x3F800000}, {728, 0x3F800000},
    {732, 0x40000000}, {736, 0x40000000}, {740, 0x40000000}, {744, 0x40000000}, {748, 0x42480000}, {752, 0x42C80000},
    {756, 0x42480000}, {760, 0x42C80000}, {764, 0x42480000}, {768, 0x42C80000}, {772, 0x42480000}, {776, 0x42C80000},
    {796, 0x40000000}, {800, 0x40000000}, {804, 0x40000000}, {808, 0x40000000}, {812, 0x3F000000}, {816, 0x42340000},
    {820, 0x40200000}, {836, 0x3E800000}, {840, 0x3F000000}, {844, 0x40000000}, {848, 0x40800000}, {852, 0x41A00000},
    {860, 0xFFFFFFFF}, {872, 0x3F800000}, {876, 0x3F800000}, {880, 0x3F800000}, {888, 0x3F800000}, {892, 0x42480000},
    {896, 0x42C80000}, {904, 0x42480000}, {908, 0x3F800000}, {912, 0x3F800000}, {916, 0x3F800000}, {920, 0x3F800000},
    {924, 0x3F800000}, {928, 0x3F800000}, {932, 0x3F800000}, {936, 0x3F800000}, {940, 0x3F800000}, {944, 0x3F800000},
    {956, 0xFFFFFFFF}, {960, 0xFFFFFFFF}, {964, 0xFFFFFFFF}, {968, 0xFFFFFFFF}, {972, 0xFFFFFFFF}, {992, 0x3F800000},
    {996, 0x40400000}, {1000, 0x3F800000}, {1004, 0x3F800000}, {1008, 0x3F800000}, {1012, 0x3F800000}, {1016, 0x3F800000},
    {1020, 0x3F800000}, {1024, 0x3F800000}, {1028, 0x3F800000}, {1076, 0x3F000000}, {1160, 0x3F800000}, {1164, 0x3F800000},
    {1168, 0x3F800000}, {1172, 0x3F800000}, {1188, 0x3EAA7EFA}, {1192, 0x3F0CCCCD}, {1204, 0x40F00000}, {1208, 0x3F800000},
    {1216, 0x40E00000}, {1232, 0x3F800000}, {1252, 0x3F800000}, {1260, 0x40C00000}, {1264, 0xBE99999A}, {1268, 0x3F666666},
    {1276, 0x3F800000}, {1288, 0xFFFFFFFF}, {1300, 0x00000003}, {1312, 0x3E800000}, {1316, 0x3F000000}, {1320, 0x40000000},
    {1324, 0x40800000}, {1328, 0x41A00000}, {1336, 0xFFFFFFFF}, {1340, 0x40C00000}, {1344, 0xBE99999A}, {1348, 0x3F666666},
    {1356, 0x3F800000}, {1368, 0xFFFFFFFF}, {1380, 0x41C80000}, {1384, 0x3F6147AE}, {1388, 0x3F800000}, {1400, 0xFFFFFFFF},
    {1404, 0xFFFFFFFF}, {1408, 0x3F800000},
    };
    std::array<u8, kLookConstantsBytes> bytes{};
    for (const Word& w : kWords) std::memcpy(bytes.data() + w.offset, &w.value, sizeof w.value);
    return bytes;
}

LookConstants engine_default_look() {
    const std::array<u8, kLookConstantsBytes> bytes = engine_default_look_bytes();
    LookConstants look;
    std::string   unused;
    decode_look_constants(bytes, look, unused);   // the size is the only refusal, and it is exact here
    return look;
}

}  // namespace echo::render
