#include <echo/codecs/resource_refs.hpp>

#include <echo/document-model/minted_name.hpp>
#include <echo/foundation/id_name.hpp>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include <echo/codecs/particle_effect_edit.hpp>
#include <echo/document-model/document.hpp>

namespace echo::codecs {
namespace {

using model::ResourceKind;


std::string_view kind_name(ResourceKind kind) noexcept {
    switch (kind) {
        case ResourceKind::Mesh: return "model";
        case ResourceKind::Material: return "material";
        case ResourceKind::MaterialEdit: return "material";
        case ResourceKind::Texture: return "texture";
        case ResourceKind::ShaderSet: return "shader set";
        case ResourceKind::ModelEdit: return "model";
        case ResourceKind::SoundEvent: return "sound event";
        default: return "asset";
    }
}

std::string asset_text(ResourceKind kind, u64 name) {
    return std::string(kind_name(kind)) + " " + foundation::id_name(name, foundation::IdKind::Asset);
}

Diagnostic refusal(std::string_view code, std::string message, std::string subject) {
    return {Severity::Blocking, std::string(code), std::move(message), std::move(subject), {}};
}

bool bytes_hold(std::span<const u8> bytes, u64 name) {
    u8 key[sizeof name];
    std::memcpy(key, &name, sizeof name);
    return std::search(bytes.begin(), bytes.end(), std::begin(key), std::end(key)) != bytes.end();
}

// Name references become the moved row's new key. A material edit's stock texture binding becomes a binding of the
// document's row by its old id, which the author step then moves to the fresh id.
model::ModelFragment repoint(model::ModelFragment body, ResourceId target, u64 name, u64 alias) {
    const Symbol64 from{name};
    const Symbol64 to{alias};
    if (auto* edit = std::get_if<model::MaterialEditBody>(&body)) {
        for (auto it = edit->stock_textures.begin(); it != edit->stock_textures.end();) {
            if (it->second != from) {
                ++it;
                continue;
            }
            edit->textures.push_back({it->first, target});
            it = edit->stock_textures.erase(it);
        }
    } else if (auto* model_edit = std::get_if<model::ModelEditBody>(&body)) {
        for (auto& [entry, replacement] : model_edit->materials) {
            if (replacement == from) replacement = to;
        }
    } else if (auto* shaderset = std::get_if<model::ShaderSetBody>(&body)) {
        for (auto& [input, texture] : shaderset->inputs) {
            if (texture == from) texture = to;
        }
    }
    return body;
}

struct BodyRefs {
    bool by_id{}, by_name{}, unrewritable{};
};

BodyRefs refs_in(const model::ModelFragment& body, ResourceId target, u64 name) {
    const Symbol64 key{name};
    BodyRefs out;
    if (const auto* mesh = std::get_if<model::MeshBody>(&body)) {
        for (const model::MeshSubmesh& sm : mesh->submeshes) out.by_id |= sm.material == target;
        out.by_id |= mesh->split_root == target;
    } else if (const auto* material = std::get_if<model::MaterialBody>(&body)) {
        for (const model::TextureBinding& b : material->bindings) out.by_id |= b.texture == target;
        // The project journal carries a material's shader set by position, not by name, so it cannot move.
        out.unrewritable |= material->shaderset == target;
    } else if (const auto* edit = std::get_if<model::MaterialEditBody>(&body)) {
        for (const model::TextureBinding& b : edit->textures) out.by_id |= b.texture == target;
        for (const auto& [input, texture] : edit->stock_textures) out.by_name |= texture == key;
    } else if (const auto* model_edit = std::get_if<model::ModelEditBody>(&body)) {
        for (const auto& [entry, replacement] : model_edit->materials) out.by_name |= replacement == key;
    } else if (const auto* shaderset = std::get_if<model::ShaderSetBody>(&body)) {
        for (const auto& [input, texture] : shaderset->inputs) out.by_name |= texture == key;
    } else if (const auto* event = std::get_if<model::SoundEventBody>(&body)) {
        out.unrewritable |= event->bank == target;
    } else if (const auto* opaque = std::get_if<model::OpaqueBody>(&body)) {
        for (const model::OpaqueRawField& field : opaque->fields) out.unrewritable |= bytes_hold(field.bytes, name);
    }
    return out;
}

bool field_names(const model::FieldValue& value, ResourceId target, u64 name) {
    if (const auto* key = std::get_if<Symbol64>(&value.v)) return static_cast<u64>(*key) == name;
    if (const auto* raw = std::get_if<u64>(&value.v)) return *raw == name;
    if (const auto* id = std::get_if<ResourceId>(&value.v)) return *id == target;
    if (const auto* bytes = std::get_if<std::vector<u8>>(&value.v)) return bytes_hold(*bytes, name);
    return false;
}

const model::Resource* find_held(const model::Document& doc, ResourceKind kind, u64 name) {
    for (const model::Resource& r : doc.resources) {
        if (r.kind == kind && static_cast<u64>(r.name) == name) return &r;
    }
    return nullptr;
}

std::string joined(const std::vector<std::string>& items) {
    std::string out;
    for (const std::string& item : items) out += (out.empty() ? "" : ", ") + item;
    return out;
}

}  // namespace

bool supports_referrer(ResourceKind kind) noexcept {
    switch (kind) {
        case ResourceKind::Mesh:
        case ResourceKind::Material:
        case ResourceKind::MaterialEdit:
        case ResourceKind::ModelEdit:
        case ResourceKind::ShaderSet: return true;
        default: return false;
    }
}

bool supports_duplicate(ResourceKind kind) noexcept {
    return kind == ResourceKind::Texture || kind == ResourceKind::Material || kind == ResourceKind::MaterialEdit;
}

std::optional<u64> record_type_of(ResourceKind kind) noexcept {
    switch (kind) {
        case ResourceKind::Texture: return static_cast<u64>(rad_hash("CGTextureResourceWin10"));
        case ResourceKind::Material:
        case ResourceKind::MaterialEdit: return static_cast<u64>(rad_hash("CGMaterialResourceWin10"));
        case ResourceKind::ParticleEffectEdit: return static_cast<u64>(rad_hash(kEffectType));
        default: return std::nullopt;
    }
}

Refs find_refs(const model::Document& doc, ResourceId target, u64 target_name) {
    Refs out;
    for (const model::Resource& r : doc.resources) {
        if (r.id == target) continue;
        const BodyRefs refs = refs_in(r.body, target, target_name);
        if (!refs.by_id && !refs.by_name && !refs.unrewritable) continue;
        if (refs.unrewritable || !supports_referrer(r.kind)) {
            out.unsupported.push_back(asset_text(r.kind, static_cast<u64>(r.name)));
            continue;
        }
        out.sites.push_back({r.id, refs.by_name ? RefVia::Name : RefVia::Id});
    }
    for (const model::Actor& actor : doc.actors) {
        for (const model::ComponentInstance& component : actor.components) {
            const bool names = std::any_of(component.fields.begin(), component.fields.end(),
                                           [&](const auto& field) { return field_names(field.second, target, target_name); });
            if (names) {
                out.unsupported.push_back("object " + (actor.name.empty() ? foundation::id_name(static_cast<u64>(actor.nodeid), foundation::IdKind::Actor) : persistence::shown_actor_name(actor.name)));
                break;
            }
        }
    }
    return out;
}

Result<model::DuplicatePlan> plan_duplicate(const model::Document& doc, ResourceKind kind, u64 name, const DuplicateDeps& deps) {
    using R = Result<model::DuplicatePlan>;
    const auto refuse = [](std::string_view code, std::string message, std::string subject) {
        return R(std::vector<Diagnostic>{refusal(code, std::move(message), std::move(subject))});
    };
    const std::string subject = asset_text(kind, name);
    if (!supports_duplicate(kind)) {
        return refuse(kDupKind, "Duplicate asset copies textures and materials; this is a " + std::string(kind_name(kind)) + ".", subject);
    }
    const model::Resource* target = find_held(doc, kind, name);
    if (target == nullptr) {
        const Result<u64> alias = deps.map_owned_name(name);
        if (!alias.has_value()) return R(std::vector<Diagnostic>(alias.diagnostics().begin(), alias.diagnostics().end()));
        const model::DerivedMark* mark = model::find_derived_mark(doc, kind, ResourceNameHash{alias.value()});
        const model::Resource*    copy = find_held(doc, kind, alias.value());
        if (mark != nullptr && mark->stock_name == name && copy != nullptr) {
            model::DuplicatePlan reused;
            reused.reused = copy->id;
            return R(std::move(reused));
        }
        return refuse(kDupNotFound, "The map does not hold this asset, so there is nothing to duplicate. Use it in the level first.", subject);
    }

    struct Pending {
        const model::Resource*   row;
        model::DerivedMark       mark;
        std::size_t              depth;
        std::vector<std::string> chain;
    };
    const Result<std::optional<model::DerivedMark>> source = deps.stock_source(kind, name);
    if (!source.has_value()) return R(std::vector<Diagnostic>(source.diagnostics().begin(), source.diagnostics().end()));
    if (!source.value()) {
        return refuse(kDupNotStock, "This " + std::string(kind_name(kind)) + " is already the map's own; edit it directly, or Clone it for a second copy.",
                      subject);
    }

    std::vector<Pending>                                queue{{target, *source.value(), 0, {subject}}};
    std::unordered_set<u32>                             moving{static_cast<u32>(target->id)};
    std::unordered_map<u32, model::ModelFragment>       rewritten;
    model::DuplicatePlan                                plan;
    for (std::size_t at = 0; at < queue.size(); ++at) {
        const model::Resource*         row      = queue[at].row;
        const std::size_t              depth    = queue[at].depth;
        const std::vector<std::string> chain    = queue[at].chain;
        const u64                      row_name = static_cast<u64>(row->name);
        const Result<u64>              alias    = deps.map_owned_name(row_name);
        if (!alias.has_value()) return R(std::vector<Diagnostic>(alias.diagnostics().begin(), alias.diagnostics().end()));
        if (deps.name_taken(row->kind, alias.value()) || find_held(doc, row->kind, alias.value()) != nullptr) {
            return refuse(kDupNameTaken,
                          "The map's own name for " + asset_text(row->kind, row_name) + " is already taken by the game or the map; rename the map.",
                          asset_text(row->kind, alias.value()));
        }
        model::DerivedMark mark = queue[at].mark;
        mark.kind = row->kind;
        mark.name = ResourceNameHash{alias.value()};
        plan.renames.push_back({row->id, mark.name, mark});

        const Refs refs = find_refs(doc, row->id, row_name);
        if (!refs.unsupported.empty()) {
            return refuse(kDupReferrer,
                          "Duplicate asset cannot re-point what uses " + asset_text(row->kind, row_name) + ": " + joined(refs.unsupported) +
                              ". Nothing was changed.",
                          subject);
        }
        for (const RefSite& site : refs.sites) {
            const model::Resource* referrer = model::find_resource(doc, site.referrer);
            if (site.via == RefVia::Name) {
                const auto held = rewritten.find(static_cast<u32>(referrer->id));
                model::ModelFragment body = held != rewritten.end() ? held->second : referrer->body;
                rewritten[static_cast<u32>(referrer->id)] = repoint(std::move(body), row->id, row_name, alias.value());
            }
            if (moving.contains(static_cast<u32>(referrer->id))) continue;
            const u64 referrer_name = static_cast<u64>(referrer->name);
            const Result<std::optional<model::DerivedMark>> stock = deps.stock_source(referrer->kind, referrer_name);
            if (!stock.has_value()) return R(std::vector<Diagnostic>(stock.diagnostics().begin(), stock.diagnostics().end()));
            if (!stock.value()) continue;   // map-owned: the re-point is all it needs
            std::vector<std::string> longer = chain;
            longer.push_back(asset_text(referrer->kind, referrer_name));
            if (!supports_duplicate(referrer->kind)) {
                return refuse(kDupReferrer,
                              "The game's own " + asset_text(referrer->kind, referrer_name) + " uses it, and Duplicate asset cannot copy a " +
                                  std::string(kind_name(referrer->kind)) + " yet: " + joined(longer) + ". Nothing was changed.",
                              subject);
            }
            if (depth + 1 > kDuplicateDepthMax || queue.size() + 1 > kDuplicateRowsMax) {
                return refuse(kDupChain,
                              "Duplicating this asset would copy a chain of game assets longer than Duplicate asset allows: " + joined(longer) +
                                  ". Nothing was changed.",
                              subject);
            }
            moving.insert(static_cast<u32>(referrer->id));
            queue.push_back({referrer, *stock.value(), depth + 1, std::move(longer)});
        }
    }
    for (auto& [id, body] : rewritten) plan.rewrites.push_back({static_cast<ResourceId>(id), std::move(body)});
    std::sort(plan.rewrites.begin(), plan.rewrites.end(),
              [](const model::BodyRewrite& a, const model::BodyRewrite& b) { return static_cast<u32>(a.id) < static_cast<u32>(b.id); });
    return R(std::move(plan));
}

}  // namespace echo::codecs
