#include "light_volumes.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

#include <echo/codecs/bc_decode.hpp>
#include <echo/codecs/scene_resource.hpp>
#include <echo/codecs/texture_author.hpp>
#include <echo/codecs/texture_resource.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/quest/texture_quest_encode.hpp>

namespace echo::quest {
namespace {

constexpr double kUnseen = 0.004;     // about four stops under a normally lit wall: differences below it don't show
constexpr double kConstant = 0.2821;  // a diffuse sample is this much of the constant term
constexpr u32    kR11G11B10Float = 26, kBc4Unorm = 80;

std::vector<Diagnostic> refusal(std::string why) { return {{Severity::Blocking, "QUEST.MERGE.LIGHT", std::move(why), {}, std::nullopt}}; }
template <typename T>
std::vector<Diagnostic> passed_on(const Result<T>& failed) {
    return {failed.diagnostics().begin(), failed.diagnostics().end()};
}

std::array<u16, 3> halves(const Light& light, double scale = 1) {
    std::array<u16, 3> out;
    for (int c = 0; c < 3; ++c) out[c] = codecs::float_to_half(static_cast<f32>(light[c] * scale));
    return out;
}

Result<LightVolumes::Texture> picture(u64 name, u32 format, u32 side, std::span<const u8> texels) {
    const Result<codecs::TextureResource> built = codecs::texture_volume_resource(format, side, side, 1, texels);
    if (!built.ok()) return passed_on(built);
    LightVolumes::Texture out{name, {}, {}};
    std::string           error;
    if (!codecs::author_texture(built.value(), out.resource, out.gpu, error)) return refusal(error);
    return out;
}

Result<LightVolumes::Texture> one_color(u64 name, const std::array<u16, 3>& rgb) {
    const u32 packed = pack_r11g11b10f(rgb[0], rgb[1], rgb[2]);
    return picture(name, kR11G11B10Float, 1, {reinterpret_cast<const u8*>(&packed), sizeof packed});
}

Result<LightVolumes::Texture> one_shade(u64 name, u8 shade) {
    return picture(name, kBc4Unorm, 4, std::array<u8, 8>{shade, shade});
}

}  // namespace

double stops_between(const Light& a, const Light& b) {
    double most = 0;
    for (int c = 0; c < 3; ++c) most = std::max(most, std::abs(std::log2(std::max(a[c], kUnseen) / std::max(b[c], kUnseen))));
    return most;
}

LightRange::LightRange() {
    lo.fill(std::numeric_limits<double>::max());
    hi.fill(0);
}
void LightRange::add(const Light& light) {
    for (int c = 0; c < 3; ++c) {
        lo[c] = std::min(lo[c], light[c]);
        hi[c] = std::max(hi[c], light[c]);
    }
}
void LightRange::add(const LightRange& other) {
    add(other.lo);
    add(other.hi);
}
Light LightRange::middle() const {
    Light out;
    for (int c = 0; c < 3; ++c) out[c] = hi[c] <= kUnseen ? hi[c] : std::sqrt(std::max(lo[c], kUnseen) * hi[c]);
    return out;
}

Result<LightVolumes> LightVolumes::read(std::vector<u8> bytes) {
    LightVolumes                        out;
    const Result<codecs::SceneResource> scene = codecs::decode_scene_resource(bytes);
    if (!scene.ok()) return passed_on(scene);
    if (scene.value().irradiance_volumes.empty()) return out;
    Result<codecs::IrradianceVolumesData> data = codecs::decode_irradiance_volumes(scene.value().irradiance_volumes);
    if (!data.ok()) return passed_on(data);
    out.scene_ = std::move(bytes);
    out.data_ = std::move(data.value());
    for (const codecs::IrradianceVolume& v : out.data_.volumes) {
        const auto samples = [](f32 half, f32 step) { return static_cast<u32>(2 * (std::abs(half) - 0.01f) / step) + 1; };
        Volume     volume;
        volume.to_unit = inverse(affine_of(v.rotation, v.center, v.half_extents));
        volume.half = {v.half_extents.x, v.half_extents.y, v.half_extents.z};
        volume.density = 1.0 / (double(v.xstep) * v.ystep * v.zstep);
        volume.samples = {samples(v.half_extents.x, v.xstep), samples(v.half_extents.y, v.ystep), samples(v.half_extents.z, v.zstep)};
        volume.first = v.diffusesampleoffset / sizeof(codecs::DiffuseSample);
        const u64 count = u64{volume.samples[0]} * volume.samples[1] * volume.samples[2];
        if (count != v.samplecount || volume.first + count > out.data_.diffusesamples.size()) return refusal("a light volume's grid does not match its samples");
        out.volumes_.push_back(volume);
    }
    out.stock_ = out.volumes_.size();
    return out;
}

i64 LightVolumes::at(const Point& point) const {
    double best = std::numeric_limits<double>::max(), best_density = 0;
    i64    chosen = kNone;
    for (std::size_t i = 0; i < volumes_.size(); ++i) {
        const Point unit = volumes_[i].to_unit.point(point);
        double      distance = 0;
        for (int k = 0; k < 3; ++k) distance += std::pow((unit[k] - std::clamp(unit[k], -1.0, 1.0)) * volumes_[i].half[k], 2);
        constexpr double kSame = 1.1920929e-7;
        if (distance >= best && (distance > best + kSame || volumes_[i].density <= best_density)) continue;
        best = std::min(best, distance);
        chosen = static_cast<i64>(i);
        best_density = volumes_[i].density;
    }
    return chosen;
}

bool LightVolumes::holds(i64 volume, const Point& point) const {
    return std::ranges::all_of(volumes_[static_cast<std::size_t>(volume)].to_unit.point(point), [](double k) { return std::abs(k) <= 1; });
}

Light LightVolumes::light(i64 volume, const Point& point) const {
    const Volume& v = volumes_[static_cast<std::size_t>(volume)];
    if (static_cast<std::size_t>(volume) >= stock_) return v.only;
    const Point           unit = v.to_unit.point(point);
    std::array<u32, 3>    from{}, to{};
    std::array<double, 3> part{};
    for (int k = 0; k < 3; ++k) {
        const double at = std::clamp((unit[k] + 1) / 2 * v.samples[k] - 0.5, 0.0, v.samples[k] - 1.0);
        from[k] = static_cast<u32>(at);
        to[k] = std::min(from[k] + 1, v.samples[k] - 1);
        part[k] = at - from[k];
    }
    Light out{};
    for (int corner = 0; corner < 8; ++corner) {
        std::array<u32, 3> cell;
        double             weight = 1;
        for (int k = 0; k < 3; ++k) {
            const bool far_side = (corner >> k & 1) != 0;
            cell[k] = far_side ? to[k] : from[k];
            weight *= far_side ? part[k] : 1 - part[k];
        }
        const codecs::DiffuseSample& sample = data_.diffusesamples[v.first + (std::size_t{cell[2]} * v.samples[1] + cell[1]) * v.samples[0] + cell[0]];
        for (int c = 0; c < 3; ++c) out[c] += weight * codecs::half_to_float(sample.rgb[c]);
    }
    return out;
}

i64 LightVolumes::add(const Point& lo, const Point& hi, const Light& light) {
    Volume v;
    v.samples = {1, 1, 1};
    v.only = light;
    v.density = 1;
    for (int k = 0; k < 3; ++k) {
        v.half[k] = (hi[k] - lo[k]) / 2;
        v.density /= 2 * v.half[k];   // the spacing that leaves one sample
        v.to_unit.linear[k * 4] = 1 / v.half[k];
        v.to_unit.offset[k] = -(hi[k] + lo[k]) / 2 / v.half[k];
    }
    volumes_.push_back(v);
    return static_cast<i64>(volumes_.size()) - 1;
}

void LightVolumes::drop_added() { volumes_.resize(stock_); }

Result<LightVolumes::Written> LightVolumes::write(u64 level) const {
    codecs::IrradianceVolumesData data = data_;
    Written                       out;
    std::vector<Diagnostic>       failed;
    const auto                    add_picture = [&](Result<Texture> made, std::vector<u64>& names) {
        if (!made.ok()) {
            failed = passed_on(made);
            return;
        }
        names.push_back(made.value().name);
        out.textures.push_back(std::move(made.value()));
    };
    for (std::size_t i = stock_; i < volumes_.size(); ++i) {
        const Volume&            v = volumes_[i];
        const std::string        base = "_merged_light_" + std::to_string(i - stock_ + 1);
        const auto               name = [&](std::string_view what) { return rad_hash_seeded(level, base + std::string(what)); };
        codecs::IrradianceVolume row;
        row.sampleoffset = data.samples.size() * sizeof(codecs::IrradianceSample);
        row.diffusesampleoffset = data.diffusesamples.size() * sizeof(codecs::DiffuseSample);
        row.dirshadowsampleoffset = data.dirshadowsamples.size() * sizeof(u16);
        row.lightshadowsampleoffset = data.lightshadowsamples.size() * sizeof(u16);
        row.samplecount = 1;
        row.textureoffset = data.texturenames.size();
        row.dirlightidx = ~0u;
        row.rotation = {0, 0, 0, 1};
        const std::pair<f32*, f32*> centre_and_half[] = {{&row.center.x, &row.half_extents.x}, {&row.center.y, &row.half_extents.y}, {&row.center.z, &row.half_extents.z}};
        for (int k = 0; k < 3; ++k) {
            *centre_and_half[k].first = static_cast<f32>(-v.to_unit.offset[k] * v.half[k]);
            *centre_and_half[k].second = static_cast<f32>(v.half[k]);
        }
        row.xstep = 2 * row.half_extents.x;
        row.ystep = 2 * row.half_extents.y;
        row.zstep = 2 * row.half_extents.z;
        data.volumes.push_back(row);

        // The directional terms are stored around a half, so a half is no direction.
        constexpr u16            kOne = 0x3C00, kHalf = 0x3800, kSmallest = 1;
        const std::array<u16, 3> constant = halves(v.only, 1 / kConstant), diffuse = halves(v.only), even{kHalf, kHalf, kHalf};
        data.samples.push_back({{constant[0], kHalf, kHalf, kHalf}, {constant[1], kHalf, kHalf, kHalf}, {constant[2], kHalf, kHalf, kHalf}});
        data.diffusesamples.push_back({{diffuse[0], diffuse[1], diffuse[2]}});
        data.dirshadowsamples.push_back(kOne);
        data.lightshadowsamples.push_back(kSmallest);   // what the game's own volumes hold without baked shadow
        add_picture(one_color(name("_0"), constant), data.texturenames);
        for (const char* direction : {"_1", "_2", "_3"}) add_picture(one_color(name(direction), even), data.texturenames);
        add_picture(one_color(name("_diffuse"), diffuse), data.diffusetexturenames);
        add_picture(one_shade(name("_dirshadow"), 255), data.dirshadowvolumenames);
        add_picture(one_shade(name("_lightshadow"), 0), data.lightshadowvolumenames);
    }
    if (!failed.empty()) return failed;
    const Result<std::vector<u8>> block = codecs::encode_irradiance_volumes(data);
    if (!block.ok()) return passed_on(block);
    Result<std::vector<u8>> scene = codecs::splice_irradiance_volumes(scene_, block.value());
    if (!scene.ok()) return passed_on(scene);
    out.scene = std::move(scene.value());
    return out;
}

}  // namespace echo::quest
