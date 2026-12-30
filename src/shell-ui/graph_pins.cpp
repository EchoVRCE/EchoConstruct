#include <ui/graph_pins.hpp>
#include <ui/object_links.hpp>
#include <ui/object_names.hpp>
#include <ui/symbol_choices.hpp>
#include <echo/persistence/edit_ops.hpp>

#include <bit>
#include <string>

namespace echo::ui {
namespace {

PinsMutant    g_mutant = PinsMutant::None;
CanvasArrange g_canvas_arrange = nullptr;

}  // namespace

void set_pins_mutant(PinsMutant m) noexcept { g_mutant = m; }

std::optional<script::Literal> pin_actor_literal(const model::Document& doc, u64 chosen_nodeid) {
    script::Literal lit{script::PinType::Actor, 0, {}};
    if (chosen_nodeid == 0) {
        if (g_mutant != PinsMutant::NoneWritesZero) {
            lit.bits = script::kMissingActor;
            lit.game_none = true;
        }
        return lit;
    }
    const model::Actor* actor = model::find_actor_by_nodeid(doc, ActorNameHash{chosen_nodeid});
    if (actor == nullptr) return std::nullopt;
    lit.bits = static_cast<u64>(static_cast<u32>(actor->id));
    return lit;
}

u64 pin_actor_nodeid(const model::Document& doc, const script::Literal& lit) {
    if (lit.game_none || lit.external || lit.bits == 0 || lit.bits == script::kMissingActor) return 0;
    const model::Actor* actor = model::find_actor(doc, static_cast<ActorId>(static_cast<u32>(lit.bits)));
    return actor != nullptr ? static_cast<u64>(actor->nodeid) : ~u64{0};
}

std::optional<script::Literal> pin_object_symbol(const model::Document& doc, u64 chosen_nodeid) {
    if (chosen_nodeid == 0) return cleared_symbol(script::PinType::Symbol);
    const model::Actor* actor = model::find_actor_by_nodeid(doc, ActorNameHash{chosen_nodeid});
    if (actor == nullptr) return std::nullopt;
    return script::Literal{script::PinType::Symbol, chosen_nodeid, shown_object_name(*actor)};
}

std::optional<u64> pin_symbol_nodeid(const model::Document& doc, const script::Literal& lit) {
    if (lit.bits == 0 || lit.bits == kNoSymbol) return 0;
    const u64 nodeid = persist::actor_of_alias(doc, lit.bits).value_or(lit.bits);
    if (model::find_actor_by_nodeid(doc, ActorNameHash{nodeid}) != nullptr) return nodeid;
    const bool typed = lit.bits == kLocalPlayer || (!lit.text.empty() && static_cast<u64>(rad_hash(lit.text)) == lit.bits);
    return typed ? std::nullopt : std::optional(lit.bits);
}

script::Edit pin_set_vector(const script::AuthoredGraph& g, const script::NodeCatalog& c, u32 node, std::string_view base, f32 x, f32 y,
                            f32 z) {
    const f32    xyz[3] = {x, y, z};
    script::Edit out{g, {}};
    for (int i = 0; i < 3; ++i) {
        std::string port(base);
        port += '.';
        port += "xyz"[i];
        script::Edit next = script::set_literal(*out.graph, c, node, port, script::Literal{script::PinType::Real, std::bit_cast<u32>(xyz[i]), {}});
        if (!next.graph) return next;
        out = std::move(next);
    }
    return out;
}

script::AuthoredGraph pin_arrange(const script::AuthoredGraph& g, const script::NodeCatalog* catalog,
                                  const std::unordered_map<u32, script::NodeExtent>* measured, std::span<const u32> selection) {
    script::LayoutOptions options;
    options.catalog = catalog;
    options.measured = measured;
    if (selection.size() >= 2 && g_mutant != PinsMutant::LayoutIgnoresSelection) options.only = selection;
    return script::auto_layout(g, options);
}

void set_canvas_arrange(CanvasArrange arrange) noexcept { g_canvas_arrange = arrange; }

script::AuthoredGraph arrange_like_canvas(const script::AuthoredGraph& g, const script::NodeCatalog* catalog, std::span<const u32> selection) {
    return g_canvas_arrange != nullptr ? g_canvas_arrange(g, selection) : pin_arrange(g, catalog, nullptr, selection);
}

}  // namespace echo::ui
