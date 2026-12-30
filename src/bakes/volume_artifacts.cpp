// encode_volumes (BAKE design 4.4, BK8b): baked probes -> the CGSceneData+280 block and its 3-D
// textures. Every row keeps its stock OBB, step, flags, light type and +56; offsets and counts are
// recomputed by the stock laws (running byte sums in volume order, 4 texture names per volume), which
// is identity on an unedited map. The dirshadow block holds every probe of every volume; the
// lightshadow block a one-value stub for a volume without shadowbake, whose two shadow textures are
// 4x4x1 BC4 stubs. A shadowbake volume's BC4 textures are x and y rounded up to 4 and, since the
// shader samples them over the same OBB, hold the probe field resampled to that size, as stock's do.

#include <echo/bakes/bake.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

#include <echo/bakes/volume_bake.hpp>
#include <echo/codecs/bc_decode.hpp>
#include <echo/codecs/irradiance_volumes.hpp>
#include <echo/codecs/texture_author.hpp>
#include <echo/codecs/texture_resource.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/foundation/primitives.hpp>

namespace echo::bakes {
namespace {

constexpr u32 kDxgiR11G11B10Float = 26, kDxgiBc4Unorm = 80;
constexpr u16 kDirShadowStub = 0x3C00, kLightShadowStub = 0x0001;   // 1.0 and the smallest half above 0, as stock

ResourceTypeHash type_named(std::string_view name) { return static_cast<ResourceTypeHash>(rad_hash(name)); }

Diagnostic refused(std::string what) {
    return {Severity::Blocking, "BAKE.FAILED", "The irradiance volumes could not be encoded: " + what + ".", "lighting", {}};
}
Status refuse(std::string what) { return Status({refused(std::move(what))}); }

struct Dims { u32 x{}, y{}, z{}; };

Status add_volume_texture(LightingArtifacts& out, Symbol64 name, u32 format, Dims d, std::span<const u8> surfaces) {
    Result<codecs::TextureResource> built = codecs::texture_volume_resource(format, d.x, d.y, d.z, surfaces);
    if (!built.has_value()) return Status(std::vector<Diagnostic>(built.diagnostics().begin(), built.diagnostics().end()));
    ArtifactFile resource{ArtifactRole::VolumeTexture, type_named("cgtextureresourceWin10"), name, "cgtextureresourceWin10", {}};
    ArtifactFile gpu{ArtifactRole::VolumeTexture, type_named("cgtextureresourceWin10gpu"), name, "cgtextureresourceWin10gpu", {}};
    std::string error;
    if (!codecs::author_texture(built.value(), resource.bytes, gpu.bytes, error)) return refuse(error);
    out.load_list_add.push_back({resource.type, name});
    out.files.push_back(std::move(resource));
    out.files.push_back(std::move(gpu));
    return {};
}

// fp16 per probe -> R11G11B10F voxels, x fastest, then y, then z (the probe order).
std::vector<u8> r11g11b10_voxels(std::span<const u16> values, u32 stride, u32 first, u64 probes) {
    std::vector<u8> bytes(probes * 4);
    for (u64 i = 0; i < probes; ++i) {
        const u16* v = &values[i * stride + first];
        const f32 r = codecs::half_to_float(v[0]);
        const f32 g = codecs::half_to_float(v[stride == 12 ? 4 : 1]);
        const f32 b = codecs::half_to_float(v[stride == 12 ? 8 : 2]);
        const u32 packed = pack_r11g11b10(r, g, b);
        std::memcpy(&bytes[i * 4], &packed, 4);
    }
    return bytes;
}

// Where texel j of `texels` sits on a grid of `probes` over the same span: (j + 0.5) / texels = (i + 0.5) / probes.
struct Tap { u32 lo{}, hi{}; f32 t{}; };
Tap tap(u32 j, u32 texels, u32 probes) {
    const f32 at = std::clamp((static_cast<f32>(j) + 0.5f) * static_cast<f32>(probes) / static_cast<f32>(texels) - 0.5f, 0.0f,
                              static_cast<f32>(probes - 1));
    const u32 lo = static_cast<u32>(at);
    return {lo, std::min(lo + 1, probes - 1), at - static_cast<f32>(lo)};
}

// One fp16 visibility per probe -> BC4 z-slices of the grid rounded up to 4 in x and y, bilinear.
Status bc4_voxels(std::span<const u16> values, Dims d, codecs::BcEncoder& encoder, std::vector<u8>& out) {
    const u32 w = (d.x + 3) / 4 * 4, h = (d.y + 3) / 4 * 4;
    // The slices lie under each other in one surface: the encoder starts its threads on every call, and for the few
    // blocks of one slice that took longer than the encoding.
    std::vector<u8> texels(u64{w} * h * d.z);
    const auto at = [&](u32 x, u32 y, u32 z) { return codecs::half_to_float(values[(u64{z} * d.y + y) * d.x + x]); };
    for (u32 z = 0; z < d.z; ++z) {
        for (u32 y = 0; y < h; ++y) {
            const Tap ty = tap(y, h, d.y);
            for (u32 x = 0; x < w; ++x) {
                const Tap tx = tap(x, w, d.x);
                const f32 row0 = at(tx.lo, ty.lo, z) + (at(tx.hi, ty.lo, z) - at(tx.lo, ty.lo, z)) * tx.t;
                const f32 row1 = at(tx.lo, ty.hi, z) + (at(tx.hi, ty.hi, z) - at(tx.lo, ty.hi, z)) * tx.t;
                const f32 v = std::clamp(row0 + (row1 - row0) * ty.t, 0.0f, 1.0f);
                texels[(u64{z} * h + y) * w + x] = static_cast<u8>(std::lround(v * 255.0f));
            }
        }
    }
    return encoder.bc4(texels, w, h * d.z, out);
}

Result<Symbol64> volume_name(const BakeInputs& in, u32 volume, const char* what) {
    Result<keys::MapScopedKey> key = keys::map_scoped(in.map_name, "irrvol" + std::to_string(volume) + "_" + what);
    if (!key.has_value()) return Result<Symbol64>(std::vector<Diagnostic>(key.diagnostics().begin(), key.diagnostics().end()));
    return key.value().hash;
}

}  // namespace

Status encode_volumes(const RawVolumes& raw, const BakeInputs& in, codecs::BcEncoder& encoder, LightingArtifacts& out) {
    if (raw.volumes.size() != in.volumes.size()) return refuse("the bake holds a different number of volumes than the level");
    codecs::IrradianceVolumesData data;
    u64 sample_bytes = 0, diffuse_bytes = 0, dir_bytes = 0, light_bytes = 0;
    for (u32 i = 0; i < in.volumes.size(); ++i) {
        const VolumeSpec& spec = in.volumes[i];
        const VolumeBake& bake = raw.volumes[i];
        const u64 n = volume_probe_count(spec);
        if (bake.index != spec.index || bake.samples.size() != n * 12 || bake.diffuse.size() != n * 3
            || bake.dirshadow.size() != n || bake.lightshadow.size() != (spec.shadow_bake ? n : 0))
            return refuse("volume " + std::to_string(i) + "'s baked blocks do not match its grid");

        codecs::IrradianceVolume row;
        std::memcpy(&row, spec.row.data(), sizeof row);
        row.sampleoffset = sample_bytes;
        row.diffusesampleoffset = diffuse_bytes;
        row.dirshadowsampleoffset = dir_bytes;
        row.lightshadowsampleoffset = light_bytes;
        row.samplecount = n;
        row.textureoffset = u64{i} * 4;
        data.volumes.push_back(row);
        sample_bytes += n * sizeof(codecs::IrradianceSample);
        diffuse_bytes += n * sizeof(codecs::DiffuseSample);
        dir_bytes += n * 2;
        light_bytes += (spec.shadow_bake ? n : 1) * 2;

        const std::size_t first = data.samples.size();
        data.samples.resize(first + n);
        std::memcpy(&data.samples[first], bake.samples.data(), n * sizeof(codecs::IrradianceSample));
        const std::size_t first_diffuse = data.diffusesamples.size();
        data.diffusesamples.resize(first_diffuse + n);
        std::memcpy(&data.diffusesamples[first_diffuse], bake.diffuse.data(), n * sizeof(codecs::DiffuseSample));
        data.dirshadowsamples.insert(data.dirshadowsamples.end(), bake.dirshadow.begin(), bake.dirshadow.end());
        if (spec.shadow_bake) data.lightshadowsamples.insert(data.lightshadowsamples.end(), bake.lightshadow.begin(), bake.lightshadow.end());
        else data.lightshadowsamples.push_back(kLightShadowStub);

        const Dims dims{spec.nx, spec.ny, spec.nz};
        for (u32 k = 0; k < 4; ++k) {
            const std::string what = "irr" + std::to_string(k);
            Result<Symbol64> name = volume_name(in, i, what.c_str());
            if (!name.has_value()) return Status(std::vector<Diagnostic>(name.diagnostics().begin(), name.diagnostics().end()));
            if (Status s = add_volume_texture(out, name.value(), kDxgiR11G11B10Float, dims, r11g11b10_voxels(bake.samples, 12, k, n));
                !s.ok())
                return s;
            data.texturenames.push_back(static_cast<u64>(name.value()));
        }
        Result<Symbol64> diffuse = volume_name(in, i, "diffuse");
        Result<Symbol64> dir = volume_name(in, i, "dirshadow");
        Result<Symbol64> light = volume_name(in, i, "lightshadow");
        for (const Result<Symbol64>* r : {&diffuse, &dir, &light})
            if (!r->has_value()) return Status(std::vector<Diagnostic>(r->diagnostics().begin(), r->diagnostics().end()));
        if (Status s = add_volume_texture(out, diffuse.value(), kDxgiR11G11B10Float, dims, r11g11b10_voxels(bake.diffuse, 3, 0, n));
            !s.ok())
            return s;
        data.diffusetexturenames.push_back(static_cast<u64>(diffuse.value()));

        const Dims shadow_dims = spec.shadow_bake ? Dims{(spec.nx + 3) / 4 * 4, (spec.ny + 3) / 4 * 4, spec.nz} : Dims{4, 4, 1};
        const u16 stubs[2] = {kDirShadowStub, kLightShadowStub};
        const std::vector<u16>* values[2] = {&bake.dirshadow, &bake.lightshadow};
        const Symbol64 names[2] = {dir.value(), light.value()};
        for (int k = 0; k < 2; ++k) {
            std::vector<u8> blocks;
            const Status s = spec.shadow_bake ? bc4_voxels(*values[k], dims, encoder, blocks)
                                              : bc4_voxels(std::span<const u16>(&stubs[k], 1), Dims{1, 1, 1}, encoder, blocks);
            if (!s.ok()) return s;
            if (Status added = add_volume_texture(out, names[k], kDxgiBc4Unorm, shadow_dims, blocks); !added.ok()) return added;
        }
        data.dirshadowvolumenames.push_back(static_cast<u64>(dir.value()));
        data.lightshadowvolumenames.push_back(static_cast<u64>(light.value()));
    }
    Result<std::vector<u8>> block = codecs::encode_irradiance_volumes(data);
    if (!block.has_value()) return Status(std::vector<Diagnostic>(block.diagnostics().begin(), block.diagnostics().end()));
    out.irradiance_block = std::move(block.value());
    std::sort(out.files.begin(), out.files.end(), [](const ArtifactFile& a, const ArtifactFile& b) {
        return static_cast<u64>(a.type) != static_cast<u64>(b.type) ? static_cast<u64>(a.type) < static_cast<u64>(b.type)
                                                                    : static_cast<u64>(a.name) < static_cast<u64>(b.name);
    });
    return {};
}

namespace {

// volume_pass's choice: a shadowbake volume of light type 2 bakes the directional light it names, unless it is Ignored.
bool has_shadow_light(const BakeInputs& in, const VolumeSpec& spec) {
    if (!spec.shadow_bake || spec.primary_light_type != 2) return false;
    const u32 named = nth_directional(in.lights, spec.light_ref);
    return named != kNoIndex && in.lights[named].rule.route != LightRoute::Ignored;
}

}  // namespace

Result<LightingArtifacts> encode_sky_volumes(const BakeInputs& in, codecs::BcEncoder& encoder) {
    constexpr f32 kPi = 3.14159265f;
    const bool sky = in.assignment.ambient != AmbientModel::None;
    const f32 above[3] = {in.assignment.ambient_radiance.r, in.assignment.ambient_radiance.g, in.assignment.ambient_radiance.b};
    const f32 ground[3] = {in.assignment.ground_ratio.r, in.assignment.ground_ratio.g, in.assignment.ground_ratio.b};
    // One sample's sums as the volume pass leaves them: the integral of L * Y over the sphere for the two-tone
    // sky (only Y00 and the y-lobe see it), and every shadow ray unblocked.
    ProbeSums open_sky;
    for (int c = 0; c < 3; ++c) {
        const f32 up = sky ? above[c] : 0.f;
        const f32 down = up * ground[c];
        open_sky.sh[0 * 3 + c] = 0.282095f * 2.f * kPi * (up + down);
        open_sky.sh[1 * 3 + c] = 0.488603f * kPi * (up - down);
    }
    open_sky.dir_vis = 1.f;
    RawVolumes raw;
    for (const VolumeSpec& spec : in.volumes) {
        ProbeSums probe = open_sky;
        probe.light_vis = has_shadow_light(in, spec) ? 1.f : 0.f;
        const std::vector<ProbeSums> sums(volume_probe_count(spec), probe);
        const VolumeFitInput fit = volume_fit_input(spec, sums, 1);
        raw.volumes.push_back(pack_volume(spec, fit, fit_volume_cpu(fit)));
    }
    LightingArtifacts out;
    if (Status s = encode_volumes(raw, in, encoder, out); !s.ok())
        return Result<LightingArtifacts>(std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end()));
    return out;
}

}  // namespace echo::bakes
