#include <ui/light_label.hpp>

#include <echo/document-model/scene_lights.hpp>
#include <echo/foundation/work_counters.hpp>
#include <echo/scripting/port_roles.hpp>
#include <echo/scripting/target_sets.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <unordered_map>

namespace echo::ui {
namespace {

std::string_view kind_word(LightKind k) { return k == LightKind::Spot ? "spot" : k == LightKind::Directional ? "directional" : "point"; }

std::string lowered(std::string_view s) {
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return out;
}

// "Twin (point, 2 of 3, at 12, 0, -4)": the label with its rank among same-named lights and its position.
std::string with_twin_rank(const model::Document& doc, const model::SceneLight& light, std::size_t rank, std::size_t named) {
    std::string label = light_choice_label(light);
    if (named < 2) return label;
    const auto pose = model::light_world_pose(doc, light);
    const Vec3 at = pose.has_value() ? pose.value().pos : light.pose.pos;
    label.pop_back();
    return label + ", " + std::to_string(rank) + " of " + std::to_string(named) + ", at " + std::to_string(std::lround(at.x)) + ", " +
           std::to_string(std::lround(at.y)) + ", " + std::to_string(std::lround(at.z)) + ")";
}

Result<script::Literal> refused(std::string code, std::string message) {
    return std::vector<Diagnostic>{{Severity::Blocking, std::move(code), std::move(message), "light", {}}};
}

}  // namespace

LightRef light_ref(const model::Document& doc, u64 engine_id) {
    if (echo::perf::mutant("light_label_hex")) {
        char hex[19];
        std::snprintf(hex, sizeof hex, "0x%016llx", static_cast<unsigned long long>(engine_id));
        return {hex, std::nullopt};
    }
    const model::SceneLight* light = script::light_by_engine_id(doc, engine_id);
    if (light == nullptr) return {std::string(kDeletedLight), std::nullopt};
    return {light->name, light_handle(*light)};
}

std::string light_label(const model::Document& doc, u64 engine_id) { return light_ref(doc, engine_id).name; }

std::string light_handle(const model::SceneLight& light) { return "l:" + std::to_string(static_cast<u32>(light.id)); }

std::string light_choice_label(const model::SceneLight& light) {
    std::string label = light.name + " (" + std::string(kind_word(model::read_fields(light).kind));
    if (model::use_of(light) == model::LightUse::BakedOnly) label += ", baked only";
    return label + ")";
}

std::optional<std::string> role_literal_label(const model::Document& doc, std::string_view node_class, std::string_view port,
                                              const script::Literal& lit) {
    const auto role = script::port_role(node_class, port);
    if (!role) return std::nullopt;
    if (*role == script::PortRole::ThisLevel) return std::string(lit.bits == script::kThisLevelBits ? kThisLevelLabel : kAnotherLevelLabel);
    return light_label(doc, lit.bits);
}

LightLiteralModel light_literal_model(const model::Document& doc, const script::AuthoredGraph& g, u32 node, std::string_view port,
                                      std::string_view filter) {
    LightLiteralModel m;
    if (const script::TargetSet* set = script::bound_port_set(g, node, port)) {
        m.current   = script::bound_port_label(*set, script::runtime_lights_of(doc).size());
        m.read_only = true;
        return m;
    }
    const script::GraphNode* n = g.node(node);
    std::optional<u64> current_id;
    if (n != nullptr) {
        if (const auto lit = n->literals.find(std::string(port)); lit != n->literals.end()) current_id = lit->second.bits;
    }
    m.current = current_id ? light_label(doc, *current_id) : std::string(kNoLightChosen);
    std::unordered_map<std::string_view, std::size_t> named;
    for (const model::SceneLight& light : doc.lights) ++named[light.name];
    std::unordered_map<std::string_view, std::size_t> ranked;
    const std::string want = lowered(filter);
    for (const model::SceneLight& light : doc.lights) {
        const std::size_t twins = named[light.name];
        const std::size_t rank = ++ranked[light.name];
        std::string label = with_twin_rank(doc, light, rank, twins);
        const u64 id = script::light_literal(doc, light).bits;
        if (twins > 1 && id == current_id) m.current = label;
        if (!want.empty() && lowered(label).find(want) == std::string::npos) continue;
        if (id == current_id) m.selected = m.choices.size();
        m.choices.push_back({std::move(label), id});
    }
    return m;
}

Result<script::Literal> light_literal_from_text(const model::Document& doc, std::string_view text) {
    if (text.starts_with("l:")) {
        for (const model::SceneLight& light : doc.lights) {
            if (light_handle(light) == text) return script::light_literal(doc, light);
        }
        return refused("SCR.LIGHT.UNKNOWN", "No light " + std::string(text) + " in the open level.");
    }
    const std::vector<const model::SceneLight*> named = script::lights_named(doc, text);
    if (named.empty()) return refused("SCR.LIGHT.UNKNOWN", "No light named \"" + std::string(text) + "\" in the open level; give its name or handle \"l:<id>\".");
    if (named.size() > 1) {
        std::string list;
        for (const model::SceneLight* light : named) {
            list += (list.empty() ? "" : ", ") + light_handle(*light) + " (" + std::string(kind_word(model::read_fields(*light).kind)) + ")";
        }
        return refused("SCR.LIGHT.AMBIGUOUS", std::to_string(named.size()) + " lights are named \"" + std::string(text) + "\": " + list + ". Give the handle.");
    }
    return script::light_literal(doc, *named.front());
}

}  // namespace echo::ui
