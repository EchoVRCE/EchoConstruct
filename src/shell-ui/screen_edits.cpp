#include <ui/screen_edits.hpp>
#include <ui/app_jobs.hpp>
#include <echo/persistence/minted_name.hpp>

#include <ui/canvas_rows.hpp>
#include <ui/controller.hpp>
#include <ui/gamemode_screen.hpp>
#include <ui/handle_math.hpp>
#include <ui/screen_catalog.hpp>
#include <ui/screen_model.hpp>
#include <ui/project_assets.hpp>
#include <ui/game_names.hpp>
#include <ui/id_name_snapshot.hpp>
#include <ui/object_names.hpp>
#include <ui/session.hpp>
#include <ui/stock_level_cache.hpp>
#include <ui/evidence_gate.hpp>
#include <ui/feature_keys.hpp>

#include <echo/assembler/canvas_stage.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/ui_canvas_add.hpp>
#include <echo/document-model/ui_canvas_edits.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/persistence/canvas_edits.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <echo/persistence/feature_origins.hpp>
#include <echo/persistence/project.hpp>
#include <echo/renderer/canvas_layout.hpp>
#include <echo/scripting/screen_buttons.hpp>
#include <echo/scripting/script_rekey.hpp>
#include <echo/document-model/command_stack.hpp>
#include <echo/foundation/keys.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <future>
#include <iterator>
#include <memory>
#include <map>
#include <set>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace echo::ui::screen_edits {
namespace {

const model::Resource* document_texture(const model::Document& doc, u64 name) {
    for (const model::Resource& r : doc.resources) {
        if (r.kind == model::ResourceKind::Texture && static_cast<u64>(r.name) == name) return &r;
    }
    return nullptr;
}

// The part of a texture key that comes from the file's name, as the material slots write it.
std::string picture_stem(const std::filesystem::path& file) {
    std::string stem;
    for (const char8_t c : file.stem().u8string()) {
        if (stem.size() == 48) break;
        const char ascii = static_cast<char>(c);
        if (ascii >= 'A' && ascii <= 'Z') stem += static_cast<char>(ascii - 'A' + 'a');
        else if ((ascii >= 'a' && ascii <= 'z') || (ascii >= '0' && ascii <= '9')) stem += ascii;
        else if (!stem.empty() && stem.back() != '_') stem += '_';
    }
    while (!stem.empty() && stem.back() == '_') stem.pop_back();
    return stem.empty() ? "picture" : stem;
}


using codecs::CanvasDoc;
using codecs::CanvasElement;
using codecs::CanvasField;
using codecs::UiPrimType;

Mutant                    g_mutant = Mutant::None;
bool                      g_name_mint_refuses = false;
CanvasBytesSource         g_source;
std::vector<u64>          g_catalog;
bool                      g_catalog_read = false;
persist::ScreenSurvey     g_survey;
std::vector<StockImage>   g_images;
std::vector<StockFont>    g_fonts;

// A stock canvas of one pixel size that empties cleanly, and the stock actors showing it whose kit builds.
struct ShapeOption {
    u64                                   canvas{};
    u32                                   elements{};
    bool                                  world_mode{};   // its header mode is one the game draws in the world
    std::vector<persist::StockButtonPick> donors;
};
struct ShapeFound {
    u32                      px_w{}, px_h{};
    std::vector<ShapeOption> options;   // fewest stock elements first
};
struct DonorLevel {
    std::filesystem::path corpus;
    std::string           name;
    bool operator==(const DonorLevel&) const = default;
};
std::vector<DonorLevel> g_loaded;    // levels New screen has asked for and got, or that do not load
DonorLevel              g_loading;   // the one g_load works on
std::future<void>       g_load;
std::unordered_map<u64, std::unordered_map<u64, f32>> g_stock_alpha;   // per stock canvas, by element symbol
constexpr std::size_t kShapeTries = 4;   // canvases tried per pixel size before the size is not offered

constexpr std::array<FloatField, 1> kFloatFields{{
    {"opacity", "Opacity", "0 is invisible, 1 is solid.", "rgba", 3, 0.f, 1.f},
}};

Diagnostic blocking(std::string code, std::string message) { return Diagnostic{Severity::Blocking, std::move(code), std::move(message), {}, {}}; }

std::vector<Diagnostic> refusal(std::string code, std::string message) { return {blocking(std::move(code), std::move(message))}; }

Status refused(std::string code, std::string message) { return Status(refusal(std::move(code), std::move(message))); }

u32 prim_type(ElementKind kind) {
    switch (kind) {
    case ElementKind::Text: return static_cast<u32>(UiPrimType::Text);
    case ElementKind::Panel: return static_cast<u32>(UiPrimType::Group);
    case ElementKind::Image: return static_cast<u32>(UiPrimType::Sprite);
    }
    return 0;
}

std::string_view kind_word(ElementKind kind) {
    switch (kind) {
    case ElementKind::Text: return "text";
    case ElementKind::Panel: return "panel";
    case ElementKind::Image: return "image";
    }
    return "element";
}

const CanvasField* field_of(const CanvasElement& e, std::string_view path) {
    const auto it = std::ranges::find(e.fields, path, &CanvasField::path);
    return it != e.fields.end() ? &*it : nullptr;
}

u64 element_name_of(std::string_view name) { return static_cast<u64>(rad_hash(name)); }

std::optional<gamemode::ScreenCanvas> canvas_row_of(const model::Document& doc, ActorId screen, u32 row) {
    const model::Actor* actor = model::find_actor(doc, screen);
    if (actor == nullptr) return std::nullopt;
    for (gamemode::ScreenCanvas& c : gamemode::screen_canvas_rows(doc, *actor)) {
        if (c.row == row) return std::move(c);
    }
    return std::nullopt;
}

// The screen's edits with `values` set, applied as the export applies them: a value the canvas refuses (an element
// two stock prims share a name with, a field it lacks) would otherwise be stored and stop every edit of the screen
// from showing or shipping.
Status check_applies(const model::Document& doc, ActorId screen, u32 row, std::span<const persist::CanvasValue> values) {
    const model::Actor* actor = model::find_actor(doc, screen);
    const u64 shown = actor ? persist::actor_shown_canvas(*actor, row) : 0;
    if (shown == 0) return refused("PRJ.CANVAS_EDIT.NO_CANVAS", "That screen row names no screen.");
    const u64 source = model::canvas_source(doc, shown);
    const std::optional<std::vector<u8>> stock = stock_canvas_bytes(source);
    if (!stock) return refused("CANVAS.NO_STOCK", "The game's screen is missing from your game install.");
    const std::span<const model::CanvasFieldEdit> existing = model::canvas_edits_of(doc, shown);
    std::vector<model::CanvasFieldEdit> trial(existing.begin(), existing.end());
    for (const persist::CanvasValue& v : values) {
        const auto same = std::ranges::find_if(trial, [&](const model::CanvasFieldEdit& e) { return e.element == v.element && e.path == v.path; });
        if (same != trial.end()) same->value = v.value;
        else trial.push_back({shown, v.element, v.path, v.value, {}});
    }
    Result<CanvasDoc> applied = codecs::apply_canvas_edits_doc(*stock, source, trial, g_source);
    if (!applied.ok()) return Status(std::vector<Diagnostic>(applied.diagnostics().begin(), applied.diagnostics().end()));
    return {};
}

Status submit(EditorController& c, ActorId screen, u32 row, std::vector<persist::CanvasValue> values, std::string_view label) {
    if (g_mutant != Mutant::SubmitUnchecked) {
        if (Status s = check_applies(c.document(), screen, row, values); !s.ok()) return s;
    }
    Result<persist::AuthoredCommand> cmd = persist::author_actor_canvas_edits(c.document(), screen, std::move(values), std::string(label), row);
    if (!cmd.ok()) return Status(std::vector<Diagnostic>(cmd.diagnostics().begin(), cmd.diagnostics().end()));
    return c.submit_command(std::move(cmd.value()), std::string(label));
}

bool pointer_driven(const codecs::UiCanvas& canvas, u32 prim) {
    const u64 pointer = r15_pointer_interact_type();
    return std::ranges::any_of(canvas.behaviours, [&](const codecs::UiBehaviour& b) { return b.type == pointer && b.prim == prim; });
}

// The add record that copies `donor`, its kind and its behaviours (a pressable donor stays pressable) taken from the
// donor itself.
Result<codecs::CanvasElementAdd> donor_add(const ButtonDonor& donor, const ElementSpec& spec) {
    std::optional<std::vector<u8>> bytes = stock_canvas_bytes(donor.canvas);
    if (!bytes) return refusal("CANVAS.ADD.DONOR", "The donor screen " + foundation::id_name(donor.canvas, foundation::IdKind::Asset) + " is not in your game install.");
    Result<codecs::UiCanvas> canvas = codecs::decode_ui_canvas(*bytes);
    if (!canvas.ok() || donor.prim >= canvas.value().prims.size()) {
        return refusal("CANVAS.ADD.DONOR", "The donor screen " + foundation::id_name(donor.canvas, foundation::IdKind::Asset) + " has no element " +
                                               std::to_string(donor.prim) + ".");
    }
    codecs::CanvasElementAdd add;
    add.kind         = canvas.value().prims[donor.prim].type;
    add.donor_canvas = donor.canvas;
    add.donor_prim   = donor.prim;
    add.rect         = spec.rect;
    add.resource     = spec.texture;
    add.button       = pointer_driven(canvas.value(), donor.prim);
    return add;
}

Result<ButtonDonor> unanswered_button_donor(const EditorController& c) {
    const std::vector<u64> scripts = script::script_assets(c.document());
    const std::filesystem::path& corpus = c.session().corpus();
    // A script that cannot be read is taken to answer: shipping an unknown action is the failure this pick avoids.
    const auto answered = [&](u64 element) {
        Result<std::vector<script::ButtonBranch>> branches = script::stock_button_branches(corpus, scripts, element);
        return !branches.ok() || !branches.value().empty();
    };
    Result<persist::ButtonDonorPick> pick = persist::pick_canvas_button_donor(canvas_survey(), answered);
    if (!pick.ok()) return std::vector<Diagnostic>(pick.diagnostics().begin(), pick.diagnostics().end());
    return ButtonDonor{pick.value().canvas, pick.value().prim};
}

Result<codecs::CanvasElementAdd> spec_add(const EditorController& c, u64 source, bool authored, const ElementSpec& spec) {
    if (spec.donor) return donor_add(*spec.donor, spec);
    // On a written canvas a text, a panel and the map maker's own image are written too. A game image keeps its
    // donor: its row holds where the picture sits in the game's sheet.
    if (authored && !spec.stock_button) {
        const bool game_image = spec.kind == ElementKind::Image && (spec.texture == 0 || std::ranges::find(stock_images(), spec.texture, &StockImage::texture) != stock_images().end());
        if (!game_image) return codecs::CanvasElementAdd{prim_type(spec.kind), codecs::kAuthoredDonor, 0, spec.rect, spec.texture, false};
    }
    // The plant copies a plain panel for a stock button, so the copy carries no pointer behaviour.
    if (spec.stock_button && g_mutant != Mutant::DropBehaviours) {
        Result<ButtonDonor> donor = unanswered_button_donor(c);
        if (!donor.ok()) return std::vector<Diagnostic>(donor.diagnostics().begin(), donor.diagnostics().end());
        return donor_add(donor.value(), spec);
    }
    std::optional<ButtonDonor> donor;
    if (spec.kind == ElementKind::Image && spec.texture != 0) {
        const std::span<const StockImage> images = stock_images();
        const auto it = std::ranges::find(images, spec.texture, &StockImage::texture);
        if (it != images.end()) donor = ButtonDonor{it->canvas, it->prim};
    }
    if (!donor) donor = find_donor(source, spec.kind);
    if (!donor) return refusal("CANVAS.ADD.DONOR", "No screen in your game install has a " + std::string(kind_word(spec.kind)) + " to copy.");
    return codecs::CanvasElementAdd{prim_type(spec.kind), donor->canvas, donor->prim, spec.rect, spec.texture, false};
}

std::array<f32, 4> rgba_of(u32 colour) {
    return {static_cast<f32>((colour >> 24) & 0xff) / 255.f, static_cast<f32>((colour >> 16) & 0xff) / 255.f,
            static_cast<f32>((colour >> 8) & 0xff) / 255.f, static_cast<f32>(colour & 0xff) / 255.f};
}

bool finite_rect(const std::array<f32, 4>& r) {
    return std::ranges::all_of(r, [](f32 v) { return std::isfinite(v); }) && r[0] < r[2] && r[1] < r[3];
}

std::optional<std::array<f32, 4>> rgba_lanes(const CanvasDoc& doc, const CanvasElement& e) {
    const CanvasField* rgba = field_of(e, "rgba");
    return rgba && rgba->width == 16 ? model::canvas_f32x4({doc.bytes.data() + rgba->offset, 16}) : std::nullopt;
}

// The emptying of a canvas: text "" on every text element and alpha 0 on every element. `uncoloured` names the
// first element with no colour to make transparent; nothing is emptied then.
struct Emptied {
    std::vector<persist::CanvasValue> values;
    std::optional<u64>                uncoloured;
};
Emptied emptied_values(const CanvasDoc& doc) {
    Emptied out;
    for (std::size_t i = 0; i < doc.elements.size(); ++i) {
        if (g_mutant == Mutant::BlankSkipsElements && i % 2 == 1) continue;
        const CanvasElement& e = doc.elements[i];
        std::optional<std::array<f32, 4>> lanes = rgba_lanes(doc, e);
        if (!lanes) {
            out.values.clear();
            out.uncoloured = e.name_sym;
            return out;
        }
        if (field_of(e, "text") != nullptr) out.values.push_back({e.name_sym, "text", model::canvas_text_bytes("")});
        (*lanes)[3] = 0.f;
        out.values.push_back({e.name_sym, "rgba", model::canvas_f32_bytes(*lanes)});
    }
    return out;
}

const std::unordered_map<u64, f32>& stock_alphas(u64 source) {
    const auto known = g_stock_alpha.find(source);
    if (known != g_stock_alpha.end()) return known->second;
    std::unordered_map<u64, f32>& alphas = g_stock_alpha[source];
    const std::optional<std::vector<u8>> bytes = stock_canvas_bytes(source);
    Result<CanvasDoc> doc = bytes ? codecs::decode_canvas(*bytes) : Result<CanvasDoc>(refusal("CANVAS.NO_STOCK", {}));
    if (!doc.ok()) return alphas;
    for (const CanvasElement& e : doc.value().elements) {
        const std::optional<std::array<f32, 4>> lanes = rgba_lanes(doc.value(), e);
        alphas.emplace(e.name_sym, lanes ? (*lanes)[3] : 1.f);
    }
    return alphas;
}

std::string shape_key(u32 w, u32 h) { return std::to_string(w) + "x" + std::to_string(h); }

std::string shape_label(u32 w, u32 h) {
    struct Named { u32 w, h; const char* name; };
    constexpr Named kNamed[]{{1920, 78, "Ticker strip"}, {1500, 400, "Banner"},   {512, 128, "Button bar"},     {1024, 512, "Billboard"}, {942, 528, "TV screen"},
                             {1024, 768, "Old monitor"}, {1024, 1440, "Poster"}, {1000, 1000, "Sharp square"}, {512, 512, "Square"},      {256, 256, "Soft square"}};
    for (const Named& n : kNamed)
        if (n.w == w && n.h == h) return n.name;
    const f32  ratio = static_cast<f32>(w) / static_cast<f32>(h);
    const char* word = ratio >= 1.6f ? "Wide" : ratio > 1.1f ? "Landscape" : ratio >= 0.9f ? "Square" : "Tall";
    return std::string(word) + ", " + std::to_string(w) + " x " + std::to_string(h);
}

// The kiosk levels, then the roster, in order: the order survey_stock_screens reads them in.
std::vector<std::string> survey_order(std::span<const persist::StockKiosk> kiosks, const std::filesystem::path& roster) {
    std::vector<std::string> order;
    for (const persist::StockKiosk& k : kiosks) {
        if (std::ranges::find(order, k.level) == order.end()) order.push_back(k.level);
    }
    if (Result<std::vector<persist::RosterEntry>> entries = persist::read_level_roster(roster); entries.has_value()) {
        for (const persist::RosterEntry& e : entries.value()) {
            if (std::ranges::find(order, e.name) == order.end()) order.push_back(e.name);
        }
    }
    return order;
}

// The levels survey_stock_screens had read when it picked: it stops at the first level that gives a pick, so every
// level up to the pick's is loaded and cached. Its shapes are W7's checked set.
std::vector<std::string> surveyed_levels(std::vector<std::string> order, const std::string& pick_level) {
    const auto last = std::ranges::find(order, pick_level);
    if (last == order.end()) return {};
    order.erase(last + 1, order.end());
    return order;
}

// Per pixel size, the stock canvases those levels load that empty cleanly, each with
// the actors showing it that can be copied by themselves. Reads no level the survey has not already read.
std::vector<ShapeFound> survey_shapes(const std::filesystem::path& corpus, std::span<const std::string> levels) {
    const std::map<u64, std::filesystem::path> files = canvas_files(corpus);
    std::map<u64, std::vector<std::string>> placed;   // canvas -> the levels loading it
    for (const std::string& level : levels) {
        for (const u64 name : level_archive_names(corpus, level)) {
            if (files.contains(name)) placed[name].push_back(level);
        }
    }
    std::map<std::pair<u32, u32>, std::vector<ShapeOption>> by_size;
    for (const auto& [canvas, on_levels] : placed) {
        std::ifstream         in(files.at(canvas), std::ios::binary);
        const std::vector<u8> stock{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
        const Result<CanvasDoc> doc = codecs::decode_canvas(stock);
        if (!doc.ok() || !doc.value().framing_proven || std::min(doc.value().px_w, doc.value().px_h) < kShapeMinSide) continue;
        // A canvas the editor can write by itself needs nothing of the stock file; any other is offered only if
        // hiding its elements leaves a canvas the publisher takes.
        const bool written = g_mutant != Mutant::BlankKeepsStockBlock && codecs::authored_like(stock).has_value();
        if (!written) {
            const Emptied emptied = emptied_values(doc.value());
            if (emptied.values.empty()) continue;
            std::vector<model::CanvasFieldEdit> edits;
            edits.reserve(emptied.values.size());
            for (const persist::CanvasValue& v : emptied.values) edits.push_back({canvas, v.element, v.path, v.value, {}});
            // Two stock elements sharing a name cannot be addressed by an edit, so that canvas refuses here.
            const Result<CanvasDoc> blank = codecs::apply_canvas_edits_doc(stock, canvas, edits, {});
            if (!blank.ok()) continue;
            const Result<std::vector<u8>> bytes = codecs::encode_canvas(blank.value());
            if (!bytes.ok()) continue;
            if (g_mutant != Mutant::BlankKeepsStockBlock && keeps_stock_block(stock, bytes.value())) continue;
        }
        u32 header_mode = 0;   // render::canvas_quads reads it at the same place
        if (stock.size() >= 32) std::memcpy(&header_mode, stock.data() + 28, 4);
        const bool world_mode = header_mode == render::kCanvasModeWorld || header_mode == render::kCanvasModeWorldRt;
        by_size[{doc.value().px_w, doc.value().px_h}].push_back({canvas, written ? 0 : static_cast<u32>(doc.value().elements.size()), world_mode, {}});
    }
    std::vector<ShapeFound> found;
    for (auto& [size, options] : by_size) {
        std::ranges::stable_sort(options, {}, &ShapeOption::elements);
        ShapeFound shape{size.first, size.second, {}};
        for (ShapeOption& option : options) {
            if (shape.options.size() >= kShapeTries) break;
            Status unread;   // the survey already reported the levels that did not load
            Result<std::vector<persist::StockButtonPick>> donors =
                EditorController::find_library_screen(corpus, option.canvas, placed.at(option.canvas), unread);
            if (!donors.has_value() || donors.value().empty()) continue;
            option.donors = std::move(donors.value());
            shape.options.push_back(std::move(option));
        }
        if (!shape.options.empty()) found.push_back(std::move(shape));
    }
    return found;
}

// Keeps, per size, the first canvas with a donor New screen can stand in a level by itself: its object takes button
// presses (the game draws that screen itself, so it needs no receiving model), or shows the canvas as a free canvas
// placed in the world that does not turn to the player; and its subtree holds no physical button. Pressable donors
// are kept alone when there are any, and donors whose subtree runs no script come first.
// The more_shapes sizes come from the same rules over every roster level; a size the checked set already offers
// keeps its checked donors and is not listed again.
void resolve_shapes(const std::filesystem::path& corpus, std::vector<ShapeFound>& checked, std::vector<ShapeFound>& more,
                    std::vector<ScreenShape>& shapes, std::vector<std::vector<persist::StockButtonPick>>& shape_donors) {
    std::map<std::string, CanvasRowSet> level_rows;
    const auto free_in_world = [&](const std::string& name, const model::Document& level, ActorId actor, u64 canvas) {
        auto rows = level_rows.find(name);
        if (rows == level_rows.end()) rows = level_rows.emplace(name, canvas_rows(level)).first;
        return std::ranges::any_of(rows->second.rows, [&](const CanvasRow& r) {
            return r.actor == actor && r.canvas == canvas && r.mode == CanvasMode::Free && r.placement == CanvasPlacement::World && !r.billboard;
        });
    };
    const CsNameHash interact = codecs::system_of_type("CR15ButtonInteractCRWin10");
    const CsNameHash script   = codecs::system_of_type("CScriptCRWin10");
    const auto resolve = [&](std::vector<ShapeFound>& list, std::string_view gate) {
        // by_size ran narrowest first; the list reads widest first.
        for (auto found = list.rbegin(); found != list.rend(); ++found) {
            if (std::ranges::find(shapes, shape_key(found->px_w, found->px_h), &ScreenShape::key) != shapes.end()) continue;
            for (ShapeOption& option : found->options) {
                std::vector<persist::StockButtonPick> plain, scripted;
                bool pressable_only = false;
                for (persist::StockButtonPick& donor : option.donors) {
                    Status                 unread;   // the survey already reported the levels that did not load
                    const model::Document* level = kit_source(corpus, donor.button.level, unread);
                    const model::Actor*    actor =
                        level ? model::find_actor_by_nodeid(*level, static_cast<ActorNameHash>(donor.button.actor)) : nullptr;
                    if (actor == nullptr) continue;
                    const bool pressable = codecs::actor_takes_button_presses(*actor);
                    if (!pressable && (pressable_only || !option.world_mode || !free_in_world(donor.button.level, *level, actor->id, option.canvas))) continue;
                    const Result<kits::Kit> kit = persist::stock_kiosk_kit(*level, donor.button);
                    if (!kit.has_value()) continue;
                    bool button = false, runs_script = false;
                    for (const kits::Member& m : kit.value().members) {
                        const model::Actor* part = model::find_actor_by_nodeid(*level, static_cast<ActorNameHash>(m.nodeid));
                        if (part == nullptr) continue;
                        for (const model::ComponentInstance& component : part->components) {
                            button      = button || component.system == interact;
                            runs_script = runs_script || component.system == script;
                        }
                    }
                    if (button && g_mutant != Mutant::ButtonDonorOffered) continue;
                    if (pressable && !pressable_only) {
                        pressable_only = true;
                        plain.clear(), scripted.clear();
                    }
                    donor.own_script   = runs_script;
                    donor.button.title = (actor->name.empty() ? "a screen" : "the screen " + persistence::shown_actor_name(actor->name)) + " of " + donor.button.level;
                    (runs_script ? scripted : plain).push_back(std::move(donor));
                }
                plain.insert(plain.end(), std::make_move_iterator(scripted.begin()), std::make_move_iterator(scripted.end()));
                if (plain.empty()) continue;
                shapes.push_back({found->px_w, found->px_h, shape_key(found->px_w, found->px_h),
                                  shape_label(found->px_w, found->px_h) + (option.elements != 0 ? ", blank by hiding the game's screen" : ""),
                                  option.canvas, option.elements, pressable_only, std::string(gate)});
                shape_donors.push_back(std::move(plain));
                break;
            }
        }
    };
    resolve(checked, {});
    resolve(more, feature_keys::kScreensMoreShapes);
}

Result<ActorId> add_screen(EditorController& c, const NewScreen& wanted, const std::function<Status()>& add_stock, std::string_view gate = {});

}  // namespace

void   set_mutant_for_test(Mutant m) noexcept { g_mutant = m; }
Mutant mutant_for_test() noexcept { return g_mutant; }
void set_name_mint_mutant_for_test(bool refuse) noexcept { g_name_mint_refuses = refuse; }

void set_canvas_source(CanvasBytesSource source, std::vector<u64> catalog) {
    g_source  = std::move(source);
    g_catalog = std::move(catalog);
    g_catalog_read = false;
    g_survey.canvases.clear();
    g_images.clear();
    g_stock_alpha.clear();
}

bool keeps_stock_block(std::span<const u8> stock, std::span<const u8> edited) {
    constexpr std::size_t kBlock = 4096;
    const std::size_t shared = std::min(stock.size(), edited.size());
    for (std::size_t at = 0; at + kBlock <= shared; at += kBlock) {
        const u8* block = stock.data() + at;
        if (std::memcmp(block, edited.data() + at, kBlock) != 0) continue;
        if (std::memcmp(block, block + 8, kBlock - 8) != 0) return true;
    }
    return false;
}

bool is_hidden(const ScreenView& v, std::size_t element) {
    if (element >= v.doc.elements.size()) return false;
    const CanvasElement& e = v.doc.elements[element];
    const std::optional<std::array<f32, 4>> lanes = rgba_lanes(v.doc, e);
    if (!lanes || (*lanes)[3] != 0.f) return false;
    const std::unordered_map<u64, f32>& stock = stock_alphas(v.source);
    const auto drawn = stock.find(e.name_sym);
    if (drawn == stock.end()) return true;
    return drawn->second != 0.f && g_mutant != Mutant::HideDeletes;
}

std::vector<u32> hidden_elements(const ScreenView& v) {
    std::vector<u32> hidden;
    for (std::size_t i = 0; i < v.doc.elements.size(); ++i) {
        if (is_hidden(v, i)) hidden.push_back(static_cast<u32>(i));
    }
    return hidden;
}

bool is_added(const model::Document& doc, const ScreenView& v, std::size_t element) {
    return element < v.doc.elements.size() &&
           model::find_canvas_edit(doc, v.shown, v.doc.elements[element].name_sym, codecs::kCanvasAddPath) != nullptr;
}

Status set_hidden(EditorController& c, ActorId screen, u32 canvas_row, u64 element, bool hidden) {
    const std::optional<gamemode::ScreenCanvas> row = canvas_row_of(c.document(), screen, canvas_row);
    if (!row || !row->view) return refused("CANVAS.LAYOUT.UNREAD", "This screen could not be read.");
    const ScreenView& v = *row->view;
    const auto it = std::ranges::find(v.doc.elements, element, &CanvasElement::name_sym);
    if (it == v.doc.elements.end()) return refused("E_NOT_FOUND", "No element \"" + codecs::canvas_element_shown(element) + "\" on that screen.");
    std::optional<std::array<f32, 4>> lanes = rgba_lanes(v.doc, *it);
    if (!lanes) return refused("E_FIELD_UNKNOWN", "Element \"" + codecs::canvas_element_shown(element) + "\" has no colour, so it cannot be hidden or shown.");
    f32 shown = 1.f;
    if (const auto stock = stock_alphas(v.source).find(it->name_sym); stock != stock_alphas(v.source).end() && stock->second != 0.f) shown = stock->second;
    (*lanes)[3] = hidden ? 0.f : shown;
    return submit(c, screen, canvas_row, {{it->name_sym, "rgba", model::canvas_f32_bytes(*lanes)}}, hidden ? "Hide screen element" : "Show screen element");
}

Result<OwnImage> encode_own_image(const std::filesystem::path& file) {
    Result<EditorController::SlotImport> imported = EditorController::encode_component_texture(codecs::InputRole::Albedo, file);
    if (!imported.ok()) return std::vector<Diagnostic>(imported.diagnostics().begin(), imported.diagnostics().end());
    return OwnImage{std::move(imported.value().file), std::move(imported.value().texture)};
}

namespace {

struct PictureTexture {
    u64                                     name{};
    std::optional<persist::AuthoredCommand> add;   // none when the map already holds this picture
};

const model::FeatureOrigin* stored_picture_record(const model::Document& doc, u64 texture) {
    const auto it = std::ranges::find_if(doc.feature_origins, [&](const model::FeatureOrigin& o) {
        return o.subject == model::FeatureOrigin::Subject::Resource && o.key == texture && o.gate == feature_keys::kScreensOwnPictures;
    });
    return it == doc.feature_origins.end() ? nullptr : &*it;
}

bool holds_picture_record(const model::Document& doc, u64 texture) { return stored_picture_record(doc, texture) != nullptr; }

Result<PictureTexture> picture_texture(EditorController& c, OwnImage& image, const std::string& label) {
    const model::Document& doc = c.document();
    const u64 body = texture_body_hash(image.texture.body);
    for (const model::Resource& r : doc.resources) {
        if (r.kind != model::ResourceKind::Texture || !holds_picture_record(doc, static_cast<u64>(r.name))) continue;
        const auto* held = std::get_if<model::TextureBody>(&r.body);
        if (held != nullptr && texture_body_hash(*held) == body) return PictureTexture{static_cast<u64>(r.name), std::nullopt};
    }
    std::string map = c.session().export_map_name();
    if (map.empty()) {
        bool defaulted = false;
        map = c.session().commit_map_name(defaulted);
    }
    PictureTexture out;
    for (u32 n = 0; out.name == 0; ++n) {
        Result<keys::MapScopedKey> key = keys::map_scoped(map, std::string(kOwnPictureCategory) + std::to_string(n));
        if (!key.ok()) return refusal("TEX.SLOT.NAME", "This map has no name to file the picture under. Name the map first.");
        if (document_texture(doc, static_cast<u64>(key.value().hash)) == nullptr) out.name = static_cast<u64>(key.value().hash);
    }
    Result<persist::AuthoredCommand> add = persist::author_resource_add(doc, model::ResourceKind::Texture, static_cast<ResourceNameHash>(out.name),
                                                                        model::ModelFragment{std::move(image.texture.body)}, label);
    if (!add.ok()) return std::vector<Diagnostic>(add.diagnostics().begin(), add.diagnostics().end());
    if (g_mutant != Mutant::OwnImageUnpackaged) out.add = std::move(add.value());
    return out;
}

model::FeatureOrigin own_picture_record(u64 texture, u32 number) {
    model::FeatureOrigin record;
    record.subject = model::FeatureOrigin::Subject::Resource;
    record.key     = texture;
    record.gate    = std::string(feature_keys::kScreensOwnPictures);
    record.index   = number;
    record.carry   = evidence::carries(record.gate);
    return record;
}

// Replaces `key`'s record with one holding `number`, unless it already holds it.
void restore_number(const model::Document& doc, u64 key, u32 number, std::vector<model::FeatureOrigin>& added,
                    std::vector<model::FeatureOrigin>& removed) {
    const model::FeatureOrigin* stored = stored_picture_record(doc, key);
    if (stored != nullptr && stored->index == number) return;
    if (stored != nullptr) removed.push_back(*stored);
    added.push_back(own_picture_record(key, number));
}

// FWR-79: a number a label shows is given once. A picture recorded before numbering, or shown with no record (the
// rebuild records those too), is numbered on the fly, so the step that adds or removes pictures stores that number
// before it can shift, and moves the mark to the highest number given, which no removal lowers. `going` are the
// pictures the step removes; `giving` is how many new numbers it gives. Returns the highest number given before it.
u32 store_shown_numbers(const model::Document& doc, const OwnPictures& held, std::span<const u64> going, u32 giving,
                        std::vector<model::FeatureOrigin>& added, std::vector<model::FeatureOrigin>& removed) {
    u32 highest = 0;
    for (const auto& [key, number] : picture_numbers(doc)) highest = std::max(highest, number);
    for (const OwnPicture& p : held.pictures) {
        highest = std::max(highest, p.number);
        if (p.number != 0 && std::ranges::find(going, p.texture) == going.end()) restore_number(doc, p.texture, p.number, added, removed);
    }
    if (highest + giving != 0) restore_number(doc, kPictureNumberMark, highest + giving, added, removed);
    return highest;
}

// The new picture's screens.own_pictures record (design 2.7 rule 3), in the same undo step as its texture. It takes
// the number after every number shown, so no picture already listed is renamed.
std::optional<persist::AuthoredCommand> picture_record(const model::Document& doc, u64 texture, const std::string& label) {
    if (g_mutant == Mutant::PictureUnrecorded) return std::nullopt;
    std::vector<model::FeatureOrigin> added, removed;
    const u32 highest = store_shown_numbers(doc, own_pictures(doc), {}, 1, added, removed);
    added.push_back(own_picture_record(g_mutant == Mutant::PictureRecordOffKey ? texture ^ 1u : texture, highest + 1));
    return persist::author_set_feature_origins(doc, added, removed, label);
}

// The texture (when new) and the canvas values as one undo step.
Status submit_picture(EditorController& c, ActorId screen, u32 canvas_row, PictureTexture texture, std::vector<persist::CanvasValue> values,
                      const std::string& label) {
    if (Status s = check_applies(c.document(), screen, canvas_row, values); !s.ok()) return s;
    Result<persist::AuthoredCommand> edits = persist::author_actor_canvas_edits(c.document(), screen, std::move(values), label, canvas_row);
    if (!edits.ok()) return Status(std::vector<Diagnostic>(edits.diagnostics().begin(), edits.diagnostics().end()));
    if (!texture.add) return c.submit_command(std::move(edits.value()), label);
    std::optional<persist::AuthoredCommand> record = picture_record(c.document(), texture.name, label);
    std::vector<persist::AuthoredCommand> parts;
    parts.push_back(std::move(*texture.add));
    parts.push_back(std::move(edits.value()));
    if (record) parts.push_back(std::move(*record));
    Result<persist::AuthoredCommand> both = persist::author_compound(std::move(parts), label);
    if (!both.ok()) return Status(std::vector<Diagnostic>(both.diagnostics().begin(), both.diagnostics().end()));
    return c.submit_command(std::move(both.value()), label);
}

constexpr std::array<f32, 4> kWholePicture{0.f, 0.f, 1.f, 1.f};

}  // namespace

Result<Added> add_own_image(EditorController& c, ActorId screen, u32 canvas_row, ElementSpec spec, OwnImage image) {
    const std::optional<gamemode::ScreenCanvas> row = canvas_row_of(c.document(), screen, canvas_row);
    if (!row || !row->view) return refusal("CANVAS.LAYOUT.UNREAD", "This screen could not be read.");
    const CanvasDoc& doc = row->view->doc;
    spec.kind = ElementKind::Image;
    if (spec.name.empty()) spec.name = free_name(doc, picture_stem(image.file));
    if (spec.rect == std::array<f32, 4>{}) {
        const f32 canvas_w = static_cast<f32>(doc.px_w), canvas_h = static_cast<f32>(doc.px_h);
        const f32 w = static_cast<f32>(std::max(image.texture.source_width, 1u)), h = static_cast<f32>(std::max(image.texture.source_height, 1u));
        const f32 fit = std::min({1.f, canvas_w / w, canvas_h / h});
        const f32 shown_w = std::max(std::round(w * fit), 1.f), shown_h = std::max(std::round(h * fit), 1.f);
        const f32 x = std::round((canvas_w - shown_w) * 0.5f), y = std::round((canvas_h - shown_h) * 0.5f);
        spec.rect = {x, y, x + shown_w, y + shown_h};
    }
    const std::string label = "Add your own picture";
    Result<PictureTexture> texture = picture_texture(c, image, label);
    if (!texture.ok()) return std::vector<Diagnostic>(texture.diagnostics().begin(), texture.diagnostics().end());
    spec.texture = texture.value().name;
    Result<PlannedAdd> planned = plan_add(c, screen, canvas_row, std::span(&spec, 1));
    if (!planned.ok()) return std::vector<Diagnostic>(planned.diagnostics().begin(), planned.diagnostics().end());
    // An image copied from one of the game's keeps that image's cut of its picture sheet; this one shows all of its own.
    planned.value().values.push_back({planned.value().added.names.front().symbol, "uv", model::canvas_f32_bytes(kWholePicture)});
    const Status done = submit_picture(c, screen, canvas_row, std::move(texture.value()), std::move(planned.value().values), label);
    if (!done.ok()) return std::vector<Diagnostic>(done.diagnostics().begin(), done.diagnostics().end());
    return std::move(planned.value().added);
}

Status replace_image(EditorController& c, ActorId screen, u32 canvas_row, u64 element, OwnImage image) {
    const std::optional<gamemode::ScreenCanvas> row = canvas_row_of(c.document(), screen, canvas_row);
    if (!row || !row->view) return refused("CANVAS.LAYOUT.UNREAD", "This screen could not be read.");
    const auto it = std::ranges::find(row->view->doc.elements, element, &CanvasElement::name_sym);
    if (it == row->view->doc.elements.end()) return refused("E_NOT_FOUND", "No element \"" + codecs::canvas_element_shown(element) + "\" on that screen.");
    if (it->kind_code != static_cast<u32>(UiPrimType::Sprite) || field_of(*it, "resource") == nullptr || field_of(*it, "uv") == nullptr) {
        return refused("E_FIELD_UNKNOWN", "Element \"" + codecs::canvas_element_shown(element) + "\" is not an image, so it has no picture to replace.");
    }
    const std::string label = "Replace screen picture";
    Result<PictureTexture> texture = picture_texture(c, image, label);
    if (!texture.ok()) return Status(std::vector<Diagnostic>(texture.diagnostics().begin(), texture.diagnostics().end()));
    const u64 name = texture.value().name;
    std::vector<persist::CanvasValue> values;
    values.push_back({it->name_sym, "resource", std::vector<u8>(reinterpret_cast<const u8*>(&name), reinterpret_cast<const u8*>(&name) + 8)});
    values.push_back({it->name_sym, "uv", model::canvas_f32_bytes(kWholePicture)});
    return submit_picture(c, screen, canvas_row, std::move(texture.value()), std::move(values), label);
}

std::string image_label(const model::Document& doc, u64 texture) {
    const std::span<const StockImage> images = stock_images();
    if (const auto it = std::ranges::find(images, texture, &StockImage::texture); it != images.end()) {
        return "Game image " + std::to_string(it - images.begin() + 1);
    }
    return document_texture(doc, texture) != nullptr ? "Your own picture" : "A picture this map does not hold";
}

namespace {

std::unordered_map<u64, TextureUsers> texture_users(const model::Document& doc) {
    std::unordered_map<u32, u64> name_of_id;
    for (const model::Resource& r : doc.resources)
        if (r.kind == model::ResourceKind::Texture) name_of_id.emplace(static_cast<u32>(r.id), static_cast<u64>(r.name));
    std::unordered_map<u64, TextureUsers> users;
    std::vector<u64> named;
    const auto by_id = [&](ResourceId id) {
        if (const auto it = name_of_id.find(static_cast<u32>(id)); it != name_of_id.end()) named.push_back(it->second);
    };
    const auto by_key = [&](Symbol64 key) { named.push_back(static_cast<u64>(key)); };
    const auto count = [&](const auto& bump) {
        std::sort(named.begin(), named.end());
        named.erase(std::unique(named.begin(), named.end()), named.end());
        for (const u64 texture : named) bump(users[texture]);
        named.clear();
    };
    for (const model::Resource& r : doc.resources) {
        const std::optional<std::string>* label = nullptr;
        if (const auto* body = std::get_if<model::MaterialBody>(&r.body)) {
            for (const model::TextureBinding& b : body->bindings) by_id(b.texture);
            for (const auto& stock : body->stock_textures) by_key(stock.second);
            label = &body->label;
        } else if (const auto* edit = std::get_if<model::MaterialEditBody>(&r.body)) {
            for (const model::TextureBinding& b : edit->textures) by_id(b.texture);
            for (const auto& stock : edit->stock_textures) by_key(stock.second);
            for (const model::TextureTint& t : edit->texture_tints) by_key(t.base_texture);
            label = &edit->label;
        } else {
            continue;
        }
        count([&](TextureUsers& u) {
            if (u.materials++ == 0 && *label) u.first_material = **label;
        });
    }
    for (const model::Actor& a : doc.actors) {
        for (const model::ComponentInstance& comp : a.components)
            for (const auto& field : comp.fields)
                if (const ResourceId* ref = std::get_if<ResourceId>(&field.second.v)) by_id(*ref);
        count([](TextureUsers& u) { ++u.objects; });
    }
    return users;
}

std::string users_phrase(const TextureUsers& u) {
    std::string out;
    if (u.materials == 1) out = u.first_material.empty() ? "a material" : "the material \"" + u.first_material + "\"";
    else if (u.materials > 1) out = std::to_string(u.materials) + " materials" + (u.first_material.empty() ? "" : ", \"" + u.first_material + "\" among them");
    if (u.objects != 0) {
        if (!out.empty()) out += " and ";
        out += u.objects == 1 ? std::string("an object") : std::to_string(u.objects) + " objects";
    }
    return out;
}

// A game element given an own picture gets the game's picture back: its resource and uv only, so the user's other
// edits on it (place, tint, order, wrap) stay.
Result<persist::AuthoredCommand> game_picture_back(const model::Document& doc, const PictureUse& use, const std::string& label) {
    Result<persist::AuthoredCommand> clear = persist::author_actor_canvas_clear(doc, use.screen, use.element, persist::CanvasClear::Fields, label, use.canvas_row);
    if (!clear.ok()) return clear;
    Result<persist::AuthoredCommand> again = persist::rebind(clear.value().entry);
    if (!again.ok()) return again;
    model::Document     stock(doc);
    model::CommandStack stack(stock);
    stack.apply(std::move(again.value().command));
    const std::optional<gamemode::ScreenCanvas> row = canvas_row_of(stock, use.screen, use.canvas_row);
    const CanvasElement* element = nullptr;
    if (row && row->view) {
        const auto it = std::ranges::find(row->view->doc.elements, use.element, &CanvasElement::name_sym);
        if (it != row->view->doc.elements.end()) element = &*it;
    }
    constexpr std::string_view kUnread = "The game's own picture for this element could not be read, so the picture is not removed.";
    if (element == nullptr) return refusal("SCREEN.PICTURE.UNREAD", std::string(kUnread));
    const auto& bytes = row->view->doc.bytes;
    std::vector<persist::CanvasValue> values;
    for (const std::string_view path : {std::string_view("resource"), std::string_view("uv")}) {
        const CanvasField* field = field_of(*element, path);
        if (field == nullptr || std::size_t{field->offset} + field->width > bytes.size()) return refusal("SCREEN.PICTURE.UNREAD", std::string(kUnread));
        const u8* at = bytes.data() + field->offset;
        values.push_back({element->name_sym, std::string(path), std::vector<u8>(at, at + field->width)});
    }
    return persist::author_actor_canvas_edits(doc, use.screen, std::move(values), label, use.canvas_row);
}

}  // namespace

std::unordered_map<u64, u32> picture_numbers(const model::Document& doc) {
    std::unordered_map<u64, u32> out;
    for (const model::FeatureOrigin& o : doc.feature_origins)
        if (o.subject == model::FeatureOrigin::Subject::Resource && o.gate == feature_keys::kScreensOwnPictures) out.emplace(o.key, o.index);
    return out;
}

// What a person calls an element in a sentence: the name it was added with, else the game's name for its symbol.
std::string element_named(const model::Document& doc, u64 shown, u64 element) {
    const ElementLabel label = element_label(doc, shown, element);
    return label.is_key ? codecs::canvas_element_shown(label.sym) : label.name;
}

OwnPictures own_pictures(const model::Document& doc) {
    OwnPictures out;
    std::unordered_map<u64, std::vector<PictureUse>> shown;
    for (const model::Actor& a : doc.actors) {
        for (const gamemode::ScreenCanvas& row : gamemode::screen_canvas_rows(doc, a)) {
            if (!row.view || !row.view->edits_fit) {
                ++out.unread;
                continue;
            }
            const CanvasDoc& canvas = row.view->doc;
            for (const CanvasElement& e : canvas.elements) {
                if (e.kind_code != static_cast<u32>(UiPrimType::Sprite)) continue;
                const CanvasField* resource = field_of(e, "resource");
                if (resource == nullptr || resource->width != 8 || std::size_t{resource->offset} + 8 > canvas.bytes.size()) continue;
                u64 texture = 0;
                std::memcpy(&texture, canvas.bytes.data() + resource->offset, 8);
                if (document_texture(doc, texture) != nullptr) shown[texture].push_back({a.id, row.row, row.shown, e.name_sym});
            }
        }
    }
    const std::unordered_map<u64, TextureUsers> users   = texture_users(doc);
    const std::unordered_map<u64, u32>          numbers = picture_numbers(doc);
    u32 highest = 0;
    for (const auto& [texture, number] : numbers) highest = std::max(highest, number);
    for (const model::Resource& r : doc.resources) {
        if (r.kind != model::ResourceKind::Texture) continue;
        const u64  texture  = static_cast<u64>(r.name);
        const auto uses     = shown.find(texture);
        const auto others   = users.find(texture);
        const auto numbered = numbers.find(texture);
        const bool recorded = numbered != numbers.end();
        if (uses == shown.end() && !recorded) {
            if (others == users.end()) out.unclaimed.push_back(texture);
            continue;
        }
        // Names stay put when another picture goes: the record's fixed number, else the element that shows it.
        std::string label;
        if (recorded && numbered->second != 0) label = "Your own picture " + std::to_string(numbered->second);
        else if (uses != shown.end()) label = "Your own picture on " + element_named(doc, uses->second.front().shown, uses->second.front().element);
        OwnPicture picture{texture, std::move(label), recorded, {}};
        if (recorded && numbered->second != 0) picture.number = numbered->second;
        if (uses != shown.end()) picture.uses = std::move(uses->second);
        if (others != users.end()) picture.others = others->second;
        out.pictures.push_back(std::move(picture));
    }
    // A picture with neither, or a name another picture already has, is numbered after the records, in map order.
    std::unordered_set<std::string> taken;
    for (OwnPicture& p : out.pictures) {
        while (p.label.empty() || taken.contains(p.label)) {
            p.number = ++highest;
            p.label  = "Your own picture " + std::to_string(p.number);
        }
        taken.insert(p.label);
    }
    return out;
}

Result<persist::AuthoredCommand> picture_removal(const model::Document& doc, std::span<const u64> textures, std::string label) {
    const OwnPictures held = own_pictures(doc);
    if (held.unread != 0) {
        return refusal("SCREEN.PICTURE.UNREAD", "A screen of this map could not be read, so the picture cannot be taken off every screen that "
                                                "shows it. Open the screen on the Screen page, then try again.");
    }
    std::vector<const OwnPicture*> going;
    for (const u64 texture : textures) {
        const auto it = std::ranges::find(held.pictures, texture, &OwnPicture::texture);
        if (it == held.pictures.end()) return refusal("SCREEN.PICTURE.NOT_OWN", "That picture is not one of this map's own pictures, so it is not removed here.");
        if (std::ranges::find(going, &*it) == going.end()) going.push_back(&*it);
    }
    if (going.empty()) return refusal("SCREEN.PICTURE.NONE", "There is no picture to remove.");
    for (const OwnPicture* p : going) {
        if (!p->others.any() || g_mutant == Mutant::PictureUsersIgnored) continue;
        return refusal("SCREEN.PICTURE.IN_USE", p->label + " is also used by " + users_phrase(p->others) + " of this map, so it is not removed: "
                                                "they would be left using a picture the map no longer holds. Give them another picture first, then remove it.");
    }

    std::vector<PictureUse> uses;
    for (const OwnPicture* p : going) uses.insert(uses.end(), p->uses.begin(), p->uses.end());
    std::vector<persist::AuthoredCommand> parts;
    // Each clear is built on what the one before left: a screen can show several of them, and a duplicate gets its own
    // copy when its original changes.
    std::unique_ptr<model::Document>     work;
    std::unique_ptr<model::CommandStack> stack;
    const bool                           shared = uses.size() > 1;
    for (const PictureUse& use : uses) {
        if (g_mutant == Mutant::PictureLeftOnScreen) break;
        if (shared && !work) {
            work  = std::make_unique<model::Document>(doc);
            stack = std::make_unique<model::CommandStack>(*work);
        }
        const model::Document& base = shared ? *work : doc;
        const std::optional<gamemode::ScreenCanvas> row = canvas_row_of(base, use.screen, use.canvas_row);
        if (!row || !row->view) return refusal("SCREEN.PICTURE.UNREAD", "A screen showing this picture could not be read, so the picture is not removed.");
        const auto it = std::ranges::find(row->view->doc.elements, use.element, &CanvasElement::name_sym);
        if (it == row->view->doc.elements.end()) continue;   // went with a parent cleared before it
        const bool added = is_added(base, *row->view, static_cast<std::size_t>(it - row->view->doc.elements.begin()));
        Result<persist::AuthoredCommand> clear = added ? persist::author_actor_canvas_clear(base, use.screen, use.element, persist::CanvasClear::Element, label, use.canvas_row)
                                                       : game_picture_back(base, use, label);
        if (!clear.ok()) return std::vector<Diagnostic>(clear.diagnostics().begin(), clear.diagnostics().end());
        if (shared) {
            Result<persist::AuthoredCommand> again = persist::rebind(clear.value().entry);
            if (!again.ok()) return std::vector<Diagnostic>(again.diagnostics().begin(), again.diagnostics().end());
            stack->apply(std::move(again.value().command));
        }
        parts.push_back(std::move(clear.value()));
    }

    std::vector<persist::ResourceChange> changes;
    std::vector<model::FeatureOrigin>    records;
    for (const OwnPicture* p : going) {
        changes.push_back({document_texture(doc, p->texture)->id, std::nullopt});
        for (const model::FeatureOrigin& o : doc.feature_origins) {
            if (o.subject == model::FeatureOrigin::Subject::Resource && o.key == p->texture && o.gate == feature_keys::kScreensOwnPictures) records.push_back(o);
        }
    }
    Result<persist::AuthoredCommand> removed = persist::author_resource_set(doc, changes, label);
    if (!removed.ok()) return std::vector<Diagnostic>(removed.diagnostics().begin(), removed.diagnostics().end());
    parts.push_back(std::move(removed.value()));
    std::vector<model::FeatureOrigin> numbered;
    store_shown_numbers(doc, held, textures, 0, numbered, records);
    if (std::optional<persist::AuthoredCommand> pruned = persist::author_set_feature_origins(doc, numbered, records, label)) parts.push_back(std::move(*pruned));
    return persist::author_compound(std::move(parts), std::move(label));
}

Status remove_pictures(EditorController& c, std::span<const u64> textures) {
    const std::string label = textures.size() == 1 ? "Remove picture" : "Remove unused pictures";
    Result<persist::AuthoredCommand> cmd = picture_removal(c.document(), textures, label);
    if (!cmd.ok()) return Status(std::vector<Diagnostic>(cmd.diagnostics().begin(), cmd.diagnostics().end()));
    return c.submit_command(std::move(cmd.value()), label);
}

u32 font_size_word(u32 stored, u32 size) noexcept { return (stored & ~0xFFFFu) | (size & 0xFFFFu); }

std::optional<TextStyle> text_style(const CanvasDoc& doc, const CanvasElement& e) {
    if (e.kind_code != static_cast<u32>(UiPrimType::Text)) return std::nullopt;
    const CanvasField* size = field_of(e, "font_size");
    const CanvasField* align = field_of(e, "align");
    const CanvasField* font = field_of(e, "resource");
    if (size == nullptr || align == nullptr || font == nullptr || size->width != 4 || align->width != 8 || font->width != 8) return std::nullopt;
    // The wrap flag sits 12 bytes before the size in the element's row (the game's text draw reads both).
    if (size->offset < 12 || std::size_t{size->offset} + 4 > doc.bytes.size() || std::size_t{align->offset} + 8 > doc.bytes.size() ||
        std::size_t{font->offset} + 8 > doc.bytes.size()) {
        return std::nullopt;
    }
    TextStyle style;
    u32 word = 0, wrap = 0;
    std::memcpy(&word, doc.bytes.data() + size->offset, 4);
    std::memcpy(&wrap, doc.bytes.data() + size->offset - 12, 4);
    std::memcpy(&style.align_x, doc.bytes.data() + align->offset, 4);
    std::memcpy(&style.align_y, doc.bytes.data() + align->offset + 4, 4);
    std::memcpy(&style.font, doc.bytes.data() + font->offset, 8);
    style.size  = word & 0xFFFFu;
    style.wraps = wrap != 0;
    return style;
}

std::span<const StockFont> stock_fonts() {
    canvas_survey();
    return g_fonts;
}

std::string font_label(u64 font) {
    const std::span<const StockFont> fonts = stock_fonts();
    const auto it = std::ranges::find(fonts, font, &StockFont::font);
    return it != fonts.end() ? "Game font " + std::to_string(it - fonts.begin() + 1) : std::string("A font the game's screens do not use");
}

std::optional<u64> font_of_label(std::string_view label) {
    for (const StockFont& f : stock_fonts()) {
        if (font_label(f.font) == label) return f.font;
    }
    return std::nullopt;
}

namespace {
// The size at which the longest line of `text` is `width` long, unless the lines are higher than 0.6 of `height` first.
u32 text_size_within(f32 width, f32 height, std::string_view text) {
    std::size_t longest = 1, line = 0, lines = 1;
    for (const char c : text) {
        if (c == '\n') line = 0, ++lines;
        else if ((static_cast<u8>(c) & 0xC0) != 0x80) longest = std::max(longest, ++line);
    }
    // The font of a new text gives every letter the same width.
    constexpr f32 kLetterWidth = 0.6f;
    const f32 by_width = width / (kLetterWidth * static_cast<f32>(longest));
    const f32 by_height = height * 0.6f / static_cast<f32>(lines);
    return static_cast<u32>(std::clamp(std::min(by_width, by_height), static_cast<f32>(kTextSizeMin), static_cast<f32>(kTextSizeMax)));
}
}  // namespace

u32 fitting_text_size(const CanvasDoc& doc, std::string_view text) {
    return text_size_within(static_cast<f32>(doc.px_w) * (2.f / 3.f), static_cast<f32>(doc.px_h), text);
}
u32 box_text_size(f32 box_w, f32 box_h, std::string_view text) { return text_size_within(box_w * 0.9f, box_h, text); }

std::vector<persist::CanvasValue> text_values(const CanvasDoc& doc, const CanvasElement& e, std::string_view text) {
    std::vector<persist::CanvasValue> values{{e.name_sym, "text", model::canvas_text_bytes(text)}};
    const CanvasField*             held = field_of(e, "text");
    const std::optional<TextStyle> style = text_style(doc, e);
    if (held == nullptr || !style || style->wraps || std::size_t{held->offset} + held->width > doc.bytes.size()) return values;
    const char* now = reinterpret_cast<const char*>(doc.bytes.data() + held->offset);
    if (style->size != fitting_text_size(doc, {now, strnlen(now, held->width)})) return values;
    TextStyle fitted = *style;
    fitted.size = fitting_text_size(doc, text);
    std::ranges::move(text_style_values(doc, e, fitted), std::back_inserter(values));
    return values;
}

std::vector<persist::CanvasValue> text_style_values(const CanvasDoc& doc, const CanvasElement& e, const TextStyle& wanted) {
    std::vector<persist::CanvasValue> values;
    const std::optional<TextStyle> now = text_style(doc, e);
    if (!now) return values;
    TextStyle to = wanted;
    to.size    = std::clamp(to.size, kTextSizeMin, kTextSizeMax);
    to.align_x = std::isfinite(to.align_x) ? std::clamp(to.align_x, 0.f, 1.f) : now->align_x;
    to.align_y = std::isfinite(to.align_y) ? std::clamp(to.align_y, 0.f, 1.f) : now->align_y;
    if (to.size != now->size) {
        u32 stored = 0;
        std::memcpy(&stored, doc.bytes.data() + field_of(e, "font_size")->offset, 4);
        const u32 word = font_size_word(stored, to.size);
        values.push_back({e.name_sym, "font_size", std::vector<u8>(reinterpret_cast<const u8*>(&word), reinterpret_cast<const u8*>(&word) + 4)});
    }
    if (to.align_x != now->align_x || to.align_y != now->align_y) {
        const std::array<f32, 2> align{to.align_x, to.align_y};
        values.push_back({e.name_sym, "align", model::canvas_f32_bytes(align)});
    }
    if (to.font != now->font) {
        values.push_back({e.name_sym, "resource", std::vector<u8>(reinterpret_cast<const u8*>(&to.font), reinterpret_cast<const u8*>(&to.font) + 8)});
    }
    return values;
}

Status set_text_style(EditorController& c, ActorId screen, u32 canvas_row, u64 element, const TextStyle& wanted) {
    const std::optional<gamemode::ScreenCanvas> row = canvas_row_of(c.document(), screen, canvas_row);
    if (!row || !row->view) return refused("CANVAS.LAYOUT.UNREAD", "This screen could not be read.");
    const ScreenView& v = *row->view;
    const auto it = std::ranges::find(v.doc.elements, element, &CanvasElement::name_sym);
    if (it == v.doc.elements.end()) return refused("E_NOT_FOUND", "No element \"" + codecs::canvas_element_shown(element) + "\" on that screen.");
    const std::optional<TextStyle> now = text_style(v.doc, *it);
    if (!now) return refused("E_FIELD_UNKNOWN", "Element \"" + codecs::canvas_element_shown(element) + "\" is not a text, so it has no text size, alignment or font.");
    if (wanted.font != now->font && std::ranges::find(stock_fonts(), wanted.font, &StockFont::font) == stock_fonts().end()) {
        return refused("SCREEN.FONT", "That is not one of the game's fonts. A text can use " + std::to_string(stock_fonts().size()) + " of them: Game font 1 is the usual one.");
    }
    std::vector<persist::CanvasValue> values = text_style_values(v.doc, *it, wanted);
    if (values.empty() || g_mutant == Mutant::TextStyleIgnored) return {};
    return submit(c, screen, canvas_row, std::move(values), "Edit screen text style");
}

Status set_wrap(EditorController& c, ActorId screen, u32 canvas_row, u64 element, bool wraps) {
    const std::optional<gamemode::ScreenCanvas> row = canvas_row_of(c.document(), screen, canvas_row);
    if (!row || !row->view) return refused("CANVAS.LAYOUT.UNREAD", "This screen could not be read.");
    const auto it = std::ranges::find(row->view->doc.elements, element, &CanvasElement::name_sym);
    if (it == row->view->doc.elements.end()) return refused("E_NOT_FOUND", "No element \"" + codecs::canvas_element_shown(element) + "\" on that screen.");
    const std::optional<TextStyle> now = text_style(row->view->doc, *it);
    if (!now) return refused("E_FIELD_UNKNOWN", "Element \"" + codecs::canvas_element_shown(element) + "\" is not a text, so it does not wrap.");
    if (now->wraps == wraps || g_mutant == Mutant::WrapIgnored) return {};
    std::vector<persist::CanvasValue> values{{element, std::string(codecs::kWrapPath), std::vector<u8>{static_cast<u8>(wraps)}}};
    return submit(c, screen, canvas_row, std::move(values), wraps ? "Wrap screen text" : "Stop wrapping screen text");
}

std::optional<DrawOrder> draw_order(const CanvasDoc& doc, std::size_t element) {
    const auto parent_of = [&](std::size_t i) -> std::optional<i32> {
        const CanvasField* f = field_of(doc.elements[i], "parent");
        if (f == nullptr || f->width != 4 || std::size_t{f->offset} + 4 > doc.bytes.size()) return std::nullopt;
        i32 parent = 0;
        std::memcpy(&parent, doc.bytes.data() + f->offset, 4);
        return parent;
    };
    if (element >= doc.elements.size()) return std::nullopt;
    const std::optional<i32> mine = parent_of(element);
    if (!mine) return std::nullopt;
    DrawOrder order;
    for (std::size_t i = 0; i < doc.elements.size(); ++i) {
        const std::optional<i32> parent = parent_of(i);
        if (!parent || *parent == static_cast<i32>(element)) return std::nullopt;
        if (*parent != *mine) continue;
        if (i < element) ++order.place;
        ++order.of;
    }
    return order;
}

Status set_order(EditorController& c, ActorId screen, u32 canvas_row, u64 element, u32 place) {
    const std::optional<gamemode::ScreenCanvas> row = canvas_row_of(c.document(), screen, canvas_row);
    if (!row || !row->view) return refused("CANVAS.LAYOUT.UNREAD", "This screen could not be read.");
    const auto it = std::ranges::find(row->view->doc.elements, element, &CanvasElement::name_sym);
    if (it == row->view->doc.elements.end()) return refused("E_NOT_FOUND", "No element \"" + codecs::canvas_element_shown(element) + "\" on that screen.");
    const std::optional<DrawOrder> now = draw_order(row->view->doc, static_cast<std::size_t>(it - row->view->doc.elements.begin()));
    if (!now) return refused("SCREEN.ORDER.PARENT", "Element \"" + codecs::canvas_element_shown(element) + "\" holds other elements, so it keeps its place in the draw order.");
    place = std::min(place, now->of - 1);
    if (place == now->place || g_mutant == Mutant::OrderIgnored) return {};
    // Every element of the group that can move is given its rank, so a later move of a sibling leaves this one
    // where the user put it, and the records apply as ranks whatever order they were written in.
    const ScreenView& v = *row->view;
    if (v.parents.size() != v.doc.elements.size() || v.children.size() != v.doc.elements.size())
        return refused("CANVAS.LAYOUT.UNREAD", "This screen could not be read.");
    const std::size_t moved = static_cast<std::size_t>(it - v.doc.elements.begin());
    std::vector<std::size_t> group;
    for (std::size_t i = 0; i < v.doc.elements.size(); ++i)
        if (i != moved && v.parents[i] == v.parents[moved]) group.push_back(i);
    group.insert(group.begin() + std::min<std::size_t>(place, group.size()), moved);
    std::vector<persist::CanvasValue> values;
    for (u32 rank = 0; rank < group.size(); ++rank) {
        const std::size_t e = group[rank];
        if (!v.children[e].empty() || (g_mutant == Mutant::OrderMovedOnly && e != moved)) continue;
        values.push_back({v.doc.elements[e].name_sym, std::string(codecs::kOrderPath),
                          std::vector<u8>(reinterpret_cast<const u8*>(&rank), reinterpret_cast<const u8*>(&rank) + 4)});
    }
    return submit(c, screen, canvas_row, std::move(values), "Change screen draw order");
}

Status remove_added(EditorController& c, ActorId screen, u32 canvas_row, u64 element) {
    const std::optional<gamemode::ScreenCanvas> row = canvas_row_of(c.document(), screen, canvas_row);
    if (!row || !row->view) return refused("CANVAS.LAYOUT.UNREAD", "This screen could not be read.");
    const ScreenView& v = *row->view;
    const auto it = std::ranges::find(v.doc.elements, element, &CanvasElement::name_sym);
    if (it == v.doc.elements.end()) return refused("E_NOT_FOUND", "No element \"" + codecs::canvas_element_shown(element) + "\" on that screen.");
    if (!is_added(c.document(), v, static_cast<std::size_t>(it - v.doc.elements.begin()))) {
        return refused("SCREEN.REMOVE.STOCK", "That element is part of the game's screen, so it cannot be removed. Hide it instead.");
    }
    Result<persist::AuthoredCommand> cmd =
        persist::author_actor_canvas_clear(c.document(), screen, element, persist::CanvasClear::Element, "Remove screen element", canvas_row);
    if (!cmd.ok()) return Status(std::vector<Diagnostic>(cmd.diagnostics().begin(), cmd.diagnostics().end()));
    return c.submit_command(std::move(cmd.value()), "Remove screen element");
}

ElementSpec default_spec(const ScreenView& v, ElementKind kind) {
    const f32 canvas_w = static_cast<f32>(v.doc.px_w), canvas_h = static_cast<f32>(v.doc.px_h);
    f32 w = canvas_w * 0.5f, h = canvas_h * 0.15f;
    ElementSpec spec;
    spec.kind = kind;
    spec.name = free_name(v.doc, kind_word(kind));
    if (kind == ElementKind::Text) {
        spec.text = "New text";
        spec.text_size = fitting_text_size(v.doc, spec.text);
        w = canvas_w * 0.8f, h = static_cast<f32>(spec.text_size) * 1.4f;
    }
    if (kind == ElementKind::Panel) {
        spec.colour = 0x1F4E79FF;   // stands out from a new screen's background, and new text, which is white, can be read on it
        w = canvas_w * 0.4f, h = canvas_h * 0.3f;
    }
    if (kind == ElementKind::Image) {
        if (const std::span<const StockImage> images = stock_images(); !images.empty()) {
            spec.texture = images.front().texture;
            w = std::max(images.front().w, 8.f), h = std::max(images.front().h, 8.f);
        }
    }
    w = std::min(w, canvas_w), h = std::min(h, canvas_h);
    const f32 x = std::round((canvas_w - w) * 0.5f), y = std::round((canvas_h - h) * 0.5f);
    spec.rect = {x, y, x + std::round(w), y + std::round(h)};
    return spec;
}

std::optional<std::vector<u8>> stock_canvas_bytes(u64 canvas) { return g_source ? g_source(canvas) : std::nullopt; }

const persist::ScreenSurvey& canvas_survey() {
    if (g_catalog_read) return g_survey;
    g_catalog_read = true;
    for (const u64 id : g_catalog) {
        std::optional<std::vector<u8>> bytes = stock_canvas_bytes(id);
        if (!bytes) continue;
        if (Result<codecs::UiCanvas> c = codecs::decode_ui_canvas(*bytes); c.ok() && c.value().status == codecs::UiDecodeStatus::Honest) {
            g_survey.canvases.emplace_back(id, std::move(c.value()));
        }
    }
    std::map<u64, std::size_t> by_texture;
    for (const auto& [id, canvas] : g_survey.canvases) {
        for (std::size_t i = 0; i < canvas.prims.size(); ++i) {
            const codecs::UiPrimitive& p = canvas.prims[i];
            if (p.type != static_cast<u32>(UiPrimType::Sprite) || p.resource == 0 || p.resource == ~u64{0}) continue;
            const auto [at, fresh] = by_texture.emplace(p.resource, g_images.size());
            if (fresh) g_images.push_back({p.resource, id, static_cast<u32>(i), p.size[0], p.size[1], 0});
            ++g_images[at->second].uses;
        }
    }
    std::stable_sort(g_images.begin(), g_images.end(), [](const StockImage& a, const StockImage& b) { return a.uses > b.uses; });
    std::map<u64, u32> font_uses;
    for (const auto& [id, canvas] : g_survey.canvases) {
        for (const codecs::UiPrimitive& p : canvas.prims) {
            if (p.type == static_cast<u32>(UiPrimType::Text) && p.resource != 0) ++font_uses[p.resource];
        }
    }
    for (const auto& [font, uses] : font_uses) g_fonts.push_back({font, uses});
    std::stable_sort(g_fonts.begin(), g_fonts.end(), [](const StockFont& a, const StockFont& b) { return a.uses > b.uses; });
    return g_survey;
}

std::span<const StockImage> stock_images() {
    canvas_survey();
    return g_images;
}

std::optional<ButtonDonor> find_donor(u64 source, ElementKind kind) {
    const u32 type = prim_type(kind);
    if (std::optional<std::vector<u8>> bytes = stock_canvas_bytes(source)) {
        if (Result<codecs::UiCanvas> c = codecs::decode_ui_canvas(*bytes); c.ok()) {
            if (std::optional<u32> prim = codecs::donor_prim_of(c.value(), type)) return ButtonDonor{source, *prim};
        }
    }
    for (const auto& [id, canvas] : canvas_survey().canvases) {
        if (std::optional<u32> prim = codecs::donor_prim_of(canvas, type)) return ButtonDonor{id, *prim};
    }
    return std::nullopt;
}

std::string free_name(const CanvasDoc& doc, std::string_view word) {
    for (int n = 1;; ++n) {
        std::string name = std::string(word) + "_" + std::to_string(n);
        const u64 element = element_name_of(name);
        if (std::ranges::none_of(doc.elements, [&](const CanvasElement& e) { return e.name_sym == element; })) return name;
    }
}

persist::CanvasValue on_top(const model::Document& doc, u64 shown, std::size_t elements, u64 element, std::size_t nth) {
    // Added elements are kept by the hash of their name, so without a rank it is chance which of them lies on top.
    u32 rank = static_cast<u32>(elements);
    for (const model::CanvasFieldEdit& e : model::canvas_edits_of(doc, shown)) {
        u32 held = 0;
        if (e.path != codecs::kOrderPath || e.value.size() != sizeof held) continue;
        std::memcpy(&held, e.value.data(), sizeof held);
        rank = std::max(rank, held + 1);
    }
    rank += static_cast<u32>(nth);
    std::vector<u8> value(sizeof rank);
    std::memcpy(value.data(), &rank, sizeof rank);
    return {element, std::string(codecs::kOrderPath), std::move(value)};
}

Result<Added> add(EditorController& c, ActorId screen, std::span<const ElementSpec> specs, std::string_view undo_label) {
    const model::Actor* actor = model::find_actor(c.document(), screen);
    if (actor == nullptr) return refusal("E_NOT_FOUND", "No such screen object.");
    const std::optional<gamemode::ScreenCanvas> row = gamemode::screen_canvas_row(c.document(), *actor);
    if (!row) return refusal("E_NOT_SCREEN", "That object shows no canvas.");
    return add(c, screen, row->row, specs, undo_label);
}

namespace {

struct SpecValues {
    Added                                          added;
    std::vector<std::vector<persist::CanvasValue>> per_spec;
    std::vector<Diagnostic>                        notes;
};

Result<SpecValues> spec_values(const EditorController& c, ActorId screen, u32 canvas_row, std::span<const ElementSpec> specs) {
    const model::Document& doc   = c.document();
    const model::Actor*    actor = model::find_actor(doc, screen);
    if (actor == nullptr) return refusal("E_NOT_FOUND", "No such screen object.");
    if (specs.empty()) return refusal("E_ARGS", "Nothing to add.");
    const u64 shown = persist::actor_shown_canvas(*actor, canvas_row);
    if (shown == 0) return refusal("PRJ.CANVAS_EDIT.NO_CANVAS", "That canvas row names no canvas.");
    const u64 source = model::canvas_source(doc, shown);
    std::optional<std::vector<u8>> stock = stock_canvas_bytes(source);
    if (!stock) return refusal("CANVAS.NO_STOCK", "The stock canvas is missing from your game install.");

    Result<CanvasDoc> current = codecs::apply_canvas_edits_doc(*stock, source, model::canvas_edits_of(doc, shown), g_source);
    if (!current.ok()) return std::vector<Diagnostic>(current.diagnostics().begin(), current.diagnostics().end());

    std::unordered_set<u64> taken;
    for (const CanvasElement& e : current.value().elements) taken.insert(e.name_sym);
    std::map<std::string_view, int> next_number;
    Added added;
    std::vector<std::vector<persist::CanvasValue>> per_spec;
    std::vector<Diagnostic> notes;
    per_spec.reserve(specs.size());
    for (const ElementSpec& spec : specs) {
        Result<codecs::CanvasElementAdd> record = spec_add(c, source, codecs::authored_marker(model::canvas_edits_of(doc, shown)) != nullptr, spec);
        if (!record.ok()) return std::vector<Diagnostic>(record.diagnostics().begin(), record.diagnostics().end());
        std::string name = spec.name;
        if (name.empty()) {
            const std::string_view word = kind_word(spec.kind);
            int& n = next_number[word];
            do name = "emk2_" + std::string(word) + "_" + std::to_string(++n);
            while (taken.contains(element_name_of(name)));
        } else if (taken.contains(element_name_of(name))) {
            if (g_name_mint_refuses)
                return refusal("CANVAS.ADD.NAME", "another element of this screen already has the name " + name);
            std::string minted;
            for (int suffix = 2; minted.empty() || taken.contains(element_name_of(minted)); ++suffix)
                minted = spec.name + "_" + std::to_string(suffix);
            notes.push_back(Diagnostic{Severity::Info, "CANVAS.ADD.NAME",
                                       "This screen already has an element named " + name + ", so the new one is named " + minted + ".",
                                       minted, {}});
            name = std::move(minted);
        }
        const u64 element = element_name_of(name);
        taken.insert(element);
        std::vector<persist::CanvasValue>& values = per_spec.emplace_back();
        values.push_back({element, std::string(codecs::kCanvasAddPath), codecs::encode_element_add(record.value())});
        values.push_back(on_top(doc, shown, current.value().elements.size(), element, added.names.size()));
        if (g_mutant != Mutant::GivenNameDropped) values.push_back({element, std::string(codecs::kGivenNamePath), std::vector<u8>(name.begin(), name.end())});
        if (!spec.text.empty()) values.push_back({element, "text", model::canvas_text_bytes(spec.text)});
        if (spec.kind == ElementKind::Text && spec.text_size != 0) {
            const u32 word = font_size_word(0, spec.text_size);
            values.push_back({element, "font_size", std::vector<u8>(reinterpret_cast<const u8*>(&word), reinterpret_cast<const u8*>(&word) + 4)});
        }
        if (spec.colour) values.push_back({element, "rgba", model::canvas_f32_bytes(rgba_of(*spec.colour))});
        script::ScreenKey key = script::ScreenKey::of_symbol(element);
        key.name = name;
        added.names.push_back(std::move(key));
    }
    return SpecValues{std::move(added), std::move(per_spec), std::move(notes)};
}

}  // namespace

Result<ButtonDonor> stock_button_donor(const EditorController& c) { return unanswered_button_donor(c); }

Result<PlannedAdd> plan_add(const EditorController& c, ActorId screen, u32 canvas_row, std::span<const ElementSpec> specs) {
    Result<SpecValues> planned = spec_values(c, screen, canvas_row, specs);
    if (!planned.ok()) return std::vector<Diagnostic>(planned.diagnostics().begin(), planned.diagnostics().end());
    PlannedAdd out{std::move(planned.value().added), {}};
    for (std::vector<persist::CanvasValue>& one : planned.value().per_spec) std::ranges::move(one, std::back_inserter(out.values));
    if (Status s = check_applies(c.document(), screen, canvas_row, out.values); !s.ok())
        return std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end());
    Result<PlannedAdd> result(std::move(out));
    for (Diagnostic& note : planned.value().notes) result.add(std::move(note));
    return result;
}

Result<Added> add(EditorController& c, ActorId screen, u32 canvas_row, std::span<const ElementSpec> specs, std::string_view undo_label) {
    Result<SpecValues> planned = spec_values(c, screen, canvas_row, specs);
    if (!planned.ok()) return std::vector<Diagnostic>(planned.diagnostics().begin(), planned.diagnostics().end());
    Added& added = planned.value().added;
    std::vector<std::vector<persist::CanvasValue>>& per_spec = planned.value().per_spec;
    const auto with_notes = [&planned](Added done) {
        Result<Added> result(std::move(done));
        for (Diagnostic& note : planned.value().notes) result.add(std::move(note));
        return result;
    };
    if (g_mutant == Mutant::OneCommandPerSpec) {
        for (std::vector<persist::CanvasValue>& values : per_spec) {
            if (Status s = submit(c, screen, canvas_row, std::move(values), undo_label); !s.ok())
                return std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end());
        }
        return with_notes(std::move(added));
    }
    std::vector<persist::CanvasValue> values;
    for (std::vector<persist::CanvasValue>& one : per_spec) std::ranges::move(one, std::back_inserter(values));
    if (Status s = submit(c, screen, canvas_row, std::move(values), undo_label); !s.ok())
        return std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end());
    return with_notes(std::move(added));
}

Status layout(EditorController& c, ActorId screen, u64 element, std::array<f32, 4> rect) {
    const model::Actor* actor = model::find_actor(c.document(), screen);
    if (actor == nullptr) return refused("E_NOT_FOUND", "No such screen object.");
    for (const gamemode::ScreenCanvas& row : gamemode::screen_canvas_rows(c.document(), *actor)) {
        if (!row.view || std::ranges::find(row.view->doc.elements, element, &CanvasElement::name_sym) == row.view->doc.elements.end()) continue;
        const CanvasDoc& doc = row.view->doc;
        if (!finite_rect(rect) || rect[0] < 0.f || rect[1] < 0.f || rect[2] > static_cast<f32>(doc.px_w) || rect[3] > static_cast<f32>(doc.px_h)) {
            return refused("E_RANGE", "The rect must be non-empty and inside the canvas, 0,0 to " + std::to_string(doc.px_w) + "," +
                                          std::to_string(doc.px_h) + " px.");
        }
        return layout(c, screen, row.row, element, rect);
    }
    return refused("E_NOT_FOUND", "No element \"" + codecs::canvas_element_shown(element) + "\" on that screen.");
}

Status layout(EditorController& c, ActorId screen, u32 canvas_row, u64 element, std::array<f32, 4> rect, std::string_view undo_label) {
    const std::optional<gamemode::ScreenCanvas> row = canvas_row_of(c.document(), screen, canvas_row);
    if (!row || !row->view) return refused("CANVAS.LAYOUT.UNREAD", "This screen's canvas could not be read, so its elements cannot be moved.");
    const ScreenView& view = *row->view;
    const auto it = std::ranges::find(view.doc.elements, element, &CanvasElement::name_sym);
    if (it == view.doc.elements.end()) return refused("E_NOT_FOUND", "No element \"" + codecs::canvas_element_shown(element) + "\" on that screen.");
    const std::size_t index = static_cast<std::size_t>(it - view.doc.elements.begin());
    if (view.rects_px.size() != view.doc.elements.size()) {
        return refused("CANVAS.LAYOUT.UNREAD", "This screen's layout could not be read, so its elements cannot be moved.");
    }
    if (g_mutant == Mutant::LayoutNoShift) rect = view.rects_px[index];
    std::vector<persist::CanvasValue> values;
    if (const model::CanvasFieldEdit* added = model::find_canvas_edit(c.document(), row->shown, it->name_sym, codecs::kCanvasAddPath)) {
        Result<codecs::CanvasElementAdd> record = codecs::decode_element_add(added->value);
        if (!record.ok()) return Status(std::vector<Diagnostic>(record.diagnostics().begin(), record.diagnostics().end()));
        record.value().rect = rect;
        values.push_back({it->name_sym, std::string(codecs::kCanvasAddPath), codecs::encode_element_add(record.value())});
    } else {
        Result<std::vector<codecs::CanvasFieldWrite>> writes = codecs::move_canvas_element(view.doc, index, rect);
        if (!writes.ok()) return Status(std::vector<Diagnostic>(writes.diagnostics().begin(), writes.diagnostics().end()));
        for (codecs::CanvasFieldWrite& w : writes.value()) values.push_back({it->name_sym, std::move(w.path), std::move(w.value)});
    }
    return submit(c, screen, canvas_row, std::move(values), undo_label);
}

Result<Added> copy_button(EditorController& c, ActorId screen, u32 canvas_row, u64 element) {
    const std::optional<gamemode::ScreenCanvas> row = canvas_row_of(c.document(), screen, canvas_row);
    if (!row || !row->view) return refusal("CANVAS.LAYOUT.UNREAD", "This screen's canvas could not be read.");
    const ScreenView& v = *row->view;
    const auto it = std::ranges::find(v.doc.elements, element, &CanvasElement::name_sym);
    if (it == v.doc.elements.end()) return refusal("E_NOT_FOUND", "No element \"" + codecs::canvas_element_shown(element) + "\" on that screen.");
    const std::size_t index = static_cast<std::size_t>(it - v.doc.elements.begin());
    if (index >= v.rects_px.size()) return refusal("CANVAS.LAYOUT.UNREAD", "This screen's layout could not be read.");
    std::array<f32, 4> r = v.rects_px[index];
    const f32 h  = r[3] - r[1] + 4.f;
    const f32 dy = r[3] + h <= static_cast<f32>(v.doc.px_h) ? h : -std::min(h, r[1]);
    r[1] += dy, r[3] += dy;
    ElementSpec spec;
    spec.rect  = r;
    spec.donor = ButtonDonor{model::canvas_source(c.document(), row->shown), static_cast<u32>(index)};
    for (int n = 1; spec.name.empty(); ++n) {
        std::string name = "button_copy_" + std::to_string(n);
        const u64 candidate = element_name_of(name);
        if (std::ranges::none_of(v.doc.elements, [&](const CanvasElement& x) { return x.name_sym == candidate; })) spec.name = std::move(name);
    }
    return add(c, screen, canvas_row, std::span(&spec, 1), "Copy screen button");
}

std::span<const FloatField> float_fields() noexcept { return kFloatFields; }

Status set_float(EditorController& c, ActorId screen, u32 canvas_row, u64 element, const FloatField& field, f32 value) {
    if (!std::isfinite(value) || value < field.min || value > field.max) {
        return refused("E_RANGE", std::string(field.key) + " is " + std::to_string(field.min) + ".." + std::to_string(field.max));
    }
    const std::optional<gamemode::ScreenCanvas> row = canvas_row_of(c.document(), screen, canvas_row);
    if (!row || !row->view) return refused("CANVAS.LAYOUT.UNREAD", "This screen's canvas could not be read.");
    const CanvasDoc& doc = row->view->doc;
    const auto it = std::ranges::find(doc.elements, element, &CanvasElement::name_sym);
    if (it == doc.elements.end()) return refused("E_NOT_FOUND", "No element \"" + codecs::canvas_element_shown(element) + "\" on that screen.");
    const CanvasField* f = field_of(*it, field.path);
    if (f == nullptr || f->width != 16) return refused("E_FIELD_UNKNOWN", "Element \"" + codecs::canvas_element_shown(element) + "\" has no " + std::string(field.key) + ".");
    std::optional<std::array<f32, 4>> lanes = model::canvas_f32x4({doc.bytes.data() + f->offset, 16});
    if (!lanes) return refused("E_FIELD_UNKNOWN", "Element \"" + codecs::canvas_element_shown(element) + "\" has no " + std::string(field.key) + ".");
    (*lanes)[field.lane] = value;
    return submit(c, screen, canvas_row, {{it->name_sym, std::string(field.path), model::canvas_f32_bytes(*lanes)}},
                  "Edit screen " + std::string(field.key));
}

std::string_view blank_screen_note() { return g_mutant == Mutant::BlankNoteDropped ? std::string_view() : kBlankScreenUnconfirmed; }

Status blank_screen(EditorController& c, ActorId screen, u32 canvas_row) {
    const std::optional<gamemode::ScreenCanvas> row = canvas_row_of(c.document(), screen, canvas_row);
    if (!row || !row->view) return refused("CANVAS.LAYOUT.UNREAD", "This screen's canvas could not be read, so it cannot be emptied.");
    if (g_mutant != Mutant::BlankKeepsStockBlock && model::canvas_edits_of(c.document(), row->shown).empty()) {
        const std::optional<std::vector<u8>> stock = stock_canvas_bytes(model::canvas_source(c.document(), row->shown));
        if (const std::optional<codecs::AuthoredCanvas> like = stock ? codecs::authored_like(*stock) : std::nullopt) {
            std::vector<persist::CanvasValue> record;
            record.push_back({0, std::string(codecs::canvas_authored_path()), codecs::encode_authored_canvas(*like)});
            return submit(c, screen, canvas_row, std::move(record), "Empty screen");
        }
    }
    Emptied emptied = emptied_values(row->view->doc);
    if (emptied.uncoloured) {
        return refused("CANVAS.BLANK.FIELD", "Element \"" + codecs::canvas_element_shown(*emptied.uncoloured) + "\" of this stock screen has no colour to make transparent, so the "
                                             "screen cannot be emptied; use a plain New screen and edit it.");
    }
    if (emptied.values.empty()) return {};
    return submit(c, screen, canvas_row, std::move(emptied.values), "Empty screen");
}

std::string given_name(const model::Document& doc, u64 shown, u64 element) {
    const model::CanvasFieldEdit* stored = model::find_canvas_edit(doc, shown, element, codecs::kGivenNamePath);
    return stored != nullptr ? std::string(stored->value.begin(), stored->value.end()) : std::string();
}

std::string ElementLabel::shown() const {
    return is_key ? codecs::canvas_element_shown(sym) + " (this element has no name of its own)" : name;
}

ElementLabel element_label(const model::Document& doc, u64 shown, u64 element) {
    std::string given = g_mutant == Mutant::NamesAsKeys ? std::string() : given_name(doc, shown, element);
    if (given.empty()) return {{}, element, true};
    return {std::move(given), element, false};
}

ElementNames::ElementNames(const model::Document& doc, const model::Actor& screen) : doc_(&doc) {
    for (const gamemode::ScreenCanvas& row : gamemode::screen_canvas_rows(doc, screen)) shown_.emplace_back(row.component.symbol, row.shown);
}

ElementLabel ElementNames::of(u64 component, u64 element) const {
    const auto row = std::ranges::find(shown_, component, &std::pair<u64, u64>::first);
    return element_label(*doc_, row != shown_.end() ? row->second : 0, element);
}

Status drop_borrowed_scripts(EditorController& c) {
    // The game's canvases New blank screen copies, and the script on the object each one comes from.
    constexpr std::pair<u64, u64> kBorrowed[] = {
        {0x79651460c0976718ull, 0xd64388f9878de2c1ull},   // 1024x512: off unless the match is paused
        {0x82bdd3cd0e164172ull, 0xb220f997c9c27806ull},   // 256x256: shown by a private match's settings
        {0x51d88ca2bae7aff8ull, 0x51d88ca2bae7aff8ull},   // 1024x768
        {0x51a76b94d9710516ull, 0x51a76b94d9710516ull},   // 942x528
        {0x149b34ef921806d3ull, 0x6739bb3c8c1cc180ull},   // 1024x1440
    };
    static const CsNameHash              script_system = codecs::system_of_type("CScriptCRWin10");
    static const Result<model::FieldRef> script_asset  = model::FieldAccess::resolve(script_system, "scriptasset");
    if (!script_asset.has_value()) return {};

    std::vector<std::pair<ActorId, int>> borrowed;
    std::string names;
    for (const model::Actor& a : c.document().actors) {
        if (std::ranges::find(a.components, script_system, &model::ComponentInstance::system) == a.components.end()) continue;
        std::optional<ActorId> healed;
        for (const gamemode::ScreenCanvas& row : gamemode::screen_canvas_rows(c.document(), a)) {
            // Only New blank screen writes this marker; a screen taken from the game never has it.
            if (codecs::authored_marker(model::canvas_edits_of(c.document(), row.shown)) == nullptr) continue;
            const auto donor = std::ranges::find(kBorrowed, model::canvas_source(c.document(), row.shown), &std::pair<u64, u64>::first);
            if (donor == std::end(kBorrowed)) continue;
            for (std::size_t i = a.components.size(); i-- > 0;) {   // last first: a removal moves only the ones after it
                if (a.components[i].system != script_system) continue;
                const model::FieldValue* value = model::FieldAccess::read(a.components[i], script_asset.value());
                const u64*               asset = value != nullptr ? std::get_if<u64>(&value->v) : nullptr;
                if (asset == nullptr || *asset != donor->second) continue;
                borrowed.emplace_back(a.id, static_cast<int>(i));
                healed = a.id;
            }
            if (healed) break;
        }
        if (healed) names += (names.empty() ? "" : ", ") + shown_object_name(a);
    }
    if (borrowed.empty()) return {};

    const std::string label = "Repair blank screens";
    BatchScope        scope(c, label, false);
    for (const auto& [actor, component] : borrowed) {
        if (Status s = c.remove_component(actor, component, label); !s.ok()) {
            const std::string why = s.diagnostics().empty() ? std::string("no reason was given") : s.diagnostics().front().message;
            return Status(std::vector{Diagnostic{Severity::Warning, "UI.OPEN.SCREEN_SCRIPT", names + ": the game may never show these screens: " + why + " Delete them and add them again with New blank screen.", {}, {}}});
        }
    }
    scope.commit();
    return Status(std::vector{Diagnostic{Severity::Info, "UI.OPEN.SCREEN_SCRIPT",
                                         "An older editor left one of the game's own scripts on these blank screens, and it could hide them in the game: " + names
                                             + ". The script is gone now. Save the map and export it again.", {}, {}}});
}

bool from_scratch(const model::Document& doc, u64 shown) {
    const std::span<const model::CanvasFieldEdit> edits = model::canvas_edits_of(doc, shown);
    if (codecs::authored_marker(edits) == nullptr) return false;
    return std::ranges::none_of(edits, [](const model::CanvasFieldEdit& e) {
        if (e.path != codecs::kCanvasAddPath) return false;
        const Result<codecs::CanvasElementAdd> add = codecs::decode_element_add(e.value);
        return !add.ok() || add.value().button || add.value().donor_canvas != codecs::kAuthoredDonor;
    });
}

Result<NewScreenList> survey_new_screens(const EditorController& c, const std::filesystem::path& roster) {
    const std::filesystem::path&             corpus = c.session().corpus();
    Result<std::vector<persist::StockKiosk>> kiosks = c.stock_kiosks(roster);
    if (!kiosks.has_value()) return std::vector<Diagnostic>(kiosks.diagnostics().begin(), kiosks.diagnostics().end());
    Status                           skipped;
    Result<persist::StockButtonPick> pick = EditorController::survey_stock_screens(corpus, kiosks.value(), roster, skipped);
    if (!pick.has_value()) return std::vector<Diagnostic>(pick.diagnostics().begin(), pick.diagnostics().end());
    NewScreenList                  list{std::move(pick.value()), {}, {}};
    list.pick.button.title = "screen of " + list.pick.button.level;   // most stock screens have no name
    const std::vector<std::string> order = survey_order(kiosks.value(), roster);
    std::vector<ShapeFound>        checked = survey_shapes(corpus, surveyed_levels(order, list.pick.button.level));
    std::vector<ShapeFound>        more = survey_shapes(corpus, order);
    resolve_shapes(corpus, checked, more, list.shapes, list.donors);
    return list;
}

void write_new_screens(const NewScreenList& list, std::ostream& out) {
    using foundation::HexKey, foundation::k0xHex16;
    out << "# The game's screens New screen copies, one row per object; the rows of one shape are tried in order. Made by\n"
           "# stock_kiosk_tests <corpus> <roster> --make-new-screens <this file>. any: the screen for no shape at all.\n"
           "shape\tset\tcanvas\telements\tbuttons\tlevel\tobject\tscript\ttitle\n";
    const auto donor_cells = [&](const persist::StockButtonPick& donor) {
        out << '\t' << donor.button.level << '\t' << HexKey(donor.button.actor, k0xHex16) << '\t' << (donor.own_script ? 1 : 0) << '\t' << donor.button.title << '\n';
    };
    out << "any\tchecked\t0\t0\t0";
    donor_cells(list.pick);
    for (std::size_t i = 0; i < list.shapes.size(); ++i) {
        const ScreenShape& s = list.shapes[i];
        for (const persist::StockButtonPick& donor : list.donors[i]) {
            out << s.key << '\t' << (s.gate.empty() ? "checked" : "new") << '\t' << HexKey(s.canvas, k0xHex16) << '\t' << s.elements << '\t' << (s.buttons ? 1 : 0);
            donor_cells(donor);
        }
    }
}

Result<NewScreenList> read_new_screens(const std::filesystem::path& table) {
    std::ifstream in(table);
    if (!in) return refusal("SCREEN.LIST_UNREAD", "Cannot read the list of screens to copy, " + echo::path_utf8(table) + ".");
    NewScreenList list;
    std::string   line;
    bool          header = true;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line.front() == '#') continue;
        if (std::exchange(header, false)) continue;
        std::vector<std::string> cells;
        std::istringstream       row(line);
        for (std::string cell; std::getline(row, cell, '\t');) cells.push_back(std::move(cell));
        const std::optional<u64> canvas = cells.size() == 9 ? foundation::parse_hex(cells[2], foundation::k0xHex16) : std::nullopt;
        const std::optional<u64> object = cells.size() == 9 ? foundation::parse_hex(cells[6], foundation::k0xHex16) : std::nullopt;
        ScreenShape              shape;
        const bool               any = !cells.empty() && cells[0] == "any";
        if (!object || (!any && (!canvas || std::sscanf(cells[0].c_str(), "%ux%u", &shape.px_w, &shape.px_h) != 2 || shape.px_w == 0 || shape.px_h == 0)))
            return refusal("SCREEN.LIST_ROW", "The list of screens to copy has a damaged row: " + line);
        persist::StockButtonPick donor;
        donor.button     = persist::StockKiosk{cells[5], *object, 0, cells[8], {}};
        donor.own_script = cells[7] == "1";
        if (any) {
            list.pick = std::move(donor);
            continue;
        }
        if (list.shapes.empty() || list.shapes.back().key != cells[0]) {
            shape.key      = cells[0];
            shape.canvas   = *canvas;
            shape.elements = static_cast<u32>(std::strtoul(cells[3].c_str(), nullptr, 10));
            shape.label    = shape_label(shape.px_w, shape.px_h) + (shape.elements != 0 ? ", blank by hiding the game's screen" : "");
            shape.buttons  = cells[4] == "1";
            if (cells[1] == "new") shape.gate = feature_keys::kScreensMoreShapes;
            list.shapes.push_back(std::move(shape));
            list.donors.emplace_back();
        }
        list.donors.back().push_back(std::move(donor));
    }
    if (list.shapes.empty() || list.pick.button.level.empty()) return refusal("SCREEN.LIST_ROW", "The list of screens to copy is empty.");
    return list;
}

namespace {
const Result<NewScreenList>& shipped_list() {
    static const Result<NewScreenList> list = read_new_screens(executable_dir() / "data" / "ui" / "new_screens.tsv");
    return list;
}

const ScreenShape* first_offered() {
    const std::span<const ScreenShape> all = shapes();
    const auto                         first = std::ranges::find_if(all, shape_offered);
    return first != all.end() ? &*first : nullptr;
}

// Whether the level the first of `donors` stands in is there, loading it on a worker when it is not. A level that does
// not load counts as there: placing the screen says why, or takes the next donor.
bool donor_level_ready(EditorController& c, std::span<const persist::StockButtonPick> donors) {
    if (donors.empty()) return true;
    DonorLevel wanted{c.session().corpus(), donors.front().button.level};
    const bool busy = survey_running();
    if (std::ranges::find(g_loaded, wanted) != g_loaded.end()) return true;
    if (busy) return false;
    g_loading = std::move(wanted);
    g_load = app_async([level = g_loading, doc_names = ui::snapshot_id_names(c.session().document(), c.session().names()), game_names = ui::game_name_source(c.session().names_shared())] {
        const foundation::ScopedIdNamer namer(doc_names, game_names);
        Status                          unread;
        kit_source(level.corpus, level.name, unread);
    });
    return false;
}

std::vector<Diagnostic> still_loading() {
    return refusal("E_BUSY", "New screen is loading the game level it copies the screen from; retry_after " + std::to_string(kSurveyRetry.count()) + " ms.");
}
}  // namespace

bool new_screen_ready(EditorController& c, std::string_view shape) {
    if (!c.session().is_open()) return true;
    const ScreenShape* widest = shape.empty() ? first_offered() : nullptr;
    return donor_level_ready(c, shape_donors(widest != nullptr ? std::string_view(widest->key) : shape));
}

void start_survey(EditorController& c, const std::filesystem::path&) { new_screen_ready(c); }

bool survey_running() {
    if (!g_load.valid()) return false;
    if (g_load.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return true;
    g_load.get();
    g_loaded.push_back(std::move(g_loading));
    return false;
}

void wait_for_survey() {
    if (g_load.valid()) g_load.wait();
    survey_running();
}

namespace {
// The more_shapes Actor record on a screen made from a donor beyond the checked set (design 2.7, 3.3 Uses).
Status record_shape(EditorController& c, ActorId screen, std::string_view gate, const std::string& label) {
    if (gate.empty() || g_mutant == Mutant::ShapeUnrecorded) return {};
    const model::Actor* actor = model::find_actor(c.document(), screen);
    if (actor == nullptr) return refused("SCREEN.NO_PICK", "The new screen is no longer in the level.");
    model::FeatureOrigin record;
    record.subject = model::FeatureOrigin::Subject::Actor;
    record.key     = static_cast<u64>(actor->nodeid);
    record.gate    = std::string(gate);
    record.carry   = evidence::carries(record.gate);
    std::optional<persist::AuthoredCommand> add = persist::author_set_feature_origins(c.document(), std::span(&record, 1), {}, label);
    if (!add) return {};
    return c.submit_command(std::move(*add), label);
}

// New text is white, so an emptied screen gets a dark panel behind it: readable in front of any wall.
Status add_background(EditorController& c, ActorId screen, const gamemode::ScreenCanvas& row) {
    if (!row.view) return refused("CANVAS.LAYOUT.UNREAD", "This screen's canvas could not be read, so it cannot get a background.");
    ElementSpec panel;
    panel.kind   = ElementKind::Panel;
    panel.name   = kBlankBackground;
    panel.rect   = {0.f, 0.f, static_cast<f32>(row.view->doc.px_w), static_cast<f32>(row.view->doc.px_h)};
    panel.colour = 0x0A0F18FF;
    const Result<Added> added = add(c, screen, row.row, std::span(&panel, 1), "Screen background");
    if (!added.ok()) return Status(std::vector<Diagnostic>(added.diagnostics().begin(), added.diagnostics().end()));
    // Added elements are kept by the hash of their name: without a rank a later text can land behind the panel.
    return submit(c, screen, row.row, {{added.value().names.front().symbol, std::string(codecs::kOrderPath), std::vector<u8>(sizeof(u32))}}, "Screen background");
}

// The game's screens are often a hand wide. A new one is read from a few steps away, so its longer side is at least
// this long. A screen shown on a model keeps the model's size.
constexpr f32 kReadableMetres = 2.f;

Status fit_new_screen(EditorController& c, ActorId screen, const gamemode::ScreenCanvas& row, const NewScreen& wanted) {
    const model::Actor* actor = model::find_actor(c.document(), screen);
    const auto part = std::ranges::find_if(actor->components, [&](const model::ComponentInstance& p) {
        return codecs::record_field_id(p.system, "scalemin") && static_cast<u64>(p.instance_name) == row.component.symbol;
    });
    if (part == actor->components.end() || !row.view || row.view->doc.px_w == 0 || row.view->doc.px_h == 0) return {};
    const auto held = [&](std::string_view field) -> const model::FieldValue* {
        const std::optional<FieldId> id = codecs::record_field_id(part->system, field);
        const auto at = std::ranges::find_if(part->fields, [&](const auto& f) { return id && f.first == *id; });
        return at != part->fields.end() ? &at->second : nullptr;
    };
    for (const char* field : {"model", "texture"}) {
        const model::FieldValue* shown_on = held(field);
        const Symbol64*          symbol   = shown_on ? std::get_if<Symbol64>(&shown_on->v) : nullptr;
        if (symbol != nullptr && static_cast<u64>(*symbol) != 0 && static_cast<u64>(*symbol) != ~u64{0}) return {};
    }
    const model::FieldValue *low = held("scalemin"), *high = held("scalemax");
    const f32 *smallest = low ? std::get_if<f32>(&low->v) : nullptr, *largest = high ? std::get_if<f32>(&high->v) : nullptr;
    if (smallest == nullptr || largest == nullptr) return {};

    // The scale is the screen's width in metres; two different ones make it grow with the distance.
    const f32 px_w = static_cast<f32>(row.view->doc.px_w), px_h = static_cast<f32>(row.view->doc.px_h);
    const f32 width = std::max(*smallest, kReadableMetres * px_w / std::max(px_w, px_h));
    std::vector<persist::AuthoredCommand> parts;
    for (const char* field : {"scalemin", "scalemax"}) {
        const model::FieldValue& before = *held(field);
        if (std::get<f32>(before.v) == width) continue;
        model::FieldValue after = before;
        after.v = width;
        Result<persist::AuthoredCommand> edit = persist::author_set_field(screen, actor->nodeid, part->system, part->instance_name,
                                                                          *codecs::record_field_id(part->system, field), std::move(after), before, "Screen size");
        if (!edit.ok()) return Status(std::vector<Diagnostic>(edit.diagnostics().begin(), edit.diagnostics().end()));
        parts.push_back(std::move(edit.value()));
    }
    if (!parts.empty()) {
        Result<persist::AuthoredCommand> size = persist::author_compound(std::move(parts), "Screen size");
        if (!size.ok()) return Status(std::vector<Diagnostic>(size.diagnostics().begin(), size.diagnostics().end()));
        if (Status s = c.submit_command(std::move(size.value()), "Screen size"); !s.ok()) return s;
    }
    if (wanted.place == ScreenAt::Object) return {};
    const std::optional<std::vector<u8>> stock = stock_canvas_bytes(model::canvas_source(c.document(), row.shown));
    const std::optional<codecs::AuthoredCanvas> frame = stock ? codecs::authored_like(*stock) : std::nullopt;
    const f32 height = width * px_h / px_w;
    const Vec3 middle = frame ? Vec3{(0.5f - frame->pivot_x) * width, (frame->pivot_y - 0.5f) * height, 0.f} : Vec3{};
    const Vec3 turned = inspect::rotate(wanted.at.rot, middle);
    Trs to = wanted.at;
    to.pos = {to.pos.x - turned.x, to.pos.y - turned.y + (wanted.place == ScreenAt::LowerEdge ? height * 0.5f : 0.f), to.pos.z - turned.z};
    return c.move_actors(std::span(&screen, 1), std::span(&to, 1));
}

// "Screen 3" where the Scene list already has a "Screen 1" and a "Screen 2", whoever named those.
std::string free_screen_name(const EditorController& c) {
    constexpr std::string_view kName = "Screen";
    u64        highest = 0, unnumbered = 0;
    const auto take = [&](std::string_view name) {
        const auto [base, number] = numbered_name(name);
        if (base != kName) return;
        highest = std::max(highest, number);
        unnumbered += number == 0;
    };
    for (const auto& [node, label] : c.editor_labels()) take(label);
    for (const model::Actor& a : c.document().actors) take(shown_object_name(a));
    return std::string(kName) + " " + std::to_string(std::max(highest, unnumbered) + 1);
}

// A blank screen starts as one of the game's, whose script would go on running it: the arena's pause screen switches
// itself off whenever the match isn't paused, so a copy with that script is never seen in the game.
Status remove_game_scripts(EditorController& c, const std::unordered_set<u32>& before) {
    const CsNameHash script = codecs::system_of_type("CScriptCRWin10");
    std::vector<std::pair<ActorId, int>> hosted;
    for (const model::Actor& a : c.document().actors) {
        if (before.contains(static_cast<u32>(a.id))) continue;
        for (std::size_t i = a.components.size(); i-- > 0;)   // last first: a removal moves only the ones after it
            if (a.components[i].system == script) hosted.emplace_back(a.id, static_cast<int>(i));
    }
    for (const auto& [actor, component] : hosted)
        if (Status s = c.remove_component(actor, component, "New blank screen"); !s.ok()) return s;
    return {};
}

// `add_stock` places the stock screen; the new screen object is found, emptied when `blank`, given its `gate`'s record
// (none for the checked set), made readable and named, as one undo step.
Result<ActorId> add_screen(EditorController& c, const NewScreen& wanted, const std::function<Status()>& add_stock, std::string_view gate) {
    const bool blank = wanted.blank;
    std::unordered_set<u32> before;
    before.reserve(c.document().actors.size());
    for (const model::Actor& a : c.document().actors) before.insert(static_cast<u32>(a.id));
    std::optional<BatchScope> scope;   // inside a batch the screen is part of that batch's step
    if (!c.session().agent_group_open()) scope.emplace(c, blank ? "New blank screen" : "New screen", false);
    if (Status s = add_stock(); !s.ok()) return std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end());
    std::optional<ActorId> made;
    for (const model::Actor& a : c.document().actors) {
        if (before.contains(static_cast<u32>(a.id)) || gamemode::screen_canvas_rows(c.document(), a).empty()) continue;
        made = a.id;
        break;
    }
    if (!made) return refusal("SCREEN.NO_PICK", "The stock screen was added but shows no canvas.");
    if (blank) {
        if (Status s = remove_game_scripts(c, before); !s.ok()) return std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end());
        const model::Actor* actor = model::find_actor(c.document(), *made);
        for (const gamemode::ScreenCanvas& row : gamemode::screen_canvas_rows(c.document(), *actor)) {
            Status s = blank_screen(c, *made, row.row);
            if (s.ok()) s = add_background(c, *made, row);
            if (!s.ok()) return std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end());
        }
    }
    if (Status s = record_shape(c, *made, gate, blank ? "New blank screen" : "New screen"); !s.ok()) {
        return std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end());
    }
    if (const std::optional<gamemode::ScreenCanvas> row = gamemode::screen_canvas_row(c.document(), *model::find_actor(c.document(), *made))) {
        if (Status s = fit_new_screen(c, *made, *row, wanted); !s.ok()) return std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end());
    }
    const std::string name = free_screen_name(c);
    if (scope) scope->commit();
    if (Status s = c.session().agent_group_open() ? c.rename_actor(*made, name) : c.name_added_actor(*made, name); !s.ok()) {
        return std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end());
    }
    return *made;
}
}  // namespace

std::span<const ScreenShape> shapes() {
    const Result<NewScreenList>& list = shipped_list();
    return list.has_value() ? std::span<const ScreenShape>(list.value().shapes) : std::span<const ScreenShape>();
}

bool shape_offered(const ScreenShape& shape) { return shape.gate.empty() || evidence::feature_offered(shape.gate); }

bool shape_filled_in_play(const ScreenShape& shape) { return shape.key == "1920x78" || shape.key == "1500x400"; }

std::string shape_not_offered_why(const ScreenShape& shape) {
    return shape_offered(shape) ? std::string() : evidence::not_offered_why(shape.gate);
}

std::span<const persist::StockButtonPick> shape_donors(std::string_view key) {
    const std::span<const ScreenShape> all = shapes();
    const auto                         at = std::ranges::find(all, key, &ScreenShape::key);
    if (at == all.end() || !shape_offered(*at)) return {};
    return shipped_list().value().donors[static_cast<std::size_t>(at - all.begin())];
}

namespace {
Result<ActorId> new_shaped_screen(EditorController&, const NewScreen&);

Result<ActorId> new_default_screen(EditorController& c, const NewScreen& wanted) {
    // A blank screen starts from an offered shape, whose emptied canvas can be published; the widest when none is named.
    // The checked sizes come first, so the default never makes a use.
    if (const ScreenShape* widest = wanted.blank ? first_offered() : nullptr) return new_shaped_screen(c, {wanted.at, true, widest->key, wanted.place});
    if (!c.session().is_open()) return refusal("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    const Result<NewScreenList>& list = shipped_list();
    if (!list.has_value()) return std::vector<Diagnostic>(list.diagnostics().begin(), list.diagnostics().end());
    const persist::StockButtonPick& pick = list.value().pick;
    if (!donor_level_ready(c, std::span(&pick, 1))) return still_loading();
    return add_screen(c, wanted, [&] { return c.add_stock_screen(pick, wanted.at); });
}

Result<ActorId> new_shaped_screen(EditorController& c, const NewScreen& screen) {
    const std::string& shape = screen.shape;
    if (!c.session().is_open()) return refusal("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    if (const Result<NewScreenList>& list = shipped_list(); !list.has_value()) return std::vector<Diagnostic>(list.diagnostics().begin(), list.diagnostics().end());
    const std::span<const ScreenShape> offered = shapes();
    const auto wanted = std::ranges::find(offered, shape, &ScreenShape::key);
    if (wanted == offered.end()) {
        std::string keys, held_back;
        for (const ScreenShape& s : offered) {
            std::string& names = shape_offered(s) ? keys : held_back;
            names += (names.empty() ? "" : ", ") + s.key;
        }
        return refusal("SCREEN.SHAPE", "New screen has no shape \"" + shape + "\". It offers: " + (keys.empty() ? "none" : keys) + "."
                                           + (held_back.empty() ? "" : " Not yet offered: " + held_back + "."));
    }
    if (!shape_offered(*wanted)) {
        return refusal("SCREEN.SHAPE.NOT_OFFERED", "New screen does not offer " + wanted->label + " yet: " + shape_not_offered_why(*wanted));
    }
    const std::span<const persist::StockButtonPick> donors = shape_donors(shape);
    if (!donor_level_ready(c, donors)) return still_loading();
    return add_screen(c, screen, [&] { return c.add_library_screen(donors, screen.at, true); }, wanted->gate);
}

}  // namespace

NewScreen add_menu_screen(const Trs& at) { return NewScreen{at, g_mutant != Mutant::AddMenuStockContent, {}, {}}; }

Trs screen_facing(Vec3 at, Vec3 reader) {
    Trs placed;
    placed.pos = at;
    placed.rot = inspect::quat_axis_angle({0.f, 1.f, 0.f}, std::atan2(reader.x, reader.z));
    return placed;
}

Result<ActorId> new_screen(EditorController& c, const NewScreen& wanted) {
    return wanted.shape.empty() ? new_default_screen(c, wanted) : new_shaped_screen(c, wanted);
}

Result<ActorId> new_screen(EditorController& c, const Trs& at, bool blank) { return new_default_screen(c, {at, blank, {}, {}}); }

Result<ActorId> new_screen(EditorController& c, const Trs& at, bool blank, std::string_view shape) {
    return new_shaped_screen(c, {at, blank, std::string(shape), {}});
}

}  // namespace echo::ui::screen_edits
