#pragma once
// The light volumes of a level as the static merge needs them: which one the game picks, the light in it, and small new
// ones that give one joined mesh the light its objects have on PC.
#include <array>
#include <span>
#include <string>
#include <vector>

#include <echo/codecs/irradiance_volumes.hpp>
#include <echo/quest/closure.hpp>
#include <echo_contracts.hpp>

#include "joined_model.hpp"

namespace echo::quest {

using Point = std::array<double, 3>;
using Light = std::array<double, 3>;   // red, green, blue

// How far apart two lights look, in stops: the color channel that differs most.
double stops_between(const Light& a, const Light& b);

// The darkest and brightest of several lights, per channel.
struct LightRange {
    Light lo, hi;
    LightRange();
    void   add(const Light&);
    void   add(const LightRange&);
    Light  middle() const;   // no light in the range is farther from it than half the range
    double stops() const { return stops_between(lo, hi); }
};

class LightVolumes {
public:
    static constexpr i64 kNone = -1;

    LightVolumes() = default;
    static Result<LightVolumes> read(std::vector<u8> scene);   // the level's CGSceneResource

    // The game's choice: the volume nearest to the point, of several at the same distance the one with the closest samples.
    i64   at(const Point&) const;
    bool  holds(i64 volume, const Point&) const;
    Light light(i64 volume, const Point&) const;   // as the Quest shader reads it, clamped at the volume's edge

    // A volume of one light over the box. Returns its place in the list.
    i64  add(const Point& lo, const Point& hi, const Light&);
    void drop_added();
    std::size_t count() const { return volumes_.size(); }
    std::size_t added() const { return volumes_.size() - stock_; }

    struct Texture {
        u64             name{};
        std::vector<u8> resource, gpu;
    };
    struct Written {
        std::vector<u8>      scene;
        std::vector<Texture> textures;
    };
    Result<Written> write(u64 level) const;   // the scene with the added volumes, and their pictures

private:
    struct Volume {
        Affine             to_unit;
        Point              half{};
        double             density{};
        std::array<u32, 3> samples{};
        std::size_t        first{};   // into data_.diffusesamples
        Light              only{};    // an added volume's light
    };
    std::vector<u8>               scene_;
    codecs::IrradianceVolumesData data_;
    std::vector<Volume>           volumes_;
    std::size_t                   stock_{};
};

}  // namespace echo::quest
