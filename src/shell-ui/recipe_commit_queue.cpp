#include <ui/app_jobs.hpp>
#include <ui/document_providers.hpp>
#include <ui/material_recipe.hpp>

#include "material_sidecar.hpp"

#include <echo/renderer/material_scene.hpp>

#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>
#include <unordered_map>

namespace echo::ui {
namespace {

using Clock = std::chrono::steady_clock;
constexpr auto kPreviewInterval = std::chrono::milliseconds(100);   // at most 10 proxy evaluations a second per slot

struct SlotKey {
    u64  stock{};
    u32  document{};
    bool has_document{};
    u64  input{};
    bool operator==(const SlotKey&) const = default;
};
struct SlotKeyHash {
    std::size_t operator()(const SlotKey& k) const noexcept {
        u64 h = k.stock * 0x9E3779B97F4A7C15ull;
        h ^= (u64{k.document} << 1 | (k.has_document ? 1u : 0u)) + 0x632BE59BD9B4E019ull + (h << 6) + (h >> 2);
        h ^= k.input + 0x94D049BB133111EBull + (h << 6) + (h >> 2);
        return static_cast<std::size_t>(h);
    }
};
SlotKey key_of(const codecs::MaterialRef& ref, Symbol64 input) {
    return {ref.stock, ref.document ? static_cast<u32>(*ref.document) : 0u, ref.document.has_value(), static_cast<u64>(input)};
}

struct Shape {
    u32 format{}, width{}, height{}, mips{};
    bool operator==(const Shape&) const = default;
};
Shape shape_of(const model::TextureBody& body) {
    if (body.mips.empty()) return {body.dxgi_format, 0, 0, 0};
    return {body.dxgi_format, body.mips.back().width, body.mips.back().height, static_cast<u32>(body.mips.size())};
}

std::mutex           g_builder_mutex;
mated::RecipeBuilder g_builder;
std::atomic<u64>     g_full_builds{0};

std::string first_message(const std::vector<Diagnostic>& d, std::string fallback) { return d.empty() ? fallback : d.front().message; }

mated::RecipeBuild real_build(const importers::TextureRecipe& recipe, const importers::RecipeInputs& inputs, const RecipeSlotFormat& format,
                              bool preview, const std::atomic<bool>& cancel) {
    mated::RecipeBuild       build;
    importers::RecipeScratch scratch;
    importers::RecipeImage   image;
    const u32 cap = preview ? std::min(importers::kRecipePreviewSide, format.default_side) : importers::kRecipeMaxSide;
    const Status evaluated = importers::evaluate_recipe(recipe, inputs, format.default_side, cap, scratch, image, &cancel);
    if (!evaluated.ok()) {
        build.error = first_message({evaluated.diagnostics().begin(), evaluated.diagnostics().end()}, "The layers could not be made.");
        return build;
    }
    importers::PixelImportRequest request;
    request.width = image.width;
    request.height = image.height;
    request.rgba = image.rgba;
    request.linear = recipe.target == importers::RecipeTarget::Colour || recipe.target == importers::RecipeTarget::Glow;
    request.dxgi_format = format.dxgi_format;
    request.census_slot = format.census;
    request.role = format.role;
    request.bc7_quality = codecs::BcQuality::Fast;
    Result<importers::TextureImportResult> encoded = importers::import_texture_pixels(request);
    if (!encoded.has_value()) {
        build.error = first_message({encoded.diagnostics().begin(), encoded.diagnostics().end()}, "The made map could not be encoded.");
        return build;
    }
    build.side = std::max(image.width, image.height);
    build.encoded = std::move(encoded.value());
    return build;
}

}  // namespace

namespace mated {
void set_recipe_builder_for_test(RecipeBuilder builder) {
    const std::lock_guard lock(g_builder_mutex);
    g_builder = std::move(builder);
}
u64 recipe_full_builds_for_test() noexcept { return g_full_builds.load(); }
}  // namespace mated

struct RecipeCommitQueue::State {
    struct Finished {
        bool               commit{};
        RecipeEdit         edit;
        RecipeSlotFormat   format;
        mated::RecipeBuild build;
    };
    struct Entry {
        Slot                      state{Slot::Idle};
        std::optional<RecipeEdit> preview, commit;   // pending; the newest wins
        u64                       commit_serial{};   // request order of the pending or in-flight commit
        bool                      inflight{}, inflight_commit{};
        std::shared_ptr<std::atomic<bool>> cancel;
        std::optional<Finished>   finished;
        Clock::time_point         last_preview{};
        u64                       proxy_asset{};     // the bound texture a proxy replaced in the viewport; 0: none
        bool                      restore{};         // put the bound map back in the viewport on the next poll
        Shape                     shown;             // the last upload's shape (replace_textures refuses an equal one)

        bool has_commit() const { return commit || (inflight && inflight_commit && cancel && !cancel->load()) || (finished && finished->commit); }
    };
    render::PreviewRenderer*                       renderer{};
    std::mutex                                     mutex;
    std::unordered_map<SlotKey, Entry, SlotKeyHash> slots;
    std::atomic<bool>                              dirty{false}, closed{false};
    u64                                            serial{};
    std::string                                    error;
    std::optional<importers::RecipeInputs>         inputs;
    std::filesystem::path                          inputs_project, inputs_corpus;
};

namespace {

using State = RecipeCommitQueue::State;

// Replaces the viewport's texture for `asset` with `body`. An upload shaped like the last one is refused by
// texture_swap_slots ("the same bytes"), so that one goes without its smallest mip.
void show(State& s, State::Entry& e, u64 asset, const model::TextureBody& body) {
    if (s.renderer == nullptr || asset == 0 || body.mips.empty()) return;
    model::TextureBody sent = body;
    if (shape_of(sent) == e.shown && sent.mips.size() > 1) sent.mips.erase(sent.mips.begin());
    const Shape shape = shape_of(sent);
    DocumentTextureProvider provider(nullptr, nullptr);
    provider.set_transient(Symbol64{asset}, std::move(sent));
    render::MaterialSources sources;
    sources.textures = &provider;
    render::MaterialScene loaded;
    std::vector<u32>      slot = render::load_textures({&asset, 1}, sources, loaded);
    if (slot.front() == render::MaterialScene::kNoTexture) slot = render::load_textures({&asset, 1}, sources, loaded, true);
    if (slot.front() == render::MaterialScene::kNoTexture || slot.front() >= loaded.textures.size()) return;
    if (s.renderer->replace_textures(std::span(&loaded.textures[slot.front()], 1)) == 1) e.shown = shape;
}

const model::TextureBody* document_body(const EditorController& c, u64 name) {
    for (const model::Resource& r : c.document().resources)
        if (r.kind == model::ResourceKind::Texture && static_cast<u64>(r.name) == name) return std::get_if<model::TextureBody>(&r.body);
    return nullptr;
}

void start(const std::shared_ptr<State>& s, const SlotKey& key, State::Entry& e, bool commit, RecipeEdit edit, RecipeSlotFormat format,
           importers::RecipeInputs inputs) {
    mated::RecipeBuilder builder;
    {
        const std::lock_guard lock(g_builder_mutex);
        builder = g_builder ? g_builder : mated::RecipeBuilder(real_build);
    }
    auto cancel = std::make_shared<std::atomic<bool>>(false);
    e.cancel = cancel;
    e.inflight = true;
    e.inflight_commit = commit;
    e.state = commit ? RecipeCommitQueue::Slot::Committing : RecipeCommitQueue::Slot::Previewing;
    ui::app_detach([s, key, commit, edit = std::move(edit), format = std::move(format), inputs = std::move(inputs), cancel, builder = std::move(builder)]() mutable {
        mated::RecipeBuild build = builder(edit.recipe, inputs, format, !commit, *cancel);
        if (commit && build.encoded && !cancel->load()) g_full_builds.fetch_add(1);
        const std::lock_guard lock(s->mutex);
        const auto it = s->slots.find(key);
        if (it == s->slots.end()) return;
        it->second.inflight = false;
        s->dirty.store(true);
        if (cancel->load() || s->closed.load()) return;
        it->second.finished = State::Finished{commit, std::move(edit), std::move(format), std::move(build)};
    });
}

}  // namespace

RecipeCommitQueue::RecipeCommitQueue(render::PreviewRenderer* renderer) : s_(std::make_shared<State>()) { s_->renderer = renderer; }

RecipeCommitQueue::~RecipeCommitQueue() {
    const std::lock_guard lock(s_->mutex);
    s_->closed.store(true);
    for (auto& [key, e] : s_->slots)
        if (e.cancel) e.cancel->store(true);
}

void RecipeCommitQueue::preview(const EditorController&, const RecipeEdit& edit) {
    const std::lock_guard lock(s_->mutex);
    State::Entry& e = s_->slots[key_of(edit.ref, edit.input)];
    if (e.preview) *e.preview = edit;
    else e.preview.emplace(edit);
    s_->dirty.store(true);
}

void RecipeCommitQueue::commit(const EditorController&, const RecipeEdit& edit) {
    const std::lock_guard lock(s_->mutex);
    State::Entry& e = s_->slots[key_of(edit.ref, edit.input)];
    if (e.inflight && e.inflight_commit && e.cancel) e.cancel->store(true);   // superseded
    if (e.finished && e.finished->commit) e.finished.reset();
    e.commit = edit;
    e.preview = edit;   // a proxy first
    e.commit_serial = ++s_->serial;
    s_->dirty.store(true);
}

bool RecipeCommitQueue::cancel_pending() {
    const std::lock_guard lock(s_->mutex);
    State::Entry* newest = nullptr;
    for (auto& [key, e] : s_->slots) {
        if (e.has_commit() && (newest == nullptr || e.commit_serial > newest->commit_serial)) newest = &e;
    }
    if (newest == nullptr) return false;
    newest->commit.reset();
    newest->preview.reset();
    if (newest->finished && newest->finished->commit) newest->finished.reset();
    if (newest->inflight && newest->inflight_commit && newest->cancel) newest->cancel->store(true);
    newest->restore = newest->proxy_asset != 0;
    newest->state = Slot::Idle;
    s_->dirty.store(true);
    return true;
}

void RecipeCommitQueue::cancel_all() {
    const std::lock_guard lock(s_->mutex);
    for (auto& [key, e] : s_->slots) {
        if (e.cancel) e.cancel->store(true);
        e.preview.reset();
        e.commit.reset();
        e.finished.reset();
        e.proxy_asset = 0;   // the renderer's scene went with the level
        e.restore = false;
        e.shown = {};
        e.state = Slot::Idle;
    }
    s_->inputs.reset();
}

void RecipeCommitQueue::poll(EditorController& c) {
    State& s = *s_;
    if (!s.dirty.exchange(false)) return;
    // Held throughout: a worker only takes it to hand its result over, and nothing below calls back into the queue.
    const std::lock_guard lock(s.mutex);
    for (auto& [key, e] : s.slots) {
        if (!e.finished) continue;
        State::Finished done = std::move(*e.finished);
        e.finished.reset();
        const RecipeEdit& edit = done.edit;
        if (!done.build.encoded) {
            s.error = done.build.error;
            e.state = Slot::Failed;
            continue;
        }
        if (!done.commit) {
            if (g_mutant_recipe_draft_in_doc) {
                (void)install_recipe_texture(c, edit.ref, edit.scope, edit.input, edit.recipe, std::move(*done.build.encoded));
            } else if (done.format.owned) {
                show(s, e, done.format.bound_texture, done.build.encoded->body);
                e.proxy_asset = done.format.bound_texture;
            }
            if (!e.inflight && !e.commit && !e.preview) e.state = Slot::Idle;
            continue;
        }
        const Result<RecipeSlotFormat> current = recipe_slot_format(c, edit.ref, edit.input);
        if (!current.has_value() || current.value().bound_texture != done.format.bound_texture) {
            s.error = "Your last paint change was dropped because the map changed underneath it.";
            e.restore = e.proxy_asset != 0;
            e.state = Slot::Failed;
            continue;
        }
        const Status installed = install_recipe_texture(c, edit.ref, edit.scope, edit.input, edit.recipe, std::move(*done.build.encoded));
        e.proxy_asset = 0;   // the install binds a new map; the old asset and its proxy leave the scene
        e.shown = {};
        if (!installed.ok()) {
            s.error = installed.diagnostics().empty() ? "The made map could not be bound." : installed.diagnostics().front().message;
            e.state = Slot::Failed;
        } else if (!e.inflight && !e.commit && !e.preview) {
            e.state = Slot::Idle;
        }
    }

    const Clock::time_point now = Clock::now();
    bool waiting = false;
    for (auto& [key, e] : s.slots) {
        if (e.restore && !e.inflight) {
            if (const model::TextureBody* bound = document_body(c, e.proxy_asset)) show(s, e, e.proxy_asset, *bound);
            e.restore = false;
            e.proxy_asset = 0;
        }
        if (e.inflight) {
            waiting = true;
            continue;
        }
        const bool due_preview = e.preview && (e.commit || now - e.last_preview >= kPreviewInterval);
        if (!due_preview && !e.commit) {
            waiting = waiting || e.preview.has_value();
            continue;
        }
        const RecipeEdit& next = due_preview ? *e.preview : *e.commit;
        Result<RecipeSlotFormat> format = recipe_slot_format(c, next.ref, next.input);
        if (!format.has_value()) {
            s.error = format.diagnostics().empty() ? "This slot can't take a made map." : format.diagnostics().front().message;
            e.preview.reset();
            e.commit.reset();
            e.state = Slot::Failed;
            continue;
        }
        const std::filesystem::path& project = c.session().project_path();
        if (!s.inputs || s.inputs_project != project || s.inputs_corpus != c.session().corpus()) {
            s.inputs = recipe_inputs(c);
            s.inputs_project = project;
            s.inputs_corpus = c.session().corpus();
        }
        if (due_preview) {
            RecipeEdit edit = std::move(*e.preview);
            e.preview.reset();
            e.last_preview = now;
            // A proxy only shows over a map this slot alone binds; elsewhere the viewport changes at the commit.
            if ((format.value().owned && s.renderer != nullptr) || g_mutant_recipe_draft_in_doc) {
                importers::RecipeInputs inputs = mated::with_document_maps(c, edit.recipe, *s.inputs);
                start(s_, key, e, false, std::move(edit), std::move(format.value()), std::move(inputs));
            } else if (!e.commit) {
                e.state = Slot::Idle;
                continue;
            }
        } else {
            RecipeEdit edit = std::move(*e.commit);
            e.commit.reset();
            importers::RecipeInputs inputs = mated::with_document_maps(c, edit.recipe, *s.inputs);
            start(s_, key, e, true, std::move(edit), std::move(format.value()), std::move(inputs));
        }
        waiting = true;
    }
    if (waiting) s.dirty.store(true);
}

RecipeCommitQueue::Slot RecipeCommitQueue::slot_state(const codecs::MaterialRef& ref, Symbol64 input) const noexcept {
    const std::lock_guard lock(s_->mutex);
    const auto it = s_->slots.find(key_of(ref, input));
    return it == s_->slots.end() ? Slot::Idle : it->second.state;
}

bool RecipeCommitQueue::busy() const noexcept {
    const std::lock_guard lock(s_->mutex);
    for (const auto& [key, e] : s_->slots)
        if (e.inflight || e.preview || e.commit || e.finished || e.restore) return true;
    return false;
}

bool RecipeCommitQueue::commit_pending() const noexcept {
    const std::lock_guard lock(s_->mutex);
    return std::ranges::any_of(s_->slots, [](const auto& slot) { return slot.second.has_commit(); });
}

const std::string& RecipeCommitQueue::last_error() const noexcept { return s_->error; }

}  // namespace echo::ui
