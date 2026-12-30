#include <ui/gamemode_screen.hpp>

#include <echo/codecs/ui_canvas.hpp>
#include <echo/codecs/ui_canvas_add.hpp>
#include <echo/document-model/document.hpp>
#include <echo/document-model/ui_canvas_edits.hpp>
#include <echo/foundation/hex_key.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/spec-registry/registry.hpp>
#include <ui/names.hpp>
#include <ui/screen_edits.hpp>
#include <ui/screen_kinds.hpp>

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace echo::ui::gamemode {
namespace {

ScreenViewSource    g_source;
detail::ScreenMutant g_mutant = detail::ScreenMutant::None;

Result<script::ScreenBinding> refuse(std::string code, std::string message) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = std::move(code);
    d.message = std::move(message);
    return Result<script::ScreenBinding>(std::vector{std::move(d)});
}

std::optional<u64> parse_hex(std::string_view text) {
    u64 v{};
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), v, 16);
    if (text.size() != 16 || ec != std::errc{} || ptr != text.data() + text.size()) return std::nullopt;
    return v;
}

// A name, or 0x<16 hex> for a name only its hash is known by (a component's instance name).
u64 name_hash(std::string_view name) {
    if (name.starts_with("0x")) {
        if (const std::optional<u64> v = parse_hex(name.substr(2))) return *v;
    }
    return static_cast<u64>(rad_hash(name));
}

std::string_view type_of(const model::ComponentInstance& comp) {
    const registry::CrLayout* layout = registry::cr_layout_for_system(comp.system);
    return layout != nullptr ? std::string_view(layout->type_name) : std::string_view();
}

u64 uiasset_of(const model::ComponentInstance& comp) {
    const Result<model::FieldRef> ref = model::FieldAccess::resolve(comp.system, "uiasset");
    if (!ref.has_value()) return 0;
    const model::FieldValue* value = model::FieldAccess::read(comp, ref.value());
    if (value == nullptr) return 0;
    if (const u64* v = std::get_if<u64>(&value->v)) return *v;
    if (const Symbol64* s = std::get_if<Symbol64>(&value->v)) return static_cast<u64>(*s);
    return 0;
}

// An unnamed element is keyed by its symbol, which bindings store; a person reads its name.
script::ScreenKey element_key(const codecs::CanvasElement& e) { return e.name.empty() ? script::ScreenKey::of_symbol(e.name_sym) : script::ScreenKey(e.name); }
// CanvasElement::name is the decoder's stored key, so a label starts from the symbol: the name given on the Screens
// page, else the element's known name.
std::string element_label(const model::Document& doc, const ScreenView& view, const codecs::CanvasElement& e) {
    std::string given = screen_edits::given_name(doc, view.shown, e.name_sym);
    return given.empty() ? codecs::canvas_element_shown(e.name) : given;
}

// A component or element key as a person reads it: its name, else the name its symbol is known by.
std::string shown_screen_key(const script::ScreenKey& key, foundation::IdKind kind) {
    return key.name.empty() ? foundation::id_name(key.symbol, kind) : key.name;
}

// The literal as a person reads it: its keys by name, never hex.
std::string shown_literal(const model::Document& doc, const foundation::KeyText& literal) {
    static const NameTable no_names;
    const DisplayRefs refs = display_refs();
    return shown_key_text(literal, refs.names != nullptr ? *refs.names : no_names, &doc);
}

// "actor:<nodeid>" or "actor:<nodeid>|<component>|<element>". Built in this session the literal is typed and its keys
// are read as numbers; read back from a file it is the text it was saved as, parsed as before.
struct ScreenLiteral {
    bool               actor_form{};    // starts with "actor:"
    std::optional<u64> nodeid;
    bool               full{};          // a "|" follows the actor
    bool               well_formed{};   // full, with a component and an element
    script::ScreenKey  component;
    script::ScreenKey  element;
};

// "<component>|<element>", the text after the actor's "|".
void parse_screen_tail(std::string_view rest, ScreenLiteral& out) {
    const std::size_t second = rest.find('|');
    if (second == std::string_view::npos || second == 0 || second + 1 == rest.size()) return;
    out.well_formed = true;
    out.component = script::ScreenKey(rest.substr(0, second));
    out.element = script::ScreenKey(rest.substr(second + 1));
}

ScreenLiteral parse_screen_literal(const foundation::KeyText& literal) {
    ScreenLiteral out;
    out.actor_form = literal.starts_with("actor:");
    if (!out.actor_form) return out;
    if (const auto text = literal.text_form()) {
        std::string_view rest = text->substr(6);
        const std::size_t bar = rest.find('|');
        out.nodeid = parse_hex(rest.substr(0, bar));
        if (bar == std::string_view::npos) return out;
        out.full = true;
        parse_screen_tail(rest.substr(bar + 1), out);
        return out;
    }
    // Typed: the actor key, then nothing, or "|", the component key, and "|<element name>" or "|", the element key;
    // or (the agent's form) the actor key and the text "|<component>|<element>".
    std::vector<foundation::KeyText::Part> parts;
    literal.for_each_part([&](const foundation::KeyText::Part& p) { parts.push_back(p); });
    const bool actor_key = (parts[0].text.empty() || parts[0].text == "actor:") && parts[1].kind == foundation::IdKind::Actor;
    if (!actor_key) return out;
    out.nodeid = parts[1].value;
    const std::size_t keys = literal.key_count();
    if (keys == 1 && parts[2].text.empty()) return out;
    out.full = true;
    if (keys == 1) {
        if (parts[2].text.front() == '|') parse_screen_tail(parts[2].text.substr(1), out);
        return out;
    }
    if (parts[2].text != "|" || keys < 2) return out;
    out.component = script::ScreenKey::of_symbol(parts[3].value);
    const std::string_view after = parts[4].text;
    if (keys == 2 && after.size() > 1 && after.front() == '|') {
        out.element = script::ScreenKey(after.substr(1));
        out.well_formed = true;
    } else if (keys == 3 && after == "|" && parts[6].text.empty()) {
        out.element = script::ScreenKey::of_symbol(parts[5].value);
        out.well_formed = true;
    }
    return out;
}

// The canvas elements in the order the Screens page lists them: depth first from the roots.
std::vector<u32> page_order(const ScreenView& view) {
    std::vector<u32> out;
    std::vector<bool> seen(view.doc.elements.size());
    std::vector<u32> stack(view.roots.rbegin(), view.roots.rend());
    while (!stack.empty()) {
        const u32 at = stack.back();
        stack.pop_back();
        if (at >= seen.size() || seen[at]) continue;
        seen[at] = true;
        out.push_back(at);
        if (at < view.children.size()) stack.insert(stack.end(), view.children[at].rbegin(), view.children[at].rend());
    }
    return out;
}

// The instance name of the canvas's k-th behaviour, read from the bytes its element's "behaviour[k].name" field names.
std::optional<u64> behaviour_name(const ScreenView& view, const codecs::CanvasElement& e, u32 k) {
    const std::string path = "behaviour[" + std::to_string(k) + "].name";
    for (const codecs::CanvasField& f : e.fields) {
        if (f.path != path) continue;
        if (f.width != 8 || f.offset > view.doc.bytes.size() || view.doc.bytes.size() - f.offset < 8) return std::nullopt;
        u64 name{};
        std::memcpy(&name, view.doc.bytes.data() + f.offset, 8);
        return name;
    }
    return std::nullopt;
}

// canvas_read, behavior and buttons for the element at `index` of a view that was read.
script::ScreenBinding with_buttons(script::ScreenBinding binding, const model::Document& doc, const ScreenView& view, u32 index) {
    binding.canvas_read = view.edits_fit;
    for (const ScreenButton& button : view.buttons) {
        if (button.element >= view.doc.elements.size()) continue;
        const codecs::CanvasElement& e = view.doc.elements[button.element];
        binding.buttons += (binding.buttons.empty() ? "" : ", ") + element_label(doc, view, e);
        if (button.element != index) continue;
        if (const std::optional<u64> name = behaviour_name(view, e, button.behaviour)) binding.behavior = script::ScreenKey::of_symbol(*name);
        else binding.canvas_read = false;
    }
    return binding;
}

}  // namespace

void set_screen_view_source(ScreenViewSource source) { g_source = std::move(source); }

Result<script::ScreenBinding> resolve_screen_arg(const model::Document& doc, const foundation::KeyText& literal) {
    const ScreenLiteral parsed = parse_screen_literal(literal);
    if (!parsed.actor_form) {
        return refuse("GM.SCREEN.NO_ACTOR", "A screen is actor:<nodeid> or actor:<nodeid>|<component>|<element>, not '" +
                                                shown_literal(doc, literal) + "'.");
    }
    const model::Actor* actor = parsed.nodeid ? model::find_actor_by_nodeid(doc, static_cast<ActorNameHash>(*parsed.nodeid)) : nullptr;
    if (actor == nullptr) return refuse("GM.SCREEN.NO_ACTOR", "'" + shown_literal(doc, literal) + "' names no object on this level.");
    const std::string actor_shown = foundation::id_name(static_cast<u64>(actor->nodeid), foundation::IdKind::Actor);

    std::shared_ptr<const ScreenView> view;
    const auto view_of = [&](const model::ComponentInstance& comp) {
        const u64 canvas = uiasset_of(comp);
        view = canvas != 0 && g_source ? g_source(doc, canvas) : nullptr;
    };

    if (parsed.full) {
        if (!parsed.well_formed) {
            return refuse("GM.SCREEN.NO_TEXT", "'" + shown_literal(doc, literal) + "' is not actor:<nodeid>|<component>|<element>.");
        }
        const std::string component_shown = shown_screen_key(parsed.component, foundation::IdKind::Object);
        const model::ComponentInstance* comp = model::find_component(*actor, static_cast<Symbol64>(parsed.component.symbol));
        if (comp == nullptr || screen_kind_for(type_of(*comp)) == nullptr) {
            return refuse("GM.SCREEN.NOT_SCREEN", "'" + component_shown + "' is not a screen component on " + actor_shown + ".");
        }
        view_of(*comp);
        script::ScreenBinding binding = *script::screen_binding(doc, actor->id, parsed.component, parsed.element);
        if (!view) return binding;
        const auto found = std::ranges::find(view->doc.elements, parsed.element.symbol, &codecs::CanvasElement::name_sym);
        if (found == view->doc.elements.end()) {
            return refuse("GM.SCREEN.NO_TEXT", "The screen '" + component_shown + "' has no element '" +
                                                   shown_screen_key(parsed.element, foundation::IdKind::Element) + "'.");
        }
        return with_buttons(std::move(binding), doc, *view, static_cast<u32>(found - view->doc.elements.begin()));
    }

    const model::ComponentInstance* chosen = nullptr;
    for (const ScreenKind& kind : screen_kinds()) {
        for (const model::ComponentInstance& comp : actor->components) {
            const ScreenKind* k = screen_kind_for(type_of(comp));
            if (k != nullptr && k->type_name == kind.type_name) {
                chosen = &comp;
                break;
            }
        }
        if (chosen != nullptr) break;
    }
    if (chosen == nullptr) return refuse("GM.SCREEN.NOT_SCREEN", actor_shown + " has no screen component, so nothing on it can show text.");

    const script::ScreenKey component = script::ScreenKey::of_symbol(static_cast<u64>(chosen->instance_name));
    const std::string component_label = foundation::id_name(static_cast<u64>(chosen->instance_name), foundation::IdKind::Object);
    view_of(*chosen);
    if (!view) {
        return refuse("GM.SCREEN.NO_TEXT", "The screen " + std::string(type_of(*chosen)) + " (" + component_label + ") on " + actor_shown +
                                               " has no canvas the editor can read, so no text element can be picked. Pick another screen, or add one on the Screen page.");
    }
    std::string found;
    for (const u32 index : page_order(*view)) {
        const codecs::CanvasElement& e = view->doc.elements[index];
        const bool is_text = e.kind_code == static_cast<u32>(codecs::UiPrimType::Text);
        if (is_text || g_mutant == detail::ScreenMutant::ActorOnlyPicksNonText) {
            return with_buttons(*script::screen_binding(doc, actor->id, component, element_key(e)), doc, *view, index);
        }
        found += (found.empty() ? "" : ", ") + element_label(doc, *view, e);
    }
    return refuse("GM.SCREEN.NO_TEXT", "The screen " + std::string(type_of(*chosen)) + " (" + component_label + ") on " + actor_shown +
                                           " has no text element (elements: " + (found.empty() ? "none" : found) + ").");
}

std::optional<u32> screen_text_cap(const model::Document& doc, const script::ScreenBinding& binding) {
    const model::Actor* actor = model::find_actor(doc, binding.actor);
    if (actor == nullptr || !g_source) return std::nullopt;
    const model::ComponentInstance* comp = model::find_component(*actor, static_cast<Symbol64>(binding.component.symbol));
    const u64 canvas = comp != nullptr ? uiasset_of(*comp) : 0;
    const std::shared_ptr<const ScreenView> view = canvas != 0 ? g_source(doc, canvas) : nullptr;
    if (!view) return std::nullopt;
    const auto element = std::ranges::find(view->doc.elements, binding.element.symbol, &codecs::CanvasElement::name_sym);
    if (element == view->doc.elements.end()) return std::nullopt;
    const auto text = std::ranges::find(element->fields, std::string_view("text"), &codecs::CanvasField::path);
    if (text == element->fields.end() || text->width == 0) return std::nullopt;
    return text->width - 1;
}

u64 screen_name_hash(std::string_view name) { return name_hash(name); }

namespace {

// Every screen component of the actor whose canvas can be read, in screen_kinds() order.
template <class Visit>
void for_each_screen_view(const model::Document& doc, const model::Actor& actor, Visit visit) {
    for (const ScreenKind& kind : screen_kinds()) {
        for (const model::ComponentInstance& comp : actor.components) {
            const ScreenKind* k = screen_kind_for(type_of(comp));
            if (k == nullptr || k->type_name != kind.type_name) continue;
            const u64 canvas = uiasset_of(comp);
            const std::shared_ptr<const ScreenView> view = canvas != 0 && g_source ? g_source(doc, canvas) : nullptr;
            if (view) visit(script::ScreenKey::of_symbol(static_cast<u64>(comp.instance_name)), *view);
        }
    }
}

}  // namespace

std::vector<ScreenText> screen_text_elements(const model::Document& doc, const model::Actor& actor) {
    std::vector<ScreenText> out;
    for_each_screen_view(doc, actor, [&](const script::ScreenKey& component, const ScreenView& view) {
        for (const u32 index : page_order(view)) {
            const codecs::CanvasElement& e = view.doc.elements[index];
            if (e.kind_code == static_cast<u32>(codecs::UiPrimType::Text)) out.push_back({component, element_key(e)});
        }
    });
    return out;
}

std::vector<ScreenText> screen_button_elements(const model::Document& doc, const model::Actor& actor) {
    std::vector<ScreenText> out;
    for_each_screen_view(doc, actor, [&](const script::ScreenKey& component, const ScreenView& view) {
        const std::size_t first = out.size();
        for (const ScreenButton& button : view.buttons) {
            if (button.element >= view.doc.elements.size()) continue;
            ScreenText entry{component, element_key(view.doc.elements[button.element])};
            const auto seen = std::ranges::find(out.begin() + static_cast<std::ptrdiff_t>(first), out.end(), entry.element.symbol,
                                                [](const ScreenText& t) { return t.element.symbol; });
            if (seen == out.end()) out.push_back(std::move(entry));
        }
    });
    return out;
}

std::optional<ScreenCanvas> screen_canvas_row(const model::Document& doc, const model::Actor& actor) {
    const auto holds_added = [&](u64 shown) {
        return shown != 0 && std::ranges::any_of(model::canvas_edits_of(doc, shown),
                                                 [](const model::CanvasFieldEdit& e) { return e.path == codecs::kCanvasAddPath; });
    };
    const model::ComponentInstance* first = nullptr;
    const model::ComponentInstance* grown = nullptr;
    u32 first_row = 0, grown_row = 0, row = 0;
    // Canonical order, as persist::actor_canvas_copy counts rows.
    for (const model::ComponentInstance* comp : model::components_in_canonical_order(actor)) {
        const ScreenKind* k = screen_kind_for(type_of(*comp));
        if (k == nullptr || k->type_name != "CCanvasUICR") continue;
        if (first == nullptr) {
            first = comp;
            first_row = row;
        }
        if (grown == nullptr && holds_added(uiasset_of(*comp))) {
            grown = comp;
            grown_row = row;
        }
        ++row;
    }
    if (first == nullptr) return std::nullopt;
    if (g_mutant == detail::ScreenMutant::CanvasRowByMemoryOrder) {
        // The count before canonical order: the actor's first canvas row as the vector holds it.
        first_row = 0;
        for (const model::ComponentInstance& c : actor.components) {
            const ScreenKind* k = screen_kind_for(type_of(c));
            if (k == nullptr || k->type_name != "CCanvasUICR") continue;
            first = &c;
            break;
        }
        grown = nullptr;
    }
    const bool by_first = grown == nullptr;
    const model::ComponentInstance& comp = by_first ? *first : *grown;
    ScreenCanvas out{script::ScreenKey::of_symbol(static_cast<u64>(comp.instance_name)), by_first ? first_row : grown_row, uiasset_of(comp), nullptr};
    if (out.shown != 0 && g_source) out.view = g_source(doc, out.shown);
    return out;
}

std::vector<ScreenCanvas> screen_canvas_rows(const model::Document& doc, const model::Actor& actor) {
    std::vector<ScreenCanvas> rows;
    for (const model::ComponentInstance* comp : model::components_in_canonical_order(actor)) {
        const ScreenKind* k = screen_kind_for(type_of(*comp));
        if (k == nullptr || k->type_name != "CCanvasUICR") continue;
        const u32     index = static_cast<u32>(rows.size());
        ScreenCanvas& row   = rows.emplace_back(ScreenCanvas{script::ScreenKey::of_symbol(static_cast<u64>(comp->instance_name)), index, uiasset_of(*comp), nullptr});
        if (row.shown != 0 && g_source) row.view = g_source(doc, row.shown);
    }
    return rows;
}

namespace detail {
void set_screen_mutant(ScreenMutant m) noexcept { g_mutant = m; }
}  // namespace detail

}  // namespace echo::ui::gamemode
