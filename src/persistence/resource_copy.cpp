#include <echo/persistence/resource_copy.hpp>

#include <algorithm>
#include <cstring>
#include <functional>

#include <echo/document-model/duplicate_resource.hpp>

#include "bytes.hpp"
#include "snapshot.hpp"

namespace echo::persist {
namespace {

using model::Resource;
using model::ResourceKind;

// Every slot of a body that names another asset by key.
void visit_names(model::ModelFragment& body, const std::function<void(Symbol64&)>& visit) {
    if (auto* material = std::get_if<model::MaterialBody>(&body)) {
        for (auto& [input, texture] : material->stock_textures) visit(texture);
    } else if (auto* edit = std::get_if<model::MaterialEditBody>(&body)) {
        for (auto& [input, texture] : edit->stock_textures) visit(texture);
    } else if (auto* model_edit = std::get_if<model::ModelEditBody>(&body)) {
        for (auto& [entry, replacement] : model_edit->materials) visit(replacement);
    } else if (auto* effect = std::get_if<model::ParticleEffectEditBody>(&body)) {
        for (auto& [row, texture] : effect->textures) visit(texture);
        for (model::EffectEmitterRef& emitter : effect->emitters) visit(emitter.effect);
    }
}

Result<std::vector<u8>> written(ResourceKind kind, const model::ModelFragment& body, const std::unordered_map<u32, u64>& names) {
    ByteWriter   out;
    const Status status = write_resource_body(out, Resource{ResourceId{}, kind, ResourceNameHash{}, body}, names);
    if (!status.ok()) return std::vector<Diagnostic>(status.diagnostics().begin(), status.diagnostics().end());
    return std::move(out).take();
}

u64 new_name(u64 taken, u32 attempt) {
    return static_cast<u64>(rad_hash("copied/" + std::to_string(taken) + "/" + std::to_string(attempt)));
}

}  // namespace

bool is_own_resource(ResourceKind kind) noexcept {
    switch (kind) {
        case ResourceKind::Mesh:
        case ResourceKind::Material:
        case ResourceKind::Texture:
        case ResourceKind::MaterialEdit:
        case ResourceKind::ModelEdit:
        case ResourceKind::ParticleEffectEdit: return true;
        default: return false;
    }
}

bool changes_game_asset(const Resource& r) noexcept {
    const u64 name = static_cast<u64>(r.name);
    if (const auto* edit = std::get_if<model::MaterialEditBody>(&r.body)) return static_cast<u64>(edit->base) == name;
    if (const auto* edit = std::get_if<model::ModelEditBody>(&r.body)) return static_cast<u64>(edit->base) == name;
    if (const auto* edit = std::get_if<model::ParticleEffectEditBody>(&r.body)) return static_cast<u64>(edit->base) == name;
    return false;
}

void collect_names(std::span<const u8> bytes, const std::unordered_set<u64>& known, std::unordered_set<u64>& found) {
    if (known.empty()) return;
    for (std::size_t at = 0; at + sizeof(u64) <= bytes.size(); ++at) {
        u64 key{};
        std::memcpy(&key, bytes.data() + at, sizeof key);
        if (known.contains(key)) found.insert(key);
    }
}

void collect_names(const model::ComponentInstance& comp, const std::unordered_set<u64>& known, std::unordered_set<u64>& found) {
    if (known.empty()) return;
    for (const auto& [field, value] : comp.fields) {
        if (const auto* symbol = std::get_if<Symbol64>(&value.v)) {
            if (known.contains(static_cast<u64>(*symbol))) found.insert(static_cast<u64>(*symbol));
        } else if (const auto* word = std::get_if<u64>(&value.v)) {
            if (known.contains(*word)) found.insert(*word);
        } else if (const auto* bytes = std::get_if<std::vector<u8>>(&value.v)) {
            collect_names(*bytes, known, found);
        }
    }
}

void rename_in(std::span<u8> bytes, const std::unordered_map<u64, u64>& renamed) {
    if (renamed.empty()) return;
    for (std::size_t at = 0; at + sizeof(u64) <= bytes.size(); ++at) {
        u64 key{};
        std::memcpy(&key, bytes.data() + at, sizeof key);
        if (const auto to = renamed.find(key); to != renamed.end()) std::memcpy(bytes.data() + at, &to->second, sizeof key);
    }
}

void rename_in(model::ComponentInstance& comp, const std::unordered_map<u64, u64>& renamed) {
    if (renamed.empty()) return;
    for (auto& [field, value] : comp.fields) {
        if (auto* symbol = std::get_if<Symbol64>(&value.v)) {
            if (const auto to = renamed.find(static_cast<u64>(*symbol)); to != renamed.end()) *symbol = static_cast<Symbol64>(to->second);
        } else if (auto* word = std::get_if<u64>(&value.v)) {
            if (const auto to = renamed.find(*word); to != renamed.end()) *word = to->second;
        } else if (auto* bytes = std::get_if<std::vector<u8>>(&value.v)) {
            rename_in(*bytes, renamed);
        }
    }
}

std::vector<const Resource*> own_resources(const model::Document& doc, const std::unordered_set<u64>& names) {
    std::unordered_map<u32, const Resource*>              by_id;
    std::unordered_map<u64, std::vector<const Resource*>> by_name;
    for (const Resource& r : doc.resources) {
        if (!is_own_resource(r.kind)) continue;
        by_id.emplace(static_cast<u32>(r.id), &r);
        by_name[static_cast<u64>(r.name)].push_back(&r);
    }
    std::vector<const Resource*>        out;
    std::unordered_set<const Resource*> seen;
    const auto visit = [&](auto&& self, const Resource* r) -> void {
        if (!seen.insert(r).second) return;
        for (const ResourceId ref : body_refs(r->body)) {
            if (const auto at = by_id.find(static_cast<u32>(ref)); at != by_id.end()) self(self, at->second);
        }
        // Models and pictures name nothing by key, and they are the large ones: only the small bodies are copied here.
        if (r->kind != ResourceKind::Mesh && r->kind != ResourceKind::Texture) {
            model::ModelFragment body = r->body;
            visit_names(body, [&](Symbol64& name) {
                const auto at = by_name.find(static_cast<u64>(name));
                if (at == by_name.end()) return;
                for (const Resource* named : at->second) self(self, named);
            });
        }
        out.push_back(r);
    };
    for (const Resource& r : doc.resources) {
        if (is_own_resource(r.kind) && names.contains(static_cast<u64>(r.name))) visit(visit, &r);
    }
    return out;
}

Result<ResourceCopies> author_resource_copies(const model::Document& target, const model::Document& source, std::string label) {
    std::unordered_set<u64>      all;
    std::unordered_map<u32, u64> source_names;   // as the target spells them, so equal content writes equal bytes
    for (const Resource& r : source.resources) {
        source_names.emplace(static_cast<u32>(r.id), static_cast<u64>(r.name));
        if (is_own_resource(r.kind)) all.insert(static_cast<u64>(r.name));
    }
    std::unordered_map<u32, u64> target_names;
    for (const Resource& r : target.resources) target_names.emplace(static_cast<u32>(r.id), static_cast<u64>(r.name));
    const auto held = [&](ResourceKind kind, u64 name) -> const Resource* {
        const auto at = std::ranges::find_if(target.resources, [&](const Resource& r) { return r.kind == kind && static_cast<u64>(r.name) == name; });
        return at != target.resources.end() ? &*at : nullptr;
    };

    ResourceCopies                      out;
    std::vector<Resource>               added;
    std::unordered_map<u32, ResourceId> id_of;   // source id -> target id
    u32                                 next = static_cast<u32>(next_resource_id(target));
    for (const Resource* from : own_resources(source, all)) {
        const u64            old_name = static_cast<u64>(from->name);
        model::ModelFragment body = from->body;
        visit_names(body, [&](Symbol64& name) {
            if (const auto to = out.renamed.find(static_cast<u64>(name)); to != out.renamed.end()) name = static_cast<Symbol64>(to->second);
        });
        if (auto* material = std::get_if<model::MaterialBody>(&body)) material->shaderset = {};
        const Result<std::vector<u8>> bytes = written(from->kind, body, source_names);
        if (!bytes.has_value()) return std::vector<Diagnostic>(bytes.diagnostics().begin(), bytes.diagnostics().end());

        u64             name = old_name;
        const Resource* shared = nullptr;
        u32             attempt = 0;
        while (const Resource* there = held(from->kind, name)) {
            const Result<std::vector<u8>> theirs = written(there->kind, there->body, target_names);
            if (theirs.has_value() && theirs.value() == bytes.value()) {
                shared = there;
                break;
            }
            if (changes_game_asset(*from)) {   // the game's name can't be changed
                out.kept.push_back(old_name);
                shared = there;
                break;
            }
            name = new_name(old_name, ++attempt);
        }
        if (name != old_name) {
            out.renamed[old_name] = name;
            source_names[static_cast<u32>(from->id)] = name;
        }
        if (shared != nullptr) {
            id_of[static_cast<u32>(from->id)] = shared->id;
            continue;
        }
        std::vector<ResourceId> refs = body_refs(body);
        for (ResourceId& ref : refs) {
            const auto to = id_of.find(static_cast<u32>(ref));
            ref = to != id_of.end() ? to->second : ResourceId{};
        }
        set_body_refs(body, refs);
        const auto id = static_cast<ResourceId>(next++);
        id_of[static_cast<u32>(from->id)] = id;
        if (changes_game_asset(*from)) out.changed.push_back(old_name);
        if (const model::DerivedMark* mark = model::find_derived_mark(source, from->kind, from->name)) {
            out.marks.push_back(*mark);
            out.marks.back().name = static_cast<ResourceNameHash>(name);
        }
        added.push_back({id, from->kind, static_cast<ResourceNameHash>(name), std::move(body)});
    }
    if (added.empty()) return out;
    Result<AuthoredCommand> command = author_resources_add(target, std::move(added), std::move(label));
    if (!command.has_value()) return std::vector<Diagnostic>(command.diagnostics().begin(), command.diagnostics().end());
    out.command = std::move(command.value());
    return out;
}

}  // namespace echo::persist
