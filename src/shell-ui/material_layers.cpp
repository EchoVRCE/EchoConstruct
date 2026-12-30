#include <ui/material_layers.hpp>

#include <array>
#include <optional>
#include <string_view>
#include <utility>

namespace echo::ui {
namespace {

constexpr std::array<std::pair<LayerId, std::string_view>, 6> kLayers = {{
    {LayerId::Base, "Base"},
    {LayerId::Normal, "Normal"},
    {LayerId::Surface, "Surface"},
    {LayerId::Emission, "Emission"},
    {LayerId::Alpha, "Alpha"},
    {LayerId::Advanced, "Advanced"},
}};

std::optional<LayerId> layer_of(const Socket& s) {
    if (s.id == "double_sided") return std::nullopt;
    if (s.kind == SocketKind::Texture) {
        switch (s.role) {
            case codecs::InputRole::Albedo: return LayerId::Base;
            case codecs::InputRole::Normal: return LayerId::Normal;
            case codecs::InputRole::Surface: return LayerId::Surface;
            case codecs::InputRole::Emissive: return LayerId::Emission;
            case codecs::InputRole::Opacity: return LayerId::Alpha;
            case codecs::InputRole::Unknown: return LayerId::Advanced;
        }
    }
    if (s.id == "colour" || s.label == "Colour strength") return LayerId::Base;
    if (s.id == "bump") return LayerId::Normal;
    if (s.id == "metal" || s.id == "roughness") return LayerId::Surface;
    if (s.id == "glow_colour" || s.id == "glow_strength") return LayerId::Emission;
    if (s.id == "pass" || s.id == "cutoff" || s.id == "see_through") return LayerId::Alpha;
    return LayerId::Advanced;
}

}  // namespace

std::vector<Layer> material_layers(const MaterialGraph& g) {
    std::vector<Layer> out;
    out.reserve(kLayers.size());
    for (const auto& [id, label] : kLayers) out.push_back({id, std::string(label), false, false, {}, {}});
    for (std::size_t i = 0; i < g.sockets.size(); ++i) {
        const Socket& s = g.sockets[i];
        const std::optional<LayerId> at = layer_of(s);
        if (!at) continue;
        Layer& layer = out[static_cast<std::size_t>(*at)];
        layer.sockets.push_back(i);
        layer.in_use |= s.edited;
        layer.drawable |= s.enabled;
        if (!s.enabled && layer.why.empty()) layer.why = s.why;
    }
    for (Layer& layer : out) {
        if (layer.drawable) layer.why.clear();
    }
    return out;
}

Status set_layer_off(EditorController& c, ResourceId id, LayerId layer) {
    const Result<MaterialGraph> graph = material_graph(c, id);
    if (!graph.has_value()) {
        Status s;
        for (const Diagnostic& d : graph.diagnostics()) s.add(d);
        return s;
    }
    const MaterialGraph& g = graph.value();
    // A body's file values are not edits: only what the user changed in the editor resets.
    const model::Resource* resource = model::find_resource(c.document(), id);
    const auto* body = resource != nullptr ? std::get_if<model::MaterialBody>(&resource->body) : nullptr;
    std::vector<SocketWrite> resets;
    for (const std::size_t i : material_layers(g)[static_cast<std::size_t>(layer)].sockets) {
        const Socket& s = g.sockets[i];
        if (!s.edited || !s.enabled || s.kind == SocketKind::Pass || s.kind == SocketKind::Flag) continue;
        if (body != nullptr && !std::ranges::binary_search(body->user_edited, edited_socket_of(s))) continue;
        SocketWrite reset{s.id, std::nullopt, std::nullopt};
        if (s.kind == SocketKind::Texture) reset.texture = "default";
        resets.push_back(std::move(reset));
    }
    if (resets.empty()) return {};
    return set_material(c, id, resets);
}

}  // namespace echo::ui
