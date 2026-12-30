#pragma once
// W4-MATLAYERS: paint layers over a whole material. Each layer paints one of the material's maps; the stack lives in
// the material sidecar (editor-only) and is baked into the material's own textures through the normal import encode,
// so PC and Quest exports only ever see plain maps. Per-slot recipes (Paint) stay as they are. No ImGui.
#include <ui/material_api.hpp>
#include <ui/material_recipe.hpp>
#include <echo/importers/texture_import.hpp>
#include <echo/importers/texture_recipe.hpp>

#include <array>
#include <atomic>
#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace echo::ui {

// Metal and Roughness paint one channel each of the Surface map (R metal, G roughness); the others a whole map.
enum class MapTarget : u8 { Colour, Glow, Metal, Roughness, Opacity };
inline constexpr std::size_t kMapTargets = 5;
enum class LayerSourceKind : u8 { Colour, Texture, TextureChannel, Noise, EdgeWear, Gradient };
using BlendMode = importers::BlendOp;

struct Source {
    LayerSourceKind    kind{LayerSourceKind::Colour};
    std::array<f32, 4> colour{1.f, 1.f, 1.f, 1.f};    // display sRGB rgb, alpha; a value target reads rgb's luminance
    std::array<f32, 4> colour_b{0.f, 0.f, 0.f, 1.f};  // Noise and Gradient: the second colour
    u64  texture{};       // Texture, TextureChannel: a project texture's name or a game map's key
    u8   channel{};       // TextureChannel: 0 R, 1 G, 2 B, 3 A
    f32  scale{4.f};      // Noise and EdgeWear's break-up: features across the map
    u32  seed{1};
    f32  amount{.5f};     // EdgeWear: 0 no wear .. 1 every bump edge
    f32  angle_deg{};     // Gradient
    bool radial{};        // Gradient
    bool operator==(const Source&) const = default;
};
struct PaintLayer {
    std::string               name;
    Source                    src;
    BlendMode                 blend{BlendMode::Normal};
    f32                       opacity{1.f};
    std::optional<ResourceId> mask;   // a project texture; luminance x alpha, resampled to the map's size
    MapTarget                 target{MapTarget::Colour};
    bool operator==(const PaintLayer&) const = default;
};
inline constexpr std::size_t kMaxPaintLayers = 16;

struct Size { u32 width{}, height{}; };
// Everything composite reads: any texture by key at its nearest mip (stock), and the project textures masks name.
struct CompositeInputs {
    importers::RecipeInputs                     maps;
    std::vector<std::pair<ResourceId, u64>>     masks;   // ResourceId -> texture name
};
// One map per slot the stack paints, display-encoded (as a decoder gives it), at the requested size.
struct CompositeMap {
    Symbol64              input{};
    codecs::InputRole     role{};
    importers::RecipeImage image;
};
struct CompositeResult {
    std::vector<CompositeMap> maps;
    std::vector<Diagnostic>   notes;    // Info: a layer skipped (no such map on this material), edge wear with no bump map
    bool                      cancelled{};
};
// Pure CPU. A slot's base is the map its socket's `texture` names in `graph` ("tex:", "map:", or the neutral value for
// "default"). Texels no layer reaches keep the base's exact values. Slots no layer paints are not in the result.
CompositeResult composite(const MaterialGraph&, std::span<const PaintLayer>, Size, const CompositeInputs&,
                          const std::atomic<bool>* cancel = nullptr);
u64 composite_runs() noexcept;   // test counter: composite calls since start

// The stack a material shows: the newest sidecar record whose made maps are still what its slots bind (so Undo and
// Redo bring their stack back with their maps). Empty: none.
std::vector<PaintLayer> material_paint_layers(const EditorController&, ResourceId);
std::optional<MapTarget> map_target_of(codecs::InputRole, std::size_t channel = 0);

// What one bake needs, gathered on the UI thread; the bake itself only reads this, so it runs on any thread.
struct LayerSlotPlan {
    Symbol64                                  input{};
    EditedSocket                              socket;      // the graph socket, {Tex, input}
    RecipeSlotFormat                          format;
    std::optional<SocketId>                   base;        // the map the stack paints over, as Socket::bound; none = the shader's own
    std::string                               base_sha;    // "tex:" bases: the stored copy of its body (.ectex)
    std::shared_ptr<const model::TextureBody> base_body;   // "tex:" bases: that body
    bool                                      painted{};   // false: the previous stack painted it, this one does not
};
struct PaintLayerPlan {
    ResourceId                 material{};
    u64                        key{};
    MaterialGraph              graph;      // painted slots' sockets name their base
    std::vector<PaintLayer>    layers;
    std::vector<PaintLayer>    previous;   // the stack material_paint_layers gave when this was planned
    std::vector<LayerSlotPlan> slots;
    CompositeInputs            inputs;
    Size                       full;
    u64                        revision{};   // EditorController::edit_revision at the plan
    std::vector<Diagnostic>    notes;        // Info: a base map that could not be found again, so the current map is the base
};
struct BakedLayers {
    CompositeResult                                                  result;
    std::vector<std::pair<Symbol64, importers::TextureImportResult>> encoded;   // full bakes only
    std::string                                                      error;
};
Result<std::shared_ptr<const PaintLayerPlan>> plan_paint_layers(const EditorController&, ResourceId, std::vector<PaintLayer>);
// Composite at `preview_side` (0: full size) and, for a full bake, encode every map in its slot's format.
std::shared_ptr<BakedLayers> bake_paint_layers(const PaintLayerPlan&, u32 preview_side, const std::atomic<bool>* cancel = nullptr);
// Binds a full bake and restores the base of every slot the stack no longer paints: ONE undo entry. MAT.LAYERS.STALE
// when the material changed since the plan.
Status install_paint_layers(EditorController&, const PaintLayerPlan&, BakedLayers&);
// plan + bake + install on the calling thread (the agent's material.layers, tests).
Status set_paint_layers(EditorController&, ResourceId, std::vector<PaintLayer>);

// The Layers list's baker: a drag previews at kLayerPreviewSide on a worker, newest wins; a release bakes full size,
// inline up to kLayerInlineTexels and on the worker above. Polled once a frame; nothing runs when nothing changed.
inline constexpr u32         kLayerPreviewSide  = 256;
inline constexpr u64         kLayerInlineTexels = u64{1} << 20;
inline constexpr u32         kLayerThumbSide    = 32;
struct LayerThumb {
    Symbol64              input{};
    codecs::InputRole     role{};
    std::vector<u32>      rgba8;    // kLayerThumbSide^2, packed ABGR as ImGui draws it
};
class PaintLayerBaker {
public:
    PaintLayerBaker();
    ~PaintLayerBaker();
    void stop();   // cancels, then joins (a cancelled bake stops within one band); for the close: it bakes nothing after
    PaintLayerBaker(const PaintLayerBaker&)            = delete;
    PaintLayerBaker& operator=(const PaintLayerBaker&) = delete;
    void preview(const EditorController&, ResourceId, std::vector<PaintLayer>);
    void preview_plan(std::shared_ptr<const PaintLayerPlan>);
    void commit(EditorController&, ResourceId, std::vector<PaintLayer>);
    void poll(EditorController&);   // UI thread; allocation-free when nothing finished
    bool busy() const noexcept;
    bool commit_pending() const noexcept;   // a released change that poll() hasn't put in the map yet
    bool wait_idle_for_test(int milliseconds);
    const std::vector<LayerThumb>& thumbs() const noexcept;
    const std::string&             last_error() const noexcept;
    struct State;
private:
    std::shared_ptr<State> s_;
};

std::string paint_layers_to_text(const EditorController&, std::span<const PaintLayer>);
std::vector<PaintLayer> paint_layers_from_text(const EditorController&, std::string_view);

enum class CompositeMutant : u8 { None, IgnoreMask, EveryFrame };
inline CompositeMutant g_composite_mutant = CompositeMutant::None;

}  // namespace echo::ui
