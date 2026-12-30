#pragma once
// A model's detail levels: read, made and edited. A game model and an imported one work alike, and a change
// reaches every object in the map that draws the model, never another model. The work runs off the UI thread and lands
// as one undo step.
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <echo_contracts.hpp>
#include <ui/controller.hpp>

namespace echo::ui {

inline constexpr std::size_t kMostLods = 5;   // the game's models have at most five

struct LodLevel {
    f32         from{}, to{};   // metres from the camera
    f32         ratio{1.0f};    // share of the near level's triangles
    std::size_t triangles{};
};
struct ModelLods {
    u64                   model{};
    bool                  imported{};
    bool                  edited{};   // the map has its own levels for this model
    Vec3                  lo{}, hi{};
    f32                   radius{};
    std::vector<LodLevel> levels;     // near to far, never empty

    std::vector<model::ModelLodBand> bands() const;
};

// Where the levels of a new set start, a choice of this editor's and no rule of the game's: 4 radii over the root of
// the level's triangle share, at least 8 m, each well past the one before, all inside `end`, where the model stops being drawn.
std::vector<model::ModelLodBand> default_lod_bands(f32 radius, f32 end);
// Moves the border between levels `border` and `border` + 1, keeping the levels in order.
void move_lod_border(std::vector<model::ModelLodBand>& bands, std::size_t border, f32 metres);

struct LodAsk {
    enum class Kind : u8 {
        Read,       // change nothing
        Defaults,   // half, a quarter and an eighth of the triangles
        Bands,      // `bands`
        Original,   // the game model's own distances and triangle shares; an imported model without lower levels
    };
    Kind                             kind{};
    std::vector<model::ModelLodBand> bands;
};

struct LodInputs;
struct LodPlan;
struct LodInputsDeleter { void operator()(LodInputs*) const; };
struct LodPlanDeleter { void operator()(LodPlan*) const; };

// The three steps of a change. start_lods copies what the work reads (UI thread), work_out_lods makes the levels (any
// thread), apply_lods writes them as one undo step, or refuses with MODEL.LODS.STALE when the map changed in between.
Result<std::unique_ptr<LodInputs, LodInputsDeleter>> start_lods(const EditorController&, u64 model, LodAsk);
Result<std::unique_ptr<LodPlan, LodPlanDeleter>>     work_out_lods(const LodInputs&);
Status                                               apply_lods(EditorController&, const LodPlan&);
const ModelLods&                                     planned_lods(const LodPlan&);

// All three steps in one call, for the agent and tests.
Status set_model_lods(EditorController&, Symbol64 model, std::vector<model::ModelLodBand> bands);
Status make_model_lods(EditorController&, Symbol64 model);
Result<ModelLods> read_model_lods(const EditorController&, Symbol64 model);

// What a Details card holds between frames: the shown model's levels and the change being worked out.
class ModelLodEditor {
public:
    // Call each frame with the picked model: reads its levels when it or the map changed, and applies a finished change.
    void             update(EditorController&, u64 model);
    void             ask(EditorController&, u64 model, LodAsk);
    const ModelLods* shown() const noexcept { return shown_ ? &*shown_ : nullptr; }
    bool             working() const noexcept { return job_.valid() && kind_ != LodAsk::Kind::Read; }
    // The last change's note or refusal, for the model it was about.
    const std::vector<Diagnostic>& messages() const noexcept { return messages_; }

private:
    using Planned = Result<std::unique_ptr<LodPlan, LodPlanDeleter>>;
    void launch(EditorController&, u64 model, LodAsk);

    std::optional<ModelLods> shown_;
    std::vector<Diagnostic>  messages_;
    std::future<Planned>     job_;
    LodAsk                   asked_;          // kept, so a change made while the map moved on is worked out again
    LodAsk::Kind             kind_{};
    u64                      job_model_{}, model_{}, revision_{}, generation_{};
};

}  // namespace echo::ui
