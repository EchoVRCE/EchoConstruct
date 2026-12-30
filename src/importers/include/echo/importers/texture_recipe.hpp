#pragma once
// MATED P2 (frozen by seam S0): a texture made in the editor, as data (the recipe) and as pixels. Pure: no Document,
// no controller, no GPU. CPU and deterministic: identical recipe and inputs give identical pixels on every machine.
// The per-texel primitives below are the ONE implementation evaluate_recipe and the Quest conversions (P5) share.
#include <echo/importers/texture_import.hpp>

#include <array>
#include <atomic>
#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace echo::importers {
inline constexpr u32 kRecipeVersion = 1, kRecipeMaxLayers = 16, kRecipeMaxSide = 4096, kRecipePreviewSide = 512;
enum class RecipeTarget : u8 { Colour, Glow, Normal, Surface, Opacity, Mask };
enum class SourceKind : u8 { Image, Solid, LinearGradient, RadialGradient, Noise, Checker, StockMap };
enum class BlendOp : u8 { Normal, Multiply, Screen, Overlay, Add, Subtract, Darken, Lighten };
struct RecipeSource {
    SourceKind kind{SourceKind::Solid};
    std::string image;                       // Image: sha256 hex of the stored source file
    u64 stock_texture{};                     // StockMap
    std::array<f32, 4> a{1, 1, 1, 1}, b{0, 0, 0, 1};   // display sRGB rgb, linear alpha
    f32 angle_deg{};                         // LinearGradient: 0 = a on the left
    f32 scale{4.f};                          // Noise: features across; Checker: cells per side
    u32 seed{1};
    u8  octaves{4};
    f32 roughness{.5f};
    u32 repeat_u{1}, repeat_v{1};
    bool flip_u{}, flip_v{};
    u8  rotate90{};                          // 0-3 quarter turns, counter-clockwise
    f32 brightness{}, contrast{}, saturation{}, hue_deg{}, gamma{1.f};
    std::optional<std::array<f32, 3>> tint;  // multiply, display sRGB
    bool invert{};
    bool operator==(const RecipeSource&) const = default;
};
struct RecipeLayer {
    std::string name;
    RecipeSource colour;                     // Normal target: a height (luminance)
    std::optional<RecipeSource> mask;        // luminance x alpha
    BlendOp blend{BlendOp::Normal};
    f32  opacity{1.f};
    bool visible{true};
    bool operator==(const RecipeLayer&) const = default;
};
struct SurfaceChannels {                     // R metal, G roughness, B tint, A diffuse
    std::array<std::optional<RecipeSource>, 4> channel;
    std::array<f32, 4> constant{0.f, 1.f, 0.f, 1.f};
    bool operator==(const SurfaceChannels&) const = default;
};
struct TextureRecipe {
    u32 version{kRecipeVersion};
    RecipeTarget target{RecipeTarget::Colour};
    u32 width{}, height{};                   // 0: largest Image source, else the caller's default; POT, <= kRecipeMaxSide
    std::vector<RecipeLayer> layers;         // bottom first
    std::optional<RecipeSource> normal_base; // Normal: an existing normal map the heights add to (UDN)
    f32 height_strength{1.f};
    SurfaceChannels surface;                 // Surface only
    bool operator==(const TextureRecipe&) const = default;
};
struct RecipeImage {
    u32 width{}, height{};
    std::vector<f32> rgba;                   // interleaved RGBA; Colour/Glow: linear light; others: raw 0..1
};
struct RecipeInputs {                        // called on worker threads; must be thread-safe
    std::function<bool(std::string_view sha, u32 width, u32 height, RecipeImage& out)> image;
    std::function<bool(u64 stock_texture, u32 width, u32 height, RecipeImage& out)>    stock;
};
class RecipeScratch {                        // reusable buffers and the source cache (<= 256 MB, LRU)
public:
    RecipeScratch();
    ~RecipeScratch();
    RecipeScratch(const RecipeScratch&)            = delete;
    RecipeScratch& operator=(const RecipeScratch&) = delete;
    std::size_t bytes_reserved() const noexcept;
    struct Impl;
    Impl& impl() noexcept { return *impl_; }
private:
    std::unique_ptr<Impl> impl_;
};

// ── Per-texel primitives (interleaved RGBA f32, in place). E_ARGS on a size mismatch.
// below = lerp(below, f(below, layer), weight[i]) per texel, f from BlendOp, in the caller's space (linear for colour).
Status blend_pixels(BlendOp, std::span<f32> below, std::span<const f32> layer, std::span<const f32> weight);
// One affine op per channel: v = v * mul + add, then saturate when `saturate`.
struct ChannelOp {
    f32  mul{1.f}, add{0.f};
    bool saturate{true};
    bool operator==(const ChannelOp&) const = default;
};
Status apply_channel_ops(std::span<f32> rgba, const std::array<ChannelOp, 4>&);
// Normals stored 0..1: xy about .5 scaled by `intensity`, z rebuilt, renormalised.
Status scale_normals(std::span<f32> rgba, f32 intensity);
// Alpha remapped so that (new alpha >= to_threshold) iff (old alpha >= from_threshold); 0 and 1 stay put.
Status remap_cutoff(std::span<f32> rgba, f32 from_threshold, f32 to_threshold);

Status validate_recipe(const TextureRecipe&);
// Size: recipe.width/height, else the largest Image, else `default_side`; then min(that, max_side). Refuses
// E_CANCELLED when *cancel became true (read between bands of at most 64 rows, several per worker).
Status evaluate_recipe(const TextureRecipe&, const RecipeInputs&, u32 default_side, u32 max_side, RecipeScratch&,
                       RecipeImage& out, const std::atomic<bool>* cancel = nullptr);
Result<std::string>      recipe_to_json(const TextureRecipe&);      // canonical
Result<TextureRecipe>    recipe_from_json(std::string_view);        // MAT.RECIPE.ARGS names the JSON path
Result<u64>              recipe_hash(const TextureRecipe&);         // sha256(canonical json)[0..8]
std::vector<std::string> recipe_images(const TextureRecipe&);       // every sha read, sorted, unique (pure walk)
std::vector<u64>         recipe_stock_textures(const TextureRecipe&);
namespace detail {
enum class RecipeMutant : u8 { None, SobelYFlipped, BlendInDisplaySpace, NoiseFloatHash };
inline RecipeMutant g_recipe_mutant = RecipeMutant::None;
}  // namespace detail
}  // namespace echo::importers
