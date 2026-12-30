#pragma once
// MATED P3 (frozen by seam S0): recipe sources and records beside the project, maps made from recipes bound to
// slots, and the queue that previews and commits them. A recipe edit (a drag or a click) is previewed from a
// low-res proxy that never enters the Document, and committed on release as ONE undo entry holding only the
// full-size map: no draft map is ever bound, so none can be orphaned. Design: sections 4.3.2-4.3.5.
#include <ui/controller.hpp>
#include <echo/importers/texture_recipe.hpp>
#include <echo/renderer/preview.hpp>

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace echo::ui {
Result<std::string>     add_recipe_source(EditorController&, const std::filesystem::path& image);   // the sha256
std::filesystem::path   recipe_source_path(const EditorController&, std::string_view sha);         // empty: absent
importers::RecipeInputs recipe_inputs(const EditorController&);   // captures what it reads; safe on workers
// The recipe that made what the slot draws now. Looked up by the slot texture body's hash, which is computed at most
// once per (texture resource, command-stack generation) and stored at install: never per frame, never in a drag.
std::optional<importers::TextureRecipe> slot_recipe(const EditorController&, const codecs::MaterialRef&, Symbol64 input);
u64 recipe_body_hash_computations() noexcept;   // test counter: whole-body hashes done since start
struct RecipeSlotFormat {
    u32 dxgi_format{};
    std::optional<importers::CensusSlot> census;
    codecs::InputRole role{};
    importers::RecipeTarget target{};
    u32  default_side{1024};   // the slot's current map's side, else 1024
    u64  bound_texture{};      // what the slot samples now (a Document texture's name or a stock key)
    bool owned{};              // bound_texture is a Document texture only this slot binds: the proxy may replace it
};
Result<RecipeSlotFormat> recipe_slot_format(const EditorController&, const codecs::MaterialRef&, Symbol64 input);
// Binds a full-size encode and records `recipe` under its body hash. One undo entry, or joins the group keyed
// `join` while that group is still on top (CommandStack::joins_open_group); with `join` set and no longer on top it
// refuses MAT.RECIPE.STALE and writes nothing.
Status install_recipe_texture(EditorController&, const codecs::MaterialRef&, codecs::EditScope, Symbol64 input,
                              const importers::TextureRecipe&, importers::TextureImportResult encoded, CommandId join = {});
// The recipe edits of every slot. Owned by the Shell (one per editor process) and polled every frame whether or not
// the Material Editor window is open. The agent's material.texture does not use it (ec_job, then the op installs).
struct RecipeEdit {
    codecs::MaterialRef      ref;
    codecs::EditScope        scope{};
    Symbol64                 input{};
    importers::TextureRecipe recipe;
};
class RecipeCommitQueue {
public:
    enum class Slot : u8 { Idle, Previewing, Committing, Failed };
    explicit RecipeCommitQueue(render::PreviewRenderer* renderer);   // null: no viewport proxy (headless)
    ~RecipeCommitQueue();                                            // cancels; never joins
    RecipeCommitQueue(const RecipeCommitQueue&)            = delete;
    RecipeCommitQueue& operator=(const RecipeCommitQueue&) = delete;
    // A drag frame: the newest edit per slot is evaluated at kRecipePreviewSide (at most 10 a second) and shown in the
    // viewport through PreviewRenderer::replace_textures when the slot's map is owned. The Document is not touched.
    void preview(const EditorController&, const RecipeEdit&);
    // A release or a click: a proxy first, then the full-size evaluate + encode, then ONE install_recipe_texture.
    void commit(const EditorController&, const RecipeEdit&);
    // Undo while a commit is pending: drops the newest pending commit and restores the bound map in the viewport.
    // True when it consumed the Undo (the shell's Undo asks this first).
    bool cancel_pending();
    void cancel_all();                                               // level close, project close
    void poll(EditorController&);   // UI thread, once a frame; allocation-free when nothing finished
    Slot slot_state(const codecs::MaterialRef&, Symbol64 input) const noexcept;
    bool busy() const noexcept;
    bool commit_pending() const noexcept;   // a released change that poll() hasn't put in the map yet
    const std::string& last_error() const noexcept;
    struct State;
private:
    std::shared_ptr<State> s_;
};
inline bool g_mutant_recipe_by_material   = false;   // must-fail: records keyed by material, not body hash
inline bool g_mutant_recipe_draft_in_doc  = false;   // must-fail: the preview proxy is installed into the Document
inline bool g_mutant_recipe_hash_per_poll = false;   // must-fail: slot_recipe rehashes the body on every call
}  // namespace echo::ui
