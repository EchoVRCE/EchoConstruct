#include "screens_page.hpp"
#include "ui_mode.hpp"
#include <echo/persistence/minted_name.hpp>
#include <echo/foundation/data_overlay.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/foundation/hex_key.hpp>

#include <ui/app_jobs.hpp>
#include <ui/evidence_gate.hpp>
#include <ui/feature_keys.hpp>
#include <ui/value_sources.hpp>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <future>
#include <iostream>
#include <map>
#include <memory>
#include <tuple>
#include <utility>
#include <vector>

#include <imgui.h>
#include <lucide_icons.h>
#include <echo/codecs/ui_canvas.hpp>
#include <echo/codecs/ui_canvas_add.hpp>
#include <echo/document-model/ui_canvas_edits.hpp>
#include <echo/persistence/canvas_edits.hpp>
#include <echo/persistence/project.hpp>
#include <echo/persistence/stock_kiosks.hpp>
#include <echo/renderer/canvas_raster.hpp>
#include <echo/scripting/screen_buttons.hpp>
#include <ui/screen_edits.hpp>
#include <ui/stock_scripts.hpp>
#include <echo/scripting/script_rekey.hpp>
#include <ui/gamemode_display.hpp>
#include <ui/gamemode_screen.hpp>
#include <ui/gamemode_view.hpp>
#include <ui/handle_math.hpp>
#include <ui/screen_catalog.hpp>
#include <ui/screen_kinds.hpp>
#include <ui/screen_model.hpp>
#include <ui/game_names.hpp>
#include <ui/id_name_snapshot.hpp>
#include <ui/session.hpp>
#include <ui/shell_layout.hpp>
#include <ui/stock_scripts.hpp>

#include "colour_field.hpp"
#include "command_hooks.hpp"
#include "commands.hpp"
#include "dock_layout.hpp"
#include "editors/canvas_editor.hpp"
#include "gizmo_overlay.hpp"
#include "graph_panel.hpp"
#include "panels.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"

namespace echo::ui::inspect::canvas {
// editors/canvas_editor.cpp: a text's size, alignment and font, the same controls as on the Inspector card.
std::optional<ui::screen_edits::TextStyle> text_style_fields(const codecs::CanvasDoc&, const codecs::CanvasElement&, int index);
}  // namespace echo::ui::inspect::canvas

namespace echo::shell {
namespace {

ImU32 with_alpha(ImU32 colour, u8 alpha) {
    return (colour & ~IM_COL32_A_MASK) | (static_cast<ImU32>(alpha) << IM_COL32_A_SHIFT);
}

using codecs::CanvasDoc;
using codecs::CanvasElement;
using codecs::CanvasField;
using Rect = std::array<f32, 4>;

constexpr render::PreviewSlot kSlot = render::PreviewSlot::Page;
constexpr f32 kHandle = 4.f;   // half the side of a resize handle, in screen pixels

struct Drag {
    enum class Kind : u8 { None, Move, Resize } kind{};
    int    element{-1};
    int    handle{-1};   // 0 top-left, then clockwise: 1 top, 2 top-right, 3 right, 4 bottom-right, 5 bottom, 6 bottom-left, 7 left
    ImVec2 start{};
    Rect   from{}, to{};
};

struct PageState {
    u64                        canvas{};
    std::optional<ActorId>     actor;
    u32                        row{ui::ScreenEntry::kNoRow};         // CanvasRowSet row: moves when an edit re-inserts the actor
    u32                        actor_row{ui::ScreenEntry::kNoRow};   // the row among its actor's canvas rows: the identity
    std::vector<ScreenPageRef> pages;
    int                        selected{-1};
    f32                        zoom{1.f};
    bool                       fit{true};
    ImVec2                     pan{};
    Drag                       drag;
    int                        text_owner{-1};
    std::array<char, 1024>     text{};
    bool                       focus_text{};
    int                        colour_owner{-1};
    std::array<f32, 4>         colour{};
    int                        geometry_owner{-1};
    std::array<f32, 4>         geometry{};   // x, y, width, height in canvas pixels
    std::future<Result<ui::screen_edits::OwnImage>> picture;   // a picture file being read, off the UI thread
    std::optional<ActorId>     picture_actor;
    u32                        picture_row{};
    std::optional<u64>         picture_replaces;   // the image element it replaces (its name symbol); none adds a new one
    bool                       open_new{};         // the Gameplay menu's New screen: open the chooser on the next draw
    std::string                problem;
    std::array<char, 64>       filter{};
    bool                       focus{};
    // Last frame's canvas mapping: screen = origin + px * scale.
    ImVec2                     origin{};
    f32                        scale{1.f};
    ImVec2                     viewport_pos{};
    ScreensPageView            last;
    const void*                preview_quads{};
    std::shared_ptr<const ui::ScreenView> view;
    u64                        branches_generation{~u64{0}};
    std::map<u64, Result<std::vector<script::ButtonBranch>>> branches;   // by element name symbol
    u64                        sent_generation{~u64{0}};
    std::map<u64, std::vector<u64>> sent;   // events each script sends, by asset
    ui::screen_edits::NewScreen new_screen;       // the chooser's choice so far
    bool                       new_at_view{true};  // placed at the middle of the view, not at new_screen.at
    std::optional<ui::screen_edits::NewScreen> new_chosen;   // picked; placed once its level is loaded
    std::string                new_problem;      // why New screen added nothing
    std::optional<ActorId>     open_made;        // the screen New screen made, opened once the catalog lists it
    int                        open_made_frames{};
    std::optional<u64>         select_sym;       // the element an Add made (its name symbol), selected once the view has it
    std::shared_ptr<const ui::ScreenView> hidden_of;   // the view `hidden` lists
    std::vector<std::string>   given;              // view's elements by index: the name an added one was given, else ""
    std::vector<std::string>   plain;              // view's elements by index: what the Screen page calls each
    std::vector<u32>           hidden;
    ui::ScreenStart            start;              // what the preview shows: the level's start, or the state picked
    std::shared_ptr<const ui::CanvasParts> parts;  // of the preview
    std::vector<bool>          out_of_view;        // view's elements by index: not in the preview
    int                        reveal{-1};         // the element the list opens its groups for
};
PageState   g;
std::string g_mutant;   // the selftest's must-fails: stale-preview, overlay-offset
const CanvasField* field_of(const CanvasElement& e, std::string_view path) {
    for (const CanvasField& f : e.fields)
        if (f.path == path) return &f;
    return nullptr;
}

std::string text_at(const CanvasDoc& doc, const CanvasField& f) {
    const char* at = reinterpret_cast<const char*>(doc.bytes.data() + f.offset);
    return std::string(at, strnlen(at, f.width));
}

std::optional<Rect> lanes_at(const CanvasDoc& doc, const CanvasElement& e, std::string_view path) {
    const CanvasField* f = field_of(e, path);
    if (f == nullptr || f->width != 16) return std::nullopt;
    return model::canvas_f32x4({doc.bytes.data() + f->offset, 16});
}

const char* kind_name(u32 kind_code) {
    switch (static_cast<codecs::UiPrimType>(kind_code)) {
        case codecs::UiPrimType::Text: return "Text";
        case codecs::UiPrimType::Group: return "Panel";
        case codecs::UiPrimType::Sprite: return "Image";
        case codecs::UiPrimType::ChildCanvas: return "Sub-canvas";
    }
    return "Other";
}

bool is_button(const ui::ScreenView& v, int i) {
    return std::any_of(v.buttons.begin(), v.buttons.end(), [&](const ui::ScreenButton& b) { return static_cast<int>(b.element) == i; });
}

std::string element_label(const ui::ScreenView& v, int i) {
    const CanvasElement& e = v.doc.elements[i];
    const bool  named = &v == g.view.get() && static_cast<std::size_t>(i) < g.given.size() && !g.given[i].empty();
    std::string label = std::string(kind_name(e.kind_code)) + "  " + (named ? g.given[i] : foundation::id_name(e.name_sym, foundation::IdKind::Element));
    if (const CanvasField* text = field_of(e, "text")) {
        const std::string shown = text_at(v.doc, *text);
        if (!shown.empty()) label += "  \"" + shown.substr(0, 24) + (shown.size() > 24 ? "...\"" : "\"");
    }
    if (is_button(v, i)) label += "  [button]";
    return label;
}

// An edit gives the actor its own copy of the canvas, so a level screen is followed by its actor and row, not its id.
const ui::ScreenEntry* current_entry() {
    const ui::ScreenCatalog& c = screen_catalog();
    if (g.actor) {
        for (const ui::ScreenEntry& e : c.level)
            if (e.actor == g.actor && e.actor_row == g.actor_row) return &e;
        return nullptr;
    }
    for (const std::vector<ui::ScreenEntry>* list : {&c.menus, &c.library, &c.level})
        for (const ui::ScreenEntry& e : *list)
            if (e.canvas == g.canvas && !e.actor) return &e;
    return nullptr;
}

// "Jumbotron screen 3  (Score board)": the object as Scene lists it, then what the game calls the picture on it.
std::string entry_label(Shell& s, const ui::ScreenEntry& e) {
    std::string label = screen_name(s, e.actor, e.canvas);
    const std::vector<model::Actor>& actors = s.session().document().actors;
    const model::Actor* on = e.actor ? model::find_actor(s.session().document(), *e.actor) : nullptr;
    if (const std::size_t at = on != nullptr ? static_cast<std::size_t>(on - actors.data()) : actors.size(); at < std::min(actors.size(), s.outline.size())) {
        const std::string& listed = s.outline[static_cast<u32>(at)].label;
        if (!listed.empty()) label = listed.starts_with(label) ? listed : listed + "  (" + label + ")";
    }
    if (e.pages > 1) label += "  (page " + std::to_string(e.page) + " of " + std::to_string(e.pages) + ")";
    if (e.buttons > 0) label += "  " + std::to_string(e.buttons) + " buttons";
    return label;
}

bool editable(const ui::ScreenEntry* e) { return g.actor.has_value() && e != nullptr && e->editable; }

bool apply_values(Shell& s, std::vector<persist::CanvasValue> values, const char* label) {
    if (!g.actor) return false;
    Result<persist::AuthoredCommand> cmd = persist::author_actor_canvas_edits(s.session().document(), *g.actor, std::move(values), label, g.actor_row);
    if (!cmd.ok()) {
        g.problem = cmd.diagnostics().empty() ? std::string("no reason was given") : cmd.diagnostics().front().message;
        return false;
    }
    // Through the controller, so the edit publishes its scene delta and the canvases rewire.
    const Status applied = s.controller.submit_command(std::move(cmd.value()), label);
    g.problem = applied.ok() || applied.diagnostics().empty() ? std::string() : applied.diagnostics().front().message;
    return applied.ok();
}

// The fields the game lays the element out by: an added element's add record, a stock element's offsets.
bool commit_rect(Shell& s, const ui::ScreenView& v, int index, const Rect& rect) {
    if (!g.actor) return false;
    const Status moved = ui::screen_edits::layout(s.controller, *g.actor, g.actor_row, v.doc.elements[index].name_sym, rect);
    g.problem = moved.ok() || moved.diagnostics().empty() ? std::string() : moved.diagnostics().front().message;
    return moved.ok();
}

void open_entry(Shell& s, u64 canvas, std::optional<ActorId> actor, u32 row) {
    const bool same = g.actor == actor && g.row == row && g.canvas == canvas;
    if (!same) {
        g.selected = -1;
        g.drag = {};
        g.text_owner = g.colour_owner = g.geometry_owner = -1;
        g.problem.clear();
        g.fit = true;
        g.view.reset();
        g.start = {};
    }
    g.canvas = canvas;
    g.actor = actor;
    g.row = row;
    g.actor_row = ui::ScreenEntry::kNoRow;
    if (actor)
        for (const ui::ScreenEntry& e : screen_catalog().level)
            if (e.actor == actor && e.row == row) g.actor_row = e.actor_row;
    g.pages = actor ? screen_pages(s, *actor, row) : std::vector<ScreenPageRef>{};
}

ImVec2 to_screen(f32 x, f32 y) { return ImVec2(g.origin.x + x * g.scale, g.origin.y + y * g.scale); }

// The overlay's box for an element. overlay-offset (must-fail) draws it one height low:
// half a height stays inside slack when the glyphs fill the lower half of a tall box.
Rect overlay_rect(const Rect& r) {
    const f32 shift = g_mutant == "overlay-offset" ? r[3] - r[1] : 0.f;
    const ImVec2 a = to_screen(r[0], r[1] + shift), b = to_screen(r[2], r[3] + shift);
    return {a.x, a.y, b.x, b.y};
}

std::array<ImVec2, 8> handle_points(const Rect& o) {
    const f32 mx = (o[0] + o[2]) * 0.5f, my = (o[1] + o[3]) * 0.5f;
    return {ImVec2(o[0], o[1]), ImVec2(mx, o[1]), ImVec2(o[2], o[1]), ImVec2(o[2], my),
            ImVec2(o[2], o[3]), ImVec2(mx, o[3]), ImVec2(o[0], o[3]), ImVec2(o[0], my)};
}

Rect dragged(const Drag& d, ImVec2 delta) {
    Rect r = d.from;
    if (d.kind == Drag::Kind::Move) {
        r[0] += delta.x, r[2] += delta.x, r[1] += delta.y, r[3] += delta.y;
        return r;
    }
    const int h = d.handle;
    if (h == 0 || h == 6 || h == 7) r[0] = std::min(r[0] + delta.x, r[2] - 1.f);
    if (h == 2 || h == 3 || h == 4) r[2] = std::max(r[2] + delta.x, r[0] + 1.f);
    if (h == 0 || h == 1 || h == 2) r[1] = std::min(r[1] + delta.y, r[3] - 1.f);
    if (h == 4 || h == 5 || h == 6) r[3] = std::max(r[3] + delta.y, r[1] + 1.f);
    return r;
}

bool in_view(int i) { return static_cast<std::size_t>(i) >= g.out_of_view.size() || !g.out_of_view[static_cast<std::size_t>(i)]; }

// The smallest element under the point: a full-screen backdrop never hides the label on it.
int element_at(const ui::ScreenView& v, ImVec2 px) {
    int best = -1;
    f32 best_area = 3.4e38f;
    for (int i = 0; i < static_cast<int>(v.rects_px.size()); ++i) {
        const Rect& r = v.rects_px[i];
        if (!in_view(i)) continue;
        if (px.x < r[0] || px.x >= r[2] || px.y < r[1] || px.y >= r[3]) continue;
        const f32 area = (r[2] - r[0]) * (r[3] - r[1]);
        if (area <= best_area) best = i, best_area = area;
    }
    return best;
}

std::pair<float, float> item_centre_px() {
    const ImVec2 lo = ImGui::GetItemRectMin(), hi = ImGui::GetItemRectMax();
    return {(lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f};
}

void draw_tree_node(const ui::ScreenView& v, u32 i, u32 depth) {
    if (depth > v.doc.elements.size()) return;
    ImGuiTreeNodeFlags flags = ImGuiTreeNodeFlags_OpenOnArrow | ImGuiTreeNodeFlags_SpanAvailWidth | ImGuiTreeNodeFlags_DefaultOpen;
    if (i >= v.children.size() || v.children[i].empty()) flags |= ImGuiTreeNodeFlags_Leaf;
    if (static_cast<int>(i) == g.selected) flags |= ImGuiTreeNodeFlags_Selected;
    const bool open = kit::TreeNodeEx(reinterpret_cast<void*>(static_cast<std::intptr_t>(i)), flags, kit::format("%s", element_label(v, static_cast<int>(i)).c_str()));
    if (ImGui::IsItemClicked() && !ImGui::IsItemToggledOpen()) g.selected = static_cast<int>(i);
    if (i < v.doc.elements.size()) ui::values::detail::live_value_probe().elements[v.doc.elements[i].name] = item_centre_px();
    if (!open) return;
    if (i < v.children.size())
        for (const u32 c : v.children[i]) draw_tree_node(v, c, depth + 1);
    ImGui::TreePop();
}

std::string first_message(std::span<const Diagnostic> diagnostics) {
    return diagnostics.empty() ? std::string("no reason was given") : diagnostics.front().message;
}

void add_element(Shell& s, const ui::screen_edits::ElementSpec& spec, const char* label) {
    const Result<ui::screen_edits::Added> added = ui::screen_edits::add(s.controller, *g.actor, g.actor_row, std::span(&spec, 1), label);
    g.problem = added.ok() ? std::string() : first_message(added.diagnostics());
    if (added.ok()) g.select_sym = added.value().names.front().symbol;
}

// Asks for a picture file and reads it on a worker; poll_picture puts it on the screen when it is ready.
void choose_picture(ActorId screen, u32 canvas_row, std::optional<u64> replaces) {
    if (g.picture.valid()) return;
    const std::filesystem::path file = project_prompts().choose_file(false, {});
    if (file.empty()) return;
    g.picture_actor    = screen;
    g.picture_row      = canvas_row;
    g.picture_replaces = replaces;
    g.picture = ui::app_async([file] { return ui::screen_edits::encode_own_image(file); });
}

void poll_picture(Shell& s) {
    if (!g.picture.valid() || g.picture.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    Result<ui::screen_edits::OwnImage> picture = g.picture.get();
    if (!picture.ok()) {
        g.problem = first_message(picture.diagnostics());
        return;
    }
    if (!g.picture_replaces) {
        const Result<ui::screen_edits::Added> added = ui::screen_edits::add_own_image(s.controller, *g.picture_actor, g.picture_row, {}, std::move(picture.value()));
        g.problem = added.ok() ? std::string() : first_message(added.diagnostics());
        if (added.ok()) g.select_sym = added.value().names.front().symbol;
    } else {
        const Status replaced = ui::screen_edits::replace_image(s.controller, *g.picture_actor, g.picture_row, *g.picture_replaces, std::move(picture.value()));
        g.problem = replaced.ok() || replaced.diagnostics().empty() ? std::string() : replaced.diagnostics().front().message;
    }
}

// Add text / panel / image: centred, one undo step each, selected once added.
void draw_add_buttons(Shell& s, const ui::ScreenView& v) {
    using ui::screen_edits::ElementKind;
    poll_picture(s);
    if (!v.doc.framing_proven) {
        kit::TextDisabled("This screen's layout is not fully read, so nothing can be added to it.");
        return;
    }
    if (kit::Button("Add text")) add_element(s, ui::screen_edits::default_spec(v, ElementKind::Text), "Add screen text");
    ImGui::SameLine();
    if (kit::Button("Add panel")) add_element(s, ui::screen_edits::default_spec(v, ElementKind::Panel), "Add screen panel");
    ImGui::SameLine();
    if (kit::Button("Add image...")) ImGui::OpenPopup("add_image");
    if (g.picture.valid()) {
        ImGui::SameLine();
        kit::TextDisabled("Reading your picture...");
    }
    if (!ImGui::BeginPopup("add_image")) return;
    if (kit::Button("Your own picture...")) {
        choose_picture(*g.actor, g.actor_row, {});
        ImGui::CloseCurrentPopup();
    }
    if (ImGui::IsItemHovered()) kit::SetTooltip("A png, jpg, bmp, tga, tif, gif, hdr or dds file. It is stored in your map, so players see it without having the file.");
    if (const std::string_view note = ui::evidence::feature_note(ui::feature_keys::kScreensOwnPictures); !note.empty()) {
        ImGui::SameLine();
        kit::TextDisabled(kit::format("%s", note.data()));
    }
    ImGui::Separator();
    const std::span<const ui::screen_edits::StockImage> images = ui::screen_edits::stock_images();
    if (images.empty()) kit::TextDisabled("None of the game's screens in your install uses an image.");
    kit::TextDisabled("The images the game's own screens use, most used first.");
    if (ImGui::BeginChild("##image_list", ImVec2(px(340.f), px(260.f)))) {
        for (std::size_t i = 0; i < images.size(); ++i) {
            const ui::screen_edits::StockImage& image = images[i];
            char line[96];
            std::snprintf(line, sizeof line, "Game image %zu   %.0f x %.0f px   on %u element%s", i + 1, image.w, image.h, image.uses, image.uses == 1 ? "" : "s");
            if (!kit::Selectable(kit::label(line))) continue;
            ui::screen_edits::ElementSpec spec = ui::screen_edits::default_spec(v, ElementKind::Image);
            const f32 w = std::clamp(image.w, 8.f, static_cast<f32>(v.doc.px_w)), h = std::clamp(image.h, 8.f, static_cast<f32>(v.doc.px_h));
            const f32 x = std::round((v.doc.px_w - w) * 0.5f), y = std::round((v.doc.px_h - h) * 0.5f);
            spec.texture = image.texture;
            spec.rect    = {x, y, x + std::round(w), y + std::round(h)};
            add_element(s, spec, "Add screen image");
            ImGui::CloseCurrentPopup();
        }
    }
    ImGui::EndChild();
    ImGui::EndPopup();
}

void set_hidden(Shell& s, const CanvasElement& e, bool hidden) {
    const Status done = ui::screen_edits::set_hidden(s.controller, *g.actor, g.actor_row, e.name_sym, hidden);
    g.problem = done.ok() ? std::string() : first_message(done.diagnostics());
}

// The elements Hide (or a blank New screen) made invisible, so each can be found and shown again. Listed again only
// when the view changes.
void draw_hidden_fold(Shell& s, const ui::ScreenView& v, bool can_edit) {
    if (g.hidden_of != g.view) g.hidden = ui::screen_edits::hidden_elements(v), g.hidden_of = g.view;
    if (g.hidden.empty()) return;
    char label[64];
    std::snprintf(label, sizeof label, "Hidden elements (%zu)###hidden_elements", g.hidden.size());
    if (!kit::CollapsingHeader(ui::shown_text(label))) return;
    for (const u32 i : g.hidden) {
        if (i >= v.doc.elements.size()) continue;
        ImGui::PushID(static_cast<int>(i));
        if (can_edit && g.actor) {
            if (kit::Button("Show")) set_hidden(s, v.doc.elements[i], false);
            ImGui::SameLine();
        }
        if (kit::Selectable(kit::label(element_label(v, static_cast<int>(i)).c_str()), g.selected == static_cast<int>(i))) g.selected = static_cast<int>(i);
        ImGui::PopID();
    }
}

// Pictures in this map (design 3.3 item 3): every own picture, the screens it shows on, Remove and Remove unused.
// Read again only when the map changes and the fold is open.
void draw_pictures_fold(Shell& s, bool can_edit) {
    namespace se = ui::screen_edits;
    static se::OwnPictures held;
    static u64             held_at = ~u64{0};
    if (!kit::CollapsingHeader("Pictures in this map###own_pictures")) return;
    const model::Document& doc = s.session().document();
    if (held_at != s.controller.document_generation()) held = se::own_pictures(doc), held_at = s.controller.document_generation();
    if (held.unread != 0) {
        kit::TextColored(to_vec4(tok::warn), kit::format("%u screen(s) of this map could not be read, so a picture they show may be missing here.",
                           held.unread));
    }
    if (held.pictures.empty()) {
        kit::TextDisabled("This map holds none of your own pictures.");
        return;
    }
    std::vector<u64> unused, remove;
    for (std::size_t i = 0; i < held.pictures.size(); ++i) {
        const se::OwnPicture& p = held.pictures[i];
        ImGui::PushID(static_cast<int>(i));
        if (p.uses.empty()) unused.push_back(p.texture);
        if (can_edit) {
            if (p.uses.empty()) {
                if (kit::Button("Remove")) remove = {p.texture};
            } else {
                if (kit::Button("Remove...")) ImGui::OpenPopup("confirm_remove_picture");
                if (ImGui::BeginPopup("confirm_remove_picture")) {
                    kit::Text(kit::format("%s is shown on %zu screen element(s). Removing it takes it off them too.", p.label.c_str(), p.uses.size()));
                    if (kit::Button("Take it off and remove")) remove = {p.texture}, ImGui::CloseCurrentPopup();
                    ImGui::SameLine();
                    if (kit::Button("Keep")) ImGui::CloseCurrentPopup();
                    ImGui::EndPopup();
                }
            }
            ImGui::SameLine();
        }
        kit::TextUnformatted(kit::text(p.label.c_str()));
        if (p.uses.empty()) {
            ImGui::SameLine();
            kit::TextDisabled("(not shown on any screen)");
        }
        for (const se::PictureUse& use : p.uses) kit::BulletText(kit::format("%s", se::given_name(doc, use.shown, use.element).c_str()));
        ImGui::PopID();
    }
    if (can_edit && unused.size() > 1 && kit::Button("Remove unused")) remove = unused;
    if (remove.empty()) return;
    const Status done = se::remove_pictures(s.controller, remove);
    g.problem = done.ok() ? std::string() : first_message(done.diagnostics());
    held_at = ~u64{0};
}

void draw_hierarchy(Shell& s, const ui::ScreenView& v, bool can_edit) {
    if (can_edit && g.actor) draw_add_buttons(s, v);
    kit::SubHeading("Elements");
    if (v.doc.elements.empty()) kit::TextDisabled("This screen has no elements.");
    for (const u32 r : v.roots) draw_tree_node(v, r, 0);
    draw_hidden_fold(s, v, can_edit);
    draw_pictures_fold(s, can_edit);
}

// Where a new screen goes, upright and turned to the viewer. `spot`: the clicked point it stands on. Without one it
// stands on the floor in the middle of the view, or hangs there when the view looks at a wall or far into the open.
void place_new_screen(const Shell& s, std::optional<Vec3> spot, ui::screen_edits::NewScreen& screen) {
    constexpr f32 kStandsWithin = 10.f, kHangsAhead = 4.f, kOffTheWall = 0.2f;
    const render::FlyCamera& camera = s.viewport.camera;
    const Vec3               ahead  = camera.forward();
    Vec3 at = spot ? *spot : viewport_centre_surface(s);
    screen.place = spot || ahead.y < -0.15f ? ui::screen_edits::ScreenAt::LowerEdge : ui::screen_edits::ScreenAt::Middle;
    if (!spot && render::vec3_length(render::vec3_sub(at, camera.eye)) > kStandsWithin) {
        at = render::vec3_add(camera.eye, render::vec3_scale(ahead, kHangsAhead));
        screen.place = ui::screen_edits::ScreenAt::Middle;
    }
    const Vec3 viewer{camera.eye.x - at.x, 0.f, camera.eye.z - at.z};
    screen.at = ui::screen_edits::screen_facing(at, viewer);
    screen.at.pos = render::vec3_add(at, ui::inspect::rotate(screen.at.rot, {0.f, 0.f, kOffTheWall}));
}

// What the script of the game that comes along with a copied screen does to it; empty for a script that switches nothing.
std::string copied_script_note(const ui::screen_edits::ScreenShape& shape) {
    if (shape.key == "1024x512") return "Shows only while the match is paused. ";
    if (shape.key == "256x256") return "Private match settings show and hide parts. ";
    return {};
}

// New screen: a shape with its proportions drawn, blank or with the game's content. The screen it made, once.
std::optional<ActorId> draw_new_screen_choices(Shell& s) {
    namespace se = ui::screen_edits;
    std::optional<ActorId>                 added;
    const std::span<const se::ScreenShape> shapes = se::shapes();
    if (shapes.empty()) {
        kit::TextDisabled("The list of screens is missing from the editor's data folder. Install the editor again.");
    } else {
        if (kit::RadioButton("Blank", g.new_screen.blank)) g.new_screen.blank = true;
        ImGui::SameLine();
        if (kit::RadioButton("With the game's content", !g.new_screen.blank)) g.new_screen.blank = false;
        kit::TextDisabled(kit::format(g.new_screen.blank ? "A dark, empty screen in the shape you pick." : "A copy of one of the game's screens in the shape you pick."));
        kit::TextDisabled(kit::format("%.*s", static_cast<int>(se::kBlankScreenUnconfirmed.size()), se::kBlankScreenUnconfirmed.data()));
        const f32 box = px(48.f);
        for (const se::ScreenShape& shape : shapes) {
            ImGui::PushID(shape.key.c_str());
            const std::string held_back = se::shape_not_offered_why(shape);
            const ImVec2 at = ImGui::GetCursorScreenPos();
            const bool   chosen = kit::Selectable(kit::label("##shape"), false, kit::enabled_unless(ui::shown_text(held_back)), ImGuiSelectableFlags_None,
                                                    ImVec2(px(380.f), box));
            const f32    scale = (box - px(8.f)) / static_cast<f32>(std::max(shape.px_w, shape.px_h));
            const ImVec2 size(std::max(shape.px_w * scale, 2.f), std::max(shape.px_h * scale, 2.f));
            const ImVec2 corner(at.x + (box - size.x) * 0.5f, at.y + (box - size.y) * 0.5f);
            ImDrawList*  draw = ImGui::GetWindowDrawList();
            draw->AddRect(corner, ImVec2(corner.x + size.x, corner.y + size.y), ImGui::GetColorU32(ImGuiCol_Text));
            const std::string script_note = g.new_screen.blank ? std::string() : copied_script_note(shape);
            const std::string use = (!script_note.empty()                                  ? script_note
                                     : !g.new_screen.blank && se::shape_filled_in_play(shape) ? "Looks empty until you play. "
                                     : shape.buttons                                       ? "Buttons can be added to it. "
                                                                                           : "For text, boxes and pictures. ") + std::to_string(shape.px_w) + " x "
                                    + std::to_string(shape.px_h) + " pixels.";
            kit::AddText(draw, ImVec2(at.x + box + px(8.f), at.y + px(4.f)), ImGui::GetColorU32(held_back.empty() ? ImGuiCol_Text : ImGuiCol_TextDisabled),
                          kit::text(shape.label.c_str()));
            kit::AddText(draw, ImVec2(at.x + box + px(8.f), at.y + px(24.f)), ImGui::GetColorU32(ImGuiCol_TextDisabled),
                          kit::text(held_back.empty() ? use.c_str() : held_back.c_str()));
            ImGui::PopID();
            if (!chosen) continue;
            se::NewScreen wanted = g.new_screen;
            wanted.shape = shape.key;
            place_new_screen(s, g.new_at_view ? std::nullopt : std::optional(g.new_screen.at.pos), wanted);
            g.new_chosen = wanted;
            g.new_problem.clear();
        }
    }
    if (g.new_chosen && !se::new_screen_ready(s.controller, g.new_chosen->shape)) {
        kit::TextDisabled("Loading the game's screen. It is placed as soon as it is there.");
    } else if (g.new_chosen) {
        const Result<ActorId> made = se::new_screen(s.controller, *std::exchange(g.new_chosen, std::nullopt));
        if (made.ok()) added = made.value();
        else g.new_problem = first_message(made.diagnostics());
    }
    if (!g.new_problem.empty()) kit::TextWrapped(kit::format("Not added: %s", g.new_problem.c_str()));
    return added;
}

void start_new_screen(Shell& s, const Trs& at, bool at_view) {
    g.new_screen  = ui::screen_edits::add_menu_screen(at);
    g.new_at_view = at_view;
    g.new_problem.clear();
    g.new_chosen.reset();
    ui::screen_edits::new_screen_ready(s.controller);   // loads while the shape is picked
}

void draw_new_screen(Shell& s) {
    const bool from_menu = std::exchange(g.open_new, false);
    const bool from_page = kit::Button(ICON_LC_PLUS "  New screen...");
    if (from_page) start_new_screen(s, {}, true);
    if (from_page || from_menu) ImGui::OpenPopup("new_screen");
    if (!ImGui::BeginPopup("new_screen")) return;
    if (const std::optional<ActorId> made = draw_new_screen_choices(s)) {
        g.open_made = made;
        g.open_made_frames = 0;
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

// From a screen's page the new screen gets a page too; from the map it stays there, selected.
void draw_new_screen_window(Shell& s) {
    if (!s.session().is_open()) return close_window(s);
    const std::optional<ActorId> made = draw_new_screen_choices(s);
    if (!made) return;
    close_window(s);
    s.controller.select(std::span<const ActorId>(&*made, 1), ui::SelectMode::Replace);
    if (!current_page().id.empty()) open_workspace(s, "screen", static_cast<u64>(static_cast<u32>(*made)));
}
const WindowRegistration kNewScreenWindow{{.id = "new_screen", .title = "New screen", .size = {440, 0}, .body = draw_new_screen_window}};

void draw_screen_picker(Shell& s, const ui::ScreenEntry* current) {
    const std::string preview = current != nullptr ? entry_label(s, *current) : std::string("Pick a screen");
    ImGui::SetNextItemWidth(px(340.f));
    if (!kit::BeginCombo(kit::label("##screen"), kit::opt_text(preview.c_str()), ImGuiComboFlags_HeightLargest)) return;
    if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
    kit::InputTextWithHint(kit::label("##filter"), "Filter", g.filter.data(), g.filter.size());
    const std::string_view filter(g.filter.data());
    const ui::ScreenCatalog& c = screen_catalog();
    const auto list = [&](const char* title, const std::vector<ui::ScreenEntry>& entries) {
        kit::SubHeading(ui::shown_text(title));
        int shown = 0;
        for (std::size_t i = 0; i < entries.size(); ++i) {
            const ui::ScreenEntry& e = entries[i];
            const std::string label = entry_label(s, e);
            if (!filter.empty() && label.find(filter) == std::string::npos) continue;
            ImGui::PushID(static_cast<int>(i));
            if (kit::Selectable(kit::gated_label(label.c_str()), current == &e)) open_entry(s, e.canvas, e.actor, e.row);
            if (ImGui::IsItemHovered()) {
                std::string why = e.reason;
                if (e.where == ui::ScreenWhere::Unplaced && e.actor) {
                    const std::optional<ui::LiteralScreenPlace> scripted = ui::literal_screen_place(
                        s.session().document(), s.session().corpus(), *e.actor, ui::evidence::feature_offered(ui::feature_keys::kScreensLiteralPlacement), [&s] { return foundation::IdNamerSources{ui::snapshot_id_names(s.session().document(), s.session().names()), ui::game_name_source(s.session().names_shared())}; });
                    if (scripted) why = scripted->note;
                    if (const std::string_view note = ui::evidence::feature_note(ui::feature_keys::kScreensLiteralPlacement);
                        scripted && scripted->state == ui::ScriptPlace::Placed && !note.empty())
                        why += " " + std::string(note) + ".";
                }
                if (!why.empty()) kit::SetTooltip(kit::format("%s: %s", ui::screen_where_label(e.where), why.c_str()));
            }
            ImGui::PopID();
            ++shown;
        }
        if (shown == 0) kit::TextDisabled("None");
    };
    ImGui::PushID("level");
    list("In this level", c.level);
    ImGui::PopID();
    ImGui::PushID("menus");
    list("Game menus", c.menus);
    ImGui::PopID();
    ImGui::PushID("library");
    list("Library (add one to this level to edit it)", c.library);
    ImGui::PopID();
    ImGui::EndCombo();
}

u32 page_number() {
    for (std::size_t k = 0; k < g.pages.size(); ++k)
        if (g.actor && g.pages[k].actor == *g.actor && g.pages[k].row == g.row) return static_cast<u32>(k + 1);
    return 0;
}

void draw_top_bar(Shell& s, const ui::ScreenEntry* current) {
    draw_new_screen(s);
    ImGui::SameLine();
    draw_screen_picker(s, current);
    if (g.pages.size() > 1) {
        const u32 page = page_number();
        ImGui::SameLine();
        if (ImGui::ArrowButton("##prev", ImGuiDir_Left) && page > 1) screens_page_turn(s, page - 2);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(px(220.f));
        const std::string label = "Page " + std::to_string(page) + " of " + std::to_string(g.pages.size());
        if (kit::BeginCombo(kit::label("##page"), kit::opt_text(label.c_str()))) {
            for (u32 k = 0; k < g.pages.size(); ++k)
                if (kit::Selectable(kit::label(g.pages[k].label.c_str()), k + 1 == page)) screens_page_turn(s, k);
            ImGui::EndCombo();
        }
        ImGui::SameLine();
        if (ImGui::ArrowButton("##next", ImGuiDir_Right) && page < g.pages.size()) screens_page_turn(s, page);
    }
    ImGui::SameLine();
    if (kit::Button("Fit")) g.fit = true;
    ImGui::SameLine();
    if (kit::Button("100%")) g.fit = false, g.zoom = 1.f, g.pan = {};
    ImGui::SameLine();
    kit::TextDisabled(kit::format("%.0f%%", g.scale * 100.f));
    if (current != nullptr) {
        ImGui::SameLine();
        kit::TextColored(to_vec4(current->where == ui::ScreenWhere::Drawn ? tok::ok : tok::warn), kit::format("%s",
                           ui::screen_where_label(current->where)));
        if (ImGui::IsItemHovered() && !current->reason.empty()) kit::SetTooltip(kit::format("%s", current->reason.c_str()));
    }
}

void show_page(Shell& s, const ScreenPageRef& page) {
    show_screen_page(page.actor, page.row);
    open_entry(s, page.canvas, page.actor, page.row);
}

// One line per screen or kiosk with alternate pages: the chosen page shows in the viewport and opens here to edit.
void draw_kiosk_switcher(Shell& s) {
    const std::vector<KioskPages> kiosks = level_kiosks(s);
    if (kiosks.empty()) return;
    const std::string header = "Kiosk pages (" + std::to_string(kiosks.size()) + " kiosks)###kiosks";
    if (!kit::CollapsingHeader(ui::shown_text(header.c_str()))) return;
    kit::TextDisabled("Showing a page is view only: the level keeps the page the game shows first.");
    for (std::size_t i = 0; i < kiosks.size(); ++i) {
        const KioskPages& k = kiosks[i];
        const auto index_of = [&](u32 row) {
            const auto at = std::find_if(k.pages.begin(), k.pages.end(), [&](const ScreenPageRef& p) { return p.row == row; });
            return at != k.pages.end() ? static_cast<std::size_t>(at - k.pages.begin()) : std::size_t{0};
        };
        const std::size_t shown = index_of(k.shown_row), stock = index_of(k.stock_row);
        const bool here = g.actor && std::any_of(k.pages.begin(), k.pages.end(), [](const ScreenPageRef& p) { return p.actor == *g.actor; });
        const auto label = [&](std::size_t j) { return k.pages[j].label + (j == stock ? " (game default)" : ""); };
        ImGui::PushID(static_cast<int>(i));
        ImGui::AlignTextToFramePadding();
        if (here) kit::TextColored(to_vec4(tok::ok), kit::format("Kiosk %zu", i + 1));
        else kit::Text(kit::format("Kiosk %zu", i + 1));
        ImGui::SameLine(px(80.f));
        kit::TextDisabled(kit::format("%zu pages", k.pages.size()));
        ImGui::SameLine(px(150.f));
        ImGui::SetNextItemWidth(px(360.f));
        if (kit::BeginCombo(kit::label("##page"), kit::opt_text(label(shown).c_str()), ImGuiComboFlags_HeightLarge)) {
            for (std::size_t j = 0; j < k.pages.size(); ++j)
                if (kit::Selectable(kit::gated_label(label(j).c_str()), j == shown)) show_page(s, k.pages[j]);
            ImGui::EndCombo();
        }
        if (!k.in_viewport && ImGui::IsItemHovered())
            kit::SetTooltip("The game adds this kiosk's screen at runtime, so the viewport has no surface for it; the page opens here to edit.");
        ImGui::SameLine();
        if (kit::Button("Edit", kit::Kind::Secondary, kit::Size::Sm)) show_page(s, k.pages[shown]);
        if (shown != stock) {
            ImGui::SameLine();
            if (kit::Button("Game default", kit::Kind::Secondary, kit::Size::Sm)) show_page(s, k.pages[stock]);
        }
        ImGui::PopID();
    }
}

void draw_canvas_view(Shell& s, const ui::ScreenView& v, bool can_edit) {
    const ImVec2 avail(std::max(ImGui::GetContentRegionAvail().x, 64.f), std::max(ImGui::GetContentRegionAvail().y, 64.f));
    const ImVec2 at = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("##screen_canvas", avail, ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonMiddle);
    const bool   hovered = ImGui::IsItemHovered();
    ImDrawList*  draw = ImGui::GetWindowDrawList();
    draw->AddRectFilled(at, ImVec2(at.x + avail.x, at.y + avail.y), tok::bg_raised);
    const f32 w = static_cast<f32>(v.doc.px_w), h = static_cast<f32>(v.doc.px_h);
    if (w <= 0.f || h <= 0.f) {
        kit::AddText(draw, ImVec2(at.x + 12.f, at.y + 12.f), tok::warn,
                     ui::shown_text(v.problems.empty() ? "This screen has no size, so there is nothing to show or change." : v.problems.front().message));
        return;
    }
    const f32 fit_scale = std::max(0.02f, std::min((avail.x - 32.f) / w, (avail.y - 32.f) / h));
    if (g.fit) g.zoom = fit_scale, g.pan = {};
    const ImGuiIO& io = ImGui::GetIO();
    if (hovered && io.MouseWheel != 0.f) {
        // Zoom about the cursor: the canvas pixel under it stays under it.
        const ImVec2 px_at((io.MousePos.x - g.origin.x) / g.scale, (io.MousePos.y - g.origin.y) / g.scale);
        g.zoom = std::clamp(g.zoom * std::pow(1.15f, io.MouseWheel), 0.05f, 8.f);
        g.fit = false;
        const ImVec2 centred(at.x + (avail.x - w * g.zoom) * 0.5f, at.y + (avail.y - h * g.zoom) * 0.5f);
        g.pan = ImVec2(io.MousePos.x - px_at.x * g.zoom - centred.x, io.MousePos.y - px_at.y * g.zoom - centred.y);
    }
    if (ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Middle, 0.f)) {
        g.pan.x += io.MouseDelta.x, g.pan.y += io.MouseDelta.y;
        g.fit = false;
    }
    g.scale = g.zoom;
    g.origin = ImVec2(std::round(at.x + (avail.x - w * g.scale) * 0.5f + g.pan.x), std::round(at.y + (avail.y - h * g.scale) * 0.5f + g.pan.y));
    g.viewport_pos = ImGui::GetMainViewport()->Pos;
    const ImVec2 end = to_screen(w, h);

    draw->PushClipRect(at, ImVec2(at.x + avail.x, at.y + avail.y), true);
    draw->AddRectFilled(g.origin, end, tok::bg_active);
    // The game's raster draws the canvas: its RT is the canvas's own pixel size (capped at 2048), shown at px x zoom.
    if (g_mutant != "stale-preview" || g.last.canvas != g.canvas) g.preview_quads = show_canvas_preview(s, kSlot, g.canvas, g.start);
    const render::CanvasStatus st = canvas_preview_status(s, kSlot);
    if (const ImTextureID image = canvas_preview_texture(s, kSlot); image != ImTextureID{}) draw->AddImage(image, g.origin, end);
    draw->AddRect(ImVec2(g.origin.x - 1.f, g.origin.y - 1.f), ImVec2(end.x + 1.f, end.y + 1.f), tok::border_open);
    if (st.state == render::CanvasStatus::State::Pending)
        kit::AddText(draw, ImVec2(at.x + 12.f, at.y + 12.f), tok::text_dim, "Rendering...");
    else if (st.state == render::CanvasStatus::State::Plate)
        kit::AddText(draw, ImVec2(at.x + 12.f, at.y + 12.f), tok::warn, kit::text(std::string(render::plate_text(st.reason)).c_str()));

    const ImVec2 mouse_px((io.MousePos.x - g.origin.x) / g.scale, (io.MousePos.y - g.origin.y) / g.scale);
    const int    hit = hovered && g.drag.kind == Drag::Kind::None ? element_at(v, mouse_px) : -1;
    if (hit >= 0 && hit != g.selected) {
        const Rect o = overlay_rect(v.rects_px[hit]);
        draw->AddRect(ImVec2(o[0], o[1]), ImVec2(o[2], o[3]), with_alpha(tok::accent, 200));
    }
    for (const ui::ScreenButton& b : v.buttons) {
        if (b.element >= v.rects_px.size() || static_cast<int>(b.element) == g.selected || !in_view(static_cast<int>(b.element))) continue;
        const Rect o = overlay_rect(v.rects_px[b.element]);
        draw->AddRect(ImVec2(o[0], o[1]), ImVec2(o[2], o[3]), with_alpha(tok::ok, 220), 0.f, 0, 1.5f);
    }
    const bool selected_ok = g.selected >= 0 && g.selected < static_cast<int>(v.rects_px.size());
    if (selected_ok) {
        const bool dragging = g.drag.kind != Drag::Kind::None && g.drag.element == g.selected;
        if (const i32 parent = g.selected < static_cast<int>(v.parents.size()) ? v.parents[g.selected] : -1; parent >= 0) {
            const Rect p = overlay_rect(v.rects_px[parent]);
            draw->AddRect(ImVec2(p[0], p[1]), ImVec2(p[2], p[3]), with_alpha(tok::warn, 90));
        }
        const Rect o = overlay_rect(dragging ? g.drag.to : v.rects_px[g.selected]);
        draw->AddRect(ImVec2(o[0], o[1]), ImVec2(o[2], o[3]), tok::warn, 0.f, 0, 2.f);
        if (can_edit)
            for (const ImVec2& p : handle_points(o))
                draw->AddRectFilled(ImVec2(p.x - kHandle, p.y - kHandle), ImVec2(p.x + kHandle, p.y + kHandle), tok::warn);
    }
    draw->PopClipRect();

    if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        int handle = -1;
        if (can_edit && selected_ok) {
            const std::array<ImVec2, 8> points = handle_points(overlay_rect(v.rects_px[g.selected]));
            for (int k = 0; k < 8 && handle < 0; ++k)
                if (std::abs(io.MousePos.x - points[k].x) <= kHandle + 2.f && std::abs(io.MousePos.y - points[k].y) <= kHandle + 2.f) handle = k;
        }
        if (handle < 0) g.selected = g.reveal = element_at(v, mouse_px);
        if (can_edit && g.selected >= 0) {
            g.drag = {handle >= 0 ? Drag::Kind::Resize : Drag::Kind::Move, g.selected, handle, io.MousePos, v.rects_px[g.selected], v.rects_px[g.selected]};
        }
    }
    if (hovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) && g.selected >= 0) g.focus_text = true;
    if (g.drag.kind != Drag::Kind::None) {
        if (g.drag.element >= static_cast<int>(v.rects_px.size())) {
            g.drag = {};   // the document changed under the drag
        } else if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            // Snapped to whole canvas pixels, the game's layout unit on screen.
            const ImVec2 delta(std::round((io.MousePos.x - g.drag.start.x) / g.scale), std::round((io.MousePos.y - g.drag.start.y) / g.scale));
            g.drag.to = dragged(g.drag, delta);
        } else {
            if (g.drag.to != g.drag.from) commit_rect(s, v, g.drag.element, g.drag.to);   // one undo entry per drag
            g.drag = {};
        }
    }
    if (hit >= 0 && g.drag.kind == Drag::Kind::None) kit::SetTooltip(ui::shown_text(g.plain[static_cast<std::size_t>(hit)]));
}

const Result<std::vector<script::ButtonBranch>>& branches_of(Shell& s, u64 element) {
    if (g.branches_generation != s.controller.document_generation()) {
        g.branches.clear();
        g.branches_generation = s.controller.document_generation();
    }
    if (const auto it = g.branches.find(element); it != g.branches.end()) return it->second;
    const std::vector<u64> assets = script::script_assets(s.session().document());
    return g.branches.emplace(element, script::stock_button_branches(s.settings.corpus, assets, element)).first->second;
}

// A copy of stock button `index` beside it: the prim with its behaviours, so the pointer presses it, and at export a
// renamed copy of the scripts answering the donor, so pressing it does what pressing the donor does.
void copy_button(Shell& s, const ui::ScreenView& v, int index) {
    if (!g.actor) return;
    Result<ui::screen_edits::Added> added = ui::screen_edits::copy_button(s.controller, *g.actor, g.actor_row, v.doc.elements[index].name_sym);
    g.problem = added.ok() || added.diagnostics().empty() ? std::string() : added.diagnostics().front().message;
    if (added.ok()) g.selected = static_cast<int>(v.doc.elements.size());
}

// The events a script sends, read once per document generation.
const std::vector<u64>& sent_events_of(Shell& s, u64 asset) {
    if (g.sent_generation != s.controller.document_generation()) {
        g.sent.clear();
        g.sent_generation = s.controller.document_generation();
    }
    if (const auto it = g.sent.find(asset); it != g.sent.end()) return it->second;
    std::vector<u64> events;
    const std::filesystem::path file = data_file(s.settings.corpus, "StreamingScriptWin10", {}, asset);
    if (Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(file); bytes.has_value()) {
        if (Result<script::ScriptModule> m = script::ScriptModule::open(std::move(bytes.value()), foundation::id_name(asset, foundation::IdKind::Script)); m.has_value())
            events = script::button_sent_events(m.value());
    }
    return g.sent.emplace(asset, std::move(events)).first->second;
}

bool clear_edit(Shell& s, const CanvasElement& e, std::string_view path, const char* label) {
    if (!model::find_canvas_edit(s.session().document(), g.canvas, e.name_sym, path)) return true;
    Result<persist::AuthoredCommand> cmd = persist::author_clear_canvas_edit(s.session().document(), g.canvas, e.name_sym, path, label);
    if (!cmd.ok()) {
        g.problem = cmd.diagnostics().empty() ? std::string("no reason was given") : cmd.diagnostics().front().message;
        return false;
    }
    const Status applied = s.controller.submit_command(std::move(cmd.value()), label);
    g.problem = applied.ok() || applied.diagnostics().empty() ? std::string() : applied.diagnostics().front().message;
    return applied.ok();
}

bool set_action(Shell& s, const CanvasElement& e, std::optional<codecs::ButtonAction> action) {
    if (!action) return clear_edit(s, e, codecs::kButtonActionPath, "Button: default action");
    static constexpr const char* kLabels[] = {"", "Button: redirect", "Button: disable", "Button: replace"};
    return apply_values(s, {{e.name_sym, std::string(codecs::kButtonActionPath), codecs::encode_button_action(*action)}},
                        kLabels[static_cast<int>(action->kind)]);
}

// A shared action changes the button on every screen showing this canvas, since the scripts answer it by name.
// "Make unique" gives this screen's copy its own name for the button, so its action changes here alone.
void draw_action_scope(Shell& s, const CanvasElement& e, bool can_edit) {
    const model::Document& doc = s.session().document();
    kit::SubHeading("Applies to");
    if (!can_edit) kit::BeginDisabled(true, "why.screen.shared");
    if (model::find_canvas_edit(doc, g.canvas, e.name_sym, codecs::kUniqueButtonPath)) {
        kit::TextWrapped("Only this screen: it has its own copy, and its own copy of the scripts answering this button.");
        if (kit::Button("Share with every screen again", kit::Kind::Secondary, kit::Size::Sm)) clear_edit(s, e, codecs::kUniqueButtonPath, "Button: share with every screen");
    } else {
        const std::size_t screens = persist::screens_sharing_element(doc, model::canvas_source(doc, g.canvas), e.name_sym);
        kit::TextWrapped(kit::format("Every screen (shared edit): this affects %zu screen%s that shows the same.", screens, screens == 1 ? "" : "s"));
        const std::optional<u64> name = g.actor ? persist::actor_unique_element_name(doc, *g.actor, e.name_sym, g.actor_row) : std::nullopt;
        if (kit::Button("Make unique for this screen", kit::Kind::Secondary, kit::Size::Sm) && name)
            apply_values(s, {{e.name_sym, std::string(codecs::kUniqueButtonPath), codecs::encode_unique_name(*name)}}, "Button: make unique for this screen");
    }
    if (!can_edit) kit::EndDisabled();
}

// Redirect / Disable / Replace for a stock button the level's scripts answer. Each choice is one undo step.
void draw_action_choice(Shell& s, const ui::ScreenView& v, int index, const std::vector<script::ButtonBranch>& branches, bool can_edit) {
    const CanvasElement& e = v.doc.elements[index];
    draw_action_scope(s, e, can_edit);
    const model::CanvasFieldEdit* stored = model::find_canvas_edit(s.session().document(), g.canvas, e.name_sym, codecs::kButtonActionPath);
    std::optional<codecs::ButtonAction> current;
    if (stored) {
        if (Result<codecs::ButtonAction> a = codecs::decode_button_action(stored->value); a.has_value()) current = a.value();
    }
    std::vector<u64> own_events;
    for (const script::ButtonBranch& b : branches) {
        for (const u64 ev : sent_events_of(s, b.asset)) own_events.push_back(ev);
    }
    std::sort(own_events.begin(), own_events.end());
    own_events.erase(std::unique(own_events.begin(), own_events.end()), own_events.end());
    std::vector<int> others;
    std::vector<u64> other_events;
    for (const ui::ScreenButton& b : v.buttons) {
        const int i = static_cast<int>(b.element);
        if (i == index || i >= static_cast<int>(v.doc.elements.size())) continue;
        const Result<std::vector<script::ButtonBranch>>& found = branches_of(s, v.doc.elements[i].name_sym);
        if (!found.has_value() || found.value().empty()) continue;
        others.push_back(i);
        for (const script::ButtonBranch& ob : found.value()) {
            for (const u64 ev : sent_events_of(s, ob.asset)) other_events.push_back(ev);
        }
    }
    std::sort(other_events.begin(), other_events.end());
    other_events.erase(std::unique(other_events.begin(), other_events.end()), other_events.end());

    kit::SubHeading("Action");
    if (!can_edit) kit::BeginDisabled(true, "why.screen.shared");
    const auto kind = current ? current->kind : codecs::ButtonActionKind{};
    if (kit::RadioButton("Default", !current)) set_action(s, e, std::nullopt);
    if (kit::RadioButton("Disable (no hover, no press)", kind == codecs::ButtonActionKind::Disable))
        set_action(s, e, codecs::ButtonAction{codecs::ButtonActionKind::Disable, 0, 0});

    kit::RadioButton("Redirect: send another event", kind == codecs::ButtonActionKind::Redirect);
    if (own_events.empty()) {
        kit::TextDisabled("  This button's scripts send no event to redirect.");
    } else {
        const u64 from = kind == codecs::ButtonActionKind::Redirect ? current->from : own_events.front();
        const u64 to = kind == codecs::ButtonActionKind::Redirect ? current->to : 0;
        ImGui::SetNextItemWidth(-1.f);
        if (kit::BeginCombo(kit::label("##redirect_from"), kit::opt_text(("Instead of " + kit::IdName(from)).c_str()))) {
            for (const u64 ev : own_events) {
                if (kit::Selectable(kit::label(kit::IdName(ev).c_str()), ev == from) && kind == codecs::ButtonActionKind::Redirect && ev != current->from)
                    set_action(s, e, codecs::ButtonAction{codecs::ButtonActionKind::Redirect, ev, to});
            }
            ImGui::EndCombo();
        }
        ImGui::SetNextItemWidth(-1.f);
        if (kit::BeginCombo(kit::label("##redirect_to"), kit::opt_text(to ? ("send " + kit::IdName(to)).c_str() : "send... (an event another button sends)"))) {
            for (const u64 ev : other_events) {
                if (ev == from) continue;
                if (kit::Selectable(kit::label(kit::IdName(ev).c_str()), ev == to)) set_action(s, e, codecs::ButtonAction{codecs::ButtonActionKind::Redirect, from, ev});
            }
            ImGui::EndCombo();
        }
    }

    kit::RadioButton("Replace: do what another button does", kind == codecs::ButtonActionKind::Replace);
    const u64 donor = kind == codecs::ButtonActionKind::Replace ? current->from : 0;
    std::string donor_label = "take the action of...";
    for (const int i : others) {
        if (v.doc.elements[i].name_sym == donor) donor_label = element_label(v, i);
    }
    ImGui::SetNextItemWidth(-1.f);
    if (kit::BeginCombo(kit::label("##replace_from"), kit::opt_text(donor_label.c_str()))) {
        for (const int i : others) {
            const u64 name = v.doc.elements[i].name_sym;
            if (kit::Selectable(kit::label(element_label(v, i).c_str()), name == donor))
                set_action(s, e, codecs::ButtonAction{codecs::ButtonActionKind::Replace, name, 0});
        }
        ImGui::EndCombo();
    }
    if (!can_edit) kit::EndDisabled();
    if (current && current->kind == codecs::ButtonActionKind::Replace)
        kit::TextDisabled("The other button keeps its own action.");
}

// "Show live value...": the values this mode's family publishes, and its own values, that fit the element's text.

// The value list, rebuilt only when the family, the own values or the evidence table change (it draws every frame).
const std::vector<ui::values::ValueSource>& cached_value_sources(const model::mode::ModeSpec& spec) {
    static std::string                          family;
    static std::vector<model::mode::OwnValue>   own;
    static u64                                  generation = ~u64{0};
    static std::vector<ui::values::ValueSource> list;
    if (spec.family != family || spec.own_values != own || ui::evidence::generation() != generation) {
        family     = spec.family;
        own        = spec.own_values;
        generation = ui::evidence::generation();
        list       = ui::values::value_sources(spec);
    }
    return list;
}

void note_live_value_row(const ui::values::ValueSource& src) {
    const auto [x, y] = item_centre_px();
    ui::values::detail::live_value_probe().rows.push_back({src.key, src.why, src.offered, x, y});
}

void draw_live_value(Shell& s, const CanvasElement& e, u32 capacity) {
    ui::values::detail::LiveValueProbe& probe = ui::values::detail::live_value_probe();
    if (kit::Button("Show live value...", kit::Kind::Secondary, kit::Size::Sm)) ImGui::OpenPopup("live_value");
    if (ImGui::IsItemHovered()) kit::SetTooltip("The game writes a score, count or clock into this text while the match runs.");
    const auto [open_x, open_y] = item_centre_px();
    probe.open_x = open_x;
    probe.open_y = open_y;
    if (!ImGui::BeginPopup("live_value")) return;
    probe.rows.clear();
    const model::Document& doc   = s.session().document();
    const model::Actor*    actor = g.actor ? model::find_actor(doc, *g.actor) : nullptr;
    std::optional<u64> component;
    if (actor != nullptr) {
        for (const ui::gamemode::ScreenCanvas& row : ui::gamemode::screen_canvas_rows(doc, *actor)) {
            if (row.shown == g.canvas) component = row.component.symbol;
        }
    }
    if (!component) {
        kit::TextDisabled("This screen is not on a screen object of the level, so no mode part can write to it.");
        ImGui::EndPopup();
        return;
    }
    const foundation::KeyText screen = ui::gamemode::full_screen_literal(*actor, *component, script::ScreenKey::of_symbol(e.name_sym));
    // Empty when the value fits this text; otherwise why it is not offered here.
    const auto misfit = [&](const ui::values::ValueSource& src) -> std::string {
        if (src.node_class != "R15NetInt" && src.node_class != "R15NetReal") return "it is not a number or a clock, so a text cannot show it";
        const std::size_t width = script::format_width(ui::values::part_format(ui::values::value_pattern(src), src.node_class));
        if (width <= capacity) return {};
        return "it needs " + std::to_string(width) + " characters and this text holds " + std::to_string(capacity);
    };
    const auto report = [&](const Status& added) {
        g.problem = added.ok() || added.diagnostics().empty() ? std::string() : added.diagnostics().front().message;
        ImGui::CloseCurrentPopup();
    };
    bool any = false;
    kit::TextDisabled("Picking a value adds a small script to your map. It writes the value into this text while the match runs.");
    for (const ui::values::ValueSource& src : cached_value_sources(s.controller.mode())) {
        any = true;
        const std::string label = src.origin == ui::values::Origin::Own ? src.label + " (this mode's own)" : src.label;
        const std::string too_wide = misfit(src);
        if (!src.offered || !too_wide.empty()) {
            const std::string why = !src.offered ? src.why : too_wide;
            kit::BeginDisabled(true, "why.screen.not_editable");
            kit::Selectable(kit::gated_label(label.c_str()));
            kit::EndDisabled();
            note_live_value_row(src);
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) kit::SetTooltip(kit::format("%s", why.c_str()));
            ImGui::Indent();
            kit::TextDisabled(kit::format("%s", why.c_str()));
            ImGui::Unindent();
            continue;
        }
        const bool picked = kit::Selectable(kit::gated_label(label.c_str()));
        note_live_value_row(src);
        if (!src.note.empty()) {
            ImGui::Indent();
            kit::TextDisabled(kit::format("%s", src.note.data()));
            ImGui::Unindent();
        }
        if (picked) report(ui::values::show_value_on_screen(s.controller, src, screen));
    }
    if (!any) kit::TextDisabled("This mode publishes no value a screen can show.");
    ImGui::EndPopup();
}

void draw_button_action(Shell& s, const ui::ScreenView& v, int index, bool added, bool can_edit) {
    const CanvasElement& e = v.doc.elements[index];
    kit::SubHeading("When pressed");
    if (added) {
        kit::TextWrapped("Same as donor: pressing this copy does what pressing the button it was copied from does. The export "
                           "ships a renamed copy of each script that answers the donor, run beside it.");
        return;
    }
    if (!can_edit) kit::BeginDisabled(true, "why.screen.not_editable");
    if (kit::Button("Copy this button", kit::Kind::Secondary, kit::Size::Sm)) copy_button(s, v, index);
    if (!can_edit) kit::EndDisabled();
    if (s.settings.corpus.empty()) {
        kit::TextDisabled("Choose the game's extracted files in Settings to see what this button does.");
        return;
    }
    const Result<std::vector<script::ButtonBranch>>& found = branches_of(s, e.name_sym);
    if (!found.has_value()) {
        kit::TextColored(to_vec4(tok::warn), kit::format("%s", found.diagnostics().front().message.c_str()));
        return;
    }
    if (found.value().empty()) {
        kit::TextWrapped("No script of this level reacts to this button, so pressing it only plays its own highlight.");
        return;
    }
    u64 last_asset = 0;
    int branch = 0;
    for (const script::ButtonBranch& b : found.value()) {
        ImGui::PushID(static_cast<int>(b.listener));
        if (b.asset != last_asset) {
            kit::TextUnformatted(kit::text(ui::script_level_title(s.controller, b.asset).c_str()));
            ImGui::SameLine();
            if (kit::Button("Open graph", kit::Kind::Secondary, kit::Size::Sm)) graph_panel_open_stock(b.asset);
            last_asset = b.asset;
            branch = 0;
        }
        kit::BulletText(kit::format("When %s: runs its branch %d", std::string(script::button_state_name(b.state)).c_str(), ++branch));
        ImGui::PopID();
    }
    kit::TextDisabled("Or rewire these branches in the graph; each change is one undo step.");
    draw_action_choice(s, v, index, found.value(), can_edit);
}

// SCREENUI P5: a library screen is added from whichever roster level holds it (the first load finds the donor on a
// worker); a donor from another level ships its resources through the export's load-list closure.
struct LibraryAdd {
    struct Found {
        Result<std::vector<persist::StockButtonPick>> donors;
        Status                                        skipped;
    };
    std::future<Found>    running;
    std::filesystem::path corpus;
    std::string           level;
    Trs                   at;
};
LibraryAdd g_library_add;

void poll_library_add(Shell& s) {
    LibraryAdd& a = g_library_add;
    if (!a.running.valid() || a.running.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    LibraryAdd::Found found = a.running.get();
    foundation::fill_names(found.skipped);
    foundation::fill_names(found.donors);
    for (const Diagnostic& d : found.skipped.diagnostics()) log(s, LogLevel::Warning, d.message);
    if (!found.donors.has_value()) {
        g.problem = found.donors.diagnostics().empty() ? std::string("no donor was found") : found.donors.diagnostics().front().message;
        log(s, LogLevel::Error, g.problem);
        return;
    }
    if (!s.session().is_open() || s.session().map_name() != a.level || s.session().corpus() != a.corpus) {
        log(s, LogLevel::Warning, "Add to this level: the level changed while the screen's donor was being found; ask again.");
        return;
    }
    const Status added = s.controller.add_library_screen(found.donors.value(), a.at, true);
    g.problem = added.ok() || added.diagnostics().empty() ? std::string() : added.diagnostics().front().message;
    for (const Diagnostic& d : added.diagnostics()) log(s, log_level(d), d.message);
    if (added.ok()) log(s, LogLevel::Info, "Added a library screen to the level.");
}

void draw_library_add(Shell& s, const ui::ScreenEntry& entry) {
    LibraryAdd& a = g_library_add;
    const bool finding = a.running.valid();
    if (finding || !s.session().is_open()) kit::BeginDisabled(true, "why.screen.adding");
    const bool clicked = kit::Button(ui::shown_text(finding ? "Adding (finding its level)..." : ICON_LC_PLUS "  Add to this level"));
    if (finding || !s.session().is_open()) kit::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        kit::SetTooltip("Copies the object that shows this screen in a stock level (this level first, else any level of the roster),\n"
                          "with its model and scripts, into the middle of the view. The export ships what it needs from that level.");
    if (!clicked) return;
    Result<std::vector<persist::RosterEntry>> roster = persist::read_level_roster(s.settings.roster);
    if (!roster.has_value()) {
        g.problem = roster.diagnostics().empty() ? std::string("the level roster did not read") : roster.diagnostics().front().message;
        return;
    }
    std::vector<std::string> levels{s.session().map_name()};
    for (const persist::RosterEntry& r : roster.value())
        if (r.name != levels.front()) levels.push_back(r.name);
    a.corpus = s.session().corpus();
    a.level = s.session().map_name();
    a.at = Trs{};
    a.at.pos = viewport_centre_surface(s);
    a.running = ui::app_async([corpus = a.corpus, canvas = entry.canvas, levels = std::move(levels), doc_names = ui::snapshot_id_names(s.session().document(), s.session().names()), game_names = ui::game_name_source(s.session().names_shared())] {
        const foundation::ScopedIdNamer namer(doc_names, game_names);
        Status skipped;
        Result<std::vector<persist::StockButtonPick>> donors = ui::EditorController::find_library_screen(corpus, canvas, levels, skipped);
        return LibraryAdd::Found{std::move(donors), std::move(skipped)};
    });
}

void draw_text_style(Shell& s, const ui::ScreenView& v, const CanvasElement& e, int index) {
    if (!g.actor) return;
    const std::optional<ui::screen_edits::TextStyle> chosen = ui::inspect::canvas::text_style_fields(v.doc, e, index);
    if (!chosen) return;
    const Status set = ui::screen_edits::set_text_style(s.controller, *g.actor, g.actor_row, e.name_sym, *chosen);
    g.problem = set.ok() || set.diagnostics().empty() ? std::string() : set.diagnostics().front().message;
}

void draw_wrap_and_order(Shell& s, const ui::ScreenView& v, const CanvasElement& e, int index) {
    if (!g.actor) return;
    const auto report_set = [](const Status& set) {
        g.problem = set.ok() || set.diagnostics().empty() ? std::string() : set.diagnostics().front().message;
    };
    if (const std::optional<ui::screen_edits::TextStyle> style = ui::screen_edits::text_style(v.doc, e)) {
        bool wraps = style->wraps;
        if (kit::Toggle("Wrap at its box", &wraps)) report_set(ui::screen_edits::set_wrap(s.controller, *g.actor, g.actor_row, e.name_sym, wraps));
    }
    const std::optional<ui::screen_edits::DrawOrder> order = ui::screen_edits::draw_order(v.doc, static_cast<std::size_t>(index));
    if (!order) {
        kit::TextDisabled("Draw order: it holds other elements, so it keeps its place.");
        return;
    }
    kit::Text(kit::format("Draw order: %u of %u (later draws over earlier)", order->place + 1, order->of));
    kit::BeginDisabled(order->place == 0, "why.screen.order_first");
    if (kit::Button("Draw earlier", kit::Kind::Secondary, kit::Size::Sm))
        report_set(ui::screen_edits::set_order(s.controller, *g.actor, g.actor_row, e.name_sym, order->place - 1));
    kit::EndDisabled();
    ImGui::SameLine();
    kit::BeginDisabled(order->place + 1 >= order->of, "why.screen.order_last");
    if (kit::Button("Draw later", kit::Kind::Secondary, kit::Size::Sm))
        report_set(ui::screen_edits::set_order(s.controller, *g.actor, g.actor_row, e.name_sym, order->place + 1));
    kit::EndDisabled();
}

void draw_colour(Shell& s, const ui::ScreenView& v, const CanvasElement& e, int index) {
    const std::optional<Rect> rgba = lanes_at(v.doc, e, "rgba");
    if (!rgba) return;
    if (g.colour_owner != index || !ImGui::IsAnyItemActive()) g.colour = *rgba, g.colour_owner = index;
    kit::ColorEdit4(kit::label("Colour"), g.colour.data(), ImGuiColorEditFlags_AlphaBar);
    if (ImGui::IsItemDeactivatedAfterEdit()) apply_values(s, {{e.name_sym, "rgba", model::canvas_f32_bytes(g.colour)}}, "Edit screen colour");
}

void clear_element(Shell& s, const CanvasElement& e, persist::CanvasClear what, const char* label) {
    Result<persist::AuthoredCommand> cmd = persist::author_actor_canvas_clear(s.session().document(), *g.actor, e.name_sym, what, label, g.actor_row);
    if (cmd.ok()) s.controller.submit_command(std::move(cmd.value()), label);
}

bool has_picture(const CanvasElement& e) {
    return e.kind_code == static_cast<u32>(codecs::UiPrimType::Sprite) && field_of(e, "resource") != nullptr && field_of(e, "uv") != nullptr;
}

void draw_properties(Shell& s, const ui::ScreenView& v, const ui::ScreenEntry* current, bool can_edit) {
    poll_library_add(s);
    if (current != nullptr && current->where == ui::ScreenWhere::Library) {
        draw_library_add(s, *current);
        ImGui::Spacing();
    }
    if (current != nullptr && !can_edit) {
        kit::TextWrapped(kit::format("%s", g.actor ? current->reason.c_str()
                                         : "View only here: a menu or library screen has no object in this level to edit it through."));
        ImGui::Spacing();
    }
    if (!v.edits_fit && !v.problems.empty())
        kit::TextColored(to_vec4(tok::warn), kit::format("This screen's edits no longer fit it, so it shows as stock: %s",
                           v.problems.front().message.c_str()));
    kit::TextDisabled(kit::format("%u x %u px, %zu elements, %zu buttons", v.doc.px_w, v.doc.px_h, v.doc.elements.size(), v.buttons.size()));
    if (g.selected < 0 || g.selected >= static_cast<int>(v.doc.elements.size())) {
        kit::TextDisabled("Click an element on the screen or in the list to edit it.");
        return;
    }
    const int index = g.selected;
    const CanvasElement& e = v.doc.elements[index];
    kit::SubHeading(ui::shown_text(kind_name(e.kind_code)));
    kit::TextDisabled(kit::format("Name: %s", foundation::id_name(e.name_sym, foundation::IdKind::Element).c_str()));
    if (ImGui::IsItemHovered()) kit::SetTooltip("Scripts find elements by name, so a stock element keeps its name.");
    if (is_button(v, index))
        draw_button_action(s, v, index, model::find_canvas_edit(s.session().document(), g.canvas, e.name_sym, codecs::kCanvasAddPath) != nullptr, can_edit);
    if (!can_edit) kit::BeginDisabled(true, "why.screen.not_editable");
    if (const CanvasField* text = field_of(e, "text")) {
        const u32 capacity = text->width - 1;
        if (g.text_owner != index || !ImGui::IsAnyItemActive()) {
            std::snprintf(g.text.data(), g.text.size(), "%s", text_at(v.doc, *text).c_str());
            g.text_owner = index;
        }
        if (g.focus_text) ImGui::SetKeyboardFocusHere(), g.focus_text = false;
        kit::InputTextMultiline(kit::label("Text"), g.text.data(), std::min<std::size_t>(capacity + 1, g.text.size()), ImVec2(-1.f, px(64.f)));
        if (ImGui::IsItemDeactivatedAfterEdit())
            apply_values(s, ui::screen_edits::text_values(v.doc, e, g.text.data()), "Edit screen text");
        kit::TextDisabled(kit::format("Up to %u characters, the room the game keeps for this text.", capacity));
        if (g.actor) draw_script_writes(s, *g.actor, g.actor_row, e.name_sym, false);
        if (g.actor) draw_live_value(s, e, capacity);
        draw_text_style(s, v, e, index);
    }
    draw_wrap_and_order(s, v, e, index);
    if (lanes_at(v.doc, e, "rgba")) {
        draw_colour(s, v, e, index);
        if (g.actor) {
            if (ui::screen_edits::is_hidden(v, static_cast<std::size_t>(index))) {
                if (kit::Button("Show")) set_hidden(s, e, false);
            } else if (kit::Button("Hide")) {
                set_hidden(s, e, true);
            }
            if (ImGui::IsItemHovered()) kit::SetTooltip("A hidden element is not drawn. It keeps its name, place and text, and is listed under Hidden elements.");
        }
    }
    if (g.actor && has_picture(e)) {
        if (kit::Button("Replace picture...")) choose_picture(*g.actor, g.actor_row, e.name_sym);
        if (ImGui::IsItemHovered()) kit::SetTooltip("Shows a picture file of yours here instead. The element keeps its name, place, size, colour and opacity.");
    }
    if (index < static_cast<int>(v.rects_px.size())) {
        if (g.geometry_owner != index || !ImGui::IsAnyItemActive()) {
            const Rect& r = v.rects_px[index];
            g.geometry = {r[0], r[1], r[2] - r[0], r[3] - r[1]};
            g.geometry_owner = index;
        }
        kit::DragFloat2(kit::label("Position (px)"), &g.geometry[0], 1.f, 0.f, 0.f, "%.0f");
        const bool moved = ImGui::IsItemDeactivatedAfterEdit();
        kit::DragFloat2(kit::label("Size (px)"), &g.geometry[2], 1.f, 1.f, 16384.f, "%.0f");
        const bool resized = ImGui::IsItemDeactivatedAfterEdit();
        if (moved || resized) {
            const std::array<f32, 4>& q = g.geometry;
            commit_rect(s, v, index, {q[0], q[1], q[0] + std::max(q[2], 1.f), q[1] + std::max(q[3], 1.f)});
        }
        kit::TextDisabled("Children move with their parent, as in game.");
    }
    const std::span<const model::CanvasFieldEdit> edits = model::canvas_edits_of(s.session().document(), g.canvas);
    const bool added = model::find_canvas_edit(s.session().document(), g.canvas, e.name_sym, codecs::kCanvasAddPath) != nullptr;
    const bool edited = std::any_of(edits.begin(), edits.end(), [&](const model::CanvasFieldEdit& x) {
        return x.element == e.name_sym && x.path != codecs::kCanvasAddPath;
    });
    if (edited && g.actor && kit::Button(ui::shown_text(added ? "Reset" : "Back to the game's own")))
        clear_element(s, e, persist::CanvasClear::Fields, "Reset screen element");
    if (added && g.actor) {
        if (edited) ImGui::SameLine();
        if (kit::Button("Remove element")) {
            clear_element(s, e, persist::CanvasClear::Element, "Remove screen element");
            g.selected = -1;
        }
    }
    if (!can_edit) kit::EndDisabled();
    if (!g.problem.empty()) kit::TextColored(to_vec4(tok::warn), kit::format("Not changed: %s", g.problem.c_str()));
}

// The entry of the screen in front, with the canvas and pages it has now.
const ui::ScreenEntry* sync_entry(Shell& s) {
    const ui::ScreenEntry* current = current_entry();
    if (current != nullptr) {
        g.canvas = current->canvas;
        if (current->row != g.row) {
            g.row = current->row;
            g.pages = screen_pages(s, *g.actor, g.row);
        }
    }
    return current;
}

// The name an id has in the game's own files, or "".
std::string game_name(u64 id) {
    std::string name = foundation::id_name(id, foundation::IdKind::Element);
    return name.starts_with("unnamed ") ? std::string() : name;
}

// Reads the canvas again when it changed. A change makes a new view, so the names are read once per change.
const ui::ScreenView& sync_view(Shell& s) {
    const model::Document& doc = s.session().document();
    if (std::shared_ptr<const ui::ScreenView> now = ui::inspect::canvas::screen_view(doc, g.canvas); now != g.view) {
        g.view = std::move(now);
        g.parts.reset();
        g.given.clear();
        g.plain = ui::plain_element_names(*g.view, game_name);
        for (std::size_t i = 0; i < g.view->doc.elements.size(); ++i) {
            const CanvasElement& e = g.view->doc.elements[i];
            g.given.push_back(ui::screen_edits::given_name(doc, g.canvas, e.name_sym));
            const CanvasField* text = field_of(e, "text");
            if (!g.given[i].empty() && (text == nullptr || text_at(g.view->doc, *text).empty())) g.plain[i] = g.given[i];
        }
        const u64 show = g.start.show;
        g.start = g.actor ? screen_start_of(s, *g.actor, g.actor_row) : ui::ScreenStart{};
        g.start.show = show;
        // the list calls a text by what the screen says: the start text, unless the map changed it
        for (const ui::ScreenStartStep& step : g.start.steps) {
            if (step.what != ui::ScreenStartStep::What::Text || step.text.empty()) continue;
            const bool own = std::ranges::any_of(doc.canvas_edits, [&](const auto& e) { return e.asset == g.canvas && e.element == step.element && e.path == "text"; });
            const auto at = std::ranges::find(g.view->doc.elements, step.element, &CanvasElement::name_sym);
            if (!own && at != g.view->doc.elements.end()) g.plain[static_cast<std::size_t>(at - g.view->doc.elements.begin())] = step.text;
        }
    }
    const ui::ScreenView& v = *g.view;
    if (std::shared_ptr<const ui::CanvasParts> parts = canvas_parts(s, g.canvas, g.start); parts != g.parts || g.out_of_view.size() != v.doc.elements.size()) {
        g.parts = std::move(parts);
        g.out_of_view.assign(v.doc.elements.size(), false);
        for (std::size_t i = 0; g.parts != nullptr && i < v.doc.elements.size(); ++i)
            g.out_of_view[i] = std::ranges::binary_search(g.parts->out_of_view, v.doc.elements[i].name_sym);
    }
    if (g.select_sym) {
        const auto made = std::ranges::find(v.doc.elements, *g.select_sym, &CanvasElement::name_sym);
        if (made != v.doc.elements.end()) g.selected = g.reveal = static_cast<int>(made - v.doc.elements.begin());
        g.select_sym.reset();
    }
    if (g.selected >= static_cast<int>(v.doc.elements.size())) g.selected = -1;
    return v;
}

// What the page showed last, for the self-test.
void note_view(Shell& s, const ui::ScreenView& v, const ui::ScreenEntry* current, bool can_edit) {
    const render::CanvasStatus st = canvas_preview_status(s, kSlot);
    const ImVec2 end = to_screen(static_cast<f32>(v.doc.px_w), static_cast<f32>(v.doc.px_h));
    g.last = ScreensPageView{
        .canvas = g.canvas, .actor = g.actor, .row = g.row, .selected = g.selected, .page = page_number(),
        .pages = static_cast<u32>(g.pages.size()), .elements = static_cast<u32>(v.doc.elements.size()), .editable = can_edit,
        .image_ready = st.state == render::CanvasStatus::State::Ready || st.state == render::CanvasStatus::State::Partial,
        .preview_quads = g.preview_quads, .status = st,
        .where = current != nullptr ? ui::screen_where_label(current->where) : "", .problem = g.problem,
        .image_rect = {g.origin.x - g.viewport_pos.x, g.origin.y - g.viewport_pos.y, end.x - g.viewport_pos.x, end.y - g.viewport_pos.y},
        .zoom = g.scale};
}

void draw_screens(Shell& s) {
    if (g.focus) {
        ImGui::SetWindowFocus();
        g.focus = false;
    }
    if (!s.session().is_open()) {
        kit::TextDisabled("Open a level to edit its screens.");
        return;
    }
    const ui::ScreenEntry* current = sync_entry(s);
    if (g.open_made) {
        // The catalog lists the new screen a frame or two after the edit; the wait is bounded.
        for (const ui::ScreenEntry& e : screen_catalog().level) {
            if (e.actor != g.open_made) continue;
            open_entry(s, e.canvas, e.actor, e.row);
            g.open_made.reset();
            break;
        }
        if (g.open_made && ++g.open_made_frames > 120) g.open_made.reset();
    }
    draw_top_bar(s, current);
    draw_kiosk_switcher(s);
    ImGui::Separator();
    if (g.canvas == 0) {
        kit::TextDisabled("Double-click a screen in the map to edit it here.");
        return;
    }
    const ui::ScreenView& v = sync_view(s);
    const bool can_edit = editable(current);

    const f32 side = px(280.f);
    ImGui::BeginChild("##hierarchy", ImVec2(side, 0.f), ImGuiChildFlags_Borders | ImGuiChildFlags_ResizeX);
    draw_hierarchy(s, v, can_edit);
    ImGui::EndChild();
    ImGui::SameLine();
    ImGui::BeginChild("##canvas", ImVec2(-px(320.f), 0.f), ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    if (v.rects_px.empty() && !v.problems.empty())
        kit::TextColored(to_vec4(tok::warn), kit::format("The layout could not be read, so elements cannot be boxed or moved: %s",
                           v.problems.front().message.c_str()));
    draw_canvas_view(s, v, can_edit && !v.rects_px.empty());
    ImGui::EndChild();
    ImGui::SameLine();
    ImGui::BeginChild("##properties", ImVec2(0.f, 0.f), ImGuiChildFlags_Borders);
    draw_properties(s, v, current, can_edit);
    ImGui::EndChild();
    note_view(s, v, current, can_edit);
}

const PanelRegistration kScreensPanel{{
    .id = "screens",
    .title = "Screens",
    .icon = ICON_LC_MONITOR,
    .slot = DockSlot::Centre,
    .order = 6,
    .body = draw_screens,
    .edge_to_edge = false,
}};

}  // namespace

ScreensPageView screens_page_view() { return g.last; }

void poll_script_places(Shell& s) {
    const std::vector<ActorId> moved = ui::script_places_moved(s.session().document());
    if (moved.empty()) return;
    std::vector<model::SceneDelta> deltas(moved.size());
    for (std::size_t i = 0; i < moved.size(); ++i) {
        deltas[i].kind = model::DeltaKind::TransformChanged;
        deltas[i].actor = moved[i];
    }
    note_canvas_deltas(deltas);
}

namespace {
void bring_page_to_front() {
    show_panel("screens");   // counts as asked for, so the first layout build keeps it open
    kit::SetWindowFocus(kit::label("###screens"));   // brings its tab to the front; a window not created yet takes g.focus when it is
    g.focus = true;
}
}  // namespace

void screens_page_open(Shell& s, u64 canvas, std::optional<ActorId> actor, u32 row) {
    open_entry(s, canvas, actor, row);
    if (new_layout() && actor) open_workspace(s, "screen", static_cast<u64>(static_cast<u32>(*actor)));
    else bring_page_to_front();
}

// ---- The Screen page of the new layout (bar_screen.cpp)

namespace {

// The view of `actor`'s screen, or of the game's own `menu` canvas when there is no actor, up to date; null while the map
// does not list that screen. The page in front may be another page of the same kiosk, so the screen is looked up only
// when the page itself changes.
const ui::ScreenView* page_view(Shell& s, std::optional<ActorId> actor, u64 menu = 0) {
    struct Front {
        std::optional<ActorId> actor;
        u64                    menu{};
        std::string            map;
        bool operator==(const Front&) const = default;
    };
    static Front front;
    if (!s.session().is_open()) return nullptr;
    Front wanted{actor, menu, s.session().map_name()};
    if (front != wanted || g.canvas == 0) {
        front = {};
        if (!actor) {
            open_entry(s, menu, std::nullopt, ui::ScreenEntry::kNoRow);
        } else if (const std::optional<ScreenTarget> target = screen_target(s, *actor)) {
            open_entry(s, target->canvas, target->actor, target->row);
        } else {
            const std::vector<ui::ScreenEntry>& level = screen_catalog().level;
            const auto it = std::ranges::find_if(level, [&](const ui::ScreenEntry& e) { return e.actor == actor; });
            if (it == level.end()) return nullptr;
            const ui::ScreenEntry entry = *it;
            open_entry(s, entry.canvas, entry.actor, entry.row);
        }
        front = std::move(wanted);
    }
    poll_picture(s);
    poll_library_add(s);
    sync_entry(s);
    return &sync_view(s);
}

const CanvasElement* selected_element() {
    if (g.view == nullptr || g.selected < 0 || static_cast<std::size_t>(g.selected) >= g.view->doc.elements.size()) return nullptr;
    return &g.view->doc.elements[static_cast<std::size_t>(g.selected)];
}

void report(const Status& done) { g.problem = done.ok() ? std::string() : first_message(done.diagnostics()); }

const char* element_icon(const ui::ScreenView& v, u32 i) {
    if (is_button(v, static_cast<int>(i))) return ICON_LC_SQUARE_MOUSE_POINTER;
    switch (static_cast<codecs::UiPrimType>(v.doc.elements[i].kind_code)) {
        case codecs::UiPrimType::Text: return ICON_LC_TYPE;
        case codecs::UiPrimType::Sprite: return ICON_LC_IMAGE;
        default: return ICON_LC_SQUARE;
    }
}

const char* element_kind(const ui::ScreenView& v, int i) {
    if (is_button(v, i)) return "Button";
    switch (static_cast<codecs::UiPrimType>(v.doc.elements[static_cast<std::size_t>(i)].kind_code)) {
        case codecs::UiPrimType::Text: return "Text";
        case codecs::UiPrimType::Sprite: return "Picture";
        default: return "Panel";
    }
}

// The stacked panel `i` is in, or `i`'s outermost parent.
u64 outermost_of(const ui::ScreenView& v, std::size_t i) {
    for (std::size_t steps = 0; steps < v.parents.size() && v.parents[i] >= 0; ++steps) i = static_cast<std::size_t>(v.parents[i]);
    return v.doc.elements[i].name_sym;
}

// Clicked in the list: the preview changes to a state that shows it.
void select_in_list(const ui::ScreenView& v, u32 i) {
    g.selected = static_cast<int>(i);
    if (in_view(g.selected) || g.parts == nullptr) return;
    const u64 panel = outermost_of(v, i);
    g.start.show = std::ranges::find(g.parts->stacked, panel) != g.parts->stacked.end() ? panel : ui::kScreenEverything;
}

// Which of its states the screen shows; only there when it has more than one.
void draw_state_choice(const ui::ScreenView& v) {
    if (g.parts == nullptr) return;
    const bool starts_smaller = std::ranges::any_of(g.start.steps, [&](const ui::ScreenStartStep& step) {
        return step.what != ui::ScreenStartStep::What::Text && step.amount == 0.f &&
               std::ranges::find(v.doc.elements, step.element, &CanvasElement::name_sym) != v.doc.elements.end();
    });
    if (g.parts->stacked.empty() && !starts_smaller) return;
    std::vector<u64>          shows{ui::kScreenAtStart};
    std::vector<ui::UserText> names{"At the start"};
    for (const u64 panel : g.parts->stacked) {
        const auto at = std::ranges::find(v.doc.elements, panel, &CanvasElement::name_sym);
        if (at == v.doc.elements.end()) continue;
        shows.push_back(panel);
        names.push_back(ui::shown_text(g.plain[static_cast<std::size_t>(at - v.doc.elements.begin())]));
    }
    shows.push_back(ui::kScreenEverything);
    names.push_back("Everything at once");
    int now = 0;
    if (choice_field(kit::label("Show"), names, static_cast<int>(std::ranges::find(shows, g.start.show) - shows.begin()), now))
        g.start.show = shows[static_cast<std::size_t>(now)];
}

bool holds_revealed(const ui::ScreenView& v, u32 i) {
    if (g.reveal < 0 || static_cast<std::size_t>(g.reveal) >= v.parents.size()) return false;
    i32 up = v.parents[static_cast<std::size_t>(g.reveal)];
    for (std::size_t steps = 0; steps < v.parents.size() && up >= 0; ++steps) {
        if (static_cast<u32>(up) == i) return true;
        up = v.parents[static_cast<std::size_t>(up)];
    }
    return false;
}

void draw_page_element(const ui::ScreenView& v, u32 i, u32 depth) {
    if (i >= v.doc.elements.size() || i >= g.plain.size() || depth > v.doc.elements.size()) return;
    const bool parent = i < v.children.size() && !v.children[i].empty();
    ImGuiTreeNodeFlags flags = ImGuiTreeNodeFlags_OpenOnArrow | ImGuiTreeNodeFlags_SpanAvailWidth;
    if (!parent) flags |= ImGuiTreeNodeFlags_Leaf;
    if (static_cast<int>(i) == g.selected) flags |= ImGuiTreeNodeFlags_Selected;
    const bool off = !in_view(static_cast<int>(i)), hidden = ui::screen_edits::is_hidden(v, i);
    const std::string label = std::string(element_icon(v, i)) + "  " + g.plain[i] + (hidden ? " (hidden)" : "");
    if (parent && holds_revealed(v, i)) ImGui::SetNextItemOpen(true);
    else if (parent && depth == 0 && v.roots.size() == 1) ImGui::SetNextItemOpen(true, ImGuiCond_Once);   // the background that holds it all
    if (off || hidden) ImGui::PushStyleColor(ImGuiCol_Text, tok::text_dim);
    const bool open = kit::TreeNodeEx(reinterpret_cast<void*>(static_cast<std::intptr_t>(i)), flags, kit::format("%s", label.c_str()));
    if (off || hidden) ImGui::PopStyleColor();
    if (off && ImGui::IsItemHovered()) kit::SetTooltip("Not on the screen right now. Click it to see it.");
    if (ImGui::IsItemClicked() && !ImGui::IsItemToggledOpen()) select_in_list(v, i);
    if (static_cast<int>(i) == g.reveal) {
        if (!ImGui::IsItemVisible()) ImGui::SetScrollHereY();
        g.reveal = -1;
    }
    if (!open) return;
    if (parent) {
        for (const u32 child : v.children[i]) draw_page_element(v, child, depth + 1);
    }
    ImGui::TreePop();
}

std::string lower(std::string text) {
    std::ranges::transform(text, text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

struct ScreenRow {
    const char* heading{};   // set: a heading, no screen
    std::string name;
    std::string note;        // where it shows, and why it can't be changed
    u64                    canvas{};
    std::optional<ActorId> actor;
    u32                    row{};
    u32                    pages{};
};

// Listed again only when the filter, the catalog or a name changes.
const std::vector<ScreenRow>& screen_rows(Shell& s) {
    using Key = std::tuple<std::string, u64, u64, const void*, std::size_t, std::size_t, std::size_t, std::size_t>;
    static std::vector<ScreenRow> rows;
    static std::optional<Key>     listed;
    const ui::ScreenCatalog&      c = screen_catalog();
    Key now{g.filter.data(), s.controller.document_generation(), s.controller.content_revision(), c.level.data(), c.level.size(), c.menus.size(), c.library.size(), s.outline_hierarchy};
    if (listed == now) return rows;
    rows.clear();
    const std::string wanted = lower(std::get<0>(now));
    const auto add = [&](const char* heading, const std::vector<ui::ScreenEntry>& entries) {
        const std::size_t first = rows.size();
        rows.push_back({.heading = heading});
        for (const ui::ScreenEntry& e : entries) {
            ScreenRow row{.name = entry_label(s, e), .canvas = e.canvas, .actor = e.actor, .row = e.row, .pages = e.pages};
            if (!wanted.empty() && lower(row.name).find(wanted) == std::string::npos) continue;
            row.note = std::string(ui::screen_where_label(e.where)) + (e.reason.empty() ? "" : ": " + e.reason);
            rows.push_back(std::move(row));
        }
        if (rows.size() == first + 1) rows.pop_back();
    };
    add("In this map", c.level);
    add("The game's menus", c.menus);
    add("More of the game's screens", c.library);
    listed = std::move(now);
    return rows;
}

void open_row(Shell& s, const ScreenRow& row) {
    if (!row.actor) return open_workspace(s, "menu_screen", row.canvas);
    if (row.pages > 1) show_screen_page(*row.actor, row.row);
    open_entry(s, row.canvas, row.actor, row.row);
    open_workspace(s, "screen", static_cast<u64>(static_cast<u32>(*row.actor)));
}

void draw_page_elements(Shell& s, const ui::ScreenView& v) {
    draw_state_choice(v);
    ImGui::BeginChild("##elements");
    if (v.doc.elements.empty()) kit::TextDisabled("Nothing on this screen yet.");
    for (const u32 root : v.roots) draw_page_element(v, root, 0);
    if (g.actor) draw_hidden_fold(s, v, screen_page_locked() == nullptr);
    if (g.actor) draw_pictures_fold(s, screen_page_locked() == nullptr);
    ImGui::EndChild();
}

void draw_text_fields(Shell& s, const ui::ScreenView& v, const CanvasElement& e) {
    namespace se = ui::screen_edits;
    const CanvasField* field = field_of(e, "text");
    if (field == nullptr) return;
    const u32   room = field->width - 1;
    std::string text = text_at(v.doc, *field);
    if (std::exchange(g.focus_text, false)) ImGui::SetKeyboardFocusHere();   // a double-click on the text
    if (text_field(kit::label("Text"), text, kit::opt_text(nullptr), 3)) {
        if (text.size() > room) refuse_field("That's too long for this text box.");
        else apply_values(s, se::text_values(v.doc, e, text), "Edit screen text");
        return;
    }
    draw_script_writes(s, *g.actor, g.actor_row, e.name_sym, false);
    draw_live_value(s, e, room);
    const std::optional<se::TextStyle> now = se::text_style(v.doc, e);
    if (!now) return;
    se::TextStyle style = *now;
    bool          set = false;
    NumberEdit    edit;
    constexpr NumberSpec kSize{.min = se::kTextSizeMin, .max = se::kTextSizeMax, .decimals = 0};
    if (number_field(kit::label("Size"), static_cast<double>(now->size), kSize, edit)) {
        style.size = static_cast<u32>(std::lround(edit.on(static_cast<double>(now->size))));
        set = true;
    }
    const std::array<ui::UserText, 3> sides{"Left", "Middle", "Right"};
    int side = 0;
    if (choice_field(kit::label("Line up"), sides, static_cast<int>(std::lround(now->align_x * 2.f)), side)) {
        style.align_x = static_cast<f32>(side) * 0.5f;
        set = true;
    }
    const std::span<const se::StockFont> fonts = se::stock_fonts();
    std::vector<ui::UserText>            names;
    std::optional<int>                   font_at;
    for (const se::StockFont& font : fonts) {
        if (font.font == now->font) font_at = static_cast<int>(names.size());
        names.push_back(ui::shown_text(se::font_label(font.font)));
    }
    int font = 0;
    if (!fonts.empty() && choice_field(kit::label("Font"), names, font_at, font)) {
        style.font = fonts[static_cast<std::size_t>(font)].font;
        set = true;
    }
    if (set) report(se::set_text_style(s.controller, *g.actor, g.actor_row, e.name_sym, style));
}

void draw_place_fields(Shell& s, const ui::ScreenView& v, int index) {
    const Rect& r = v.rects_px[static_cast<std::size_t>(index)];
    const std::array<f32, 4>            now{r[0], r[1], r[2] - r[0], r[3] - r[1]};
    const std::array<ui::UserLabel, 4>  labels{kit::label("From the left"), kit::label("From the top"), kit::label("Width"), kit::label("Height")};
    for (std::size_t i = 0; i < now.size(); ++i) {
        NumberEdit       edit;
        const NumberSpec spec = i < 2 ? NumberSpec{.decimals = 0} : NumberSpec{.min = 1, .max = 16384, .decimals = 0};
        if (!number_field(labels[i], static_cast<double>(now[i]), spec, edit)) continue;
        std::array<f32, 4> q = now;
        q[i] = static_cast<f32>(edit.on(static_cast<double>(now[i])));
        commit_rect(s, v, index, {q[0], q[1], q[0] + q[2], q[1] + q[3]});
        return;
    }
}

}  // namespace

void draw_all_screens(Shell& s) {
    if (!s.session().is_open()) return kit::TextDisabled("Open a map to see its screens.");
    if (kit::Button(ICON_LC_PLUS "  New screen...")) screens_page_new_screen(s);
    kit::SearchField("##find_screen", g.filter.data(), g.filter.size(), "Find a screen");
    std::optional<ScreenRow> go;
    ImGui::BeginChild("##all_screens");
    const std::vector<ScreenRow>& rows = screen_rows(s);
    if (rows.empty()) kit::TextDisabled("Nothing found. Try another word.");
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(rows.size()), ImGui::GetTextLineHeightWithSpacing());
    while (clipper.Step()) {
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
            const ScreenRow& row = rows[static_cast<std::size_t>(i)];
            if (row.heading != nullptr) {
                kit::TextDisabled(kit::format("%s", row.heading));
                continue;
            }
            const bool front = row.actor ? g.actor == row.actor && g.row == row.row : !g.actor && g.canvas == row.canvas;
            ImGui::PushID(i);
            if (kit::Selectable(kit::gated_label(row.name.c_str()), front)) go = row;
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) kit::SetTooltip(kit::format("%s", row.note.c_str()));
            ImGui::PopID();
        }
    }
    ImGui::EndChild();
    if (go) open_row(s, *go);
}

// The switch over the left column. True while it shows the list of all screens.
static bool draw_left_choice() {
    static bool all = false;
    if (kit::BeginSegmented("##left")) {
        if (kit::SegmentButton("This screen", !all)) all = false;
        if (kit::SegmentButton("All screens", all)) all = true;
        kit::EndSegmented();
    }
    return all;
}

const char* screen_page_locked() { return g.view != nullptr && editable(current_entry()) ? nullptr : "This screen can't be changed"; }

const char* screen_page_needs_element() {
    if (const char* why = screen_page_locked()) return why;
    return selected_element() != nullptr ? nullptr : "Click something on the screen first";
}

const char* screen_page_needs_button() {
    if (const char* why = screen_page_locked()) return why;
    return g.view->buttons.empty() ? "This screen has no button to copy" : nullptr;
}

void screen_page_left(Shell& s, ActorId actor) {
    if (draw_left_choice()) return draw_all_screens(s);
    const ui::ScreenView* v = page_view(s, actor);
    if (v == nullptr) return;
    if (const std::optional<ScreenPageRef> page = screen_page_choice(g.pages, g.actor.value_or(actor), g.row)) {
        show_page(s, *page);
        return;   // `v` belongs to the page that was in front
    }
    draw_page_elements(s, *v);
}

static void draw_page_centre(Shell& s, const ui::ScreenView& v) {
    ImGui::BeginChild("##canvas", ImVec2(0.f, -(ImGui::GetFrameHeightWithSpacing() + px(6.f))), ImGuiChildFlags_None,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    draw_canvas_view(s, v, screen_page_locked() == nullptr && !v.rects_px.empty());
    ImGui::EndChild();
    note_view(s, v, current_entry(), screen_page_locked() == nullptr);
    const ui::ScreenEntry* entry = current_entry();
    if (!g.problem.empty()) kit::TextColored(to_vec4(tok::warn), kit::format("Not changed: %s", g.problem.c_str()));
    else if (g.picture.valid()) kit::TextDisabled("Reading your picture...");
    else if (!g.actor) kit::TextDisabled("One of the game's own screens. You can look at it, but not change it here.");
    else if (screen_page_locked() != nullptr) kit::TextDisabled(kit::format("%s", entry != nullptr ? entry->reason.c_str() : "This screen can't be changed."));
    else if (v.rects_px.empty() && !v.doc.elements.empty()) kit::TextColored(to_vec4(tok::warn), "Nothing can be moved on this screen: its layout could not be read.");
    else kit::TextDisabled(kit::format("%u x %u", v.doc.px_w, v.doc.px_h));
    ImGui::SameLine();
    kit::TextDisabled(kit::format("Shown at %.0f %%", g.scale * 100.f));
    ImGui::SameLine();
    if (kit::Button("100 %", kit::Kind::Secondary, kit::Size::Sm, "bar.screen.full_size")) g.fit = false, g.zoom = 1.f, g.pan = {};
}

void screen_page_centre(Shell& s, ActorId actor) {
    const ui::ScreenView* v = page_view(s, actor);
    if (v == nullptr) {
        kit::EmptyState(ICON_LC_MONITOR, "Getting this screen ready", "If it stays like this, the game adds this screen while you play and it can't be changed here.");
        return;
    }
    draw_page_centre(s, *v);
}

void draw_colour_row(Shell& s, const ui::ScreenView& v, const CanvasElement& e) {
    const std::optional<Rect> rgba = lanes_at(v.doc, e, "rgba");
    if (!rgba) return;
    Rect       next = *rgba;
    Rgb        picked{next[0], next[1], next[2]};
    NumberEdit opacity;
    const bool recoloured = colour_field(kit::label("Colour"), picked, object_colours(), picked) == FieldState::Final;
    if (recoloured) next = {picked.r, picked.g, picked.b, next[3]};
    const bool faded = slider_field(kit::label("Opacity"), next[3] * 100.0, {.min = 0, .max = 100, .unit = "%", .decimals = 0}, opacity);
    if (faded) next[3] = static_cast<f32>(opacity.on(next[3] * 100.0) / 100.0);
    if (recoloured || faded) apply_values(s, {{e.name_sym, "rgba", model::canvas_f32_bytes(next)}}, "Edit screen colour");
}

static void draw_shown_and_reset(Shell& s, const ui::ScreenView& v, const CanvasElement& e) {
    bool shown = false;
    if (switch_field(kit::label("Shown"), !ui::screen_edits::is_hidden(v, static_cast<std::size_t>(g.selected)), shown)) set_hidden(s, e, !shown);
    const std::span<const model::CanvasFieldEdit> edits = model::canvas_edits_of(s.session().document(), g.canvas);
    const bool edited = std::ranges::any_of(edits, [&](const model::CanvasFieldEdit& x) { return x.element == e.name_sym && x.path != codecs::kCanvasAddPath; });
    if (edited && kit::Button("Undo all changes to it")) clear_element(s, e, persist::CanvasClear::Fields, "Reset screen element");
}

static void draw_page_details(Shell& s, const ui::ScreenView& v) {
    const CanvasElement* e = selected_element();
    if (const ui::ScreenEntry* entry = current_entry(); entry != nullptr && entry->where == ui::ScreenWhere::Library) {
        draw_library_add(s, *entry);
        ImGui::Spacing();
    }
    if (e == nullptr) {
        kit::PageHeading(ui::shown_text(screen_name(s, g.actor, g.canvas)));
        if (const ui::ScreenEntry* entry = current_entry(); entry != nullptr && !entry->note().empty()) kit::TextWrapped(kit::format("%s", entry->note().c_str()));
        kit::TextDisabled(kit::format("%u x %u, %zu parts, %zu buttons", v.doc.px_w, v.doc.px_h, v.doc.elements.size(), v.buttons.size()));
        kit::TextWrapped("Click something on the screen to change it.");
        return;
    }
    const int  index = g.selected;
    const auto place = static_cast<std::size_t>(index);
    const bool locked = screen_page_locked() != nullptr;
    kit::PageHeading(ui::shown_text(std::string(element_icon(v, static_cast<u32>(index))) + "  " + g.plain[place]));
    if (locked) kit::BeginDisabled(true, "why.screen.not_editable");
    if (begin_section("screen.look", ui::shown_text(element_kind(v, index)), nullptr, true)) {
        if (g.actor) draw_text_fields(s, v, *e);
        draw_colour_row(s, v, *e);
        if (g.actor && has_picture(*e) && kit::Button("Change the picture...")) choose_picture(*g.actor, g.actor_row, e->name_sym);
        if (g.actor && has_picture(*e)) draw_script_writes(s, *g.actor, g.actor_row, e->name_sym, true);
        if (g.actor) draw_shown_and_reset(s, v, *e);
        end_section();
    }
    if (is_button(v, index) && begin_section("screen.pressed", "When pressed", nullptr, true)) {
        draw_button_action(s, v, index, ui::screen_edits::is_added(s.session().document(), v, place), !locked);
        end_section();
    }
    if (place < v.rects_px.size()) {
        const Rect&       r = v.rects_px[place];
        const std::string summary = std::to_string(std::lround(r[0])) + ", " + std::to_string(std::lround(r[1]));
        if (begin_section("screen.position", "Position", ui::shown_text(summary), true)) {
            draw_place_fields(s, v, index);
            end_section();
        }
    }
    if (g.actor && begin_section("screen.advanced", "Advanced")) {
        if (const std::optional<ui::screen_edits::TextStyle> style = ui::screen_edits::text_style(v.doc, *e)) {
            bool wraps = false;
            if (switch_field(kit::label("Long lines go on below"), style->wraps, wraps)) report(ui::screen_edits::set_wrap(s.controller, *g.actor, g.actor_row, e->name_sym, wraps));
        }
        if (const std::optional<ui::screen_edits::DrawOrder> order = ui::screen_edits::draw_order(v.doc, place))
            kit::TextDisabled(kit::format("Drawn as number %u of %u; later ones are on top. Order in the bar moves it.", order->place + 1, order->of));
        if (const std::string own = game_name(e->name_sym); !own.empty()) kit::TextDisabled(kit::format("The game calls it %s", own.c_str()));
        end_section();
    }
    if (locked) kit::EndDisabled();
}

void screen_page_details(Shell& s, ActorId actor) {
    if (const ui::ScreenView* v = page_view(s, actor)) draw_page_details(s, *v);
}

void screen_page_add_text(Shell& s) { add_element(s, ui::screen_edits::default_spec(*g.view, ui::screen_edits::ElementKind::Text), "Add screen text"); }
void screen_page_add_panel(Shell& s) { add_element(s, ui::screen_edits::default_spec(*g.view, ui::screen_edits::ElementKind::Panel), "Add screen panel"); }

void screen_page_add_picture(Shell& s) {
    ChooseSpec spec;
    spec.title = "Pick a picture";
    spec.empty = "None of the game's pictures were found. Choose a file of your own.";
    const std::span<const ui::screen_edits::StockImage> images = ui::screen_edits::stock_images();
    for (std::size_t i = 0; i < images.size(); ++i) {
        const std::string size = std::to_string(std::lround(images[i].w)) + " x " + std::to_string(std::lround(images[i].h));
        spec.rows.push_back({.key = i, .name = "Game picture " + std::to_string(i + 1), .where = size, .icon = ICON_LC_IMAGE});
    }
    spec.browse = "Choose a file...";
    spec.on_browse = [](Shell&) {
        if (screen_page_locked() == nullptr) choose_picture(*g.actor, g.actor_row, {});
    };
    spec.on_pick = [](Shell& shell, u64 key) {
        const std::span<const ui::screen_edits::StockImage> all = ui::screen_edits::stock_images();
        if (key >= all.size() || screen_page_locked() != nullptr) return;
        const f32 screen_w = static_cast<f32>(g.view->doc.px_w), screen_h = static_cast<f32>(g.view->doc.px_h);
        const f32 w = std::clamp(all[key].w, 8.f, screen_w), h = std::clamp(all[key].h, 8.f, screen_h);
        const f32 x = std::round((screen_w - w) * 0.5f), y = std::round((screen_h - h) * 0.5f);
        ui::screen_edits::ElementSpec image = ui::screen_edits::default_spec(*g.view, ui::screen_edits::ElementKind::Image);
        image.texture = all[key].texture;
        image.rect    = {x, y, x + std::round(w), y + std::round(h)};
        add_element(shell, image, "Add screen image");
    };
    choose(s, std::move(spec));
}

void screen_page_add_button(Shell& s) {
    copy_button(s, *g.view, is_button(*g.view, g.selected) ? g.selected : static_cast<int>(g.view->buttons.front().element));
}

void screen_page_duplicate(Shell& s) {
    namespace se = ui::screen_edits;
    const ui::ScreenView& v = *g.view;
    const CanvasElement*  e = selected_element();
    const auto            index = static_cast<std::size_t>(g.selected);
    if (e == nullptr || index >= v.rects_px.size()) return;
    if (is_button(v, g.selected)) return copy_button(s, v, g.selected);
    const bool      text = field_of(*e, "text") != nullptr;
    se::ElementSpec spec = se::default_spec(v, text ? se::ElementKind::Text : has_picture(*e) ? se::ElementKind::Image : se::ElementKind::Panel);
    // beside the original, or on its other side when that would leave the screen
    const Rect& r = v.rects_px[index];
    constexpr f32 kStep = 16.f;
    const f32 dx = r[2] + kStep <= static_cast<f32>(v.doc.px_w) ? kStep : -kStep, dy = r[3] + kStep <= static_cast<f32>(v.doc.px_h) ? kStep : -kStep;
    spec.rect = {r[0] + dx, r[1] + dy, r[2] + dx, r[3] + dy};
    if (text) spec.text = text_at(v.doc, *field_of(*e, "text"));
    Result<se::PlannedAdd> plan = se::plan_add(s.controller, *g.actor, g.actor_row, std::span(&spec, 1));
    if (!plan.ok()) {
        g.problem = first_message(plan.diagnostics());
        return;
    }
    const u64                         made = plan.value().added.names.front().symbol;
    std::vector<persist::CanvasValue> values = std::move(plan.value().values);
    for (const std::string_view path : {"rgba", "font_size", "align", "resource", "uv"}) {
        const CanvasField* field = field_of(*e, path);
        if (field == nullptr) continue;
        const auto at = v.doc.bytes.begin() + field->offset;
        values.push_back({made, std::string(path), std::vector<u8>(at, at + field->width)});
    }
    if (apply_values(s, std::move(values), "Duplicate screen element")) g.select_sym = made;
}

// An added element goes; one of the game's own can only be hidden, which its Shown switch brings back.
void screen_page_delete(Shell& s) {
    const CanvasElement* e = selected_element();
    if (e == nullptr) return;
    if (ui::screen_edits::is_added(s.session().document(), *g.view, static_cast<std::size_t>(g.selected)))
        report(ui::screen_edits::remove_added(s.controller, *g.actor, g.actor_row, e->name_sym));
    else set_hidden(s, *e, true);
    g.selected = -1;
}

void screen_page_order(Shell& s, ScreenOrder to) {
    const CanvasElement* e = selected_element();
    if (e == nullptr) return;
    const std::optional<ui::screen_edits::DrawOrder> now = ui::screen_edits::draw_order(g.view->doc, static_cast<std::size_t>(g.selected));
    if (!now || now->of == 0) {
        g.problem = "it holds other things, so it keeps its place";
        return;
    }
    u32 place = 0;
    switch (to) {
        case ScreenOrder::Front: place = now->of - 1; break;
        case ScreenOrder::Forward: place = std::min(now->place + 1, now->of - 1); break;
        case ScreenOrder::Backward: place = now->place == 0 ? 0 : now->place - 1; break;
        case ScreenOrder::Back: break;
    }
    const u64 element = e->name_sym;
    if (place == now->place) return;
    report(ui::screen_edits::set_order(s.controller, *g.actor, g.actor_row, element, place));
    g.select_sym = element;
}

void screen_page_align(Shell& s, std::optional<float> across, std::optional<float> down) {
    if (g.view == nullptr || g.selected < 0 || static_cast<std::size_t>(g.selected) >= g.view->rects_px.size()) return;
    Rect r = g.view->rects_px[static_cast<std::size_t>(g.selected)];
    const auto put = [](f32& from, f32& to, f32 room, float where) {
        const f32 size = to - from;
        from = std::round((room - size) * where);
        to = from + size;
    };
    if (across) put(r[0], r[2], static_cast<f32>(g.view->doc.px_w), *across);
    if (down) put(r[1], r[3], static_cast<f32>(g.view->doc.px_h), *down);
    commit_rect(s, *g.view, g.selected, r);
}

void screen_page_fit() { g.fit = true; }

std::string screen_page_size() {
    return g.view == nullptr ? std::string() : std::to_string(g.view->doc.px_w) + " x " + std::to_string(g.view->doc.px_h);
}

std::optional<ScreenPageRef> screen_page_choice(std::span<const ScreenPageRef> pages, ActorId actor, u32 row) {
    if (pages.size() < 2) return std::nullopt;
    std::vector<ui::UserText> names;
    std::optional<int>        at;
    const ScreenPageRef*      first = nullptr;
    for (std::size_t i = 0; i < pages.size(); ++i) {
        if (pages[i].actor == actor && pages[i].row == row) at = static_cast<int>(i);
        if (pages[i].opens_first) first = &pages[i];
        names.push_back(ui::shown_text(pages[i].label + (pages[i].opens_first ? " (starts here)" : "")));
    }
    int now = 0;
    if (choice_field(kit::label("Page"), names, at, now)) return pages[static_cast<std::size_t>(now)];
    if (first == nullptr || !at || &pages[static_cast<std::size_t>(*at)] == first) return std::nullopt;
    kit::TextWrapped("You are looking at another page than the game starts on.");
    if (kit::Button("Show the first one", kit::Kind::Secondary, kit::Size::Sm)) return *first;
    return std::nullopt;
}

void choose_menu_screen(Shell& s) {
    if (!s.session().is_open()) return message(s, "Open a map first.");
    ChooseSpec spec;
    spec.title = "The game's menu screens";
    spec.empty = "No menu screens were found in your copy of the game.";
    for (const ui::ScreenEntry& e : screen_catalog().menus) {
        spec.rows.push_back({.key = e.canvas, .name = screen_name(s, std::nullopt, e.canvas),
                             .where = e.where == ui::ScreenWhere::MainMenu ? "main menu" : "while playing", .icon = ICON_LC_MONITOR});
    }
    spec.on_pick = [](Shell& shell, u64 canvas) {
        close_window(shell);
        open_workspace(shell, "menu_screen", canvas);
    };
    choose(s, std::move(spec));
}

void menu_page_left(Shell& s, u64 canvas) {
    if (draw_left_choice()) return draw_all_screens(s);
    const ui::ScreenView* v = page_view(s, std::nullopt, canvas);
    if (v != nullptr) draw_page_elements(s, *v);
}

void menu_page_centre(Shell& s, u64 canvas) {
    const ui::ScreenView* v = page_view(s, std::nullopt, canvas);
    if (v != nullptr) draw_page_centre(s, *v);
}

void menu_page_details(Shell& s, u64 canvas) {
    if (const ui::ScreenView* v = page_view(s, std::nullopt, canvas)) draw_page_details(s, *v);
}

namespace {

// The screen object selected in the level, with the canvas row the Screens page edits.
struct SelectedScreen {
    ActorId id{};
    u32     row{};
    u64     shown{};
    std::shared_ptr<const ui::ScreenView> view;
};
std::optional<SelectedScreen> selected_screen(const Shell& s) {
    const std::optional<ActorId> id = s.controller.selection().primary();
    const model::Actor* actor = id ? model::find_actor(s.controller.document(), *id) : nullptr;
    if (actor == nullptr || !ui::is_screen_actor(*actor)) return std::nullopt;
    const std::optional<ui::gamemode::ScreenCanvas> row = ui::gamemode::screen_canvas_row(s.controller.document(), *actor);
    if (!row || !row->view) return std::nullopt;
    return SelectedScreen{*id, row->row, row->shown, row->view};
}
std::string needs_screen(const Shell& s) { return selected_screen(s) ? std::string() : std::string("Select a screen in the level first."); }

void open_chooser(Shell& s, const Trs& at, bool at_view) {
    start_new_screen(s, at, at_view);
    if (new_layout()) return open_window(s, "new_screen");
    bring_page_to_front();
    g.open_new = true;
}

bool run_new_screen(Shell& s) {
    if (new_layout() && !s.session().is_open()) {
        message(s, "Open a map first.");
        return false;
    }
    open_chooser(s, {}, true);
    return true;
}

bool run_add_text(Shell& s) {
    const std::optional<SelectedScreen> screen = selected_screen(s);
    if (!screen) return false;
    const ui::screen_edits::ElementSpec spec = ui::screen_edits::default_spec(*screen->view, ui::screen_edits::ElementKind::Text);
    const Result<ui::screen_edits::Added> added = ui::screen_edits::add(s.controller, screen->id, screen->row, std::span(&spec, 1), "Add screen text");
    // The first change to a level's own screen gives it its own canvas, so the row is read again before it is opened.
    const std::optional<SelectedScreen> now = selected_screen(s);
    if (now) screens_page_open(s, now->shown, now->id, now->row);
    g.problem = added.ok() ? std::string() : first_message(added.diagnostics());
    if (added.ok()) g.select_sym = added.value().names.front().symbol;
    return added.ok();
}

bool run_add_picture(Shell& s) {
    const std::optional<SelectedScreen> screen = selected_screen(s);
    if (!screen) return false;
    screens_page_open(s, screen->shown, screen->id, screen->row);
    choose_picture(screen->id, screen->row, {});
    return true;
}

// Read by the tests: id, menu, label, shortcut and parity are literals.
const ExtCommandRegistration kNewScreenCommand{{"screens.new", "Gameplay", "New screen...", "", "op:screen.new", run_new_screen, nullptr, nullptr}};
const ExtCommandRegistration kAddScreenTextCommand{{"screens.add_text", "Gameplay", "Add text to the selected screen", "", "op:screen.add", run_add_text, needs_screen, nullptr}};
const ExtCommandRegistration kAddScreenPictureCommand{{"screens.add_picture", "Gameplay", "Add your own picture to the selected screen...", "", "op:screen.add", run_add_picture, needs_screen, nullptr}};

}  // namespace

void screens_page_new_screen(Shell& s) { open_chooser(s, {}, true); }
void screens_page_new_screen(Shell& s, const Trs& at) { open_chooser(s, at, false); }

bool screens_page_turn(Shell& s, u32 page_index) {
    if (page_index >= g.pages.size()) return false;
    show_page(s, g.pages[page_index]);
    return true;
}

void screens_page_select(int element) { g.selected = element; }

bool screens_page_set_action(Shell& s, std::optional<codecs::ButtonAction> action) {
    const std::shared_ptr<const ui::ScreenView> v = g.view;
    if (!v || g.selected < 0 || g.selected >= static_cast<int>(v->doc.elements.size())) return false;
    return set_action(s, v->doc.elements[g.selected], action);
}

bool screens_page_set_text(Shell& s, std::string_view text) {
    if (!g.view || g.selected < 0 || g.selected >= static_cast<int>(g.view->doc.elements.size()) || !editable(current_entry())) return false;
    const CanvasElement& e = g.view->doc.elements[g.selected];
    if (field_of(e, "text") == nullptr) return false;
    return apply_values(s, ui::screen_edits::text_values(g.view->doc, e, text), "Edit screen text");
}

bool screens_page_move(Shell& s, const std::array<f32, 4>& rect_px) {
    if (!g.view || g.selected < 0 || g.selected >= static_cast<int>(g.view->doc.elements.size()) || !editable(current_entry())) return false;
    return commit_rect(s, *g.view, g.selected, rect_px);
}

std::array<f32, 4> screens_page_element_rect(int element) {
    if (!g.view || element < 0 || element >= static_cast<int>(g.view->rects_px.size())) return {};
    const Rect o = overlay_rect(g.view->rects_px[element]);
    return {o[0] - g.viewport_pos.x, o[1] - g.viewport_pos.y, o[2] - g.viewport_pos.x, o[3] - g.viewport_pos.y};
}

// Ã¢â€â‚¬Ã¢â€â‚¬ --selftest-screens Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬Ã¢â€â‚¬

namespace {

// The box around every pixel that differs between two frames, within `limit`; empty when none does.
struct Diff {
    int x0{1 << 30}, y0{1 << 30}, x1{-1}, y1{-1};
    u64 count{};
};
Diff diff_box(const render::CapturedFrame& a, const render::CapturedFrame& b, const Rect& limit) {
    Diff d;
    if (a.width != b.width || a.height != b.height || a.rgba.size() != b.rgba.size()) return d;
    const int lx0 = std::max(0, static_cast<int>(limit[0])), ly0 = std::max(0, static_cast<int>(limit[1]));
    const int lx1 = std::min(static_cast<int>(a.width), static_cast<int>(limit[2])), ly1 = std::min(static_cast<int>(a.height), static_cast<int>(limit[3]));
    for (int y = ly0; y < ly1; ++y)
        for (int x = lx0; x < lx1; ++x) {
            const std::size_t i = (static_cast<std::size_t>(y) * a.width + x) * 4;
            const int delta = std::abs(a.rgba[i] - b.rgba[i]) + std::abs(a.rgba[i + 1] - b.rgba[i + 1]) + std::abs(a.rgba[i + 2] - b.rgba[i + 2]);
            if (delta < 24) continue;
            d.x0 = std::min(d.x0, x), d.y0 = std::min(d.y0, y), d.x1 = std::max(d.x1, x), d.y1 = std::max(d.y1, y);
            ++d.count;
        }
    return d;
}

}  // namespace

int run_screens_selftest(Shell& s, const std::string& level, const std::string& mutant, const std::filesystem::path& shots,
                         const std::function<bool()>& host_frame,
                         const std::function<const render::CapturedFrame*(const std::filesystem::path&)>& host_shot) {
    // A level load focuses the Viewport for its first frames; the old layout's page is asked to the front before every frame.
    bool       in_front = false;
    const auto frame = [&] {
        if (in_front && !new_layout()) kit::SetWindowFocus(kit::label("###screens"));
        return host_frame();
    };
    const auto shot = [&](const std::filesystem::path& file) {
        if (in_front && !new_layout()) kit::SetWindowFocus(kit::label("###screens"));
        return host_shot(file);
    };
    using Clock = std::chrono::steady_clock;
    int failures = 0;
    const auto check = [&](bool ok, const std::string& what) {
        std::cout << (ok ? "  PASS " : "  FAIL ") << what << std::endl;
        if (!ok) ++failures;
        return ok;
    };
    const auto finish = [&] {
        std::cout << (failures == 0 ? "SCREENS SELFTEST PASS" : "SCREENS SELFTEST FAIL") << std::endl;
        return failures == 0 ? 0 : 1;
    };
    const auto pump_until = [&](const std::function<bool()>& done, double seconds) {
        const Clock::time_point deadline = Clock::now() + std::chrono::milliseconds(static_cast<long long>(seconds * 1000));
        while (!done()) {
            if (Clock::now() > deadline || !frame()) return false;
        }
        return true;
    };
    const auto rendered = [&]() -> u64 {
        render::CanvasRaster* raster = s.renderer ? render::canvas_raster_of(*s.renderer) : nullptr;
        return raster != nullptr ? raster->stats().canvases_rendered : 0;
    };
    // The page handed its slot a layout other than `since` (the one shown before the action), and the raster has
    // drawn that layout. Only the Page slot counts: bound canvases rendering elsewhere say nothing about it.
    const auto settle = [&](const void* since) {
        const auto drawn = [&] {
            const ScreensPageView v = screens_page_view();
            return v.preview_quads != nullptr && v.preview_quads != since && v.image_ready;
        };
        if (pump_until(drawn, 20.0)) return frame() && frame();
        const ScreensPageView v = screens_page_view();
        std::printf("    not settled: preview state %d reason %d, layout %s, %llu canvases rendered, wiring busy %d, viewport visible %d\n",
                    static_cast<int>(v.status.state), static_cast<int>(v.status.reason), v.preview_quads != since ? "new" : "unchanged",
                    static_cast<unsigned long long>(rendered()), canvas_wiring_busy(s) ? 1 : 0, s.viewport.visible ? 1 : 0);
        if (render::CanvasRaster* raster = s.renderer ? render::canvas_raster_of(*s.renderer) : nullptr) {
            const render::CanvasRasterStats& st = raster->stats();
            std::printf("    raster: %llu frames, %llu from the queue, %llu pipelines, work queued %d, game ui %d\n",
                        static_cast<unsigned long long>(st.frames), static_cast<unsigned long long>(st.queue_frames),
                        static_cast<unsigned long long>(st.pipelines_created), raster->work_queued() ? 1 : 0, game_ui_on(s) ? 1 : 0);
        }
        return false;
    };
    // The page's refusal reason goes into the check's line.
    const auto edited = [&](const std::string& what, bool ok) {
        check(ok, ok || g.problem.empty() ? what : what + " (refused: " + g.problem + ")");
    };
    g_mutant = mutant;
    if (mutant == "row-order") _putenv_s("ECHO_PAGES_IN_ROW_ORDER", "1");
    std::filesystem::create_directories(shots);

    if (!s.session().is_open()) open_level(s, level);
    if (!check(s.session().is_open(), "opens " + level)) return finish();
    frame();   // the first frame after a load closes the pages of the map before
    check(pump_until([] { return !screen_catalog().level.empty(); }, 180.0), "the level's screens are listed");
    const ui::ScreenCatalog& c = screen_catalog();

    // Every page of every multi-page screen opens from the page selector.
    u32 groups = 0, short_groups = 0;
    const ui::ScreenEntry* target = nullptr;
    for (const ui::ScreenEntry& e : c.level) {
        if (!e.actor || e.pages < 2 || e.page != 1) continue;
        ++groups;
        if (screen_pages(s, *e.actor, e.row).size() != e.pages) ++short_groups;
        if (target == nullptr || e.pages > target->pages) target = &e;
    }
    if (groups > 0) check(short_groups == 0, std::to_string(groups) + " multi-page screens list all their pages (" + std::to_string(short_groups) + " short)");
    if (target == nullptr) {
        // A single screen: the drawn one with the most text elements (the arena's scoreboard).
        u32 best = 0;
        for (const ui::ScreenEntry& e : c.level) {
            if (!e.actor || e.where != ui::ScreenWhere::Drawn) continue;
            const auto v = ui::inspect::canvas::screen_view(s.session().document(), e.canvas);
            const u32 texts = static_cast<u32>(std::count_if(v->doc.elements.begin(), v->doc.elements.end(),
                                                             [](const CanvasElement& x) { return field_of(x, "text") != nullptr; }));
            if (texts > best) best = texts, target = &e;
        }
    }
    if (!check(target != nullptr, "a screen to open")) return finish();
    const std::string stem = "screens_" + level;
    const u32         pages = target->pages;
    const void* before = screens_page_view().preview_quads;
    screens_page_open(s, target->canvas, target->actor, target->row);
    in_front = true;
    frame();
    check(!new_layout() || current_page().id == "screen", "the Screen page is in front");
    check(settle(before), "the Screen page draws " + entry_label(s, *target) + " with the game's raster");
    ScreensPageView view = screens_page_view();
    const auto canvas_view = ui::inspect::canvas::screen_view(s.session().document(), view.canvas);
    check(view.elements > 0 && std::abs((view.image_rect[2] - view.image_rect[0]) - canvas_view->doc.px_w * view.zoom) < 0.5f
              && std::abs((view.image_rect[3] - view.image_rect[1]) - canvas_view->doc.px_h * view.zoom) < 0.5f,
          "the canvas shows at its own pixel size times the zoom (" + std::to_string(canvas_view->doc.px_w) + " x "
              + std::to_string(canvas_view->doc.px_h) + " px at " + std::to_string(view.zoom) + ")");
    if (pages > 1) {
        u32 opened = 0;
        for (u32 k = 0; k < pages; ++k) {
            screens_page_turn(s, k);
            frame();
            const ScreensPageView p = screens_page_view();
            opened += p.page == k + 1 && p.elements > 0 ? 1 : 0;
        }
        check(opened == pages, std::to_string(opened) + " of " + std::to_string(pages) + " pages open on the page selector");
        screens_page_turn(s, 0);
        before = screens_page_view().preview_quads;
        settle(before);
    }
    const auto page_actors = [&] {
        std::vector<ActorId> out;
        const ScreensPageView now = screens_page_view();
        if (now.actor)
            for (const ScreenPageRef& p : screen_pages(s, *now.actor, now.row)) out.push_back(p.actor);
        return out;
    };
    const std::vector<ActorId> stock_order = page_actors();
    check(shot(shots / (stem + "_page1.png")) != nullptr, "full-frame shot " + stem + "_page1.png");

    // Alignment against the game raster: the glyphs the raster draws for an edited text land inside that element's
    // box on the page. The text element with the widest box is edited.
    view = screens_page_view();
    const auto v0 = ui::inspect::canvas::screen_view(s.session().document(), view.canvas);
    int text_element = -1;
    f32 widest = 0.f;
    for (int i = 0; i < static_cast<int>(v0->doc.elements.size()) && i < static_cast<int>(v0->rects_px.size()); ++i) {
        const CanvasField* f = field_of(v0->doc.elements[i], "text");
        const f32 wd = v0->rects_px[i][2] - v0->rects_px[i][0];
        if (f != nullptr && f->width >= 5 && wd > widest && v0->rects_px[i][3] - v0->rects_px[i][1] >= 8.f) widest = wd, text_element = i;
    }
    if (!check(text_element >= 0 && view.editable, "an editable text element to align against")) return finish();
    screens_page_select(text_element);
    frame();
    before = screens_page_view().preview_quads;
    edited("the page clears the text", screens_page_set_text(s, ""));
    settle(before);
    const render::CapturedFrame* blank_frame = shot(shots / (stem + "_blank.png"));
    const render::CapturedFrame  blank = blank_frame != nullptr ? *blank_frame : render::CapturedFrame{};
    before = screens_page_view().preview_quads;
    edited("the page writes WWWW into the text", screens_page_set_text(s, "WWWW"));
    settle(before);
    const render::CapturedFrame* filled = shot(shots / (stem + "_text.png"));
    const ScreensPageView        now = screens_page_view();
    const Rect box = screens_page_element_rect(text_element);
    if (filled != nullptr && !blank.rgba.empty()) {
        const Diff inside = diff_box(blank, *filled, now.image_rect);
        std::printf("    glyph diff: %llu px in [%d,%d]-[%d,%d]; element box [%.0f,%.0f]-[%.0f,%.0f]\n", static_cast<unsigned long long>(inside.count),
                    inside.x0, inside.y0, inside.x1, inside.y1, box[0], box[1], box[2], box[3]);
        check(inside.count >= 20, "the page's canvas redraws with the edited text (" + std::to_string(inside.count) + " px changed)");
        const f32 slack = 2.f + now.zoom;
        check(inside.count > 0 && inside.x0 >= box[0] - slack && inside.x1 <= box[2] + slack && inside.y0 >= box[1] - slack && inside.y1 <= box[3] + slack,
              "the game raster's glyphs for the edited text land inside the element's box on the page");
    } else {
        check(false, "the two alignment shots were taken");
    }

    // A move lands exactly where it was dropped: 10 canvas pixels right.
    const auto v1 = ui::inspect::canvas::screen_view(s.session().document(), now.canvas);
    const Rect from = v1->rects_px[text_element];
    before = screens_page_view().preview_quads;
    edited("the page moves the element", screens_page_move(s, {from[0] + 10.f, from[1], from[2] + 10.f, from[3]}));
    frame();   // the renderer's frame rewires the canvases, and the catalog with them
    frame();
    const auto v2 = ui::inspect::canvas::screen_view(s.session().document(), screens_page_view().canvas);
    check(static_cast<std::size_t>(text_element) < v2->rects_px.size() && std::abs(v2->rects_px[text_element][0] - (from[0] + 10.f)) < 0.01f
              && std::abs(v2->rects_px[text_element][2] - (from[2] + 10.f)) < 0.01f,
          "the moved element lays out 10 px right of where it was");
    settle(before);
    if (pages > 1) {
        const ScreensPageView edited_view = screens_page_view();
        check(edited_view.page == 1 && edited_view.pages == pages && page_actors() == stock_order,
              "the edited page stays page 1 of " + std::to_string(pages) + " and every page keeps its number (now page "
                  + std::to_string(edited_view.page) + " of " + std::to_string(edited_view.pages) + ")");
    }
    check(shot(shots / (stem + "_edited.png")) != nullptr, "full-frame shot " + stem + "_edited.png");
    return finish();
}

}  // namespace echo::shell
