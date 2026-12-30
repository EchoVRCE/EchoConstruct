// Material: what colours the selected props and where to change it (MATERIALS_SPLITTER §6.0-6.2). Each stock
// material they draw edits its colour, glow and surface values Everywhere it is used or on the selected props only
// (their own copy); a texture-driven colour tints the bound map; a team-coloured or per-prop tint edits that source.
// Above them, each material slot of the prop's model swaps for any material the level draws (its textures, values
// and shader); one "Change applies to" governs swaps and edits alike. An imported model can take a stock look instead.
#include <windows.h>
#include <commdlg.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstring>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <future>
#include <map>
#include <memory>
#include <ranges>
#include <string>
#include <tuple>

#include <echo/foundation/primitives.hpp>
#include <echo/bakes/colour_sources.hpp>
#include <echo/bakes/rest_colour.hpp>
#include <echo/bakes/script_colour_pick.hpp>
#include <echo/importers/texture_tint.hpp>
#include <ui/app_jobs.hpp>
#include <ui/document_providers.hpp>
#include <ui/inspect_widgets.hpp>
#include <ui/material_library.hpp>
#include <ui/material_thumbnails.hpp>
#include <ui/name_rank.hpp>
#include <ui/object_names.hpp>

#include "bake_ui.hpp"
#include "hierarchy_state.hpp"
#include "look_bodies.hpp"
#include "panels.hpp"
#include "library_panel.hpp"
#include "material_drop.hpp"
#include "material_editor.hpp"
#include "material_editor_view.hpp"
#include "material_surface.hpp"
#include "object_picture.hpp"
#include "ui_test_hooks.hpp"
#include "viewport_tools.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {
namespace fs = std::filesystem;
namespace {

using RowKey = std::pair<u64, u64>;   // (shaderset, element)

struct Picture {
    std::optional<u32>                   tile;   // into the atlas's material tiles
    bool                                 requested{};
    ui::MaterialThumbnails::Missing      missing{ui::MaterialThumbnails::Missing::None};
};

struct LevelEntry {
    ui::EditorController::LevelMaterial material;
    std::string label;    // the plain name, and what is special about it
    std::string search;   // the plain name and the game's, lower case
    bool        named{};
    std::string game_name;
    bool        from_afar{};   // a farther detail level's
};

struct MaterialUi {
    u64                                    built_revision{~0ull};
    ActorId                                built_actor{};
    ui::EditorController::PickScope        slot_scope{ui::EditorController::PickScope::ThisLevel};
    ui::EditorController::PickScope        backdrop_scope{ui::EditorController::PickScope::ThisLevel};
    std::vector<LevelEntry>                slot_choices;   // the slot picker's rows, rebuilt when it opens or its scope changes
    const LevelEntry*                      shown_for{};    // the list `shown` filters, by address and size, and its filter
    std::size_t                            shown_count{};
    std::string                            shown_filter;
    std::vector<u32>                       shown;
    u64                                    hover_material{};
    double                                 hover_since{};
    std::optional<ui::EditorController::PropMaterial> prop;
    std::vector<ui::StockMaterial>         families;
    std::vector<std::string>               names;
    std::string                            error;

    ui::MaterialThumbnails                 thumbs;
    std::filesystem::path                  thumbs_corpus;
    std::string                            thumbs_level;
    std::map<RowKey, Picture>              pictures;
    std::vector<RowKey>                    tile_row;    // material tile -> its row
    std::vector<u64>                       tile_used;   // frame a tile was last drawn
    u64                                    frame{};
    int                                    texture_read{-1};   // the frame the last texture was decoded in
    std::map<u64, ui::EditorController::MaterialSwatch> swatches;   // by material, read while the swap picker is open
    int                                    swatch_read{-1};    // the frame the last one was read in

    std::optional<std::string>             level_built;   // the level `level` and `families` were built for
    std::vector<LevelEntry>                level;
    char                                   filter[64]{};
};

MaterialUi& material_ui() {
    static MaterialUi ui;
    return ui;
}

RowKey key_of(const importers::ShadersetRow& row) { return {row.shaderset, row.element}; }

// Pictures are rendered for the level the map started from, whose stock props bind every stock row.
void keep_worker(Shell& s, MaterialUi& m) {
    const std::filesystem::path& corpus = s.session().corpus();
    const std::string&           level = s.session().settings().level_name;
    if (m.thumbs.running() && corpus == m.thumbs_corpus && level == m.thumbs_level) return;
    m.thumbs_corpus = corpus;
    m.thumbs_level = level;
    m.pictures.clear();
    m.tile_row.assign(kMaterialThumbnailTiles, RowKey{});
    m.tile_used.assign(kMaterialThumbnailTiles, 0);
    m.thumbs.start(corpus, level, user_settings_file("material-thumbnails"));
}

// Into the least recently drawn tile. Its owner asks again when it is next drawn.
void put_in_tile(MaterialUi& m, const ThumbnailAtlas& atlas, const RowKey& key, const std::vector<u8>& rgba) {
    const u32 slot = static_cast<u32>(std::min_element(m.tile_used.begin(), m.tile_used.end()) - m.tile_used.begin());
    if (const auto owner = m.pictures.find(m.tile_row[slot]); owner != m.pictures.end() && owner->second.tile == slot) {
        owner->second.tile.reset();
        owner->second.requested = false;
    }
    if (!upload_thumbnail(atlas.tiles - kMaterialThumbnailTiles + slot, rgba)) return;
    m.tile_row[slot] = key;
    m.tile_used[slot] = m.frame;
    m.pictures[key].requested = true;
    m.pictures[key].tile = slot;
}

// A few finished pictures per frame; an evicted one comes from the disk cache when it is asked for again.
void receive_pictures(MaterialUi& m, const ThumbnailAtlas& atlas) {
    for (ui::MaterialThumbnails::Done& done : m.thumbs.take(4)) {
        Picture& picture = m.pictures[key_of(done.row)];
        picture.missing = done.missing;
        if (done.rgba.empty() || atlas.texture == ImTextureID{}) continue;
        put_in_tile(m, atlas, key_of(done.row), done.rgba);
    }
}

constexpr u64 kTexturePicture = ~u64{0};   // the second half of a texture's key in `pictures`; no shaderset row has it

// 128 x 128 opaque sRGB, as the atlas takes it.
std::vector<u8> tile_pixels(const importers::DecodedMip& mip) {
    constexpr u32   side = 128;
    std::vector<u8> out(std::size_t{side} * side * 4, 255);
    if (mip.width == 0 || mip.height == 0) return out;
    for (u32 y = 0; y < side; ++y) {
        for (u32 x = 0; x < side; ++x) {
            const f32* from = &mip.rgba[(std::size_t{y * mip.height / side} * mip.width + x * mip.width / side) * 4];
            u8*        to = &out[(std::size_t{y} * side + x) * 4];
            for (int k = 0; k < 3; ++k) to[k] = static_cast<u8>(std::clamp(from[k], 0.f, 1.f) * 255.f + 0.5f);
        }
    }
    return out;
}

f32 to_srgb(f32 linear) {
    const f32 c = std::clamp(linear, 0.f, 1.f);
    return c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1.f / 2.4f) - 0.055f;
}

// The picture of a slot's texture; at most one is read a frame.
void draw_texture_picture(Shell& s, MaterialUi& m, u64 texture, float size, ImU32 tint = IM_COL32_WHITE) {
    if (m.tile_row.empty()) {
        m.tile_row.assign(kMaterialThumbnailTiles, RowKey{});
        m.tile_used.assign(kMaterialThumbnailTiles, 0);
    }
    const ThumbnailAtlas atlas = thumbnail_atlas();
    const RowKey         key{texture, kTexturePicture};
    Picture&             picture = m.pictures[key];
    if (!picture.requested && atlas.texture != ImTextureID{} && m.texture_read != ImGui::GetFrameCount()) {
        m.texture_read = ImGui::GetFrameCount();
        const Result<importers::DecodedMip> mip = s.controller.decode_texture_mip(texture, 128);
        if (!mip.has_value()) picture.requested = true, picture.missing = ui::MaterialThumbnails::Missing::Unrendered;
        else put_in_tile(m, atlas, key, tile_pixels(mip.value()));
    }
    const ImVec2 at = ImGui::GetCursorScreenPos();
    ImDrawList*  list = ImGui::GetWindowDrawList();
    if (picture.tile) {
        const u32 tile = atlas.tiles - kMaterialThumbnailTiles + *picture.tile;
        m.tile_used[*picture.tile] = m.frame;
        const f32 step = 1.f / static_cast<f32>(atlas.columns);
        const f32 u = static_cast<f32>(tile % atlas.columns) * step, v = static_cast<f32>(tile / atlas.columns) * step;
        list->AddImage(atlas.texture, at, {at.x + size, at.y + size}, {u, v}, {u + step, v + step}, tint);
    } else {
        list->AddRectFilled(at, {at.x + size, at.y + size}, ImGui::GetColorU32(ImGuiCol_FrameBg));
    }
    ImGui::Dummy({size, size});
}

// Beside a material's name: its texture in its colour, or the colour alone. Nothing where neither is known.
void draw_swatch(Shell& s, MaterialUi& m, u64 material, float size) {
    auto known = m.swatches.find(material);
    if (known == m.swatches.end() && m.swatch_read != ImGui::GetFrameCount()) {
        m.swatch_read = ImGui::GetFrameCount();
        known = m.swatches.emplace(material, s.controller.material_swatch(material)).first;
    }
    if (known == m.swatches.end()) return ImGui::Dummy({size, size});
    const ui::EditorController::MaterialSwatch& swatch = known->second;
    ImU32 colour = IM_COL32_WHITE;
    if (swatch.colour) {
        const auto& [r, g, b] = *swatch.colour;
        const f32 peak = std::max({r, g, b, 1.f});   // a glow's colour can be brighter than white
        colour = ImGui::ColorConvertFloat4ToU32({to_srgb(r / peak), to_srgb(g / peak), to_srgb(b / peak), 1.f});
    }
    if (swatch.texture != 0 && m.pictures[{swatch.texture, kTexturePicture}].missing == ui::MaterialThumbnails::Missing::None)
        return draw_texture_picture(s, m, swatch.texture, size, colour);
    const ImVec2 at = ImGui::GetCursorScreenPos();
    if (swatch.colour) ImGui::GetWindowDrawList()->AddRectFilled(at, {at.x + size, at.y + size}, colour);
    ImGui::Dummy({size, size});
}

void draw_picture(MaterialUi& m, const ThumbnailAtlas& atlas, const importers::ShadersetRow* row, float size) {
    const ImVec2 at = ImGui::GetCursorScreenPos();
    ImDrawList*  list = ImGui::GetWindowDrawList();
    Picture*     picture = row ? &m.pictures[key_of(*row)] : nullptr;
    if (picture && !picture->tile && !picture->requested) {
        picture->requested = true;
        m.thumbs.request(*row);
    }
    if (picture && picture->tile && atlas.texture != ImTextureID{}) {
        const u32 tile = atlas.tiles - kMaterialThumbnailTiles + *picture->tile;
        m.tile_used[*picture->tile] = m.frame;
        const f32 step = 1.f / static_cast<f32>(atlas.columns);
        const f32 u = static_cast<f32>(tile % atlas.columns) * step, v = static_cast<f32>(tile / atlas.columns) * step;
        list->AddImage(atlas.texture, at, {at.x + size, at.y + size}, {u, v}, {u + step, v + step});
    } else {
        list->AddRectFilled(at, {at.x + size, at.y + size}, ImGui::GetColorU32(ImGuiCol_FrameBg));
        if (picture && picture->missing != ui::MaterialThumbnails::Missing::None) {
            list->AddLine(at, {at.x + size, at.y + size}, ImGui::GetColorU32(ImGuiCol_Border));
        }
    }
    ImGui::Dummy({size, size});
    if (picture && !picture->tile && ImGui::IsItemHovered()) {
        switch (picture->missing) {
            case ui::MaterialThumbnails::Missing::None:       kit::SetTooltip("Drawing a preview..."); break;
            case ui::MaterialThumbnails::Missing::NoProp:     kit::SetTooltip("No preview: no prop in this level uses this material."); break;
            case ui::MaterialThumbnails::Missing::NotDrawn:   kit::SetTooltip("No preview: this level only draws this material far away (a distant detail level)."); break;
            case ui::MaterialThumbnails::Missing::Unrendered: kit::SetTooltip("No preview: the level could not be opened to draw it."); break;
        }
    }
}

void rebuild(Shell& s, MaterialUi& m, ActorId actor) {
    m.built_revision = s.content_revision;
    m.built_actor = actor;
    m.prop = s.controller.prop_material(actor);
}

std::string lower(std::string_view text) {
    std::string out(text);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

const ui::StockMaterial* family_of(const MaterialUi& m, const importers::ShadersetRow& row) {
    const auto f = std::find_if(m.families.begin(), m.families.end(), [&](const ui::StockMaterial& x) { return x.row == row; });
    return f == m.families.end() ? nullptr : &*f;
}

// Lit shaders read the level's baked light and shadows; unlit and glow shaders don't.
const char* light_tag(const ui::StockMaterial& family) { return family.glow ? "Glow" : family.lit ? "Lit" : "Unlit"; }

std::string shader_line(Shell& s, const MaterialUi& m, const importers::ShadersetRow& row) {
    const std::string_view name = s.session().names().lookup(row.shaderset);
    std::string text = "Shader: " + (name.empty() ? std::string("an unnamed game shader") : std::string(name));
    if (const u32 element = static_cast<u32>(row.element); element != 0) text += " #" + std::to_string(element);
    if (const ui::StockMaterial* family = family_of(m, row)) text += std::string(", ") + light_tag(*family) + ", " + ui::material_hint(*family);
    return text;
}

// "Field A lod 1, blue" is what the game draws of "Field A, blue" from further away; lod 0 is the near one.
bool say_from_afar(std::string& label) {
    const std::size_t at = label.rfind(" lod ");
    if (at == std::string::npos) return false;
    const std::size_t end = std::min(label.find_first_not_of("0123456789", at + 5), label.size());
    const std::string step = label.substr(at + 5, end - at - 5);
    if (step.empty() || (end < label.size() && label[end] != ',' && label[end] != ' ')) return false;
    label.erase(at, end - at);
    if (const std::size_t word = label.find(" lod "); word != std::string::npos) label.erase(word, 4);
    if (step == "0") return false;
    label += ", seen from afar " + step;
    return true;
}

LevelEntry level_entry(Shell& s, const MaterialUi& m, const ui::EditorController::LevelMaterial& material) {
    LevelEntry entry{.material = material};
    entry.named = !s.session().names().lookup(material.material).empty();
    entry.game_name = s.controller.material_display_name(material.material);
    entry.label = ui::plain_stored_name(entry.game_name, s.session().names());
    entry.search = lower(entry.label + " " + entry.game_name);
    entry.from_afar = say_from_afar(entry.label);
    if (const ui::StockMaterial* family = family_of(m, material.shader); family != nullptr && family->glow) entry.label += "   (glows)";
    return entry;
}

// What can be taken comes first, then what has a name.
void sort_entries(std::vector<LevelEntry>& entries) {
    std::ranges::sort(entries, {}, [](const LevelEntry& e) { return std::tuple<bool, bool, bool, bool, const std::string&>(!e.material.why_not.empty(), !e.named, e.material.movable_only, e.from_afar, e.search); });
}

// Every word of `query` (lower case), in any order.
bool has_words(std::string_view text, std::string_view query) {
    return std::ranges::all_of(std::views::split(query, ' '), [&](auto&& word) { return text.find(std::string_view(word.begin(), word.end())) != std::string_view::npos; });
}

// The swap picker's list and the imported model's stock looks, built once per level.
void build_level_lists(Shell& s, MaterialUi& m) {
    const std::string& level = s.session().settings().level_name;
    if (!s.session().is_open() || m.level_built == level) return;
    m.level_built = level;
    m.families.clear();
    m.names.clear();
    m.error.clear();
    Result<std::vector<ui::StockMaterial>> families = ui::stock_materials(
        s.controller.document(), [&s](u64 shaderset, std::vector<u8>& out) { return s.controller.shaderset_bytes(shaderset, out); });
    if (families.has_value()) {
        m.families = std::move(families.value());
        m.names = ui::material_names(m.families, s.session().names());
    } else if (!families.diagnostics().empty()) {
        m.error = families.diagnostics().front().message;
    }
    m.level.clear();
    for (const ui::EditorController::LevelMaterial& material : s.controller.level_materials()) m.level.push_back(level_entry(s, m, material));
    sort_entries(m.level);
}

using PanelMaterial = ui::EditorController::PanelMaterial;

// A texture tint being dragged: previewed as a transient BGRA8 chain, encoded in the base's format on release.
struct TintDrag {
    std::vector<ActorId>                  actors;   // whom "only the selected ones" meant when it began
    codecs::MaterialRef                   ref;
    codecs::EditScope                     scope{};
    ui::EditorController::TintTarget      target;
    u64                                   shown_key{};   // the map the batches sample now: the base, or its earlier tint
    importers::DecodedChain               chain;
    Rgb                                   linear{1.f, 1.f, 1.f};
    model::TintMode                       mode{model::TintMode::Multiply};
    model::HueShift                       hue{};
    bool                                  dirty{};
    std::chrono::steady_clock::time_point shown{};
};

struct TintJob {
    TintDrag                                drag;
    u64                                     generation{};   // of the map it was started in
    std::future<Result<model::TextureBody>> body;
};

// Replace and Reload decode and encode off the UI thread; the slot shows the elapsed time until it installs.
struct SlotJob {
    std::vector<ActorId>                                  actors;
    u64                                                   generation{};
    codecs::MaterialRef                                   ref;
    codecs::EditScope                                     scope{};
    Symbol64                                              input{};
    std::string                                           file_name;
    std::chrono::steady_clock::time_point                 started;
    std::future<Result<ui::EditorController::SlotImport>> result;
};

struct MapTexture {
    u64         key{};
    std::string label;
    std::string game_name;
    std::string search;   // both names, lower case
};

struct EditUi {
    std::vector<ActorId>              built_for;
    std::vector<PanelMaterial>        materials;
    std::vector<std::string>          material_names;                    // beside materials, once they are drawn
    std::vector<bakes::ColourSource>  sources;
    bool                              gesture{};
    std::optional<TintDrag>           tint;
    std::optional<TintJob>            job;
    std::map<std::pair<u64, u64>, model::TintMode> modes;   // (material, input) -> the mode the user picked
    std::map<std::pair<u64, u64>, model::HueShift> hues;    // (material, input) -> the hue range the user set
    std::optional<SlotJob>            slot_job;
    std::map<std::pair<u64, u64>, std::optional<ui::EditorController::MaterialSlot>> slots;   // (material, input)
    std::chrono::steady_clock::time_point slots_read{};
    std::vector<MapTexture>           map_choices;
    char                              map_filter[64]{};
    codecs::EditScope                 scope{codecs::EditScope::Everywhere};   // "Change applies to", until the selection changes
    std::vector<ui::EditorController::PropMaterialSlot> prop_slots;   // empty unless the selection draws one game model
    std::size_t                       model_users{};                     // props drawing that model
    std::vector<ui::MaterialSummary>  customs;                           // project_materials(), sorted by key
    u64                               customs_revision{~0ull};
    std::map<u64, SurfaceUi>          surfaces;                          // per custom key, for the selection
    NewMaterialUi                     dialog;
    std::size_t                       drop_slot{~std::size_t{0}};
    std::string                       drop_refusal;                      // a dropped material that does not fit
    std::map<std::pair<u64, bool>, ui::EditorController::ConvertChoice> convert_choices;   // (material, glow), per rebuild
    bool                              details{};                         // built for Details, where edits stay on the selection
    std::vector<std::vector<std::size_t>> drawn_by;                      // Details: beside built_for, into materials
    std::vector<std::vector<std::size_t>> far_by;                        // of those, the ones drawn from further away only
    std::vector<u64>                  shared_only;                       // can only change for every object at once
    int                               drawn_frame{};                     // the Materials window: when `surfaces` were last drawn
};

// Details > Look and the Materials window stand side by side, each with its own "Applies to", running edits and dialogs.
enum class Host : u8 { Details, Window };
Host g_host = Host::Details;
struct HostScope {
    explicit HostScope(Host host) : before(std::exchange(g_host, host)) {}
    ~HostScope() { g_host = before; }
    HostScope(const HostScope&) = delete;
    HostScope& operator=(const HostScope&) = delete;
    Host before;
};

bool shares_only(const EditUi& e, const PanelMaterial& pm) { return std::ranges::find(e.shared_only, pm.ref.stock) != e.shared_only.end(); }

// Everywhere when the selection is every user of the material: Only selected would change the same props. Details says
// so when a material it changes can't be split off; the window refuses instead (held_back).
codecs::EditScope scope_of(const EditUi& e, const PanelMaterial& pm) {
    const bool every_user = pm.selected_users >= pm.users || (g_host == Host::Details && shares_only(e, pm));
    return every_user ? codecs::EditScope::Everywhere : e.scope;
}

// "Only the selected ones" is on, and a change here would reach others all the same.
bool held_back(const EditUi& e, const PanelMaterial& pm) {
    return g_host == Host::Window && e.scope == codecs::EditScope::OnlySelected && pm.selected_users < pm.users && shares_only(e, pm);
}

EditUi& edit_ui() {
    static std::array<EditUi, 2> uis;
    return uis[static_cast<std::size_t>(g_host)];
}

void report(Shell& s, const Status& status) {
    for (const Diagnostic& d : status.diagnostics()) {
        const LogLevel level = log_level(d);
        log(s, level, d.message);
    }
}

f32 to_linear(f32 srgb) {
    const f32 c = std::clamp(srgb, 0.f, 1.f);
    return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
}

void note(const std::string& text) {
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    kit::TextWrapped(kit::format("%s", text.c_str()));
    ImGui::PopStyleColor();
}

// Every edit until the mouse is up and nothing is active is one undo entry, a picker popup's drag included.
void start_edit(Shell& s, EditUi& e) {
    if (e.gesture && s.controller.material_edit_open()) return;
    s.controller.begin_material_edit();
    e.gesture = true;
}

void show_texture_change(Shell& s) {
    if (s.renderer == nullptr) return;
    const model::SceneDelta changed{model::DeltaKind::ResourceChanged, {}, {}, {}};
    s.renderer->apply_deltas(std::span(&changed, 1), s.controller.document());
    redraw_viewport(s);
}

void preview_tint(Shell& s, TintDrag& drag) {
    ui::ViewportAssets* assets = viewport_assets();
    if (assets == nullptr) return;
    if (drag.mode == model::TintMode::Multiply && drag.linear == Rgb{1.f, 1.f, 1.f}) {
        assets->document_textures().clear_transient(Symbol64{drag.shown_key});
    } else if (Result<model::TextureBody> body = ui::transient_tint(drag.chain, drag.linear, drag.mode, drag.hue); body.has_value()) {
        assets->document_textures().set_transient(Symbol64{drag.shown_key}, std::move(body.value()));
    }
    drag.dirty = false;
    drag.shown = std::chrono::steady_clock::now();
    show_texture_change(s);
}

void clear_tint_preview(Shell& s, const TintDrag& drag) {
    if (ui::ViewportAssets* assets = viewport_assets()) assets->document_textures().clear_transient(Symbol64{drag.shown_key});
    show_texture_change(s);
}

// The user may have picked something else while the work behind `edit` ran.
void land(Shell& s, codecs::EditScope scope, std::span<const ActorId> actors, const std::function<Status()>& edit) {
    report(s, scope == codecs::EditScope::OnlySelected ? edit_for_objects(s.controller, actors, edit) : edit());
}

void install_tint(Shell& s, const TintDrag& drag, model::TextureBody body) {
    land(s, drag.scope, drag.actors,
         [&] { return s.controller.apply_texture_tint(drag.ref, drag.scope, drag.target, drag.linear, drag.mode, std::move(body), drag.hue); });
    clear_tint_preview(s, drag);
}

void finish_gesture(Shell& s, EditUi& e) {
    if (!e.gesture || ImGui::IsAnyItemActive() || ImGui::IsMouseDown(ImGuiMouseButton_Left)) return;
    s.controller.end_material_edit();
    e.gesture = false;
    if (!e.tint) return;
    TintDrag drag = std::move(*e.tint);
    e.tint.reset();
    if (drag.mode == model::TintMode::Multiply && drag.linear == Rgb{1.f, 1.f, 1.f}) {
        install_tint(s, drag, {});
        return;
    }
    // A BC7 encode at 2048 takes seconds: it runs off the frame and installs when it lands. `chain` is the base map,
    // so a hue shift never compounds on the slot's earlier tint.
    std::future<Result<model::TextureBody>> body =
        ui::app_async([chain = drag.chain, linear = drag.linear, mode = drag.mode, hue = drag.hue] {
            return importers::tint_texture(chain, chain.dxgi_format, linear, mode, hue);
        });
    e.job = TintJob{std::move(drag), s.controller.document_generation(), std::move(body)};
}

void poll_job(Shell& s, EditUi& e) {
    if (!e.job || s.controller.material_edit_open() || e.job->body.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    Result<model::TextureBody> body = e.job->body.get();
    const TintDrag drag = std::move(e.job->drag);
    const bool     same_map = e.job->generation == s.controller.document_generation();
    e.job.reset();
    if (!same_map) return;
    if (!body.has_value()) {
        report(s, Status(std::vector<Diagnostic>(body.diagnostics().begin(), body.diagnostics().end())));
        clear_tint_preview(s, drag);
        return;
    }
    install_tint(s, drag, std::move(body.value()));
}

std::string material_label(Shell& s, u64 key) { return s.controller.material_display_name(key); }
std::string plain_material_label(Shell& s, u64 key) {
    std::string label = ui::plain_stored_name(material_label(s, key), s.session().names());
    say_from_afar(label);
    return label;
}

// A copy of a game material is called after it, or after the object that wears it when the game's name isn't known.
std::string name_for_copy(Shell& s, u64 stock, ActorId wearer) {
    const model::Actor* actor = model::find_actor(s.controller.document(), wearer);
    const bool          named = !s.session().names().lookup(stock).empty();
    return ui::free_material_name(s.controller, named || actor == nullptr ? plain_material_label(s, stock) : ui::shown_object_name(*actor));
}

bool is_edited(const PanelMaterial& pm, Symbol64 name) {
    return std::any_of(pm.edited.begin(), pm.edited.end(), [&](const model::MaterialParam& p) { return p.name == name; });
}

int id_of(u64 key) { return static_cast<int>(key ^ (key >> 32)); }

void property_row(Shell& s, EditUi& e, const PanelMaterial& pm, const codecs::PropertyInfo& p) {
    ImGui::PushID(id_of(static_cast<u64>(p.name)));
    std::array<f32, 4> next = p.value;
    bool changed = false;
    switch (p.control) {
        case codecs::PropertyControl::Colour: {
            float srgb[3] = {to_srgb(p.value[0]), to_srgb(p.value[1]), to_srgb(p.value[2])};
            changed = kit::ColorEdit3(kit::label(p.label.c_str()), srgb, ImGuiColorEditFlags_Float);
            for (int k = 0; k < 3; ++k) next[k] = to_linear(srgb[k]);
            break;
        }
        case codecs::PropertyControl::Strength:
        case codecs::PropertyControl::Slider: {
            // Roughness shows as stored: the engine's sqrt roughness squares to the GGX alpha (ps_09), exactly as the
            // perceptual roughness of glTF and Blender does, so an import's 0.3 reads 0.3 here.
            float shown = p.value[0];
            const ImGuiSliderFlags flags = p.log_scale ? ImGuiSliderFlags_Logarithmic : ImGuiSliderFlags_None;
            changed = kit::SliderFloat(kit::label(p.label.c_str()), &shown, p.min, p.max, "%.3f", flags);
            next[0] = shown;
            if (shown > p.max) note("Above the game's own maximum, so it may look different in game.");
            break;
        }
        case codecs::PropertyControl::ColourGuess: {
            // HDR: the picker edits the hue and an intensity drag carries values above 1, unclamped.
            const std::string tooltip = p.hint + "\nField: " + p.raw_label;
            changed = ui::inspect::colour_edit(p.label, std::span<f32>(next.data(), p.count), ui::inspect::ColourSpace::Linear, true, tooltip) !=
                      ui::inspect::WidgetEdit::None;
            break;
        }
        case codecs::PropertyControl::Advanced:
            changed = kit::DragScalarN(kit::label(p.label.c_str()), ImGuiDataType_Float, next.data(), p.count, 0.01f);
            break;
        case codecs::PropertyControl::ReadOnly:
            kit::BeginDisabled(true, "why.material.value_fixed");
            kit::DragScalarN(kit::label(p.label.c_str()), ImGuiDataType_Float, next.data(), p.count, 0.01f);
            kit::EndDisabled();
            note(p.read_only_reason);
            break;
    }
    if (changed) {
        start_edit(s, e);
        report(s, s.controller.set_material_param(pm.ref, scope_of(e, pm), p.name, next));
    }
    if (is_edited(pm, p.name)) {
        ImGui::SameLine();
        if (kit::Button("Reset", kit::Kind::Secondary, kit::Size::Sm)) report(s, s.controller.reset_material_param(pm.ref, scope_of(e, pm), p.name));
    }
    ImGui::PopID();
}

// A Colors row's raw handle under Advanced, read-only: one edit path per handle.
void colour_mirror_row(const codecs::PropertyInfo& p) {
    ImGui::PushID(id_of(static_cast<u64>(p.name)));
    std::array<f32, 4> shown = p.value;
    kit::BeginDisabled(true, "why.material.value_fixed");
    kit::DragScalarN(kit::label(p.raw_label.c_str()), ImGuiDataType_Float, shown.data(), p.count, 0.01f);
    kit::EndDisabled();
    note("Edit it under Colours as \"" + p.label + "\".");
    ImGui::PopID();
}

const model::Resource* tinted_texture(Shell& s, const PanelMaterial& pm, Symbol64 input) {
    if (!pm.ref.document) return nullptr;
    const model::Resource* edit = model::find_resource(s.controller.document(), *pm.ref.document);
    const auto* body = edit ? std::get_if<model::MaterialEditBody>(&edit->body) : nullptr;
    if (body == nullptr) return nullptr;
    for (const model::TextureBinding& b : body->textures)
        if (b.input_name == input) return model::find_resource(s.controller.document(), b.texture);
    return nullptr;
}

std::optional<TintDrag> read_tint(Shell& s, EditUi& e, const PanelMaterial& pm, Symbol64 input, std::optional<model::TintMode> mode) {
    Result<ui::EditorController::TintTarget> target = s.controller.texture_tint_target(pm.ref, input);
    ui::ViewportAssets* assets = viewport_assets();
    if (!target.has_value()) {
        report(s, Status(std::vector<Diagnostic>(target.diagnostics().begin(), target.diagnostics().end())));
        return std::nullopt;
    }
    if (assets == nullptr) {
        log(s, LogLevel::Warning, "Open a level before tinting a texture.");
        return std::nullopt;
    }
    Result<importers::DecodedChain> chain = ui::decode_stock_texture(assets->textures(), Symbol64{target.value().base_texture});
    if (!chain.has_value()) {
        report(s, Status(std::vector<Diagnostic>(chain.diagnostics().begin(), chain.diagnostics().end())));
        return std::nullopt;
    }
    TintDrag drag;
    drag.actors = e.built_for;
    drag.ref = pm.ref;
    drag.scope = scope_of(e, pm);
    drag.target = target.value();
    const model::Resource* earlier = tinted_texture(s, pm, input);
    drag.shown_key = earlier != nullptr ? static_cast<u64>(earlier->name) : target.value().base_texture;
    drag.mode = mode.value_or(importers::default_tint_mode(chain.value()));
    drag.chain = std::move(chain.value());
    return drag;
}

void begin_tint(Shell& s, EditUi& e, const PanelMaterial& pm, Symbol64 input, std::optional<model::TintMode> mode) {
    e.tint = read_tint(s, e, pm, input, mode);
    if (e.tint) start_edit(s, e);
}

// A button on the row of the last one, or on the next row when it doesn't fit.
bool row_button(const char* text, kit::Size size = kit::Size::Md) {
    ImGui::SameLine();
    if (ImGui::GetContentRegionAvail().x < ImGui::CalcTextSize(text, nullptr, true).x + ImGui::GetStyle().FramePadding.x * 2.f) ImGui::NewLine();
    return kit::Button(ui::shown_text(text), kit::Kind::Secondary, size);
}

// A field's width that leaves room for its label in a narrow column.
float field_width(const char* label) {
    return std::min(px(220.f), ImGui::GetContentRegionAvail().x - ImGui::CalcTextSize(label).x - ImGui::GetStyle().ItemInnerSpacing.x);
}

// Route 2: a colour that recolours (or multiplies) the input's map, so the texture's pattern stays.
void tint_row(Shell& s, EditUi& e, const PanelMaterial& pm, const char* label, Symbol64 input) {
    ImGui::PushID(id_of(static_cast<u64>(input)));
    const auto current = std::find_if(pm.tints.begin(), pm.tints.end(), [&](const model::TextureTint& t) { return t.input == input; });
    const bool dragging = e.tint && e.tint->ref.stock == pm.ref.stock && e.tint->target.input == input;
    const Rgb linear = dragging ? e.tint->linear : current != pm.tints.end() ? current->tint : Rgb{1.f, 1.f, 1.f};
    float srgb[3] = {to_srgb(linear.r), to_srgb(linear.g), to_srgb(linear.b)};
    const bool busy = e.job.has_value();
    const std::pair<u64, u64> mode_key{pm.ref.stock, static_cast<u64>(input)};
    const auto picked = e.modes.find(mode_key);
    std::optional<model::TintMode> mode;
    if (picked != e.modes.end()) mode = picked->second;
    else if (current != pm.tints.end()) mode = current->mode;

    kit::BeginDisabled(busy || (e.tint.has_value() && !dragging), "why.material.tint_busy");
    const bool changed = kit::ColorEdit3(kit::gated_label(label), srgb, ImGuiColorEditFlags_Float);
    kit::EndDisabled();
    if (changed && !dragging) begin_tint(s, e, pm, input, mode);
    const model::TintMode shown_mode = dragging ? e.tint->mode : mode.value_or(model::TintMode::Recolour);
    int mode_index = shown_mode == model::TintMode::Recolour ? 0 : shown_mode == model::TintMode::Multiply ? 1 : 2;
    ImGui::SetNextItemWidth(field_width("How"));
    kit::BeginDisabled(busy || e.tint.has_value(), "why.material.tint_busy");
    static const ui::UserText kModes[] = {"Recolour (keeps the shading)", "Multiply (darkens strong colours)",
                                          "Hue shift (moves one colour range)"};
    if (kit::Combo(kit::label("How"), &mode_index, kModes)) {
        e.modes[mode_key] = mode_index == 0 ? model::TintMode::Recolour : mode_index == 1 ? model::TintMode::Multiply : model::TintMode::HueShift;
    }
    if (ImGui::IsItemHovered()) kit::SetTooltip("How the colour above goes onto the texture.");
    kit::EndDisabled();
    // Hue shift: the colour above is the new hue; these pick the hues that move. Lo above hi wraps through red.
    bool hue_moved = false;
    model::HueShift hue = dragging ? e.tint->hue
                        : e.hues.contains(mode_key) ? e.hues[mode_key]
                        : current != pm.tints.end() && current->mode == model::TintMode::HueShift ? current->hue
                                                                                                    : model::HueShift{200.f, 250.f, 0.f, 1.f, 15.f};
    if (shown_mode == model::TintMode::HueShift) {
        kit::BeginDisabled(busy || (e.tint.has_value() && !dragging), "why.material.tint_busy");
        ImGui::SetNextItemWidth(field_width("Hues that move"));
        hue_moved |= kit::DragFloat2(kit::label("Hues that move"), &hue.from_lo, 1.f, 0.f, 359.f, "%.0f deg", ImGuiSliderFlags_AlwaysClamp);
        ImGui::SetNextItemWidth(field_width("Hues that move"));
        hue_moved |= kit::DragFloat(kit::label("Feather"), &hue.feather, 0.5f, 0.f, 180.f, "%.0f deg", ImGuiSliderFlags_AlwaysClamp);
        ImGui::SetNextItemWidth(field_width("Hues that move"));
        hue_moved |= kit::DragFloat(kit::label("Saturation"), &hue.sat_scale, 0.01f, 0.f, 4.f, "x%.2f", ImGuiSliderFlags_AlwaysClamp);
        kit::EndDisabled();
        if (hue_moved) e.hues[mode_key] = hue;
        if (hue_moved && !dragging && !e.tint) begin_tint(s, e, pm, input, model::TintMode::HueShift);
    }
    if ((changed || hue_moved) && e.tint && e.tint->ref.stock == pm.ref.stock && e.tint->target.input == input) {
        e.tint->linear = Rgb{to_linear(srgb[0]), to_linear(srgb[1]), to_linear(srgb[2])};
        if (e.tint->mode == model::TintMode::HueShift) {
            e.tint->hue    = hue;
            e.tint->hue.to = importers::hue_degrees(Rgb{srgb[0], srgb[1], srgb[2]});
        }
        e.tint->dirty = true;
    }
    if (current != pm.tints.end() && !busy) {
        ImGui::SameLine();
        if (kit::Button("Reset", kit::Kind::Secondary, kit::Size::Sm)) {
            Result<ui::EditorController::TintTarget> target = s.controller.texture_tint_target(pm.ref, input);
            if (target.has_value()) {
                report(s, s.controller.apply_texture_tint(pm.ref, scope_of(e, pm), target.value(), Rgb{1.f, 1.f, 1.f},
                                                          model::TintMode::Multiply, {}));
            } else {
                report(s, Status(std::vector<Diagnostic>(target.diagnostics().begin(), target.diagnostics().end())));
            }
        }
    }
    if (busy && e.job->drag.ref.stock == pm.ref.stock && e.job->drag.target.input == input) note("Encoding the tinted texture...");
    if (const model::Resource* texture = tinted_texture(s, pm, input)) {
        const auto* body = std::get_if<model::TextureBody>(&texture->body);
        if (body != nullptr && !body->mips.empty() && std::max(body->mips.back().width, body->mips.back().height) > 2048) {
            note("The tinted copy uses " + std::to_string(importers::resident_bytes(*body) >> 20) + " MB of video memory.");
        }
    }
    ImGui::PopID();
}

// The light the material casts in bakes, apart from the glow drawn on it.
void bake_light_row(Shell& s, EditUi& e, const PanelMaterial& pm) {
    const std::optional<f32> set = s.controller.bake_light_output(pm.ref);
    float shown = set.value_or(1.f);
    if (kit::SliderFloat(kit::label("Light it gives off"), &shown, 0.f, 50.f, "x%.2f", ImGuiSliderFlags_Logarithmic))
        report(s, s.controller.set_bake_light_output(pm.ref, scope_of(e, pm), std::max(shown, 0.f)));
    if (set) {
        ImGui::SameLine();
        if (kit::Button("Reset##bake_light", kit::Kind::Secondary, kit::Size::Sm)) report(s, s.controller.set_bake_light_output(pm.ref, scope_of(e, pm), std::nullopt));
    }
    note("How much it lights up what is around it once the lighting is finished. How bright it looks itself stays the same.");
}

// Whether the material can be made colourable, worked out once per rebuild.
const ui::EditorController::ConvertChoice& convert_choice_of(Shell& s, EditUi& e, const PanelMaterial& pm, bool glow) {
    auto cached = e.convert_choices.find({pm.ref.stock, glow});
    if (cached == e.convert_choices.end()) cached = e.convert_choices.emplace(std::pair{pm.ref.stock, glow}, s.controller.convert_choice(pm, glow)).first;
    return cached->second;
}

// The Colour or Glow colour control when the material has no tint handle for it (§6.1 routes 2 to 4).
void routed_colour(Shell& s, EditUi& e, const PanelMaterial& pm, const char* label, const codecs::RouteChoice& route, bool glow) {
    switch (route.route) {
        case codecs::Route::Handle: return;   // drawn with the material's other properties
        case codecs::Route::TextureTint:
            tint_row(s, e, pm, label, route.handle_or_input);
            note("This material has no colour setting of its own, so this tints its texture.");
            return;
        case codecs::Route::ColourSource:
            kit::TextUnformatted(kit::text(label));
            note("This colour comes from the prop itself (its team or its own tint), so change it under \"Tint of the object\" above.");
            return;
        case codecs::Route::Convert: {
            kit::TextUnformatted(kit::text(label));
            using Offer = ui::EditorController::ConvertOffer;
            const ui::EditorController::ConvertChoice& choice = convert_choice_of(s, e, pm, glow);
            if (choice.offer == Offer::Refused) {
                note(choice.sentence.empty() ? "This material can't be made colourable." : choice.sentence);
                return;
            }
            note(glow ? "This material can't glow in a colour yet."
                      : "This material has no colour to change yet.");
            const bool lossy = choice.offer != Offer::Lossless;
            if (lossy) note(choice.sentence);
            const std::string popup = std::string(glow ? "Let it glow##" : "Make it colourable##") + label;
            const char* button = lossy ? (glow ? "Let it glow anyway..." : "Make it colourable anyway...") : (glow ? "Let it glow..." : "Make it colourable...");
            // The game's table says which shader draws a material, so this can't be done for some of its objects.
            kit::BeginDisabled(scope_of(e, pm) == codecs::EditScope::OnlySelected, "why.material.convert_all");
            if (kit::Button(ui::shown_text(button))) ImGui::OpenPopup(popup.c_str());
            kit::EndDisabled();
            ECHO_TEST_OPEN(popup.c_str());
            if (kit::BeginPopupModal(kit::label(popup.c_str()), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
                if (lossy) {
                    kit::TextWrapped(kit::format("This changes all %zu objects with this material. %s Undo takes it back.", pm.users,
                                       choice.sentence.c_str()));
                } else {
                    kit::TextWrapped(kit::format("This changes all %zu objects with this material. Undo takes it back.", pm.users));
                }
                if (kit::Button(ui::shown_text("Change them"))) {
                    report(s, s.controller.convert_material_to_standard(s.controller.selection().actors(), pm.ref, scope_of(e, pm), glow,
                                                                        lossy));
                    ImGui::CloseCurrentPopup();
                }
                ImGui::SameLine();
                if (kit::Button("Cancel")) ImGui::CloseCurrentPopup();
                ImGui::EndPopup();
            }
            return;
        }
        case codecs::Route::None:
            kit::TextUnformatted(kit::text(label));
            note(route.why.empty() ? "This colour can't be changed on this material." : route.why);
            return;
    }
}

const char* role_name(codecs::InputRole role) {
    switch (role) {
        case codecs::InputRole::Albedo:   return "Colour map";
        case codecs::InputRole::Emissive: return "Glow map";
        case codecs::InputRole::Normal:   return "Bump map";
        case codecs::InputRole::Surface:  return "Surface map";
        case codecs::InputRole::Opacity:  return "See-through map";
        case codecs::InputRole::Unknown:  break;
    }
    return "Other map";
}

std::string texture_label(Shell& s, u64 key) {
    const std::string_view name = s.session().names().lookup(key);
    if (!name.empty()) return std::string(name);
    return kit::IdName(key);
}

fs::path pick_png_file(const std::string& suggested) {
    std::wstring buffer = fs::path(std::u8string(suggested.begin(), suggested.end())).wstring() + L".png";
    for (wchar_t& c : buffer)
        if (c == L'/' || c == L'\\' || c == L':') c = L'_';
    buffer.resize(MAX_PATH);
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof ofn;
    ofn.hwndOwner = GetActiveWindow();
    ofn.lpstrFilter = L"PNG image (*.png)\0*.png\0";
    ofn.lpstrFile = buffer.data();
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrDefExt = L"png";
    ofn.Flags = OFN_NOCHANGEDIR | OFN_OVERWRITEPROMPT;
    return GetSaveFileNameW(&ofn) ? fs::path(buffer.c_str()) : fs::path{};
}

const ui::EditorController::MaterialSlot* slot_of(Shell& s, EditUi& e, const PanelMaterial& pm, Symbol64 input) {
    const auto now = std::chrono::steady_clock::now();
    // A file changing on disk moves no revision, so Reload's state is re-read once a second.
    if (now - e.slots_read >= std::chrono::seconds(1)) {
        e.slots.clear();
        e.slots_read = now;
    }
    const std::pair<u64, u64> key{pm.ref.stock, static_cast<u64>(input)};
    auto at = e.slots.find(key);
    if (at == e.slots.end()) {
        Result<ui::EditorController::MaterialSlot> slot = s.controller.material_slot(pm.ref, input);
        at = e.slots.emplace(key, slot.has_value() ? std::optional(std::move(slot.value())) : std::nullopt).first;
    }
    return at->second ? &*at->second : nullptr;
}

void start_import(Shell& s, EditUi& e, const codecs::MaterialRef& ref, codecs::EditScope scope, const ui::EditorController::MaterialSlot& slot,
                  fs::path file) {
    if (file.empty()) return;
    const std::u8string name = file.filename().u8string();
    SlotJob job{e.built_for, s.controller.document_generation(), ref, scope, slot.input, std::string(name.begin(), name.end()), std::chrono::steady_clock::now(), {}};
    job.result = ui::app_async([file = std::move(file), format = slot.import_format, role = slot.role, census = slot.census] {
        return ui::EditorController::import_slot_file(file, format, role, census);
    });
    e.slot_job = std::move(job);
    log(s, LogLevel::Info, "Importing " + e.slot_job->file_name + "...");
}

void start_slot_import(Shell& s, EditUi& e, const PanelMaterial& pm, const ui::EditorController::MaterialSlot& slot, fs::path file) {
    start_import(s, e, pm.ref, scope_of(e, pm), slot, std::move(file));
}

void poll_slot_job(Shell& s, EditUi& e) {
    if (!e.slot_job || s.controller.material_edit_open()) return;
    if (e.slot_job->result.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    SlotJob job = std::move(*e.slot_job);
    e.slot_job.reset();
    Result<ui::EditorController::SlotImport> imported = job.result.get();
    if (!imported.has_value()) {
        report(s, Status(std::vector<Diagnostic>(imported.diagnostics().begin(), imported.diagnostics().end())));
        return;
    }
    if (job.generation != s.controller.document_generation()) return;   // another map is open
    for (const Diagnostic& d : imported.value().texture.notes) log(s, LogLevel::Info, d.message);
    land(s, job.scope, job.actors, [&] {
        const Status installed = s.controller.replace_material_texture(job.ref, job.scope, job.input, std::move(imported.value()));
        if (installed.ok()) log(s, LogLevel::Info, "Imported " + job.file_name + ".");
        return installed;
    });
    e.slots.clear();
}

void save_slot_png(Shell& s, const codecs::MaterialRef& ref, const ui::EditorController::MaterialSlot& slot) {
    Result<std::vector<u8>> png = s.controller.material_slot_png(ref, slot.input);
    if (!png.has_value()) {
        report(s, Status(std::vector<Diagnostic>(png.diagnostics().begin(), png.diagnostics().end())));
        return;
    }
    const fs::path file = pick_png_file(texture_label(s, slot.texture));
    if (file.empty()) return;
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(png.value().data()), static_cast<std::streamsize>(png.value().size()));
    if (!out.flush()) {
        log(s, LogLevel::Error, "The PNG could not be written to " + echo::path_utf8(file) + ". Check that the folder is writable.");
        return;
    }
    log(s, LogLevel::Info, "Saved " + echo::path_utf8(file) + ". Edit it, then Replace the slot with it, or Reload once it is the slot's file.");
}

// By name. Different textures of one name are numbered.
std::vector<MapTexture> map_textures(Shell& s, codecs::InputRole role) {
    std::vector<MapTexture> out;
    for (const u64 key : s.controller.map_textures(role)) {
        std::string game_name = texture_label(s, key);
        std::string label = ui::plain_stored_name(game_name, s.session().names());
        out.push_back({key, std::move(label), std::move(game_name), {}});
    }
    std::ranges::sort(out, [](const MapTexture& a, const MapTexture& b) {
        if (a.label != b.label) return ui::natural_less(a.label, b.label) || (!ui::natural_less(b.label, a.label) && a.label < b.label);
        return a.game_name < b.game_name;
    });
    std::string name;
    int         number = 0;
    for (MapTexture& t : out) {
        number = t.label == name ? number + 1 : 1;
        name = t.label;
        if (number > 1) t.label += " (" + std::to_string(number) + ")";
        t.search = lower(t.label + " " + t.game_name);
    }
    return out;
}

void map_texture_menu(Shell& s, EditUi& e, const PanelMaterial& pm, const ui::EditorController::MaterialSlot& slot) {
    if (row_button("Use a texture from this map...", kit::Size::Sm)) {
        e.map_choices = map_textures(s, slot.role);
        e.map_filter[0] = '\0';
        ImGui::OpenPopup("map textures");
    }
    if (!ImGui::BeginPopup("map textures")) return;
    if (e.map_choices.empty()) {
        note("No material in this map binds a texture of this kind.");
        ImGui::EndPopup();
        return;
    }
    if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
    ImGui::SetNextItemWidth(px(360.f));
    kit::InputTextWithHint(kit::label("##find_texture"), ICON_LC_SEARCH "  Search by name", e.map_filter, sizeof e.map_filter);
    const std::string needle = lower(e.map_filter);
    std::vector<const MapTexture*> shown;
    for (const MapTexture& t : e.map_choices)
        if (has_words(t.search, needle)) shown.push_back(&t);

    MaterialUi& pictures = material_ui();
    pictures.frame = static_cast<u64>(ImGui::GetFrameCount());
    const float swatch = px(40.f);
    ImGui::BeginChild("##map_textures", {px(360.f), px(320.f)}, ImGuiChildFlags_Borders);
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(shown.size()));
    while (clipper.Step()) {
        for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
            const MapTexture& t = *shown[static_cast<std::size_t>(row)];
            const bool        current = slot.texture == t.key;
            ImGui::PushID(id_of(t.key));
            draw_texture_picture(s, pictures, t.key, swatch);
            ImGui::SameLine();
            ImGui::PushStyleVar(ImGuiStyleVar_SelectableTextAlign, {0.f, 0.5f});
            const bool picked = kit::Selectable(kit::label(t.label.c_str()), current, 0, {0.f, swatch});
            ImGui::PopStyleVar();
            if (ImGui::IsItemHovered()) kit::SetTooltip(kit::format("%s", t.game_name.c_str()));
            if (picked) ImGui::CloseCurrentPopup();
            if (picked && !current) {
                report(s, s.controller.use_map_texture(pm.ref, scope_of(e, pm), slot.input, t.key));
                e.slots_read = {};   // read again in the next frame: `slot` is one of them
            }
            ImGui::PopID();
        }
    }
    if (shown.empty()) kit::TextDisabled("No texture matches.");
    ImGui::EndChild();
    ImGui::EndPopup();
}

const char* source_sentence(ui::SourceState state) {
    switch (state) {
        case ui::SourceState::Changed:    return "The file changed since it was imported.";
        case ui::SourceState::Missing:    return "The file it was imported from is gone.";
        case ui::SourceState::NotCurrent: return "The slot holds an earlier import of the file (an undo); Reload reads it again.";
        default:                          return nullptr;
    }
}

// One row per overridable input: what it samples, then Replace, Save as PNG, Use a texture from this map, Reload, Reset.
void slot_row(Shell& s, EditUi& e, const PanelMaterial& pm, const codecs::ShaderInputInfo& in, bool routed) {
    using Kind = ui::EditorController::SlotKind;
    const ui::EditorController::MaterialSlot* slot = slot_of(s, e, pm, in.name);
    const char* role = role_name(in.role);
    const bool tintable = in.role == codecs::InputRole::Albedo || in.role == codecs::InputRole::Emissive;
    if (slot == nullptr) {
        kit::TextUnformatted(kit::text(role));
        note("This slot can't be read here.");
        return;
    }
    if (slot->texture != 0) {
        draw_texture_picture(s, material_ui(), slot->texture, px(72.f));
        ImGui::SameLine();
    }
    ImGui::BeginGroup();
    if (routed) {
        kit::TextUnformatted(kit::text(role));
        note(slot->kind == Kind::Stock || slot->kind == Kind::Tinted ? "Tinted by the colour above."
                                                                     : "Uses another texture, so the colour above can't tint it. Reset the slot to tint again.");
    } else if (tintable && (slot->kind == Kind::Stock || slot->kind == Kind::Tinted)) {
        tint_row(s, e, pm, role, in.name);
    } else {
        kit::TextUnformatted(kit::text(role));
    }
    switch (slot->kind) {
        case Kind::Stock:      note(slot->texture ? "The game's map: " + texture_label(s, slot->texture) + "." : "No map."); break;
        case Kind::Tinted:     break;
        case Kind::MapTexture: note("This map's texture " + texture_label(s, slot->texture) + "."); break;
        case Kind::Imported: {
            const std::u8string file = slot->source ? slot->source->named_file().filename().u8string() : std::u8string();
            note(slot->source ? "Imported from " + std::string(file.begin(), file.end()) + "." : "Imported; where from was not recorded.");
            if (slot->source && slot->source->file.empty()) note("You have not chosen that file on this PC, so it was not read. Replace picks it.");
            else if (const char* sentence = source_sentence(slot->source_state)) note(sentence);
            break;
        }
    }
    const bool importing = e.slot_job && e.slot_job->ref.stock == pm.ref.stock && e.slot_job->input == in.name;
    if (importing) {
        const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - e.slot_job->started).count();
        note("Importing " + e.slot_job->file_name + "... " + std::to_string(seconds) + " s");
    }
    if (!slot->why.empty()) {
        note(slot->why);
        if (slot->texture != 0 && kit::Button("Save as PNG...", kit::Kind::Secondary, kit::Size::Sm)) save_slot_png(s, pm.ref, *slot);
    } else {
        kit::BeginDisabled(e.slot_job.has_value() || e.tint.has_value() || e.job.has_value(), "why.material.slot_busy");
        if (kit::Button("Replace...", kit::Kind::Secondary, kit::Size::Sm)) start_slot_import(s, e, pm, *slot, pick_image_file());
        kit::EndDisabled();
        if (slot->texture != 0 && row_button("Save as PNG...", kit::Size::Sm)) save_slot_png(s, pm.ref, *slot);
        kit::BeginDisabled(e.slot_job.has_value() || e.tint.has_value() || e.job.has_value(), "why.material.slot_busy");
        map_texture_menu(s, e, pm, *slot);
        if (slot->kind == Kind::Imported && slot->source && !slot->source->file.empty()) {
            if (row_button("Reload", kit::Size::Sm)) start_slot_import(s, e, pm, *slot, slot->source->file);
        }
        if (slot->kind == Kind::Imported || slot->kind == Kind::MapTexture) {
            if (row_button("Reset", kit::Size::Sm)) {
                report(s, s.controller.reset_material_texture(pm.ref, scope_of(e, pm), in.name));
                e.slots_read = {};   // `slot` is still needed below
            }
        }
        kit::EndDisabled();
    }
    if (slot->kind == Kind::Imported && slot->document) {
        const model::Resource* texture = model::find_resource(s.controller.document(), *slot->document);
        const auto* body = texture ? std::get_if<model::TextureBody>(&texture->body) : nullptr;
        if (body != nullptr && !body->mips.empty() && std::max(body->mips.back().width, body->mips.back().height) > 2048) {
            note("It uses " + std::to_string(importers::resident_bytes(*body) >> 20) + " MB of video memory.");
        }
    }
    ImGui::EndGroup();
}

void texture_slots(Shell& s, EditUi& e, const PanelMaterial& pm) {
    for (const codecs::ShaderInputInfo& in : pm.inputs) {
        if (!in.overridable) continue;
        ImGui::PushID(id_of(static_cast<u64>(in.name)));
        const bool routed = (pm.routes.colour.route == codecs::Route::TextureTint && pm.routes.colour.handle_or_input == in.name)
                            || (pm.routes.glow_colour.route == codecs::Route::TextureTint && pm.routes.glow_colour.handle_or_input == in.name);
        slot_row(s, e, pm, in, routed);
        ImGui::Separator();
        ImGui::PopID();
    }
    const auto fixed = std::ranges::count(pm.inputs, false, &codecs::ShaderInputInfo::overridable);
    if (fixed == 0) return;
    const std::string line = fixed == 1 ? "1 map is fixed by the shader" : std::to_string(fixed) + " maps are fixed by the shader";
    if (!kit::TreeNodeEx(kit::label((line + "###fixed_maps").c_str()), ImGuiTreeNodeFlags_None)) return;
    note("The game sets these itself, so they can't be changed here.");
    for (const codecs::ShaderInputInfo& in : pm.inputs) {
        if (!in.overridable) kit::BulletText(kit::text(role_name(in.role)));
    }
    ImGui::TreePop();
}

// The one roughness value of a material, which Details shows as Shine.
bool is_roughness(const codecs::PropertyInfo& p) { return p.control == codecs::PropertyControl::Slider && p.label == "Roughness"; }

void value_rows(Shell& s, EditUi& e, const PanelMaterial& pm) {
    if (pm.dynamic) note("The game refreshes this material's values while it runs, so an edit may not show in game.");
    routed_colour(s, e, pm, "Colour", pm.routes.colour, false);
    using Control = codecs::PropertyControl;
    const auto in_advanced = [](Control c) { return c == Control::Advanced || c == Control::ReadOnly; };
    for (const codecs::PropertyInfo& p : pm.properties) {
        if (!in_advanced(p.control) && p.control != Control::ColourGuess) property_row(s, e, pm, p);
    }
    routed_colour(s, e, pm, "Glow colour", pm.routes.glow_colour, true);
    if (pm.routes.glow_strength.route == codecs::Route::None) {
        kit::TextUnformatted("Glow strength");
        note(pm.routes.glow_strength.why.empty() ? "This material can't glow." : pm.routes.glow_strength.why);
    }
    bake_light_row(s, e, pm);
    const bool has_colours = std::any_of(pm.properties.begin(), pm.properties.end(), [](const codecs::PropertyInfo& p) { return p.control == Control::ColourGuess; });
    if (has_colours && kit::TreeNodeEx(kit::label("Colours"), ImGuiTreeNodeFlags_DefaultOpen)) {
        note("Colours this look uses. Most have no name in the game files, so the labels are best guesses.");
        for (const codecs::PropertyInfo& p : pm.properties) {
            if (p.control == Control::ColourGuess) property_row(s, e, pm, p);
        }
        ImGui::TreePop();
    }
    // Closed where several materials stand under each other: they are long, and the next one would be far down.
    if (kit::TreeNodeEx(kit::label("Raw shader values"), e.materials.size() > 1 ? ImGuiTreeNodeFlags_None : ImGuiTreeNodeFlags_DefaultOpen)) {
        for (const codecs::PropertyInfo& p : pm.properties) {
            if (in_advanced(p.control)) property_row(s, e, pm, p);
            else if (p.control == Control::ColourGuess) colour_mirror_row(p);
        }
        ImGui::TreePop();
    }
}

constexpr float kTwoColumns = 600.f;   // from this width a slot shows its textures beside its values

// Everything one game material holds.
void material_rows(Shell& s, EditUi& e, const PanelMaterial& pm) {
    // By position, not key: an Only-selected edit swaps the stock key for the props' copy mid-drag.
    ImGui::PushID(static_cast<int>(&pm - e.materials.data()));
    const bool held = held_back(e, pm);
    if (held) {
        note(std::to_string(pm.users - pm.selected_users) + " other objects use this material and it can't be split off for the selected ones. " +
             "Choose \"Every object that shares it\" above to change it for all of them.");
    }
    kit::BeginDisabled(held, "why.material.shared_only");
    if (!pm.locked.empty()) {
        kit::TextWrapped(kit::format(ICON_LC_TRIANGLE_ALERT "  %s", pm.locked.c_str()));
    } else if (ImGui::GetContentRegionAvail().x >= px(kTwoColumns) &&
               ImGui::BeginTable("beside", 2, ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_BordersInnerV)) {
        ImGui::TableNextColumn();
        ImGui::PushItemWidth(ImGui::GetContentRegionAvail().x * 0.5f);
        value_rows(s, e, pm);
        ImGui::PopItemWidth();
        ImGui::TableNextColumn();
        ImGui::PushItemWidth(ImGui::GetContentRegionAvail().x * 0.5f);
        texture_slots(s, e, pm);
        ImGui::PopItemWidth();
        ImGui::EndTable();
    } else {
        ImGui::PushItemWidth(ImGui::GetContentRegionAvail().x * 0.5f);
        // The values can fill several pages, so a picture is not looked for below them.
        kit::SubHeading("Textures");
        texture_slots(s, e, pm);
        kit::SubHeading("Values");
        value_rows(s, e, pm);
        ImGui::PopItemWidth();
    }
    if (pm.ref.document && kit::Button("Reset material")) report(s, s.controller.reset_material(pm.ref, scope_of(e, pm)));
    kit::EndDisabled();
    ImGui::PopID();
}

bool source_editable(const bakes::ColourSource& source, bool script_drives) {
    switch (source.kind) {
        case bakes::ColourSourceKind::ScriptTeam:     return source.script_var.has_value();
        case bakes::ColourSourceKind::InstanceColour: return !script_drives;
        case bakes::ColourSourceKind::VertexColour:   return true;
        default:                                      return false;
    }
}

// The prop's own colour sources (§6.0): a team script's REAL4 or the prop's tint, never the shared material.
void prop_colours(Shell& s, EditUi& e, std::span<const ActorId> selected) {
    const auto driving = std::find_if(e.sources.begin(), e.sources.end(), [](const bakes::ColourSource& c) { return c.drives; });
    const bool script_drives = driving != e.sources.end() && driving->kind == bakes::ColourSourceKind::ScriptTeam;
    bool any = false;
    for (std::size_t i = 0; i < e.sources.size(); ++i) {
        const bakes::ColourSource& source = e.sources[i];
        if (!source_editable(source, script_drives)) continue;
        if (!any) kit::SubHeading("Tint of the object");
        any = true;
        ImGui::PushID(static_cast<int>(i));
        // The Look card's swatch and write: what is shown is what a pick of the same colour stores.
        const std::array<f32, 3> shown = bakes::picker_colour(source);
        float srgb[3] = {shown[0], shown[1], shown[2]};
        if (kit::ColorEdit3(kit::label(source.label.c_str()), srgb, ImGuiColorEditFlags_Float)) {
            start_edit(s, e);
            report(s, s.controller.set_colour_source(selected, source, {srgb[0], srgb[1], srgb[2], 1.f}));
        }
        if (!source.note.empty()) note(source.note);
        if (source.kind == bakes::ColourSourceKind::InstanceColour) note("The materials below keep their own colours.");
        ImGui::PopID();
    }
    if (script_drives) note("The team script sets this prop's colour, so its own tint does not show.");
}

// The model an object's slots are read from: the first it lists, a static row's before any other.
std::optional<u64> model_of(const codecs::RestModels& rest, const model::Actor& actor) {
    const std::vector<importers::DrawnModel> drawn = importers::listed_models(rest, actor);
    return drawn.empty() ? std::nullopt : std::optional<u64>(drawn.front().asset);
}

std::optional<u64> model_of(const codecs::RestModels& rest, const model::Document& doc, ActorId id) {
    const model::Actor* actor = model::find_actor(doc, id);
    return actor != nullptr ? model_of(rest, *actor) : std::nullopt;
}

std::size_t objects_of_model(const codecs::RestModels& rest, const model::Document& doc, u64 model) {
    return static_cast<std::size_t>(std::ranges::count_if(doc.actors, [&](const model::Actor& a) { return model_of(rest, a) == model; }));
}

// What the selected objects draw, read once for Details and the Materials window together.
struct Drawn {
    std::array<u64, 2>                                  read_at{~u64{0}, ~u64{0}};   // the map and its last edit that counts
    std::vector<ActorId>                                actors;
    ui::EditorController::PanelMaterialsByActor         materials;
    std::vector<bakes::ColourSource>                    sources;
    std::vector<ui::EditorController::PropMaterialSlot> slots;   // empty unless they draw one model
    std::size_t                                         model_users{};
};

// Thousands of objects draw hundreds of materials, more than a frame can read from the disk. False while a worker reads them.
bool material_files_read(Shell& s, std::span<const ActorId> selected) {
    using Files = ui::EditorController::MaterialFiles;
    struct Job {
        std::vector<ActorId> actors;
        std::future<Files>   files;
    };
    constexpr std::size_t     kReadAtOnce = 8;   // so few take less time than a frame has
    static std::optional<Job> job;
    if (job) {
        if (job->files.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return false;
        s.controller.keep_material_files(job->files.get());
        const bool wanted = std::ranges::equal(selected, job->actors);
        job.reset();
        if (wanted) return true;   // not asked again: a file that can't be read would start this over and over
    }
    Files unread = s.controller.unread_material_files(selected);
    if (unread.files.size() <= kReadAtOnce) return true;
    job.emplace(Job{{selected.begin(), selected.end()}, ui::app_async(&ui::EditorController::read_material_files, std::move(unread))});
    return false;
}

// Null while their files are being read.
const Drawn* read_drawn(Shell& s, std::span<const ActorId> selected) {
    static Drawn d;
    // Where one object stands can change its colour: a ring takes that of the launch tube around it.
    const u64                edit = selected.size() == 1 ? s.controller.edit_revision() : s.controller.looks_revision();
    const std::array<u64, 2> now{s.controller.document_generation(), edit};
    if (d.read_at == now && std::ranges::equal(selected, d.actors)) return &d;
    if (!material_files_read(s, selected)) return nullptr;
    d = Drawn{.read_at = now, .actors{selected.begin(), selected.end()}, .materials = s.controller.panel_materials_by_actor(selected)};
    if (selected.empty()) return &d;
    d.sources = bakes::colour_sources(s.session().document(), selected.front(),
                                      [&s](u64 shaderset, std::vector<u8>& out) { return s.controller.shaderset_bytes(shaderset, out); });
    const model::Document&   doc = s.controller.document();
    const codecs::RestModels rest(doc);
    const std::optional<u64> drawn = model_of(rest, doc, selected.front());
    if (!drawn || !std::ranges::all_of(selected, [&](ActorId id) { return model_of(rest, doc, id) == drawn; })) return &d;
    d.slots = s.controller.prop_material_slots(selected.front());
    d.model_users = objects_of_model(rest, doc, *drawn);
    return &d;
}

// False while the files of so many objects are still being read: `e` is empty until then.
bool rebuild_edits(Shell& s, EditUi& e, std::span<const ActorId> selected) {
    e.built_for.assign(selected.begin(), selected.end());
    static const Drawn nothing;
    const Drawn*       read = read_drawn(s, selected);
    const Drawn&       drawn = read != nullptr ? *read : nothing;
    // The frames of a value's drag read the same materials again: which maps they have stays.
    const bool same_maps = s.controller.material_edit_open() && std::ranges::equal(e.materials, drawn.materials.materials, {}, [](const PanelMaterial& p) { return p.ref.stock; },
                                                                                   [](const PanelMaterial& p) { return p.ref.stock; });
    e.materials = drawn.materials.materials;
    e.material_names.clear();
    e.drawn_by = drawn.materials.of_actor;
    e.far_by = drawn.materials.far_of_actor;
    e.sources = drawn.sources;
    e.prop_slots = drawn.slots;
    e.model_users = drawn.model_users;
    e.shared_only.clear();
    if (!same_maps) e.slots.clear();
    e.convert_choices.clear();
    return read != nullptr;
}

// The swap picker's searchable list, inside an open popup. Returns the entry picked, if it differs from `current`.
// Filtering runs when the text or the list changes, not per frame; rows are clipped. A row with a reason it can't be
// taken is shown dimmed with that reason. `hovered` gets the row under the mouse. `pictures` come first in the list; a
// clicked one goes to `picked_picture`.
const LevelEntry* pick_level_material(Shell& s, MaterialUi& m, std::span<const LevelEntry> entries, u64 current,
                                      const LevelEntry** hovered = nullptr, std::span<const PictureSource> pictures = {},
                                      const PictureSource** picked_picture = nullptr) {
    if (ImGui::IsWindowAppearing()) {
        ImGui::SetKeyboardFocusHere();
        m.swatches.clear();   // an edit since then may have changed a colour
    }
    ImGui::SetNextItemWidth(px(420.f));
    kit::InputTextWithHint(kit::label("##find"), ICON_LC_SEARCH "  Search by name or level", m.filter, sizeof m.filter);
    const std::string needle = lower(m.filter);
    if (m.shown_for != entries.data() || m.shown_count != entries.size() || m.shown_filter != needle) {
        m.shown_for = entries.data();
        m.shown_count = entries.size();
        m.shown_filter = needle;
        m.shown.clear();
        for (u32 i = 0; i < entries.size(); ++i) {
            if (has_words(entries[i].search, needle)) m.shown.push_back(i);
        }
        // Without a search the list keeps its own order. What can't be taken stays last.
        if (!needle.empty()) std::ranges::stable_sort(m.shown, {}, [&](u32 i) {
            const LevelEntry& e = entries[i];
            return std::pair(!e.material.why_not.empty(), std::min(ui::name_rank(e.label, needle), ui::name_rank(e.game_name, needle)));
        });
    }
    m.frame = static_cast<u64>(ImGui::GetFrameCount());
    const float swatch = px(28.f);
    ImGui::BeginChild("##level_materials", {px(420.f), px(320.f)}, ImGuiChildFlags_Borders);
    const LevelEntry* picked = nullptr;
    bool any_picture = false;
    for (const PictureSource& picture : pictures) {
        if (!has_words(lower(picture.name), needle)) continue;
        any_picture = true;
        ImGui::PushID(picture.name.c_str());
        draw_swatch(s, m, picture.material, swatch);
        ImGui::SameLine();
        ImGui::PushStyleVar(ImGuiStyleVar_SelectableTextAlign, {0.f, 0.5f});
        const bool pressed = kit::Selectable(kit::gated_label((picture.name + "   (your picture)").c_str()), false, 0, {0.f, swatch});
        ImGui::PopStyleVar();
        if (pressed) {
            *picked_picture = &picture;
            ImGui::CloseCurrentPopup();
        }
        if (ImGui::IsItemHovered()) kit::SetTooltip("Puts this picture on the object. Its material stays the same.");
        ImGui::PopID();
    }
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(m.shown.size()));
    while (clipper.Step()) {
        for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
            const LevelEntry& entry = entries[m.shown[static_cast<std::size_t>(row)]];
            ImGui::PushID(row);
            const bool chosen = entry.material.material == current;
            const bool refused = !entry.material.why_not.empty();
            const std::string label = entry.material.movable_only ? entry.label + "   (only on objects that move)" : entry.label;
            draw_swatch(s, m, entry.material.material, swatch);
            ImGui::SameLine();
            if (refused) kit::BeginDisabled(true, "why.material.entry_unavailable");
            ImGui::PushStyleVar(ImGuiStyleVar_SelectableTextAlign, {0.f, 0.5f});
            const bool pressed = kit::Selectable(kit::gated_label(label.c_str()), chosen, 0, {0.f, swatch});
            ImGui::PopStyleVar();
            if (pressed) {
                if (!chosen) picked = &entry;
                ImGui::CloseCurrentPopup();
            }
            if (ImGui::BeginDragDropSource()) {
                ImGui::SetDragDropPayload(kStockMaterialPayload, &entry.material.material, sizeof entry.material.material);
                kit::TextUnformatted(kit::text(entry.label.c_str()));
                ImGui::EndDragDropSource();
            }
            if (refused) kit::EndDisabled();
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                if (hovered != nullptr) *hovered = &entry;
                kit::SetTooltip(kit::format("%s\nThe game's name: %s\n%s%s%s", entry.label.c_str(), entry.game_name.c_str(), shader_line(s, m, entry.material.shader).c_str(),
                                  refused ? "\n" : "", entry.material.why_not.c_str()));
            }
            ImGui::PopID();
        }
    }
    if (m.shown.empty() && !any_picture) kit::TextDisabled("No material matches.");
    ImGui::EndChild();
    return picked;
}

std::string megabytes(u64 bytes) {
    char text[32];
    std::snprintf(text, sizeof text, "%.1f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
    return text;
}

// All levels rows name the first level drawing the material, and how many more do.
LevelEntry scoped_entry(Shell& s, const MaterialUi& m, const ui::EditorController::LevelMaterial& material, const importers::ResourceCatalog* catalog) {
    LevelEntry entry = level_entry(s, m, material);
    if (catalog != nullptr && material.level >= 0 && static_cast<std::size_t>(material.level) < catalog->levels().size()) {
        std::string where = catalog->levels()[static_cast<std::size_t>(material.level)];
        if (material.level_count > 1) where += ", +" + std::to_string(material.level_count - 1) + " levels";
        entry.label += "   " + where + (material.loaded_here ? "   [Loaded here]" : "");
        entry.search += " " + lower(where);
    }
    return entry;
}

// The This level / All levels toggle; true when it changed. Without a catalog yet, says so and stays This level.
bool scope_toggle(const importers::ResourceCatalog* catalog, ui::EditorController::PickScope& scope) {
    using Scope = ui::EditorController::PickScope;
    ImGui::SameLine();
    if (catalog == nullptr) {
        kit::TextDisabled("(other levels: still indexing)");
        return false;
    }
    int picked = scope == Scope::AllLevels ? 1 : 0;
    bool changed = kit::RadioButton("This level", &picked, 0);
    ImGui::SameLine();
    changed |= kit::RadioButton("All levels", &picked, 1);
    scope = picked == 1 ? Scope::AllLevels : Scope::ThisLevel;
    return changed;
}

// Gives slot `slot` of each group's model another material, all in one undo step; one refusal takes back the rest.
void swap_all(Shell& s, std::span<const std::vector<ActorId>> groups, std::size_t slot, u64 material, codecs::EditScope scope) {
    if (g_host == Host::Window && scope == codecs::EditScope::OnlySelected) {
        const model::Document&   doc = s.controller.document();
        const codecs::RestModels rest(doc);
        for (const std::vector<ActorId>& group : groups) {
            const std::optional<u64> model = model_of(rest, doc, group.front());
            if (!model || !ui::import_mesh_of(s.controller, group.front()) || objects_of_model(rest, doc, *model) <= group.size()) continue;
            return message(s, "One of these is an imported model, and all its copies share its materials. Choose \"Every object that shares it\" to change them all.");
        }
    }
    const std::size_t depth = s.session().commands().undo_depth();
    s.controller.begin_material_edit();
    bool taken = true;
    for (const std::vector<ActorId>& group : groups) {
        const Status swapped = s.controller.swap_prop_material(group, static_cast<u32>(slot), material, scope);
        report(s, swapped);
        if (taken = swapped.ok(); !taken) break;
    }
    s.controller.end_material_edit();
    if (!taken && s.session().commands().undo_depth() > depth) s.controller.undo();
}

// `groups`: the objects by model, the shown one first. The list is what the first group's slot can take.
void swap_popup(Shell& s, MaterialUi& m, const ui::EditorController::PropMaterialSlot& now, std::span<const std::vector<ActorId>> groups,
                std::size_t slot, codecs::EditScope edit_scope) {
    if (!ImGui::BeginPopup("swap")) return;
    using Scope = ui::EditorController::PickScope;
    const u64 current = now.imported ? now.named : now.material;
    const std::shared_ptr<const importers::ResourceCatalog> catalog = s.controller.resource_catalog();
    const bool can_widen = catalog != nullptr;
    bool rebuild = ImGui::IsWindowAppearing();
    kit::TextUnformatted("Pick a material");
    // Esc in the search field only leaves the field; the next click would then go into closing the list.
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) ImGui::CloseCurrentPopup();
    rebuild |=scope_toggle(catalog.get(), m.slot_scope);
    const Scope scope = can_widen ? m.slot_scope : Scope::ThisLevel;
    if (now.imported && scope == Scope::AllLevels) kit::TextDisabled("Another level's material is converted onto this model's own shader.");
    static std::vector<PictureSource> pictures;
    if (rebuild) {
        pictures = imported_pictures(s);
        m.slot_choices.clear();
        m.shown_for = nullptr;
        for (const ui::EditorController::LevelMaterial& material : s.controller.prop_material_choices(groups.front(), static_cast<u32>(slot), scope)) {
            m.slot_choices.push_back(scoped_entry(s, m, material, scope == Scope::AllLevels ? catalog.get() : nullptr));
        }
        sort_entries(m.slot_choices);
    }
    const LevelEntry*    hovered = nullptr;
    const PictureSource* picture = nullptr;
    if (const LevelEntry* picked = pick_level_material(s, m, m.slot_choices, current, &hovered, pictures, &picture)) {
        swap_all(s, groups, slot, picked->material.material, edit_scope);
    }
    if (picture != nullptr) {
        std::vector<ActorId> objects;
        for (const std::vector<ActorId>& group : groups) objects.insert(objects.end(), group.begin(), group.end());
        put_picture_on(s, std::move(objects), static_cast<u32>(slot), *picture);
    }
    // The cost of the hovered row once it has been under the mouse ~150 ms, so a sweep down the list asks for nothing.
    const double now_s = ImGui::GetTime();
    const u64 hovered_material = hovered != nullptr ? hovered->material.material : 0;
    if (hovered_material != m.hover_material) {
        m.hover_material = hovered_material;
        m.hover_since = now_s;
    }
    if (hovered == nullptr) {
        kit::TextDisabled("Hover a material to see what it pulls into the map.");
    } else if (hovered->material.loaded_here) {
        kit::TextDisabled("Already loaded by this map: free.");
    } else if (now_s - m.hover_since < 0.15) {
        kit::TextDisabled("...");
    } else {
        const ui::EditorController::PickCost cost = s.controller.pick_cost(hovered->material.material, hovered->material.shader);
        if (cost.pending) {
            kit::TextDisabled("Computing what it pulls in...");
        } else {
            kit::TextDisabled(kit::format("Pulls in %s%u files the map does not load yet (%s to load; the map file grows by about %u bytes)",
                                cost.missing > 0 ? "at least " : "", cost.files, megabytes(cost.load_bytes).c_str(), cost.files * 16u));
        }
    }
    ImGui::EndPopup();
}

}  // namespace

// BACKDROP2: the backdrop card's material row, the slot row's twin: the piece's material, Swap... with the same
// picker (only the materials the piece's vertices can feed), and Use its own material once swapped.
void backdrop_material_row(Shell& s, model::BackdropPiece piece, u64 drawn) {
    MaterialUi& m = material_ui();
    build_level_lists(s, m);
    static std::vector<LevelEntry> choices;
    const std::vector<model::BackdropMaterial>& swaps = s.controller.document().backdrop_materials;
    const auto swap = std::ranges::find(swaps, piece, &model::BackdropMaterial::piece);
    const bool swapped = swap != swaps.end();
    ImGui::PushID("backdrop_material");
    ImGui::AlignTextToFramePadding();
    kit::TextUnformatted("Material");
    const char* label = ICON_LC_REPLACE "  Swap...";
    const float width = ImGui::CalcTextSize(label).x + ImGui::GetStyle().FramePadding.x * 2.f;
    ImGui::SameLine(std::max(ImGui::GetCursorPosX(), ImGui::GetContentRegionMax().x - width));
    const std::shared_ptr<const importers::ResourceCatalog> catalog = s.controller.resource_catalog();
    const auto fill_choices = [&] {
        using Scope = ui::EditorController::PickScope;
        const Scope scope = catalog != nullptr ? m.backdrop_scope : Scope::ThisLevel;
        choices.clear();
        for (const ui::EditorController::LevelMaterial& material : s.controller.backdrop_material_choices(piece, scope)) {
            choices.push_back(scoped_entry(s, m, material, scope == Scope::AllLevels ? catalog.get() : nullptr));
        }
        sort_entries(choices);
    };
    if (kit::Button(ui::shown_text(label))) {
        m.filter[0] = '\0';
        fill_choices();
        ImGui::OpenPopup("swap_backdrop");
    }
    g_backdrop_swap_spot = ImVec2((ImGui::GetItemRectMin().x + ImGui::GetItemRectMax().x) * 0.5f, (ImGui::GetItemRectMin().y + ImGui::GetItemRectMax().y) * 0.5f);
    if (ImGui::IsItemHovered()) kit::SetTooltip("Give this piece another material, from this map or any of the game's. One undo step.");
    if (ImGui::BeginPopup("swap_backdrop")) {
        kit::TextUnformatted("Swap this backdrop piece's material");
        if (scope_toggle(catalog.get(), m.backdrop_scope)) fill_choices();
        kit::TextDisabled(kit::format("%zu materials fit this piece", choices.size()));
        if (const LevelEntry* picked = pick_level_material(s, m, choices, drawn)) report(s, s.controller.swap_backdrop_material(piece, picked->material.material));
        ImGui::EndPopup();
    }
    std::string name = material_label(s, drawn);
    if (swapped) name += " (swapped)";
    kit::TextUnformatted(kit::text(name.c_str()));
    if (swapped) {
        if (!new_layout()) kit::TextDisabled(kit::format("%s", shader_line(s, m, {swap->shaderset, swap->element}).c_str()));
        if (kit::Button(ICON_LC_UNDO_2 "  Use its own material")) report(s, s.controller.swap_backdrop_material(piece, 0));
    }
    note("The backdrop's colours can't be edited. Pick another material to change its look.");
    ImGui::PopID();
}

namespace {

// The custom material drawn as `key`, from project_materials() re-read once per revision (not during a drag).
const ui::MaterialSummary* custom_of(Shell& s, EditUi& e, u64 key) {
    if (e.customs_revision != s.content_revision && !s.controller.material_edit_open()) {
        e.customs = ui::project_materials(s.controller);
        std::ranges::sort(e.customs, {}, &ui::MaterialSummary::key);
        e.customs_revision = s.content_revision;
    }
    const auto at = std::ranges::lower_bound(e.customs, key, {}, &ui::MaterialSummary::key);
    return at != e.customs.end() && at->key == key ? &*at : nullptr;
}

std::vector<ui::AssignTarget> slot_targets(std::span<const ActorId> selected, std::size_t slot) {
    std::vector<ui::AssignTarget> targets(selected.size());
    for (std::size_t i = 0; i < selected.size(); ++i) {
        targets[i].prop = selected[i];
        targets[i].slot = static_cast<u32>(slot);
    }
    return targets;
}

// Objects that aren't selected draw this material of the user's own too, so editing it would change them.
bool others_wear(const EditUi& e, const ui::MaterialSummary& custom) {
    const auto pm = std::ranges::find(e.materials, custom.key, [](const PanelMaterial& p) { return p.ref.stock; });
    return pm != e.materials.end() ? pm->selected_users < pm->users : custom.users > e.built_for.size();
}

// A material of the user's own with all its settings in place.
void custom_rows(Shell& s, EditUi& e, const ui::MaterialSummary& custom) {
    if (e.scope == codecs::EditScope::OnlySelected && others_wear(e, custom)) {
        note("Other objects wear this material too. \"Edit a copy\" gives the selected ones a copy of their own. To change it for all, choose \"Every object that shares it\" above.");
        return;
    }
    SurfaceUi& surface = e.surfaces[custom.key];
    surface.unusable_last = true;
    ImGui::PushItemWidth(ImGui::GetContentRegionAvail().x * 0.5f);
    draw_surface(s.controller, surface, custom.id, s.content_revision, unbaked_imports(s));
    ImGui::PopItemWidth();
    if (surface.request) run_surface_request(s, *std::exchange(surface.request, std::nullopt));
}

void close_surfaces(Shell& s, EditUi& e) {
    for (auto& [key, surface] : e.surfaces) {
        if (surface.gesture) s.controller.end_material_edit();
    }
    e.surfaces.clear();
}

void show_on_slot(Shell& s, const EditUi& e, std::vector<ActorId> objects, std::size_t slot, PictureSource picture) {
    Result<std::vector<ui::PicturePlace>> places = ui::picture_places(s.controller, objects, static_cast<u32>(slot));
    if (!places.has_value()) return message(s, places.diagnostics().empty() ? "A picture can't go on this material." : places.diagnostics().front().message);
    if (std::ranges::any_of(places.value(), [&](const ui::PicturePlace& p) { return p.ref.stock == picture.material; })) return message(s, "This part has that picture already.");
    if (e.scope == codecs::EditScope::Everywhere)
        for (ui::PicturePlace& place : places.value()) place.scope = codecs::EditScope::Everywhere;
    put_picture_into(s, std::move(objects), std::move(places.value()), std::move(picture));
}

// A Library tile let go on the material of a slot, or on one part of an imported model (`submesh`).
void take_tile(Shell& s, EditUi& e, std::span<const ActorId> selected, std::size_t slot, const ui::AssignTarget* submesh) {
    if (std::ranges::any_of(selected, [&](ActorId id) { return actor_locked(s, id); })) return message(s, "That object is locked. Unlock it in Scene first.");
    const auto wear = [&](ResourceId id) {
        const std::optional<DroppedMaterial> material = dropped_material(s.controller, id);
        if (!material) return message(s, "That material is no longer in this project."), false;
        const bool has_it = std::ranges::all_of(selected, [&](ActorId object) {
            const std::vector<ui::EditorController::PropMaterialSlot> slots = s.controller.prop_material_slots(object);
            return slot < slots.size() && slots[slot].material == material->key;
        });
        if (has_it) return message(s, "This part has that material already."), false;
        const std::vector<ui::AssignTarget> targets = submesh != nullptr ? std::vector{*submesh} : slot_targets(selected, slot);
        std::string                         refusal;
        if (assign_checked(s.controller, targets, id, e.scope, refusal)) return e.drop_refusal.clear(), true;
        return message(s, refusal), false;
    };
    const auto show = [&](PictureSource picture) {
        if (submesh != nullptr) return message(s, "A picture goes on all parts with this material. Drop it on the material above them.");
        show_on_slot(s, e, {selected.begin(), selected.end()}, slot, std::move(picture));
    };
    drop_look_tile(s, selected.front(), wear, show);
}

// A material's card or a Library tile dropped on a slot row: it goes on when every selected prop's slot fits, else the why.
void slot_drop_target(Shell& s, EditUi& e, std::span<const ActorId> selected, std::size_t slot, bool copies_too = false) {
    if (!ImGui::BeginDragDropTarget()) return;
    if (const ImGuiPayload* payload = accept_part_drop()) {
        if (copies_too) {
            message(s, "This imported model's copies share its materials. Choose \"Every object that shares it\" above first.");
        } else if (payload->IsDataType(kTilePayload)) {
            take_tile(s, e, selected, slot, nullptr);
        } else if (payload->DataSize == sizeof(ResourceId)) {
            ResourceId id{};
            std::memcpy(&id, payload->Data, sizeof id);
            e.drop_slot = slot;
            assign_checked(s.controller, slot_targets(selected, slot), id, e.scope, e.drop_refusal);
        }
    }
    ImGui::EndDragDropTarget();
}

// An imported slot is every part that shares one material; a Project material dropped on a part goes on that part only.
void part_drop_targets(Shell& s, EditUi& e, ActorId actor, std::size_t slot_index, u64 slot_material) {
    const std::optional<ResourceId> mesh = ui::import_mesh_of(s.controller, actor);
    const model::Document& doc = s.controller.document();
    const model::Resource* resource = mesh ? model::find_resource(doc, *mesh) : nullptr;
    const auto* body = resource != nullptr ? std::get_if<model::MeshBody>(&resource->body) : nullptr;
    if (body == nullptr) return;
    std::vector<u32> parts;
    for (u32 i = 0; i < body->submeshes.size(); ++i) {
        const model::Resource* material = model::find_resource(doc, body->submeshes[i].material);
        if (material != nullptr && static_cast<u64>(material->name) == slot_material) parts.push_back(i);
    }
    if (parts.size() < 2) return;
    ImGui::PushID("parts");
    ImGui::Indent();
    for (const u32 part : parts) {
        ImGui::PushID(static_cast<int>(part));
        kit::Selectable(kit::label(("Part " + std::to_string(part + 1)).c_str()), false);
        if (ImGui::IsItemHovered()) kit::SetTooltip("Drag a material from the Library here to put it on this part only.");
        if (ImGui::BeginDragDropTarget()) {
            if (const ImGuiPayload* payload = accept_part_drop()) {
                ui::AssignTarget target;
                target.mesh    = *mesh;
                target.submesh = part;
                if (payload->IsDataType(kTilePayload)) {
                    take_tile(s, e, std::span(&actor, 1), slot_index, &target);
                } else if (payload->DataSize == sizeof(ResourceId)) {
                    ResourceId id{};
                    std::memcpy(&id, payload->Data, sizeof id);
                    e.drop_slot = slot_index;
                    assign_checked(s.controller, std::span(&target, 1), id, e.scope, e.drop_refusal);
                }
            }
            ImGui::EndDragDropTarget();
        }
        ImGui::PopID();
    }
    ImGui::Unindent();
    ImGui::PopID();
}

void draw_slots(Shell& s, MaterialUi& m, EditUi& e, std::span<const ActorId> selected) {
    const std::size_t count = e.prop_slots.size();
    // An imported model's materials are the model's own, so every copy of it shows them.
    const bool copies_too = e.prop_slots.front().imported && e.scope == codecs::EditScope::OnlySelected && e.model_users > selected.size();
    if (copies_too) {
        note("This is an imported model, and its " + std::to_string(e.model_users) + " copies share its materials. Choose \"Every object that shares it\" above to put other ones on.");
    }
    for (std::size_t i = 0; i < count; ++i) {
        const ui::EditorController::PropMaterialSlot& slot = e.prop_slots[i];
        const ui::MaterialSummary*               found = custom_of(s, e, slot.material);
        const std::optional<ui::MaterialSummary> custom = found != nullptr ? std::optional(*found) : std::nullopt;
        const bool own = custom && (e.scope == codecs::EditScope::Everywhere || !others_wear(e, *custom));
        ImGui::PushID(static_cast<int>(i));
        ImGui::Separator();
        ImGui::BeginGroup();
        std::string name = custom ? display_label(s.controller, *custom) + " (yours)" : plain_material_label(s, slot.named);
        if (!custom && slot.named != slot.material) name += " (own copy)";
        kit::SubHeading(ui::shown_text((count > 1 ? std::to_string(i + 1) + " of " + std::to_string(count) + ":  " + name : name).c_str()));

        kit::BeginDisabled(copies_too, "why.material.import_copies");
        if (kit::Button(ICON_LC_REPLACE "  Swap...")) {
            m.filter[0] = '\0';
            ImGui::OpenPopup("swap");
        }
        if (ImGui::IsItemHovered()) kit::SetTooltip("Put another material here: its textures, colours and shader. Or drag a material or a picture from the Library onto this one.");
        swap_popup(s, m, slot, std::array{std::vector<ActorId>(selected.begin(), selected.end())}, i, e.scope);
        kit::EndDisabled();
        kit::BeginDisabled(copies_too && !own, "why.material.import_copies");
        const bool edit = row_button(own ? ICON_LC_PENCIL "  Edit" : custom ? ICON_LC_PENCIL "  Edit a copy" : ICON_LC_PENCIL "  Customize");
        if (ImGui::IsItemHovered()) kit::SetTooltip(kit::text(own ? "Every setting of this material, with its tiling, features and Quest notes." : "Makes a material of your own that looks like this one, and opens it."));
        const bool paint = row_button(ICON_LC_BRUSH "  Paint");
        if (ImGui::IsItemHovered()) kit::SetTooltip("Paint layers over it: colours, pictures, noise, worn edges, with masks.");
        kit::EndDisabled();
        kit::BeginDisabled(copies_too, "why.material.import_copies");
        if (row_button(ICON_LC_SPARKLES "  Use custom material...")) open_new_material(e.dialog, slot_targets(selected, i), e.scope);
        if (ImGui::IsItemHovered()) kit::SetTooltip("Make your own material from any game material and put it here.");
        kit::EndDisabled();
        if (edit || paint) {
            ui::MaterialSource from;
            if (custom) from.custom = custom->id;
            else from.stock = slot.material;
            const Result<ResourceId> made = own ? Result<ResourceId>(custom->id)
                                                : customize_material(s.controller, from, slot_targets(selected, i), e.scope, custom ? copy_label(s.controller, *custom) : name_for_copy(s, slot.named, selected.front()));
            if (!made.has_value()) report(s, Status(std::vector<Diagnostic>(made.diagnostics().begin(), made.diagnostics().end())));
            else if (paint) open_material_layers(s, made.value());
            else open_material_editor(s, made.value());
        }
        if (slot.approximate) {
            kit::TextColored(ImGui::GetStyle().Colors[ImGuiCol_PlotHistogram],
                               kit::format(slot.shader.shaderset == 0 ? "approximate (movable object)" : "approximate (a material only movable objects draw)"));
            if (ImGui::IsItemHovered()) {
                kit::SetTooltip("The game's shader for this material can't draw here, so its colour and maps were converted onto the "
                                  "model's own shader. Static objects wearing a material static props draw look exactly like game geometry.");
            }
        }
        kit::TextDisabled(kit::format("%s", shader_line(s, m, slot.shader).c_str()));
        const auto pm = std::find_if(e.materials.begin(), e.materials.end(), [&](const PanelMaterial& p) { return p.ref.stock == slot.material; });
        // A custom material edits only through the material API: its Surface, never the stock editor.
        if (custom) custom_rows(s, e, *custom);
        else if (pm != e.materials.end()) material_rows(s, e, *pm);
        ImGui::EndGroup();
        slot_drop_target(s, e, selected, i, copies_too);
        if (!copies_too && slot.imported && selected.size() == 1) part_drop_targets(s, e, selected.front(), i, slot.material);
        if (e.drop_slot == i && !e.drop_refusal.empty()) {
            kit::TextColored(ImGui::GetStyle().Colors[ImGuiCol_PlotHistogram], kit::format("%s", e.drop_refusal.c_str()));
        }
        ImGui::PopID();
        ImGui::Spacing();
    }
    note("Lit shaders take the level's light and shadows; unlit and glow shaders ignore them.");
}

// Materials the selection draws that no slot above shows: a selection of several models, or an imported model.
void other_materials(Shell& s, EditUi& e) {
    const auto in_slot = [&](const PanelMaterial& pm) { return std::ranges::find(e.prop_slots, pm.ref.stock, &ui::EditorController::PropMaterialSlot::material) != e.prop_slots.end(); };
    // One open material costs milliseconds a frame, and a whole map has hundreds.
    const ImGuiTreeNodeFlags open_at_first = std::ranges::count_if(e.materials, std::not_fn(in_slot)) <= 6 ? ImGuiTreeNodeFlags_DefaultOpen : ImGuiTreeNodeFlags_None;
    if (e.material_names.size() != e.materials.size()) {
        e.material_names.clear();
        for (const PanelMaterial& pm : e.materials) e.material_names.push_back(plain_material_label(s, pm.ref.stock));
    }
    bool any = false;
    for (const PanelMaterial& pm : e.materials) {
        if (in_slot(pm)) continue;
        if (!any) kit::SubHeading(ui::shown_text(e.prop_slots.empty() ? "Materials" : "Other materials"));
        any = true;
        ImGui::PushID(static_cast<int>(&pm - e.materials.data()));
        if (const ui::MaterialSummary* found = custom_of(s, e, pm.ref.stock)) {
            const ui::MaterialSummary custom = *found;
            if (kit::CollapsingHeader(ui::shown_text((display_label(s.controller, custom) + " (yours)###material").c_str()), open_at_first)) {
                const bool own = e.scope == codecs::EditScope::Everywhere || !others_wear(e, custom);
                const bool edit = kit::Button(ui::shown_text(own ? ICON_LC_PENCIL "  Edit" : ICON_LC_PENCIL "  Edit a copy"));
                if (ImGui::IsItemHovered()) kit::SetTooltip(kit::text(own ? "Every setting of this material. A change shows on every object that wears it."
                                                                          : "Gives the selected objects a copy of this material and opens the copy. The others keep this one."));
                const bool paint = row_button(ICON_LC_BRUSH "  Paint");
                if (own && edit) open_material_editor(s, custom.id);
                if (own && paint) open_material_layers(s, custom.id);
                if (!own && (edit || paint)) {
                    ui::MaterialSource from;
                    from.custom = custom.id;
                    make_own_for_selected(s, from, custom.key, copy_label(s.controller, custom), e.scope, paint);
                }
                custom_rows(s, e, custom);
            }
        } else if (kit::CollapsingHeader(ui::shown_text((e.material_names[static_cast<std::size_t>(&pm - e.materials.data())] + "###material").c_str()), open_at_first)) {
            kit::TextDisabled(kit::format("%zu of the %zu objects that use it are selected", pm.selected_users, pm.users));
            const bool customize = kit::Button(ICON_LC_PENCIL "  Customize");
            if (ImGui::IsItemHovered()) kit::SetTooltip("Makes a material of your own that looks like this one, and opens it.");
            const bool paint = row_button(ICON_LC_BRUSH "  Paint");
            if (ImGui::IsItemHovered()) kit::SetTooltip("Paint layers over it: colours, pictures, noise, worn edges, with masks.");
            if (customize || paint) {
                ui::MaterialSource from;
                from.stock = pm.ref.stock;
                make_own_for_selected(s, from, pm.ref.stock, {}, e.scope, paint);
            }
            material_rows(s, e, pm);
        }
        ImGui::PopID();
    }
}

// An imported model keeps its own materials; it can take one stock material's look and shader for every submesh.
void stock_look(Shell& s, MaterialUi& m, ActorId actor) {
    if (m.built_revision != s.content_revision || m.built_actor != actor) rebuild(s, m, actor);
    if (!m.prop) return;
    if (!m.error.empty()) kit::TextWrapped(kit::format(ICON_LC_TRIANGLE_ALERT "  %s", m.error.c_str()));

    keep_worker(s, m);
    const ThumbnailAtlas atlas = thumbnail_atlas();
    receive_pictures(m, atlas);
    const float thumb = px(40.f);
    const importers::ShadersetRow current = m.prop->rows.empty() ? importers::ShadersetRow{} : m.prop->rows.front();
    kit::SubHeading("Stock look of this imported model");
    note("Gives every part of this model one stock material's values and shader. It applies to every prop of this model (" +
         std::to_string(m.prop->props_sharing) + ").");
    const auto now = std::find_if(m.families.begin(), m.families.end(), [&](const ui::StockMaterial& f) { return f.row == current; });
    draw_picture(m, atlas, now == m.families.end() ? nullptr : &now->row, thumb);
    ImGui::SameLine();
    ImGui::BeginGroup();
    if (now == m.families.end()) {
        kit::TextUnformatted("a stock look this level's table does not list");
    } else {
        kit::TextUnformatted(kit::text(m.names[static_cast<std::size_t>(now - m.families.begin())].c_str()));
        kit::TextDisabled(kit::format("%s, %s", light_tag(*now), ui::material_hint(*now).c_str()));
    }
    ImGui::EndGroup();

    for (std::size_t i = 0; i < m.families.size(); ++i) {
        const ui::StockMaterial& f = m.families[i];
        ImGui::PushID(static_cast<int>(i));
        draw_picture(m, atlas, &f.row, thumb);
        ImGui::SameLine();
        const bool chosen = f.row == current;
        const std::string label = m.names[i] + "\n" + light_tag(f) + ", " + ui::material_hint(f);
        if (kit::Selectable(kit::gated_label(label.c_str()), chosen, 0, {0.f, thumb})) {
            if (!chosen) report(s, s.controller.set_prop_material(actor, f.row));
        }
        if (ImGui::IsItemHovered()) {
            kit::SetTooltip(kit::format("%s\nUsed by %u rows of this level's table%s%s", f.label.c_str(), f.uses,
                              f.base_input ? "; takes a base colour texture" : "", f.normal_input ? " and a normal map" : ""));
        }
        ImGui::PopID();
    }
}

}  // namespace

// ---- Details > Look (look_bodies.hpp)

namespace look {
namespace {

constexpr std::size_t kNoSlot = ~std::size_t{0};
constexpr std::size_t kMostLiveObjects = 8;   // more of them change when the mouse is let go

// Objects whose colour is their own, not their material's.
struct SourceEdit {
    bakes::ColourSource  source;
    std::vector<ActorId> ids;
};

// What a part's edits write to.
struct Plan {
    std::vector<SourceEdit>           sources;
    std::vector<std::size_t>          materials;   // into EditUi::materials
    std::vector<std::size_t>          coloured;    // those that hold the colour of an object without a colour of its own
    std::vector<std::size_t>          farther;     // what the same objects draw from further away: takes the same colour and shine
    std::vector<std::vector<ActorId>> models;      // the objects by model, for a swap
    std::size_t                       slot{kNoSlot};
    ui::EditorController::PropMaterialSlot shown_slot;
};

struct ParamEdit {
    codecs::MaterialRef ref;
    codecs::EditScope   scope{};
    Symbol64            name{};
    std::array<f32, 4>  value{};
};

struct ColourEdit {
    Rgb                     srgb{};
    std::vector<SourceEdit> sources;
    std::vector<ParamEdit>  params;
    std::vector<TintDrag>   tints;
};

using TintBodies = std::vector<Result<model::TextureBody>>;
struct ColourJob {
    ColourEdit              edit;
    std::vector<ActorId>    actors;
    u64                     generation{};
    std::future<TintBodies> bodies;
};

// The part of rebuild_look that goes through the objects, a few milliseconds of it a frame.
struct Reading {
    std::size_t             next{};
    int                     frame{-1};
    Plan                    main;
    std::vector<Rgb>        own_colours;
    bakes::ColourUseOfModel colour_uses;
};

struct LookUi {
    std::vector<ActorId>     shown;
    u64                      revision{~u64{0}};
    u64                      placed{~u64{0}};   // the edit `tube` was last read after
    std::optional<ActorId>   tube;
    State                    state;
    std::vector<Plan>        plans;
    bool                     all_alike{};
    bool                     takes_game_look{};   // one imported model, which can wear a game material whole
    bool                     live{};      // a value is being dragged: `state` keeps what it was before
    std::size_t              live_depth{};
    int                      live_frame{};
    std::vector<std::vector<f32>> rough_before;   // per object and material it draws, from before the drag
    std::optional<ColourJob> job;
    std::optional<Reading>   reading;
};

LookUi& look_ui() {
    static std::array<LookUi, 2> uis;
    return uis[static_cast<std::size_t>(g_host)];
}

Rgb srgb_of(const std::array<f32, 4>& linear) { return {to_srgb(linear[0]), to_srgb(linear[1]), to_srgb(linear[2])}; }

const codecs::PropertyInfo* property_of(const PanelMaterial& pm, Symbol64 name) {
    const auto at = std::ranges::find(pm.properties, name, &codecs::PropertyInfo::name);
    return at != pm.properties.end() ? &*at : nullptr;
}

const codecs::PropertyInfo* roughness_of(const PanelMaterial& pm) {
    const auto at = std::ranges::find_if(pm.properties, is_roughness);
    return at != pm.properties.end() && pm.locked.empty() ? &*at : nullptr;
}

f32 roughness_value(const PanelMaterial& pm) {
    const codecs::PropertyInfo* rough = roughness_of(pm);
    return rough != nullptr ? rough->value[0] : 0.f;
}

std::vector<std::vector<f32>> roughness_by_object(const EditUi& e) {
    std::vector<std::vector<f32>> out;
    out.reserve(e.drawn_by.size());
    for (const auto& drawn : e.drawn_by) {
        std::vector<f32>& own = out.emplace_back();
        for (const std::size_t index : drawn) own.push_back(roughness_value(e.materials[index]));
    }
    return out;
}

// Beside e.materials. A drag's first write can give the objects their own copies of a material, so the values are found
// through the objects that draw it, not by its name.
std::vector<f32> roughness_before(const EditUi& e, const std::vector<std::vector<f32>>& by_object) {
    std::vector<f32> out;
    out.reserve(e.materials.size());
    for (const PanelMaterial& pm : e.materials) out.push_back(roughness_value(pm));
    for (std::size_t i = 0; i < std::min(by_object.size(), e.drawn_by.size()); ++i) {
        for (std::size_t k = 0; k < std::min(by_object[i].size(), e.drawn_by[i].size()); ++k) out[e.drawn_by[i][k]] = by_object[i][k];
    }
    return out;
}

std::optional<Rgb> material_colour(const PanelMaterial& pm) {
    if (!pm.locked.empty()) return std::nullopt;
    const codecs::RouteChoice& route = pm.routes.colour;
    if (route.route == codecs::Route::Handle) {
        const codecs::PropertyInfo* p = property_of(pm, route.handle_or_input);
        return p != nullptr ? std::optional<Rgb>(srgb_of(p->value)) : std::nullopt;
    }
    if (route.route != codecs::Route::TextureTint) return std::nullopt;
    const auto tint = std::ranges::find(pm.tints, route.handle_or_input, &model::TextureTint::input);
    return tint != pm.tints.end() ? Rgb{to_srgb(tint->tint.r), to_srgb(tint->tint.g), to_srgb(tint->tint.b)} : Rgb{1.f, 1.f, 1.f};
}

// A value every one of them has, or nothing once two differ.
template <class T>
struct Shared {
    std::optional<T> value;
    std::size_t      count{};
    template <class Same>
    void add(const T& next, Same same) {
        if (count++ == 0) value = next;
        else if (value && !same(*value, next)) value.reset();
    }
};
bool same_rgb(const Rgb& a, const Rgb& b) { return std::abs(a.r - b.r) < 1e-3f && std::abs(a.g - b.g) < 1e-3f && std::abs(a.b - b.b) < 1e-3f; }

void add_once(std::vector<std::size_t>& list, std::size_t index) {
    if (std::ranges::find(list, index) == list.end()) list.push_back(index);
}

// The object's own colour, when that is what shows: its team's, its own tint, or the tint its material leaves the
// colour to.
std::optional<bakes::ColourSource> own_colour(Shell& s, ActorId id, const PanelMaterial* material, bakes::ColourUseOfModel& uses) {
    std::vector<bakes::ColourSource> sources = bakes::colour_sources(
        s.session().document(), id, [&s](u64 shaderset, std::vector<u8>& out) { return s.controller.shaderset_bytes(shaderset, out); }, false, &uses);
    const bool left_to_object = material == nullptr || material->routes.colour.route == codecs::Route::ColourSource;
    for (bakes::ColourSource& source : sources) {
        const bool team = source.kind == bakes::ColourSourceKind::ScriptTeam && source.drives && source.script_var.has_value();
        const bool tint = source.kind == bakes::ColourSourceKind::InstanceColour && (source.drives || left_to_object);
        if (team || tint) return std::move(source);
    }
    return std::nullopt;
}

void add_source(Plan& plan, bakes::ColourSource source, ActorId id) {
    // A team colour belongs to one object's script, so it is written on its own; a tint is the same write for all.
    const bool shares = source.kind == bakes::ColourSourceKind::InstanceColour;
    const auto group = std::ranges::find_if(plan.sources, [&](const SourceEdit& g) { return shares && g.source.kind == source.kind; });
    if (group != plan.sources.end()) group->ids.push_back(id);
    else plan.sources.push_back({std::move(source), {id}});
}

std::string name_of(Shell& s, EditUi& e, const PanelMaterial& pm) {
    const ui::MaterialSummary* custom = custom_of(s, e, pm.ref.stock);
    return custom != nullptr ? display_label(s.controller, *custom) : plain_material_label(s, pm.ref.stock);
}

std::vector<std::size_t> with_farther(std::vector<std::size_t> materials, const Plan& plan) {
    for (const std::size_t index : plan.farther) add_once(materials, index);
    return materials;
}

// What the user reads of a part, from what its edits write to.
Part describe(Shell& s, EditUi& e, const Plan& plan, std::span<const Rgb> own_colours, std::size_t objects) {
    Part                part;
    Shared<Rgb>         colour;
    Shared<f32>         shine;
    Shared<std::string> name;
    std::string         why;
    std::size_t         others = 0;
    for (const Rgb& own : own_colours) colour.add(own, same_rgb);
    for (const std::size_t index : plan.materials) {
        const PanelMaterial& pm = e.materials[index];
        name.add(name_of(s, e, pm), std::equal_to<>{});
        const std::size_t    unselected = pm.users - std::min(pm.users, pm.selected_users);
        if (std::ranges::find(e.shared_only, pm.ref.stock) != e.shared_only.end()) others += unselected;
        else part.alike += unselected;
        if (const codecs::PropertyInfo* rough = roughness_of(pm)) shine.add(std::clamp(1.f - rough->value[0], 0.f, 1.f) * 100.f, [](f32 a, f32 b) { return std::abs(a - b) < 0.05f; });
        if (std::ranges::find(plan.coloured, index) == plan.coloured.end()) continue;
        if (const std::optional<Rgb> own = material_colour(pm)) colour.add(*own, same_rgb);
        else if (why.empty() && pm.routes.colour.route != codecs::Route::ColourSource) {
            why = !pm.locked.empty() ? pm.locked : pm.routes.colour.why;
            if (pm.locked.empty() && pm.routes.colour.route == codecs::Route::Convert) {
                const ui::EditorController::ConvertChoice& choice = convert_choice_of(s, e, pm, false);
                const bool refused = choice.offer == ui::EditorController::ConvertOffer::Refused;
                why = refused && !choice.sentence.empty() ? choice.sentence : "It has no colour to change yet. The Materials window can make it colourable.";
            }
        }
    }
    if (!look_ui().live) {   // a dragged value keeps the fields from before
        Shared<u64> picture;
        for (const std::size_t index : plan.materials) {
            const Result<ui::PicturePlace> place = ui::picture_place(s.controller, e.materials[index].ref.stock);
            if (place.has_value()) picture.add(place.value().picture, std::equal_to<>{});
            if (picture.count > 1 && !picture.value) break;   // Mixed already
        }
        part.picture = picture.value;
        part.can_picture = picture.count != 0;
    }
    part.material = name.count == 0 ? "None" : name.value.value_or("Mixed");
    part.colour = colour.value;
    part.can_colour = colour.count != 0;
    part.shine = shine.value;
    part.can_shine = shine.count != 0;
    if (others != 0 && (part.can_colour || part.can_shine)) {
        part.note = "Other objects use this material too, so a change here also changes " + std::to_string(others) + (others == 1 ? " object" : " objects") +
                    " you did not select.";
    }
    if (!part.can_colour) part.note += (part.note.empty() ? "" : " ") + (why.empty() ? std::string("The colour of this material can't be changed.") : why);
    else if (!why.empty()) part.note += (part.note.empty() ? "" : " ") + std::string(objects == 1 ? "One of its materials keeps its colour." : "Some of these keep their colour: their material has none to change.");
    if (part.can_colour && std::ranges::any_of(plan.farther, [&](std::size_t i) { return !material_colour(e.materials[i]); }))
        part.note += (part.note.empty() ? "" : " ") + std::string("Seen from further away, it keeps its old colour.");
    return part;
}

void put_together(Shell& s, LookUi& l, EditUi& e, std::span<const ActorId> actors, Plan main, std::span<const Rgb> own_colours) {
    State next;
    next.colouring = l.job.has_value();
    next.all_alike = l.all_alike;

    const std::vector<ActorId> all(actors.begin(), actors.end());
    if (e.prop_slots.empty()) {
        // By model, so that one pick in the list reaches them all.
        const model::Document&   doc = s.controller.document();
        const codecs::RestModels rest(doc);
        std::map<u64, std::size_t> group_of;
        bool every = true;
        for (const ActorId id : actors) {
            const std::optional<u64> model = model_of(rest, doc, id);
            if (every = every && model.has_value(); !every) break;
            const auto [at, added] = group_of.emplace(*model, main.models.size());
            if (added) main.models.emplace_back();
            main.models[at->second].push_back(id);
        }
        const std::vector<ui::EditorController::PropMaterialSlot> slots =
            every && !main.models.empty() ? s.controller.prop_material_slots(main.models.front().front()) : std::vector<ui::EditorController::PropMaterialSlot>{};
        if (!slots.empty()) {
            main.slot = 0;
            main.shown_slot = slots.front();
        }
        if (!main.materials.empty() || !main.sources.empty()) {
            next.parts.push_back(describe(s, e, main, own_colours, actors.size()));
            l.plans.push_back(std::move(main));
        }
    } else {
        for (std::size_t i = 0; i < e.prop_slots.size(); ++i) {
            Plan plan;
            plan.slot = i;
            plan.shown_slot = e.prop_slots[i];
            plan.models = {all};
            for (std::size_t k = 0; k < e.materials.size(); ++k) {
                if (e.materials[k].ref.stock == e.prop_slots[i].material) plan.materials.push_back(k);
            }
            if (i == 0) plan.sources = main.sources;
            if (i > 0 || own_colours.size() < actors.size()) plan.coloured = plan.materials;
            if (i == 0) plan.farther = main.farther;
            const bool farther = !plan.materials.empty() && std::ranges::find(main.farther, plan.materials.front()) != main.farther.end();
            Part part = describe(s, e, plan, i == 0 ? own_colours : std::span<const Rgb>{}, actors.size());
            if (plan.materials.empty()) part.material = plain_material_label(s, e.prop_slots[i].named);
            if (farther) part.title = "Seen from further away";
            else if (e.prop_slots.size() > 1) part.title = "Part " + std::to_string(i + 1) + " of " + std::to_string(e.prop_slots.size() - main.farther.size());
            if (e.prop_slots[i].imported && e.model_users > actors.size()) {
                part.note += (part.note.empty() ? "" : " ") + std::string("Choosing another material changes all ") + std::to_string(e.model_users) + " copies of this model.";
            }
            if (e.prop_slots[i].approximate) part.note += (part.note.empty() ? "" : " ") + std::string("The game can't draw this material on this model, so it looks a little different.");
            next.parts.push_back(std::move(part));
            l.plans.push_back(std::move(plan));
        }
    }
    // The object's own colour covers the whole object: the other parts would only repeat it.
    if (!own_colours.empty()) {
        for (std::size_t i = 1; i < next.parts.size(); ++i) next.parts[i].can_colour = false;
    }
    if (l.live && next.parts.size() == l.state.parts.size()) return;   // the fields keep the values from before the drag
    l.state = std::move(next);
}

// Reads on where the last frame stopped, then puts the parts together.
void read_look(Shell& s, LookUi& l, EditUi& e, std::span<const ActorId> actors) {
    constexpr std::chrono::milliseconds kPerFrame{8};
    Reading& r = *l.reading;
    if (r.frame == ImGui::GetFrameCount()) return;
    r.frame = ImGui::GetFrameCount();

    // Every object that shows its own colour puts it in the first part.
    Plan&             main = r.main;
    std::vector<Rgb>& own_colours = r.own_colours;
    const auto        until = std::chrono::steady_clock::now() + kPerFrame;
    for (; r.next < actors.size(); ++r.next) {
        if (r.next % 8 == 7 && std::chrono::steady_clock::now() > until) {
            l.state = State{.reading = true, .all_alike = l.all_alike};
            return;
        }
        const std::size_t    i = r.next;
        const bool           draws = i < e.drawn_by.size() && !e.drawn_by[i].empty();
        const PanelMaterial* first = draws ? &e.materials[e.drawn_by[i].front()] : nullptr;
        if (std::optional<bakes::ColourSource> own = own_colour(s, actors[i], first, r.colour_uses)) {
            const std::array<f32, 3> shown = bakes::picker_colour(*own);
            own_colours.push_back({shown[0], shown[1], shown[2]});
            add_source(main, std::move(*own), actors[i]);
        } else if (draws) {
            add_once(main.coloured, e.drawn_by[i].front());
            for (const std::size_t index : e.far_by[i]) add_once(main.farther, index);
        }
        if (draws) add_once(main.materials, e.drawn_by[i].front());
    }
    put_together(s, l, e, actors, std::move(main), own_colours);
    l.reading.reset();
}

void rebuild_look(Shell& s, LookUi& l, EditUi& e, std::span<const ActorId> actors) {
    e.shared_only = s.controller.shared_only_materials(e.materials, actors);
    l.takes_game_look = actors.size() == 1 && (e.prop_slots.empty() || e.prop_slots.front().imported) && s.controller.prop_material(actors.front()).has_value();
    l.plans.clear();
    l.reading.emplace();
    read_look(s, l, e, actors);
}

ColourEdit colour_edit(EditUi& e, const Plan& plan, const Rgb& srgb) {
    ColourEdit edit{srgb, plan.sources, {}, {}};
    for (const std::size_t index : with_farther(plan.coloured, plan)) {
        const PanelMaterial& pm = e.materials[index];
        if (pm.routes.colour.route != codecs::Route::Handle || !material_colour(pm)) continue;
        std::array<f32, 4> value = property_of(pm, pm.routes.colour.handle_or_input)->value;
        value[0] = to_linear(srgb.r);
        value[1] = to_linear(srgb.g);
        value[2] = to_linear(srgb.b);
        edit.params.push_back({pm.ref, scope_of(e, pm), pm.routes.colour.handle_or_input, value});
    }
    return edit;
}

// Writes inside the material edit the caller opened.
bool write(Shell& s, ColourEdit& edit, TintBodies* bodies) {
    bool ok = true;
    const auto keep = [&](const Status& status) {
        report(s, status);
        ok = ok && status.ok();
    };
    for (const SourceEdit& own : edit.sources) {
        if (ok) keep(s.controller.set_colour_source(own.ids, own.source, {edit.srgb.r, edit.srgb.g, edit.srgb.b, 1.f}));
    }
    for (const ParamEdit& p : edit.params) {
        if (ok) keep(s.controller.set_material_param(p.ref, p.scope, p.name, p.value));
    }
    for (std::size_t i = 0; bodies != nullptr && ok && i < bodies->size(); ++i) {
        Result<model::TextureBody>& body = (*bodies)[i];
        const TintDrag&             tint = edit.tints[i];
        if (!body.has_value()) keep(Status(std::vector<Diagnostic>(body.diagnostics().begin(), body.diagnostics().end())));
        else keep(s.controller.apply_texture_tint(tint.ref, tint.scope, tint.target, tint.linear, tint.mode, std::move(body.value()), tint.hue));
    }
    return ok;
}

void end_live(Shell& s, LookUi& l) {
    s.controller.end_material_edit();
    l.live = false;
    l.revision = ~u64{0};
}

// One value being changed: `make` returns the edit for the materials as they are now.
template <class Make>
void follow(Shell& s, LookUi& l, FieldState state, Make make) {
    if (state == FieldState::Idle) return;
    const auto depth = [&] { return s.session().commands().undo_depth(); };
    if (state == FieldState::Preview && l.shown.size() > kMostLiveObjects) return;
    if (state == FieldState::Cancelled) {
        if (!l.live) return;
        end_live(s, l);
        if (depth() > l.live_depth) s.controller.undo();
        return;
    }
    if (!l.live) {
        s.controller.begin_material_edit();
        l.live = true;
        l.live_depth = depth();
    }
    l.live_frame = ImGui::GetFrameCount();
    ColourEdit edit = make();
    const bool ok = write(s, edit, nullptr);
    if (ok && state == FieldState::Preview) return;
    if (ok) report(s, s.controller.share_equal_looks(l.shown));
    end_live(s, l);
    if (!ok && depth() > l.live_depth) s.controller.undo();
}

void start_colour_job(Shell& s, LookUi& l, EditUi& e, const Plan& plan, ColourEdit edit) {
    for (const std::size_t index : with_farther(plan.coloured, plan)) {
        const PanelMaterial& pm = e.materials[index];
        if (pm.routes.colour.route != codecs::Route::TextureTint || !material_colour(pm)) continue;
        const auto now = std::ranges::find(pm.tints, pm.routes.colour.handle_or_input, &model::TextureTint::input);
        std::optional<TintDrag> tint = read_tint(s, e, pm, pm.routes.colour.handle_or_input, now != pm.tints.end() ? std::optional(now->mode) : std::nullopt);
        if (!tint) return;   // it said why
        tint->linear = {to_linear(edit.srgb.r), to_linear(edit.srgb.g), to_linear(edit.srgb.b)};
        if (now != pm.tints.end()) tint->hue = now->hue;
        if (tint->mode == model::TintMode::HueShift) tint->hue.to = importers::hue_degrees(edit.srgb);
        edit.tints.push_back(std::move(*tint));
    }
    struct Input {
        importers::DecodedChain chain;
        Rgb                     linear;
        model::TintMode         mode;
        model::HueShift         hue;
    };
    std::vector<Input> inputs;
    for (TintDrag& tint : edit.tints) inputs.push_back({std::move(tint.chain), tint.linear, tint.mode, tint.hue});
    // Encoding a large texture takes seconds, so it runs beside the frame and the whole edit lands when it is done.
    std::future<TintBodies> bodies = ui::app_async([inputs = std::move(inputs)] {
        TintBodies out;
        for (const Input& in : inputs) out.push_back(importers::tint_texture(in.chain, in.chain.dxgi_format, in.linear, in.mode, in.hue));
        return out;
    });
    l.job = ColourJob{std::move(edit), l.shown, s.controller.document_generation(), std::move(bodies)};
    l.state.colouring = true;
}

void poll_colour_job(Shell& s, LookUi& l) {
    if (!l.job || l.live || s.controller.material_edit_open()) return;
    if (l.job->bodies.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    TintBodies bodies = l.job->bodies.get();
    ColourJob  job = std::move(*l.job);
    l.job.reset();
    l.revision = ~u64{0};
    if (job.generation != s.controller.document_generation()) return;   // another map is open
    std::erase_if(job.actors, [&](ActorId id) { return model::find_actor(s.controller.document(), id) == nullptr; });
    if (job.actors.empty()) return;   // all deleted meanwhile

    // "Only the selected" is read from the selection, and the user may have picked something else meanwhile.
    const std::vector<ActorId> now(s.controller.selection().actors().begin(), s.controller.selection().actors().end());
    const std::vector<LightId> lights(s.controller.selection().lights().begin(), s.controller.selection().lights().end());
    const bool moved_on = now != job.actors;
    if (moved_on) s.controller.select(job.actors, ui::SelectMode::Replace);
    const std::size_t depth = s.session().commands().undo_depth();
    s.controller.begin_material_edit();
    const bool ok = write(s, job.edit, &bodies);
    if (ok) report(s, s.controller.share_equal_looks(job.actors));
    s.controller.end_material_edit();
    if (!ok && s.session().commands().undo_depth() > depth) s.controller.undo();
    if (!moved_on) return;
    s.controller.select(now, ui::SelectMode::Replace);
    for (const LightId light : lights) s.controller.select_light(light, true);
}

// A ring takes the colour of the launch tube it stands in: the one thing here that a move can change.
std::optional<ActorId> tube_of(Shell& s, std::span<const ActorId> actors) {
    const model::Document& doc = s.session().document();
    const model::Actor*    actor = actors.size() == 1 ? model::find_actor(doc, actors.front()) : nullptr;
    const std::optional<bakes::ScriptColourSite> site = actor != nullptr ? bakes::script_colour_site(doc, *actor) : std::nullopt;
    return site ? std::optional<ActorId>(site->var.actor) : std::nullopt;
}

bool tube_changed(Shell& s, LookUi& l, std::span<const ActorId> actors) {
    if (l.placed == s.doc_revision) return false;
    l.placed = s.doc_revision;
    return tube_of(s, actors) != l.tube;
}

}  // namespace

const State& sync(Shell& s, std::span<const ActorId> actors) {
    LookUi& l = look_ui();
    EditUi& e = edit_ui();
    if (l.live && l.live_frame < ImGui::GetFrameCount() - 1) end_live(s, l);   // its field is no longer drawn: keep what it reached
    finish_gesture(s, e);
    poll_job(s, e);
    poll_slot_job(s, e);
    poll_colour_job(s, l);
    if (e.tint && e.tint->dirty && std::chrono::steady_clock::now() - e.tint->shown >= std::chrono::milliseconds(66)) preview_tint(s, *e.tint);
    const bool same = std::ranges::equal(actors, l.shown);
    if (same && l.revision == s.controller.looks_revision() && e.details && !tube_changed(s, l, actors)) {
        if (l.reading) read_look(s, l, e, actors);
        return l.state;
    }
    if (!same) {
        if (l.live) end_live(s, l);
        l.all_alike = false;
        e.drop_refusal.clear();
    }
    l.shown.assign(actors.begin(), actors.end());
    l.revision = s.controller.looks_revision();
    l.placed = s.doc_revision;
    l.tube = tube_of(s, actors);
    e.details = true;
    const bool read = rebuild_edits(s, e, actors);
    e.scope = l.all_alike ? codecs::EditScope::Everywhere : codecs::EditScope::OnlySelected;
    if (!read) {
        l.revision = ~u64{0};   // asks again with the next frame
        l.takes_game_look = false;
        l.plans.clear();
        l.reading.reset();
        l.state = State{.reading = true, .all_alike = l.all_alike};
        return l.state;
    }
    rebuild_look(s, l, e, actors);
    return l.state;
}

void set_all_alike(bool on) {
    look_ui().all_alike = on;
    look_ui().revision = ~u64{0};
}

void colour_changed(Shell& s, std::size_t part, FieldState state, const Rgb& srgb) {
    LookUi& l = look_ui();
    EditUi& e = edit_ui();
    if (part >= l.plans.size()) return;
    const bool tints = std::ranges::any_of(with_farther(l.plans[part].coloured, l.plans[part]), [&](std::size_t i) {
        return e.materials[i].routes.colour.route == codecs::Route::TextureTint && material_colour(e.materials[i]).has_value();
    });
    if (tints) {
        if (state != FieldState::Final) return;
        if (l.job) return log(s, LogLevel::Info, "The last colour is still being put on its texture. Try again in a moment.");
        return start_colour_job(s, l, e, l.plans[part], colour_edit(e, l.plans[part], srgb));
    }
    follow(s, l, state, [&] { return colour_edit(e, l.plans[part], srgb); });
}

void shine_changed(Shell& s, std::size_t part, FieldState state, const NumberEdit& typed) {
    LookUi& l = look_ui();
    EditUi& e = edit_ui();
    if (part >= l.plans.size()) return;
    if (state == FieldState::Idle) return;
    if (!l.live) l.rough_before = roughness_by_object(e);
    follow(s, l, state, [&] {
        const std::vector<f32> before = roughness_before(e, l.rough_before);
        ColourEdit             edit;
        for (const std::size_t index : with_farther(l.plans[part].materials, l.plans[part])) {
            const PanelMaterial&        pm = e.materials[index];
            const codecs::PropertyInfo* rough = roughness_of(pm);
            if (rough == nullptr) continue;
            std::array<f32, 4> value = rough->value;
            value[0] = static_cast<f32>(1.0 - typed.on((1.0 - before[index]) * 100.0) / 100.0);
            edit.params.push_back({pm.ref, scope_of(e, pm), rough->name, value});
        }
        return edit;
    });
}

namespace {

// `part`: into the plans. None: every part of the objects shown.
void replace_picture(Shell& s, std::optional<std::size_t> part) {
    const LookUi& l = look_ui();
    const EditUi& e = edit_ui();
    Result<std::vector<ui::PicturePlace>> found = ui::picture_places(s.controller, l.shown, std::nullopt);
    if (!found.has_value()) return report(s, Status(std::vector<Diagnostic>(found.diagnostics().begin(), found.diagnostics().end())));
    std::vector<ui::PicturePlace> places = std::move(found.value());
    if (part) {
        const std::vector<std::size_t> materials = with_farther(l.plans[*part].materials, l.plans[*part]);
        std::erase_if(places, [&](const ui::PicturePlace& p) {
            return std::ranges::none_of(materials, [&](std::size_t i) { return e.materials[i].ref.stock == p.ref.stock; });
        });
    }
    if (e.scope == codecs::EditScope::Everywhere)
        for (ui::PicturePlace& place : places) place.scope = codecs::EditScope::Everywhere;
    const std::vector<ActorId> objects = l.shown;
    if (const fs::path file = pick_image_file(); !file.empty()) put_picture_into(s, objects, std::move(places), picture_from_file(file));
}

}  // namespace

void picture_row(Shell& s, std::size_t part) {
    const LookUi& l = look_ui();
    MaterialUi&   m = material_ui();
    if (part >= l.plans.size() || part >= l.state.parts.size()) return;
    const std::optional<u64> picture = l.state.parts[part].picture;
    const bool               none = picture == u64{0};
    m.frame = static_cast<u64>(ImGui::GetFrameCount());
    ImGui::PushID("picture");
    const float label_w = std::min(px(102.f), ImGui::GetContentRegionAvail().x * 0.42f);   // as in material_button
    const float left = ImGui::GetCursorPosX();
    ImGui::AlignTextToFramePadding();
    kit::TextColored(to_vec4(tok::text_2), "Picture");
    ImGui::SameLine(left + label_w + px(8.f));
    if (picture && !none) {
        draw_texture_picture(s, m, *picture, px(40.f));
        ImGui::SameLine();
    } else if (!picture) {
        kit::TextUnformatted("Mixed");
        ImGui::SameLine();
    }
    if (kit::Button(ui::shown_text(none ? "Add a picture..." : "Replace..."))) {
        if (l.state.parts.size() > 1) ImGui::OpenPopup("where");
        else replace_picture(s, std::nullopt);
    }
    item_tooltip("ux2.look.picture");
    if (ImGui::BeginPopup("where")) {
        if (kit::Selectable(kit::label("On all parts..."))) replace_picture(s, std::nullopt);
        if (kit::Selectable(kit::label("Only on this part..."))) replace_picture(s, part);
        ImGui::EndPopup();
    }
    ImGui::PopID();
}

void material_button(Shell& s, std::size_t part) {
    LookUi&     l = look_ui();
    EditUi&     e = edit_ui();
    MaterialUi& m = material_ui();
    if (part >= l.plans.size() || part >= l.state.parts.size()) return;
    const Plan        plan = l.plans[part];
    const std::string name = l.state.parts[part].material;
    build_level_lists(s, m);
    ImGui::BeginGroup();
    const float label_w = std::min(px(102.f), ImGui::GetContentRegionAvail().x * 0.42f);   // the columns of fields.cpp
    const float left = ImGui::GetCursorPosX();
    ImGui::AlignTextToFramePadding();
    kit::TextColored(to_vec4(tok::text_2), "Material");
    ImGui::SameLine(left + label_w + px(8.f));
    kit::BeginDisabled(plan.slot == kNoSlot, "why.material.no_slots");
    if (kit::Button(ui::shown_text((name + "###swap").c_str()))) {
        m.filter[0] = '\0';
        ImGui::OpenPopup("swap");
    }
    kit::EndDisabled();
    item_tooltip("ux2.look.material");
    if (plan.slot != kNoSlot) swap_popup(s, m, plan.shown_slot, plan.models, plan.slot, g_host == Host::Window ? e.scope : codecs::EditScope::OnlySelected);
    ImGui::EndGroup();
    if (g_host == Host::Window) return;   // each slot below takes a dropped material itself
    if (plan.slot == kNoSlot || plan.models.size() != 1) return;
    slot_drop_target(s, e, l.shown, plan.slot);
    if (e.drop_slot == plan.slot && !e.drop_refusal.empty()) kit::TextColored(to_vec4(tok::warn), kit::format("%s", e.drop_refusal.c_str()));
}

namespace {

// False while one of the materials the part's edits write to can't be split off for the selected ones.
bool may_change(const LookUi& l, const EditUi& e, std::size_t part) {
    return part < l.plans.size() && std::ranges::none_of(with_farther(l.plans[part].materials, l.plans[part]),
                                                         [&](std::size_t i) { return i < e.materials.size() && held_back(e, e.materials[i]); });
}

// Ends a drag whose field is gone and lands finished work, also while neither place is drawn.
void tick(Shell& s) {
    LookUi& l = look_ui();
    if (l.live && l.live_frame < ImGui::GetFrameCount() - 1) end_live(s, l);
    poll_colour_job(s, l);
}

}  // namespace
}  // namespace look

namespace {

void applies_to(const EditUi& e) {
    const std::size_t count = e.built_for.size();
    int               everyone = e.scope == codecs::EditScope::Everywhere ? 1 : 0;
    kit::TextUnformatted("Applies to:");
    const std::string alone = count == 1 ? "Only the selected object" : "Only the " + std::to_string(count) + " selected objects";
    if (kit::RadioButton(ui::shown_text(alone.c_str()), &everyone, 0)) look::set_all_alike(false);
    if (ImGui::GetContentRegionAvail().x > px(460.f)) ImGui::SameLine();
    if (kit::RadioButton("Every object that shares it", &everyone, 1)) look::set_all_alike(true);
    if (e.scope == codecs::EditScope::OnlySelected) {
        note("The selected ones get their own copy of their model and materials first, so nothing else changes.");
    } else if (e.model_users > 0) {
        note("Swap, Customize and Paint change all " + std::to_string(e.model_users) + " objects of this model. A value changes every object that uses that material.");
    } else {
        note("Another material goes on every object of the selected models. A value changes every object that uses that material.");
    }
}

void change_together(Shell& s, const look::State& state) {
    kit::SubHeading(ui::shown_text(("All " + std::to_string(edit_ui().built_for.size()) + " objects together").c_str()));
    for (std::size_t i = 0; i < state.parts.size(); ++i) {
        ImGui::PushID(static_cast<int>(i));
        kit::BeginDisabled(!look::may_change(look::look_ui(), edit_ui(), i), "why.material.shared_only");
        draw_look_fields(s, state, i);
        kit::EndDisabled();
        ImGui::PopID();
    }
}

// The selected objects where they wear `worn`. No targets: a message said why.
ui::WornTargets worn_targets(Shell& s, u64 worn, codecs::EditScope scope) {
    ui::WornTargets found = ui::targets_wearing(s.controller, worn, scope);
    switch (found.refusal) {
        case ui::WornTargets::Refusal::None: break;
        case ui::WornTargets::Refusal::NoneFits: message(s, "None of the selected objects can take another material here."); break;
        case ui::WornTargets::Refusal::AllLocked:
            message(s, found.locked == 1 ? "The object is locked, so it stays as it is. Unlock it in Scene first."
                                         : "The objects are locked, so they stay as they are. Unlock them in Scene first.");
            break;
        case ui::WornTargets::Refusal::LockedCopy: message(s, "A locked object shares this material and would change too, so nothing was changed. Unlock it in Scene first."); break;
        case ui::WornTargets::Refusal::SharedImport:
            message(s, "This is an imported model, and all its copies share its materials. To change them all, choose \"Every object that shares it\" on the page Selected object of the Materials window, then try again.");
            break;
    }
    return found;
}

void tell_locked(Shell& s, std::size_t locked) {
    if (locked > 0) message(s, locked == 1 ? "One locked object stays as it is." : std::to_string(locked) + " locked objects stay as they are.");
}

// The window's "Applies to". Its page Selected object may not have been drawn since the last pick, which starts at Only selected.
codecs::EditScope window_scope(const Shell& s) {
    const HostScope     window(Host::Window);
    const look::LookUi& l = look::look_ui();
    return l.all_alike && std::ranges::equal(l.shown, s.controller.selection().actors()) ? codecs::EditScope::Everywhere : codecs::EditScope::OnlySelected;
}

void put_on_selected(Shell& s, ResourceId material, u64 worn) {
    const codecs::EditScope scope = window_scope(s);
    const ui::WornTargets   found = worn_targets(s, worn, scope);
    std::string             refusal;
    if (found.targets.empty()) return;
    if (assign_checked(s.controller, found.targets, material, scope, refusal)) tell_locked(s, found.locked);
    else message(s, refusal);
}

}  // namespace

void draw_put_on_selected(Shell& s, const ui::MaterialSummary& material) {
    static std::vector<std::pair<u64, std::string>> worn;   // read when the button is pressed: many objects take a while
    const std::span<const ActorId> selected = s.controller.selection().actors();
    const char* label = window_scope(s) == codecs::EditScope::Everywhere ? ICON_LC_REPLACE "  Put it on the selected objects and all their copies"
                        : selected.size() == 1                           ? ICON_LC_REPLACE "  Put it on the selected object"
                                                                         : ICON_LC_REPLACE "  Put it on the selected objects";
    if (kit::Button(ui::shown_text(label))) {
        worn.clear();
        const std::vector<ui::MaterialSummary> own = ui::project_materials(s.controller);
        for (const auto& slots : s.controller.prop_material_slots(selected)) {
            for (const ui::EditorController::PropMaterialSlot& slot : slots) {
                if (slot.material == material.key || std::ranges::find(worn, slot.material, &std::pair<u64, std::string>::first) != worn.end()) continue;
                const auto yours = std::ranges::find(own, slot.material, &ui::MaterialSummary::key);
                worn.emplace_back(slot.material, yours != own.end() ? display_label(s.controller, *yours) + " (yours)" : plain_material_label(s, slot.named));
            }
        }
        if (worn.empty()) message(s, "None of the selected objects can take another material here.");
        else if (worn.size() == 1) put_on_selected(s, material.id, worn.front().first);
        else ImGui::OpenPopup("put on");
    }
    if (ImGui::IsItemHovered()) kit::SetTooltip("Takes the place of one of their materials. One undo step.");
    if (!ImGui::BeginPopup("put on")) return;
    kit::TextDisabled("In place of");
    for (const auto& [key, name] : worn) {
        if (kit::Selectable(kit::label((name + "##" + std::to_string(key)).c_str()))) put_on_selected(s, material.id, key);
    }
    ImGui::EndPopup();
}

void make_own_for_selected(Shell& s, const ui::MaterialSource& from, u64 worn, std::string label, codecs::EditScope scope, bool open_layers) {
    const ui::WornTargets found = worn_targets(s, worn, scope);
    if (found.targets.empty()) return;
    if (label.empty()) label = name_for_copy(s, worn, *found.targets.front().prop);
    const Result<ResourceId> made = customize_material(s.controller, from, found.targets, scope, std::move(label));
    if (!made.has_value()) return message(s, made.diagnostics().empty() ? "The material could not be made." : made.diagnostics().front().message);
    tell_locked(s, found.locked);
    if (open_layers) open_material_layers(s, made.value());
    else open_material_editor(s, made.value());
}

void draw_object_materials(Shell& s) {
    const std::vector<ActorId> selected(s.controller.selection().actors().begin(), s.controller.selection().actors().end());
    if (selected.empty()) {
        empty_hint(ICON_LC_PALETTE, "Select an object to see and change its colours and materials, or pick a material in the list.");
        return;
    }
    const HostScope window(Host::Window);
    MaterialUi&     m = material_ui();
    EditUi&         e = edit_ui();
    if (!std::ranges::equal(selected, e.built_for)) close_surfaces(s, e);
    e.drawn_frame = ImGui::GetFrameCount();
    const look::State state = look::sync(s, selected);   // a copy: an edit below reads the objects again
    build_level_lists(s, m);
    m.frame = static_cast<u64>(ImGui::GetFrameCount());

    const bool locked = std::ranges::any_of(selected, [&](ActorId id) { return actor_locked(s, id); });
    if (locked) note("Some of the selected objects are locked, so nothing can be changed here. Unlock them in Scene first.");
    kit::BeginDisabled(locked, "why.object.locked");
    if (!e.prop_slots.empty() || !e.materials.empty()) applies_to(e);
    if (state.reading) note("Reading the selected objects...");
    if (state.colouring) note("Colouring the texture. It shows in a moment.");
    prop_colours(s, e, selected);
    // Objects of one model have every value of their slots below, for all of them at once.
    if (selected.size() > 1 && e.prop_slots.empty() && !state.parts.empty()) change_together(s, state);
    if (!e.prop_slots.empty()) draw_slots(s, m, e, selected);
    other_materials(s, e);
    if (!state.reading && e.prop_slots.empty() && e.materials.empty()) note("This has no material of the game to change.");
    if (look::look_ui().takes_game_look) {
        kit::BeginDisabled(e.scope == codecs::EditScope::OnlySelected && e.model_users > 1, "why.material.import_copies");
        stock_look(s, m, selected.front());
        kit::EndDisabled();
    }
    kit::EndDisabled();
    draw_new_material(s.controller, e.dialog, s.content_revision);
    if (e.dialog.created) open_material_editor(s, *std::exchange(e.dialog.created, std::nullopt));
}

void tick_material_edits(Shell& s) {
    for (const Host host : {Host::Details, Host::Window}) {
        const HostScope in(host);
        EditUi&         e = edit_ui();
        finish_gesture(s, e);
        poll_job(s, e);
        poll_slot_job(s, e);
        look::tick(s);
        if (!e.surfaces.empty() && e.drawn_frame < ImGui::GetFrameCount() - 1) close_surfaces(s, e);
    }
}

namespace {

const PanelRegistration kMaterialPanel{{
    .id = "Material",
    .title = "Material",
    .icon = ICON_LC_PALETTE,
    .slot = DockSlot::Right,
    .order = 2,
    .body = draw_object_materials,
}};

}  // namespace

void run_surface_request(Shell& s, const SurfaceRequest& request) {
    EditUi& e = edit_ui();
    const codecs::MaterialRef ref{request.key, request.material};
    Result<ui::EditorController::MaterialSlot> slot = s.controller.material_slot(ref, Symbol64{request.input});
    if (!slot.has_value()) {
        report(s, Status(std::vector<Diagnostic>(slot.diagnostics().begin(), slot.diagnostics().end())));
        return;
    }
    if (request.kind == SurfaceRequest::Kind::SavePng) {
        save_slot_png(s, ref, slot.value());
        return;
    }
    if (!slot.value().why.empty()) {
        log(s, LogLevel::Warning, slot.value().why);
        return;
    }
    if (e.slot_job) {
        log(s, LogLevel::Info, "Another image is still importing. Replace this map once " + e.slot_job->file_name + " is in.");
        return;
    }
    // The write set_material dispatches a tex: socket to (the custom material's own key and resource, Everywhere);
    // the file import runs off the frame, as every Replace does.
    const bool reload = request.kind == SurfaceRequest::Kind::Reload && slot.value().source;
    start_import(s, e, ref, codecs::EditScope::Everywhere, slot.value(), reload ? slot.value().source->file : pick_image_file());
}

void poll_surface_jobs(Shell& s) { poll_slot_job(s, edit_ui()); }

void shutdown_material() {
    material_ui().thumbs.stop();
    stop_material_layer_bakes();
    for (const Host host : {Host::Details, Host::Window}) {
        const HostScope in(host);
        if (edit_ui().job) edit_ui().job->body.wait();
    }
}

}  // namespace echo::shell
