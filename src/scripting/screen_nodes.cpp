#include <echo/scripting/screen_nodes.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <utility>

#include <echo/foundation/id_name.hpp>

namespace echo::script {
namespace {

constexpr std::array<ScreenNodeInfo, 4> kScreenNodes{{
    {ScreenNode::SetText, "SetText2Node", "Set Screen Text", "actorname", "componentname", "uiitemname"},
    {ScreenNode::SetColour, "SetColorUINode", "Set Screen Colour", "actorname", "componentname", "itemname"},
    {ScreenNode::Show, "EnableComponentNode", "Show Screen", "actor", "component", ""},
    {ScreenNode::PointerState, "R15PointerInteractStateExpression", "Screen Button State", "actor", "component", "element"},
}};

constexpr u64 kAnyGamespace = ~0ull;

detail::ScreenNodeMutant g_mutant = detail::ScreenNodeMutant::None;

Literal symbol(const ScreenKey& key) { return {PinType::Symbol, key.symbol, {}}; }

std::string shown(const ScreenKey& key, foundation::IdKind kind) { return key.name.empty() ? foundation::id_name(key.symbol, kind) : key.name; }

PinType input_type(const NodeTypeInfo* entry, std::string_view port) {
    if (entry != nullptr) {
        for (const CatalogPort& p : entry->ports) {
            if (!p.output && p.name == port) return p.type;
        }
    }
    return PinType::Actor;
}

}  // namespace

std::span<const ScreenNodeInfo> screen_nodes() noexcept { return kScreenNodes; }

const ScreenNodeInfo& screen_node(ScreenNode kind) noexcept { return kScreenNodes[static_cast<size_t>(kind)]; }

std::optional<std::string_view> screen_friendly_name(std::string_view type) noexcept {
    for (const ScreenNodeInfo& n : kScreenNodes) {
        if (n.type == type && n.kind != ScreenNode::Show) return n.friendly;
    }
    return std::nullopt;
}

ScreenKey::ScreenKey(std::string_view text) {
    if (text.empty()) return;
    const std::string_view hex = text.substr(std::min<std::size_t>(text.size(), 2));
    const auto [ptr, ec] = std::from_chars(hex.data(), hex.data() + hex.size(), symbol, 16);
    if (text.starts_with("0x") && hex.size() == 16 && ec == std::errc{} && ptr == hex.data() + hex.size()) return;
    symbol = static_cast<u64>(rad_hash(text));
    name = std::string(text);
}

std::optional<ScreenBinding> screen_binding(const model::Document& doc, ActorId actor, ScreenKey component, ScreenKey element) {
    const model::Actor* a = model::find_actor(doc, actor);
    if (!a) return std::nullopt;
    return ScreenBinding{actor, a->nodeid, std::move(component), std::move(element)};
}

std::optional<ScreenNode> screen_node_for_type(std::string_view type) noexcept {
    for (const ScreenNodeInfo& n : kScreenNodes) {
        if (n.type == type) return n.kind;
    }
    return std::nullopt;
}

Edit add_screen_node(const AuthoredGraph& graph, const NodeCatalog& cat, ScreenNode kind, float x, float y,
                     const ScreenBinding& binding) {
    Edit step = add_node(graph, cat, screen_node(kind).type, x, y);
    if (!step.graph) return step;
    const u32 id = step.graph->nodes.back().id;
    return apply_screen_binding(*step.graph, cat, id, kind, binding);
}

Edit apply_screen_binding(const AuthoredGraph& graph, const NodeCatalog& cat, u32 id, ScreenNode kind,
                          const ScreenBinding& binding) {
    const ScreenNodeInfo& info = screen_node(kind);
    if (binding.component.empty()) return {std::nullopt, "'" + std::string(info.friendly) + "' needs a canvas component."};
    if (!info.element_port.empty() && binding.element.empty())
        return {std::nullopt, "'" + std::string(info.friendly) + "' needs a canvas element."};
    if (kind == ScreenNode::Show && binding.nodeid == ActorNameHash{})
        return {std::nullopt, "'" + std::string(info.friendly) + "' needs the actor's nodeid."};
    if (kind == ScreenNode::PointerState && !binding.canvas_read && g_mutant != detail::ScreenNodeMutant::ButtonSkipCanvasRead) {
        return {std::nullopt, shown(binding.component, foundation::IdKind::Object) + "'s page can't be read here, so the editor can't tell which elements are "
                              "buttons. Open the level with its game data, then pick the button again."};
    }
    if (kind == ScreenNode::PointerState && binding.behavior.empty() && g_mutant != detail::ScreenNodeMutant::ButtonSkipBehavior) {
        return {std::nullopt, shown(binding.element, foundation::IdKind::Element) + " on " +
                              shown(binding.component, foundation::IdKind::Object) + " is not a button; pressable elements: " +
                              (binding.buttons.empty() ? std::string("none") : binding.buttons) + "."};
    }
    const GraphNode* node = graph.node(id);
    if (node == nullptr) return {std::nullopt, "That node no longer exists."};

    Edit step{graph, {}};
    const auto set = [&](std::string_view port, Literal value) {
        if (step.graph) step = set_literal(*step.graph, cat, id, port, std::move(value));
    };
    if (kind == ScreenNode::Show) set(info.actor_port, {PinType::Symbol, static_cast<u64>(binding.nodeid), {}});
    else {
        // the pin type is the catalogue's: Set Screen Text's actor is an Actor, the pointer expression's an actor_var_t
        set(info.actor_port, {input_type(cat.find(node->type), info.actor_port), static_cast<u64>(static_cast<u32>(binding.actor)), {}});
    }
    set(info.component_port, symbol(binding.component));
    if (!info.element_port.empty()) set(info.element_port, symbol(binding.element));
    if (kind == ScreenNode::PointerState) set("behaviorname", symbol(binding.behavior));
    if (kind == ScreenNode::Show) {
        set("type", symbol(kStockCanvasComponentType));
        set("gamespace", {PinType::Symbol, kAnyGamespace, {}});
        if (!node->literals.contains("enable")) set("enable", {PinType::Bool, 1, {}});
    }
    return step;
}

namespace detail {
void set_screen_node_mutant(ScreenNodeMutant m) noexcept { g_mutant = m; }
}  // namespace detail

}  // namespace echo::script
