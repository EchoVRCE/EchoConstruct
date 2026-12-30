// GM-P4: the Screens page and the canvas card as agent ops, over ui::screen_edits: a new (blank) world screen,
// added elements, layout, and the button actions.
#include <cmath>
#include <ui/game_names.hpp>
#include <ui/id_name_snapshot.hpp>
#include <ui/names.hpp>
#include <cstdio>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <echo/codecs/ui_canvas_add.hpp>
#include <echo/document-model/ui_canvas_edits.hpp>
#include <echo/persistence/canvas_edits.hpp>
#include <ui/controller.hpp>
#include <ui/gamemode_screen.hpp>
#include <ui/screen_edits.hpp>
#include <echo/renderer/affine.hpp>
#include <ui/canvas_rows.hpp>
#include <ui/evidence_gate.hpp>
#include <ui/feature_keys.hpp>
#include <ui/screen_catalog.hpp>
#include "content.hpp"
#include "json_util.hpp"
#include "op_registry.hpp"
#include "row_source.hpp"
#include "screen_element_arg.hpp"
#include "spatial_math.hpp"

namespace echo::agent {
namespace {

namespace se = ui::screen_edits;

Result<OpResult> refused_from(const Status& s) {
    return Result<OpResult>(std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end()));
}

}  // namespace

std::optional<u64> element_arg(const Json& v) {
    if (!v.is_string() || v.as_string().empty()) return std::nullopt;
    const std::string& typed = v.as_string();
    if (typed.starts_with("0x")) return foundation::parse_hex(typed, foundation::k0xHex16);
    return static_cast<u64>(rad_hash(typed));
}

namespace {

Json element_json(const script::ScreenKey& element) { return id_json(HexKey(element.symbol, foundation::k0xHex16)); }

std::optional<u64> u64_arg(const Json& v) {
    if (v.is_number() && v.as_number() >= 0) return static_cast<u64>(v.as_number());
    if (!v.is_string()) return std::nullopt;
    std::string_view s = v.as_string();
    if (std::optional<u64> unnamed = ui::resolve_unnamed(s)) return unnamed;
    if (s.starts_with("0x")) s.remove_prefix(2);
    if (s.empty() || s.size() > 16) return std::nullopt;
    u64 out = 0;
    for (const char ch : s) {
        const int d = ch >= '0' && ch <= '9' ? ch - '0' : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 : ch >= 'A' && ch <= 'F' ? ch - 'A' + 10 : -1;
        if (d < 0) return std::nullopt;
        out = out << 4 | static_cast<u64>(d);
    }
    return out;
}

std::optional<std::array<f32, 4>> rect_arg(const Json& v) {
    if (!v.is_array() || v.size() != 4) return std::nullopt;
    std::array<f32, 4> r{};
    for (std::size_t i = 0; i < 4; ++i) {
        if (!v[i].is_number()) return std::nullopt;
        r[i] = static_cast<f32>(v[i].as_number());
    }
    return r;
}

std::optional<u32> colour_arg(const Json& v) {
    if (!v.is_array() || (v.size() != 3 && v.size() != 4)) return std::nullopt;
    u32 out = 0;
    for (std::size_t lane = 0; lane < 4; ++lane) {
        const double x = lane < v.size() ? (v[lane].is_number() ? v[lane].as_number() : -1.0) : 1.0;
        if (!(x >= 0.0 && x <= 1.0)) return std::nullopt;
        out = out << 8 | static_cast<u32>(std::lround(x * 255.0));
    }
    return out;
}

struct Screen {
    std::string handle;
    ActorId     id{};
};

Result<Screen> one_screen(OpContext& ctx, const Json& args, std::string_view op) {
    Result<std::vector<std::string>> targets = resolve_targets(ctx, args["id"], 1);
    if (!targets.ok()) return std::vector<Diagnostic>(targets.diagnostics().begin(), targets.diagnostics().end());
    if (targets.value().size() != 1) return std::vector<Diagnostic>{agent_error("E_SELECTOR_NOT_SINGLE", std::string(op) + ": `id` names exactly one screen object")};
    Result<std::vector<ActorId>> live = live_actors(ctx, targets.value());
    if (!live.ok()) return std::vector<Diagnostic>(live.diagnostics().begin(), live.diagnostics().end());
    return Screen{targets.value().front(), live.value().front()};
}

Result<se::ElementSpec> element_spec(const Json& e) {
    const auto bad = [](std::string message) { return std::vector<Diagnostic>{agent_error("E_ARGS", "screen.add: " + std::move(message))}; };
    se::ElementSpec spec;
    const std::string& kind = e["kind"].as_string();
    if (kind == "text") spec.kind = se::ElementKind::Text;
    else if (kind == "panel") spec.kind = se::ElementKind::Panel;
    else if (kind == "image") spec.kind = se::ElementKind::Image;
    else return bad("kind is text, panel or image");
    const std::optional<std::array<f32, 4>> rect = rect_arg(e["rect"]);
    if (!rect) return bad("rect is [x0, y0, x1, y1] in canvas pixels");
    spec.rect = *rect;
    if (e["name"].is_string()) spec.name = e["name"].as_string();
    if (e["text"].is_string()) spec.text = e["text"].as_string();
    if (!e["colour"].is_null()) {
        spec.colour = colour_arg(e["colour"]);
        if (!spec.colour) return bad("colour is [r,g,b] or [r,g,b,a], each 0..1");
    }
    if (!e["texture"].is_null()) {
        const std::optional<u64> texture = u64_arg(e["texture"]);
        if (!texture) return bad("texture is a 0x<16 hex> texture id");
        spec.texture = *texture;
    }
    if (e["donor"].is_object()) {
        const std::optional<u64> canvas = u64_arg(e["donor"]["canvas"]);
        if (!canvas || !e["donor"]["prim"].is_number()) return bad("donor is {canvas:\"0x<hex>\", prim:<index>}");
        spec.donor = se::ButtonDonor{*canvas, static_cast<u32>(e["donor"]["prim"].as_number())};
    }
    spec.stock_button = e["stock_button"].is_bool() && e["stock_button"].as_bool();
    return spec;
}

void note_if_blank(OpResult& result, bool blank) {
    if (blank && !se::blank_screen_note().empty()) result.warnings.emplace_back(se::blank_screen_note());
}

Result<OpResult> run_screen_new(OpContext& ctx, const Json& args) {
    Trs at;
    if (!read_vec3(args["at"], at.pos)) return failed("E_ARGS", "screen.new needs at:[x,y,z]");
    if (args["facing"].is_number()) at.rot = quat_from_yaw_deg(static_cast<f32>(args["facing"].as_number()));
    const bool blank = args["blank"].is_bool() && args["blank"].as_bool();
    Result<ActorId> made = args["shape"].is_string() ? se::new_screen(ctx.shell, at, blank, args["shape"].as_string()) : se::new_screen(ctx.shell, at, blank);
    if (!made.ok()) return std::vector<Diagnostic>(made.diagnostics().begin(), made.diagnostics().end());
    OpResult result;
    if (const model::Actor* actor = model::find_actor(ctx.shell.document(), made.value())) result.added.push_back(handle_of(*actor));
    note_if_blank(result, blank);
    return result;
}

// create's screen source: Add > New screen. The chooser on the Screens page makes its screen with the same call.
Result<OpResult> run_create_screen(OpContext& ctx, const Json& from, const Trs& at) {
    if (!from.is_object()) return failed("E_ARGS", "screen is {shape?, blank?}: shape is a size New screen offers, \"<width>x<height>\"");
    se::NewScreen wanted = se::add_menu_screen(at);
    if (from["blank"].is_bool()) wanted.blank = from["blank"].as_bool();
    if (from["shape"].is_string()) wanted.shape = from["shape"].as_string();
    Result<ActorId> made = se::new_screen(ctx.shell, wanted);
    if (!made.ok()) return std::vector<Diagnostic>(made.diagnostics().begin(), made.diagnostics().end());
    OpResult result;
    if (const model::Actor* actor = model::find_actor(ctx.shell.document(), made.value())) result.added.push_back(handle_of(*actor));
    note_if_blank(result, wanted.blank);
    return result;
}

Result<OpResult> run_screen_add(OpContext& ctx, const Json& args) {
    Result<Screen> screen = one_screen(ctx, args, "screen.add");
    if (!screen.ok()) return std::vector<Diagnostic>(screen.diagnostics().begin(), screen.diagnostics().end());
    std::vector<se::ElementSpec> specs;
    if (args["elements"].is_array()) {
        for (std::size_t i = 0; i < args["elements"].size(); ++i) {
            Result<se::ElementSpec> spec = element_spec(args["elements"][i]);
            if (!spec.ok()) return std::vector<Diagnostic>(spec.diagnostics().begin(), spec.diagnostics().end());
            specs.push_back(std::move(spec.value()));
        }
    } else {
        Result<se::ElementSpec> spec = element_spec(args);
        if (!spec.ok()) return std::vector<Diagnostic>(spec.diagnostics().begin(), spec.diagnostics().end());
        specs.push_back(std::move(spec.value()));
    }
    Result<se::Added> added = se::add(ctx.shell, screen.value().id, specs, specs.size() == 1 ? "Add screen element" : "Add screen elements");
    if (!added.ok()) return std::vector<Diagnostic>(added.diagnostics().begin(), added.diagnostics().end());
    Json names = Json::array();
    for (const script::ScreenKey& n : added.value().names) names.push(element_json(n));
    Json value = Json::object();
    value.set("elements", std::move(names));
    OpResult result;
    result.changed    = {screen.value().handle};
    result.value_json = value.dump();
    return result;
}

Result<OpResult> run_screen_layout(OpContext& ctx, const Json& args) {
    Result<Screen> screen = one_screen(ctx, args, "screen.layout");
    if (!screen.ok()) return std::vector<Diagnostic>(screen.diagnostics().begin(), screen.diagnostics().end());
    const std::optional<std::array<f32, 4>> rect = rect_arg(args["rect"]);
    const std::optional<u64> element = element_arg(args["element"]);
    if (!element || !rect) return failed("E_ARGS", "screen.layout needs id, element (its name, or 0x<16 hex>) and rect:[x0,y0,x1,y1] in canvas pixels");
    OpResult result;
    result.changed = {screen.value().handle};
    return settle(se::layout(ctx.shell, screen.value().id, *element, *rect), std::move(result));
}

// The Screens page's "When pressed" and "Applies to" choices, one undo step each.
Result<OpResult> run_screen_button(OpContext& ctx, const Json& args) {
    Result<Screen> screen = one_screen(ctx, args, "screen.button");
    if (!screen.ok()) return std::vector<Diagnostic>(screen.diagnostics().begin(), screen.diagnostics().end());
    const model::Document& doc   = ctx.shell.document();
    const model::Actor*    actor = model::find_actor(doc, screen.value().id);
    const std::optional<u64> element = element_arg(args["element"]);
    const std::string&       action = args["action"].as_string();
    if (actor == nullptr || !element) return failed("E_ARGS", "screen.button needs id, element (its name, or 0x<16 hex>) and action");
    const ui::gamemode::ScreenCanvas* canvas = nullptr;
    const std::vector<ui::gamemode::ScreenCanvas> rows = ui::gamemode::screen_canvas_rows(doc, *actor);
    for (const ui::gamemode::ScreenCanvas& row : rows) {
        if (args["row"].is_number() && row.row != static_cast<u32>(args["row"].as_number())) continue;
        if (row.view && std::ranges::find(row.view->doc.elements, *element, &codecs::CanvasElement::name_sym) != row.view->doc.elements.end()) {
            canvas = &row;
            break;
        }
    }
    if (canvas == nullptr) return failed("E_NOT_FOUND", "screen.button: no element \"" + codecs::canvas_element_shown(*element) + "\" on " + screen.value().handle);
    const bool pressable = std::ranges::any_of(canvas->view->buttons, [&](const ui::ScreenButton& b) {
        return b.element < canvas->view->doc.elements.size() && canvas->view->doc.elements[b.element].name_sym == *element;
    });
    if (!pressable) return failed("E_NOT_BUTTON", "screen.button: \"" + codecs::canvas_element_shown(*element) + "\" is not a button (no R15PointerInteractBehavior drives it)");
    OpResult result;
    result.changed = {screen.value().handle};
    const auto write = [&](std::string_view path, std::vector<u8> value, std::string label) {
        Result<persist::AuthoredCommand> cmd = persist::author_actor_canvas_edits(doc, actor->id, {{*element, std::string(path), std::move(value)}}, label, canvas->row);
        if (!cmd.ok()) return Status(std::vector<Diagnostic>(cmd.diagnostics().begin(), cmd.diagnostics().end()));
        return ctx.shell.submit_command(std::move(cmd.value()), std::move(label));
    };
    const auto clear = [&](std::string_view path, std::string label) {
        if (model::find_canvas_edit(doc, canvas->shown, *element, path) == nullptr) return Status{};
        Result<persist::AuthoredCommand> cmd = persist::author_clear_canvas_edit(doc, canvas->shown, *element, path, label);
        if (!cmd.ok()) return Status(std::vector<Diagnostic>(cmd.diagnostics().begin(), cmd.diagnostics().end()));
        return ctx.shell.submit_command(std::move(cmd.value()), std::move(label));
    };
    const auto action_of = [](codecs::ButtonActionKind kind, u64 from, u64 to) { return codecs::encode_button_action({kind, from, to}); };
    if (action == "default") return settle(clear(codecs::kButtonActionPath, "Button: default action"), std::move(result));
    if (action == "disable") return settle(write(codecs::kButtonActionPath, action_of(codecs::ButtonActionKind::Disable, 0, 0), "Button: disable"), std::move(result));
    if (action == "redirect") {
        const std::optional<u64> from = u64_arg(args["from"]), to = u64_arg(args["event"]);
        if (!from || !to || *from == *to) return failed("E_ARGS", "screen.button redirect needs from (an event this button sends) and event (the one to send instead), each 0x<16 hex>");
        return settle(write(codecs::kButtonActionPath, action_of(codecs::ButtonActionKind::Redirect, *from, *to), "Button: redirect"), std::move(result));
    }
    if (action == "replace") {
        const auto& elements = canvas->view->doc.elements;
        const std::optional<u64> like_element = element_arg(args["like"]);
        const auto like = like_element ? std::ranges::find(elements, *like_element, &codecs::CanvasElement::name_sym) : elements.end();
        if (like == elements.end() || like->name_sym == *element) return failed("E_ARGS", "screen.button replace needs like: another button element of this screen");
        return settle(write(codecs::kButtonActionPath, action_of(codecs::ButtonActionKind::Replace, like->name_sym, 0), "Button: replace"), std::move(result));
    }
    if (action == "copy") {
        Result<se::Added> added = se::copy_button(ctx.shell, actor->id, canvas->row, *element);
        if (!added.ok()) return std::vector<Diagnostic>(added.diagnostics().begin(), added.diagnostics().end());
        Json value = Json::object();
        value.set("element", element_json(added.value().names.front()));
        result.value_json = value.dump();
        return result;
    }
    if (action == "unique") {
        const std::optional<u64> unique = persist::actor_unique_element_name(doc, actor->id, *element, canvas->row);
        if (!unique) return failed("E_NOT_SCREEN", "screen.button: that canvas row names no canvas");
        return settle(write(codecs::kUniqueButtonPath, codecs::encode_unique_name(*unique), "Button: make unique for this screen"), std::move(result));
    }
    if (action == "share") return settle(clear(codecs::kUniqueButtonPath, "Button: share with every screen"), std::move(result));
    return failed("E_ARGS", "screen.button action is default, disable, redirect, replace, copy, unique or share");
}

// create's canvas_element source: the Screens page's Add text / panel / image, one element on a screen's canvas row
// (`row`, else the row the page edits), as one undo step. The element is the screen_element {id: screen, sub: "<row>/<name>"}.
Result<OpResult> run_canvas_element(OpContext& ctx, const Json& from, const Trs&) {
    if (!from.is_object()) {
        return failed("E_ARGS", "canvas_element is {screen, kind:text|panel|image, rect:[x0,y0,x1,y1], name?, text?, colour?, file?, texture?, donor?, stock_button?, row?}");
    }
    Json which = Json::object();
    which.set("id", from["screen"]);
    Result<Screen> screen = one_screen(ctx, which, "canvas_element");
    if (!screen.ok()) return std::vector<Diagnostic>(screen.diagnostics().begin(), screen.diagnostics().end());
    Result<se::ElementSpec> spec = element_spec(from);
    if (!spec.ok()) return std::vector<Diagnostic>(spec.diagnostics().begin(), spec.diagnostics().end());
    if (g_mutant_ops6_canvas_drops_text) spec.value().text.clear();
    const model::Actor* actor = model::find_actor(ctx.shell.document(), screen.value().id);
    std::optional<u32>  row;
    if (from["row"].is_number()) row = static_cast<u32>(from["row"].as_number());
    else if (actor != nullptr) {
        if (const std::optional<ui::gamemode::ScreenCanvas> shown = ui::gamemode::screen_canvas_row(ctx.shell.document(), *actor)) row = shown->row;
    }
    if (!row) return failed("E_NOT_SCREEN", "canvas_element: " + screen.value().handle + " has no canvas row to add to");
    Result<se::Added> added = std::vector<Diagnostic>{};
    if (from["file"].is_string()) {
        // The map maker's own picture: `file` is an image file on this computer.
        if (spec.value().kind != se::ElementKind::Image) return failed("E_ARGS", "canvas_element: file is a picture for kind image");
        Result<se::OwnImage> picture = se::encode_own_image(std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(from["file"].as_string().c_str()))));
        if (!picture.ok()) return std::vector<Diagnostic>(picture.diagnostics().begin(), picture.diagnostics().end());
        added = se::add_own_image(ctx.shell, screen.value().id, *row, std::move(spec.value()), std::move(picture.value()));
    } else {
        added = se::add(ctx.shell, screen.value().id, *row, std::span(&spec.value(), 1), "Add screen element");
    }
    if (!added.ok()) return std::vector<Diagnostic>(added.diagnostics().begin(), added.diagnostics().end());
    const script::ScreenKey& element = added.value().names.front();
    Json value = Json::object();
    value.set("screen", screen.value().handle);
    value.set("element", element_json(element));
    value.set("sub", id_json(KeyText(std::to_string(*row) + "/", HexKey(element.symbol, foundation::k0xHex16), IdKind::Element)));
    OpResult result;
    result.changed    = {screen.value().handle};
    result.value_json = value.dump();
    return result;
}

void add_op(std::string name, std::string signature, std::string summary, std::string example, Result<OpResult> (*run)(OpContext&, const Json&)) {
    OpDef op;
    op.name      = std::move(name);
    op.signature = std::move(signature);
    op.summary   = std::move(summary);
    op.examples  = {std::move(example)};
    op.run       = run;
    register_op(std::move(op));
}

Result<std::string> read_screen_pictures(const ReadContext& ctx, const Json&) {
    if (ctx.shell == nullptr) return std::vector<Diagnostic>{agent_error("E_ARGS", "screen_pictures runs on the main thread")};
    const model::Document&          doc  = ctx.shell->document();
    const se::OwnPictures           held = se::own_pictures(doc);
    Json pictures = Json::array();
    for (const se::OwnPicture& p : held.pictures) {
        Json shown = Json::array();
        for (const se::PictureUse& use : p.uses) {
            const model::Actor* screen = model::find_actor(doc, use.screen);
            Json on = Json::object();
            on.set("screen", screen != nullptr ? handle_of(*screen) : std::string());
            on.set("element", se::given_name(doc, use.shown, use.element));
            on.set("row", static_cast<double>(use.canvas_row));
            shown.push(std::move(on));
        }
        Json picture = Json::object();
        picture.set("name", p.label);
        picture.set("in_use", !p.uses.empty());
        picture.set("shown_on", std::move(shown));
        pictures.push(std::move(picture));
    }
    Json value = Json::object();
    value.set("pictures", std::move(pictures));
    value.set("unread_screens", static_cast<double>(held.unread));
    return value.dump();
}

// Takes the picture off every screen showing it, then removes it and its record: the Screens page's Remove picture.
Result<OpResult> run_picture_remove(OpContext& ctx, const Json& args) {
    const se::OwnPictures held = se::own_pictures(ctx.shell.document());
    std::vector<u64> textures;
    const auto by_name = [&](const Json& name) {
        if (!name.is_string()) return false;
        const auto it = std::ranges::find(held.pictures, name.as_string(), &se::OwnPicture::label);
        if (it == held.pictures.end()) return false;
        textures.push_back(it->texture);
        return true;
    };
    const Json& names = args["name"];
    if (names.is_array()) {
        for (std::size_t i = 0; i < names.size(); ++i)
            if (!by_name(names[i])) return failed("SCREEN.PICTURE.NOT_OWN", "screen.picture_remove: each name is a picture's name from read screen_pictures");
    } else if (names.is_string()) {
        if (!by_name(names)) return failed("SCREEN.PICTURE.NOT_OWN", "screen.picture_remove: \"" + names.as_string() + "\" is not one of this map's own pictures (read screen_pictures)");
    } else if (args["unused"].is_bool() && args["unused"].as_bool()) {
        for (const se::OwnPicture& p : held.pictures)
            if (p.uses.empty()) textures.push_back(p.texture);
        if (textures.empty()) return failed("SCREEN.PICTURE.NONE", "screen.picture_remove: this map has no unused picture");
    } else {
        return failed("E_ARGS", "screen.picture_remove needs name (a picture's name from read screen_pictures, or a list) or unused:true");
    }
    return settle(se::remove_pictures(ctx.shell, textures), OpResult{});
}

const char* script_place_state(ui::ScriptPlace state) {
    switch (state) {
    case ui::ScriptPlace::Placed: return "placed";
    case ui::ScriptPlace::GateOff: return "gate_off";
    case ui::ScriptPlace::Reading: return "reading";
    case ui::ScriptPlace::FollowsPlayer: return "follows_player";
    case ui::ScriptPlace::ParentMissing: return "parent_missing";
    }
    return "?";
}

// The Screens page's note on each screen the file leaves unplaced that its start-up script places, and where the
// viewport draws it (3.3 item 5): both read literal_screen_place with the gate as it is now.
Result<std::string> read_screen_places(const ReadContext& ctx, const Json&) {
    if (ctx.shell == nullptr) return std::vector<Diagnostic>{agent_error("E_ARGS", "screen_places runs on the main thread")};
    const model::Document&      doc     = ctx.shell->document();
    const std::filesystem::path corpus  = ctx.shell->session().corpus();
    const bool                  offered = ui::evidence::feature_offered(ui::feature_keys::kScreensLiteralPlacement);
    const ui::LaunchNames       names   = [&ctx] {
        const ui::EditorSession& session = ctx.shell->session();
        return foundation::IdNamerSources{ui::snapshot_id_names(session.document(), session.names()),
                                          ui::game_name_source(session.names_shared())};
    };
    std::set<ActorId> listed;
    Json places = Json::array();
    for (const ui::CanvasRow& row : ui::canvas_rows(doc).rows) {
        if (row.mode != ui::CanvasMode::Free || row.placement != ui::CanvasPlacement::Unplaced || !listed.insert(row.actor).second) continue;
        const model::Actor*                         screen = model::find_actor(doc, row.actor);
        const std::optional<ui::LiteralScreenPlace> place  = ui::literal_screen_place(doc, corpus, row.actor, offered, names);
        if (screen == nullptr || !place) continue;
        Json p = Json::object();
        p.set("screen", handle_of(*screen));
        p.set("state", script_place_state(place->state));
        p.set("note", place->note);
        if (place->state == ui::ScriptPlace::Placed) p.set("at", vec_json(render::affine_translation(place->world)));
        places.push(std::move(p));
    }
    Json value = Json::object();
    value.set("places", std::move(places));
    return value.dump();
}

// New screen's shapes as the Screens page draws them, over the same shapes() and shape_not_offered_why.
Result<std::string> read_screen_shapes(const ReadContext&, const Json&) {
    const std::span<const se::ScreenShape> listed = se::shapes();
    Json shapes = Json::array();
    for (const se::ScreenShape& s : listed) {
        Json shape = Json::object();
        shape.set("shape", s.key);
        shape.set("label", s.label);
        shape.set("buttons", s.buttons);
        shape.set("new_shape", !s.gate.empty());
        shape.set("offered", se::shape_offered(s));
        if (std::string why = se::shape_not_offered_why(s); !why.empty()) shape.set("why", std::move(why));
        shapes.push(std::move(shape));
    }
    Json value = Json::object();
    value.set("ready", !listed.empty());
    value.set("shapes", std::move(shapes));
    return value.dump();
}

const bool registered = [] {
    add_op("screen.picture_remove", "screen.picture_remove {name | name:[...] | unused:true}",
           "Remove picture: the map maker's own picture is taken off every screen that shows it (an added image element is "
           "removed; a game element given it gets the game's picture back) and removed from the map, with its record, as one "
           "undo step. unused:true removes every picture no screen shows (Remove unused). Names come from read screen_pictures. A "
           "picture a material or an object also uses is refused SCREEN.PICTURE.IN_USE, naming them.",
           R"({"op":"screen.picture_remove","name":"Your own picture 1"})", run_picture_remove);
    ReadKindDef pictures;
    pictures.kind        = "screen_pictures";
    pictures.signature   = "screen_pictures {}";
    pictures.summary     = "The map's own pictures, as the Screen page's Pictures in this map lists them: name (what screen.picture_remove takes), in_use and the "
                           "screens and elements each is shown on. unread_screens counts screens that could not be read.";
    pictures.main_thread = true;
    pictures.run         = read_screen_pictures;
    register_read_kind(std::move(pictures));
    ReadKindDef places;
    places.kind        = "screen_places";
    places.signature   = "screen_places {}";
    places.summary     = "Each screen the file leaves unplaced that its start-up script places, as the Screen page notes it: screen, "
                         "state (placed, reading, gate_off, follows_player, parent_missing), the page's note and, when placed, at: "
                         "where the viewport draws it. On reading, read it again.";
    places.main_thread = true;
    places.run         = read_screen_places;
    register_read_kind(std::move(places));
    ReadKindDef shapes;
    shapes.kind        = "screen_shapes";
    shapes.signature   = "screen_shapes {}";
    shapes.summary     = "New screen's shapes, as the Screen page lists them: shape (what screen.new's shape takes), label, buttons "
                         "(buttons can be added), new_shape (a new shape, not tested in game yet), offered and, when not offered, why. "
                         "ready is false when the editor's list of screens is missing.";
    shapes.main_thread = true;
    shapes.run         = read_screen_shapes;
    register_read_kind(std::move(shapes));
    add_op("screen.new", "screen.new {at:[x,y,z], blank?, shape?, facing?}",
           "New screen: a copy of a stock world screen at `at` (facing = yaw in degrees); blank:true empties every stock element (text \"\", "
           "alpha 0; the elements keep their names and are listed as hidden). shape is a canvas size New screen offers, \"<width>x<height>\" "
           "in pixels; a shape it does not offer is refused SCREEN.SHAPE with the list of those it does. A blank screen with no shape takes "
           "the widest. One undo step. E_BUSY {retry_after} while the one game level it copies from loads, a few seconds the first time: send it again.",
           R"({"op":"screen.new","at":[0,2,5],"blank":true,"shape":"1024x512"})", run_screen_new);
    add_op("screen.add", "screen.add {id, kind:text|panel|image, rect, name?, text?, colour?, texture?, donor?, stock_button?} | {id, elements:[...]}",
           "Add text / panel / image: elements copied from stock donors onto the screen's canvas, rect [x0,y0,x1,y1] in canvas px; donor "
           "{canvas, prim} copies that prim, stock_button:true a stock button no script of this level answers. All in one undo step; "
           "returns the element names.",
           R"({"op":"screen.add","id":"<handle>","kind":"text","rect":[40,20,600,90],"name":"score","text":"0"})", run_screen_add);
    add_op("screen.layout", "screen.layout {id, element, rect}",
           "Moves an element so the game lays it out at rect [x0,y0,x1,y1] (canvas px); its children follow. E_RANGE outside the canvas.",
           R"({"op":"screen.layout","id":"<handle>","element":"score","rect":[40,120,600,190]})", run_screen_layout);
    add_op("screen.button", "screen.button {id, element, action:default|disable|redirect|replace|copy|unique|share, from?, event?, like?, row?}",
           "A screen button's When pressed (default, disable, redirect from->event, replace like another button, copy) and Applies to "
           "(unique to this screen, share again), as the Screen page sets them. One undo step.",
           R"({"op":"screen.button","id":"<handle>","element":"btn_start","action":"disable"})", run_screen_button);
    CreateSource canvas_element;
    canvas_element.key       = "canvas_element";
    canvas_element.signature = "canvas_element: {screen, kind:text|panel|image, rect:[x0,y0,x1,y1], name?, text?, colour?, file?, texture?, donor?, stock_button?, row?}";
    canvas_element.summary   = "Add text / panel / image on a screen object's canvas (rect in canvas px); `at` is not used. Returns the element's "
                               "screen_element sub; set_fields edits it from there.";
    canvas_element.examples  = {R"({"op":"create","from":{"canvas_element":{"screen":"<handle>","kind":"text","rect":[40,20,600,90],"text":"0"}}})"};
    canvas_element.run       = run_canvas_element;
    register_create_source(std::move(canvas_element));
    CreateSource screen;
    screen.key       = "screen";
    screen.signature = "screen: {shape?, blank?}";
    screen.summary   = "Library > Screens, a blank screen at `at`, with none of the game's screen content. shape is a size New screen offers, "
                       "\"<width>x<height>\" in pixels (the widest when left out; one it does not offer is refused SCREEN.SHAPE with the list); "
                       "blank:false copies the game's screen of that shape instead. One undo step. E_BUSY {retry_after} while the game's screens "
                       "are being read. Add to it with create's canvas_element.";
    screen.examples  = {R"({"op":"create","at":[0,2,5],"from":{"screen":{"shape":"1024x512"}}})"};
    screen.run       = run_create_screen;
    register_create_source(std::move(screen));
    return true;
}();

}  // namespace
}  // namespace echo::agent
