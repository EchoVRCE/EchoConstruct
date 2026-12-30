#include <echo/bakes/colour_sources.hpp>

#include <echo/bakes/rest_colour.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/static_instance_resource.hpp>
#include <echo/codecs/vertex_colour_use.hpp>
#include <echo/document-model/nested_access.hpp>
#include <echo/foundation/primitives.hpp>

#include <algorithm>
#include <cmath>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <variant>

namespace echo::bakes {
namespace {

constexpr std::size_t kMaxColourPickers = 16;   // §6.0 CS4: more distinct values get one "Tint all"
constexpr u32 kTableHeaderValues = 5;           // a nested table's count, capacity, grow chunk, alignment, flags
constexpr u32 kReal4RowValues = 6;              // SScriptCD::SReal4Data: id, name, val_x..val_w

Status refusal(const char* code, std::string message, std::string subject = {}) {
    Status status;
    status.add({Severity::Blocking, code, std::move(message), std::move(subject), {}});
    return status;
}

std::optional<u64> u64_of(const model::FieldValue* value) {
    if (value == nullptr) return std::nullopt;
    if (const auto* n = std::get_if<u64>(&value->v)) return *n;
    if (const auto* s = std::get_if<Symbol64>(&value->v)) return static_cast<u64>(*s);
    return std::nullopt;
}

std::optional<u64> row_asset(const model::ComponentInstance& row) {
    Result<model::FieldRef> ref = model::FieldAccess::resolve(row.system, "asset");
    if (!ref.ok()) return std::nullopt;
    const std::optional<u64> asset = u64_of(model::FieldAccess::read(row, ref.value()));
    if (!asset || *asset == 0 || *asset == ~0ull) return std::nullopt;
    return asset;
}

std::array<f32, 4> linear_of_gamma(const std::array<f32, 4>& srgb) {
    return {std::pow(std::clamp(srgb[0], 0.f, 1.f), 2.2f), std::pow(std::clamp(srgb[1], 0.f, 1.f), 2.2f),
            std::pow(std::clamp(srgb[2], 0.f, 1.f), 2.2f), srgb[3]};
}

// The instance colour law (F5) as a linear rgba: a < 0 holds linear rgb, otherwise the VS raises it to 2.2.
std::array<f32, 4> linear_of_instance(const std::array<f32, 4>& colour) {
    const std::array<f32, 3> rgb = instance_colour_term(colour);
    return {rgb[0], rgb[1], rgb[2], std::fabs(colour[3])};
}

std::array<f32, 4> linear_of_rgba8(u32 rgba) {
    std::array<f32, 4> c{};
    for (int k = 0; k < 4; ++k) c[k] = static_cast<f32>((rgba >> (8 * k)) & 0xFFu) / 255.f;
    return linear_of_gamma(c);
}

bool white(const std::array<f32, 4>& colour) { return colour[0] == 1.f && colour[1] == 1.f && colour[2] == 1.f; }

const model::Resource* static_table(const model::Document& doc) {
    const auto name = static_cast<ResourceNameHash>(rad_hash_seeded(~0ull, codecs::static_instance_emitter().type_name));
    for (const model::Resource& r : doc.resources)
        if (r.kind == model::ResourceKind::Opaque && r.name == name) return &r;
    return nullptr;
}

// How the model's shaderset rows (from the level's static-instance table) use COLOR. Unknown when the model
// has no rows there, as the scripted instance-model meshes do, or a row's shaderset cannot be read.
codecs::ColourUse model_colour_use(const model::Document& doc, u64 model, const ShadersetBytes& shaderset_bytes) {
    using codecs::ColourUse;
    const model::Resource* table = static_table(doc);
    const auto* body = table != nullptr ? std::get_if<model::OpaqueBody>(&table->body) : nullptr;
    if (body == nullptr || !shaderset_bytes) return ColourUse::Unknown;
    Result<std::vector<u8>> bytes = codecs::static_instance_model_from_body(*body);
    if (!bytes.ok()) return ColourUse::Unknown;
    Result<codecs::StaticInstanceResource> decoded = codecs::decode_static_instance_resource(bytes.value());
    if (!decoded.ok()) return ColourUse::Unknown;
    const codecs::StaticInstanceResource& t = decoded.value();
    const auto asset = std::find_if(t.assets.begin(), t.assets.end(), [&](const auto& a) { return a.model == model; });
    if (asset == t.assets.end() || asset->shaderset_row_count == 0
        || u64{asset->first_shaderset} + asset->shaderset_row_count > t.shadersets.size())
        return ColourUse::Unknown;
    bool albedo = false, emissive = false;
    std::unordered_map<u64, std::vector<u8>> fetched;
    for (u32 i = 0; i < asset->shaderset_row_count; ++i) {
        const codecs::KeyValue64& row = t.shadersets[asset->first_shaderset + i];
        auto [it, fresh] = fetched.try_emplace(row.key);
        if (fresh && !shaderset_bytes(row.key, it->second)) it->second.clear();
        if (it->second.empty()) return ColourUse::Unknown;
        const ColourUse use = codecs::row_colour_use(it->second, static_cast<u32>(row.value & 0xFFFFFFFFu));
        if (use == ColourUse::Unknown) return ColourUse::Unknown;
        albedo |= use == ColourUse::Albedo || use == ColourUse::Both;
        emissive |= use == ColourUse::Emissive || use == ColourUse::Both;
    }
    return albedo && emissive ? ColourUse::Both : albedo ? ColourUse::Albedo : emissive ? ColourUse::Emissive : ColourUse::None;
}

const model::MeshBody* imported_mesh(const model::Document& doc, u64 model, ResourceId* id = nullptr) {
    for (const model::Resource& r : doc.resources) {
        if (r.kind != model::ResourceKind::Mesh || static_cast<u64>(r.name) != model) continue;
        const auto* mesh = std::get_if<model::MeshBody>(&r.body);
        if (mesh != nullptr && id != nullptr) *id = r.id;
        return mesh;
    }
    return nullptr;
}

std::string props(std::size_t n) { return std::to_string(n) + (n == 1 ? " prop" : " props"); }

model::FieldValue* mutable_value(model::ComponentInstance& c, const model::FieldValue* value) {
    for (auto& [id, v] : c.fields)
        if (&v == value) return &v;
    return nullptr;
}

struct Real4Columns {
    bool ok{};
    model::NestedFieldRef id, name, value[4];
};

const Real4Columns& real4_columns() {
    static const Real4Columns columns = [] {
        Real4Columns out;
        const CsNameHash script = codecs::system_of_type("CScriptCRWin10");
        if (static_cast<u64>(script) == 0) return out;
        const auto take = [&](std::string_view name, model::NestedFieldRef& slot) {
            Result<model::NestedFieldRef> ref = model::NestedAccess::resolve(script, "real4data", name);
            if (ref.ok()) slot = ref.value();
            return ref.ok();
        };
        out.ok = take("id", out.id) && take("name", out.name) && take("val_x", out.value[0]) && take("val_y", out.value[1])
                 && take("val_z", out.value[2]) && take("val_w", out.value[3]);
        return out;
    }();
    return columns;
}

model::FieldValue value_of(u64 v) { return {registry::ValueKind::U64, v}; }
model::FieldValue value_of(f32 v) { return {registry::ValueKind::F32, v}; }

// A new real4data row for `var`, inserted after the table's last row. The tail is one id-numbered stream
// (NestedAccess), so every value after the insertion point moves up by one row.
Status append_real4_row(model::ComponentInstance& script, ScriptVarRef var, const std::array<f32, 4>& value) {
    const Real4Columns& columns = real4_columns();
    const std::vector<std::string> labels = model::NestedAccess::labels(script);
    const auto header = std::find(labels.begin(), labels.end(), "real4data count");
    if (header == labels.end())
        return refusal("MAT.COLOUR.SCRIPT_TABLE", "This script's variable table could not be read, so its colour was not changed.");
    const u32 rows = static_cast<u32>(model::NestedAccess::read(script, columns.name).size());

    std::vector<u32> ids;
    ids.reserve(script.fields.size());
    for (const auto& [id, v] : script.fields) ids.push_back(static_cast<u32>(id));
    std::sort(ids.begin(), ids.end());
    const u32 base = ids[ids.size() - labels.size()];
    const u32 count_at = base + static_cast<u32>(header - labels.begin());
    const u32 insert_at = count_at + kTableHeaderValues + rows * kReal4RowValues;

    model::FieldValue* count = nullptr;
    model::FieldValue* capacity = nullptr;
    for (auto& [id, v] : script.fields) {
        const u32 at = static_cast<u32>(id);
        if (at >= insert_at) id = static_cast<FieldId>(at + kReal4RowValues);
        if (at == count_at) count = &v;
        if (at == count_at + 1) capacity = &v;
    }
    u32* count_value = count != nullptr ? std::get_if<u32>(&count->v) : nullptr;
    if (count_value == nullptr || capacity == nullptr || *count_value != rows)
        return refusal("MAT.COLOUR.SCRIPT_COUNT", "This script's variable table could not be read, so its colour was not changed.",
                       "real4data count at tail " + std::to_string(count_at - base) + " of " + std::to_string(labels.size()) + ", capacity kind "
                           + std::to_string(capacity != nullptr ? capacity->v.index() : 99) + ", count kind " + std::to_string(count != nullptr ? count->v.index() : 99) + ", "
                           + std::to_string(rows) + " rows");
    *count_value = rows + 1;
    std::visit([&](auto& held) {
        using T = std::decay_t<decltype(held)>;
        if constexpr (std::is_same_v<T, u32> || std::is_same_v<T, u64> || std::is_same_v<T, i32>)
            held = std::max(held, static_cast<T>(rows + 1));
    }, capacity->v);
    const ScriptVarNames names = script_var_names(var.variable);
    const model::FieldValue row[kReal4RowValues] = {value_of(names.id), value_of(names.name), value_of(value[0]),
                                                    value_of(value[1]),  value_of(value[2]),   value_of(value[3])};
    for (u32 k = 0; k < kReal4RowValues; ++k) script.fields.emplace_back(static_cast<FieldId>(insert_at + k), row[k]);
    return {};
}

}  // namespace

bool same_script_colour(const std::array<f32, 4>& a, const std::array<f32, 4>& b) {
    constexpr f32 kRoundOff = 2e-6f;   // two pow round trips of a value in 0..1
    for (int k = 0; k < 4; ++k)
        if (std::fabs(a[k] - b[k]) > kRoundOff) return false;
    return true;
}

Status set_script_colour_override(model::ComponentInstance& script, ScriptVarRef var, std::array<f32, 4> value) {
    const Real4Columns& columns = real4_columns();
    if (!columns.ok || script.system != codecs::system_of_type("CScriptCRWin10"))
        return refusal("MAT.COLOUR.NOT_A_SCRIPT", "The colour belongs to a script, and this component is not one.");
    if (var.variable == 0) return refusal("MAT.COLOUR.NO_VARIABLE", "This script colour has no recovered name or id, so it cannot be written.");
    const auto ids = model::NestedAccess::read(script, columns.id);
    const auto names = model::NestedAccess::read(script, columns.name);
    std::array<std::vector<const model::FieldValue*>, 4> channels;
    for (int k = 0; k < 4; ++k) channels[k] = model::NestedAccess::read(script, columns.value[k]);
    const model::ComponentInstance before = script;
    bool written = false;
    for (std::size_t r = 0; r < names.size(); ++r) {
        if (!script_var_row_matches(ids[r], names[r], var.variable)) continue;
        for (int k = 0; k < 4; ++k) {
            model::FieldValue* channel = mutable_value(script, channels[k][r]);
            if (channel == nullptr || !std::holds_alternative<f32>(channel->v)) {
                script = before;
                return refusal("MAT.COLOUR.SCRIPT_TABLE", "This script's colour row could not be read, so its colour was not changed.");
            }
            channel->v = value[k];
        }
        written = true;   // every matching row: the script reads the last, the game may read any
    }
    if (written) return {};
    Status appended = append_real4_row(script, var, value);
    if (!appended.ok()) {
        script = before;
        return appended;
    }
    const auto check = model::NestedAccess::read(script, columns.name);
    if (check.size() != names.size() + 1 || !script_var_row_matches(nullptr, check.back(), var.variable)) {
        script = before;
        return refusal("MAT.COLOUR.SCRIPT_APPEND", "The script's colour row could not be added, so its colour was not changed.",
                       std::to_string(check.size()) + " rows after the append");
    }
    return {};
}

std::vector<ColourSource> colour_sources(const model::Document& doc, ActorId id, const ShadersetBytes& shaderset_bytes, bool count_users,
                                         ColourUseOfModel* known) {
    std::vector<ColourSource> out;
    const model::Actor* actor = model::find_actor(doc, id);
    if (actor == nullptr) return out;

    const std::vector<const model::ComponentInstance*> rows = colour_rows(*actor);
    std::optional<u64> model;
    for (const model::ComponentInstance* row : rows)
        if (!model) model = row_asset(*row);
    std::size_t sharing = 0;
    if (model && count_users) {
        for (const model::Actor& a : doc.actors)
            for (const model::ComponentInstance* row : colour_rows(a))
                if (row_asset(*row) == model) {
                    ++sharing;
                    break;
                }
    }
    codecs::ColourUse use = codecs::ColourUse::Unknown;
    if (const auto seen = known && model ? known->find(*model) : ColourUseOfModel::iterator{}; known && model && seen != known->end()) {
        use = seen->second;
    } else if (model) {
        use = model_colour_use(doc, *model, shaderset_bytes);
        if (known) known->emplace(*model, use);
    }
    const bool colour_shows = use != codecs::ColourUse::None;
    const ColourTerm colour_term = use == codecs::ColourUse::Albedo ? ColourTerm::Albedo : ColourTerm::Emission;

    const std::optional<ScriptColourSite> site = script_colour_site(doc, *actor);
    if (site) {
        ColourSource s;
        s.kind = ColourSourceKind::ScriptTeam;
        s.term = colour_term;
        s.drives = colour_shows;
        s.label = "Team colour (script)";
        const std::size_t members = count_users ? script_colour_members(doc, site->var).size() : 0;
        s.note = !colour_shows ? "The team script sets a colour this surface's shader does not show."
                 : site->kind == ScriptColourKind::Goal
                     ? "The goal's script sets this colour for this goal's current team; the other goal has its own. The game multiplies "
                       "the goal's materials by it: white at brightness 1 shows the colours of the materials below unchanged."
                     : "The launch tube's script sets this colour for the tube's current team. Change applies to: this tube's mouth and "
                       "rings (" + props(members) + "). The game multiplies their materials by it: white at brightness 1 shows the "
                       "materials' own colours unchanged.";
        s.value = site->var.space == ScriptColourSpace::Gamma ? linear_of_gamma(site->stored) : site->stored;
        s.script_var = site->var;
        out.push_back(std::move(s));
    }

    bool tint_drives = false;
    if (!rows.empty() && colour_shows) {
        std::array<f32, 4> stored{1.f, 1.f, 1.f, 1.f};
        static constexpr std::string_view kChannel[4] = {"r", "g", "b", "a"};
        for (int k = 0; k < 4; ++k) {
            Result<model::FieldRef> ref = model::FieldAccess::resolve(rows.front()->system, kChannel[k]);
            const model::FieldValue* value = ref.ok() ? model::FieldAccess::read(*rows.front(), ref.value()) : nullptr;
            if (const f32* channel = value != nullptr ? std::get_if<f32>(&value->v) : nullptr) stored[k] = *channel;
        }
        ColourSource s;
        s.kind = ColourSourceKind::InstanceColour;
        s.term = colour_term;
        s.drives = tint_drives = !site && !white(stored);
        s.label = "Tint (this prop only)";
        s.note = site ? "Set by the team script." : "Multiplies the colour of this prop alone.";
        s.value = linear_of_instance(stored);
        out.push_back(std::move(s));
    }

    bool mesh_drives = false;
    const model::MeshBody* mesh = model && colour_shows ? imported_mesh(doc, *model) : nullptr;
    if (mesh != nullptr && !mesh->colors_rgba8.empty()) {
        std::vector<u32> distinct;
        for (const u32 c : mesh->colors_rgba8) {
            if (std::find(distinct.begin(), distinct.end(), c) != distinct.end()) continue;
            distinct.push_back(c);
            if (distinct.size() > kMaxColourPickers) break;
        }
        const bool tint_all = distinct.size() > kMaxColourPickers;
        mesh_drives = !site && std::any_of(distinct.begin(), distinct.end(), [](u32 c) { return (c & 0xFFFFFFu) != 0xFFFFFFu; });
        const std::string shared = "Change applies to: every prop of this model (" + props(sharing) + ").";
        if (tint_all) {
            ColourSource s;
            s.kind = ColourSourceKind::VertexColour;
            s.term = colour_term;
            s.drives = mesh_drives;
            s.label = "Tint all built-in colours";
            s.note = "The mesh holds more than 16 colours; this multiplies all of them. " + shared;
            s.value = {1.f, 1.f, 1.f, 1.f};
            out.push_back(std::move(s));
        } else {
            for (const u32 c : distinct) {
                ColourSource s;
                s.kind = ColourSourceKind::VertexColour;
                s.term = colour_term;
                s.drives = mesh_drives && (c & 0xFFFFFFu) != 0xFFFFFFu;
                s.label = "Built-in mesh colour";
                s.note = "A colour stored in the mesh itself. " + shared;
                s.value = linear_of_rgba8(c);
                s.colour0 = c;
                out.push_back(std::move(s));
            }
        }
    }

    if (model) {
        ColourSource s;
        s.kind = ColourSourceKind::MaterialTint;
        s.term = ColourTerm::Albedo;
        s.drives = !(site && colour_shows) && !tint_drives && !mesh_drives;
        s.label = "Material";
        s.note = "Its colour and glow are changed under Look. Change applies to: Everywhere (" + props(sharing) + ").";
        if (site && colour_shows) s.note += " Its colour is multiplied by the team colour.";
        ResourceId mesh_id{};
        if (const model::MeshBody* imported = imported_mesh(doc, *model, &mesh_id); imported != nullptr && !imported->submeshes.empty())
            s.material = codecs::MaterialRef{0, imported->submeshes.front().material};
        out.push_back(std::move(s));
    }

    if (std::any_of(doc.resources.begin(), doc.resources.end(),
                    [](const model::Resource& r) { return r.kind == model::ResourceKind::PostProcessSettings; })) {
        ColourSource s;
        s.kind = ColourSourceKind::Look;
        s.term = ColourTerm::Screen;
        s.label = "Map look";
        s.note = "The map's look also tints everything.";
        out.push_back(std::move(s));
    }
    std::stable_partition(out.begin(), out.end(), [](const ColourSource& s) { return s.drives; });
    return out;
}

}  // namespace echo::bakes
