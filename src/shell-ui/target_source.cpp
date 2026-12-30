#include <ui/target_source.hpp>

#include <map>
#include <mutex>

#include <echo/bakes/bake_inputs.hpp>
#include <echo/codecs/material_params.hpp>
#include <echo/codecs/material_resource.hpp>
#include <echo/document-model/document.hpp>
#include <ui/mesh_source.hpp>

namespace echo::ui {
namespace {

const model::Resource* named_resource(const model::Document& doc, model::ResourceKind kind, u64 name) {
    for (const model::Resource& r : doc.resources) {
        if (r.kind == kind && static_cast<u64>(r.name) == name) return &r;
    }
    return nullptr;
}

class ShipTargetSource final : public script::TargetSource {
public:
    ShipTargetSource(const model::Document& doc, std::filesystem::path corpus)
        : doc_(doc), lights_(script::runtime_lights_of(doc)), materials_(std::move(corpus)) {}

    script::ExpandMode mode() const override { return script::ExpandMode::Ship; }
    std::span<const script::LightTarget> runtime_lights() const override { return lights_; }

    std::optional<std::array<f32, 4>> authored_value(u64 material, u64 parameter) const override {
        std::lock_guard lock(mutex_);
        const auto decoded = decoded_.try_emplace(material).first;
        if (!decoded->second.tried) {
            decoded->second.tried = true;
            decoded->second.properties = properties_of(material);
        }
        for (const codecs::PropertyInfo& p : decoded->second.properties) {
            if (static_cast<u64>(p.name) == parameter) return p.value;
        }
        return std::nullopt;
    }

private:
    struct Decoded {
        bool                              tried{};
        std::vector<codecs::PropertyInfo> properties;
    };

    // The material as the export ships it: a document edit lowered onto its stock bytes, else the stock bytes. A
    // converted material (MaterialBody) needs the row's shader family to decode, which a row does not carry, so its
    // rows keep their captured restore (SCR.SET.RESTORE_CAPTURED).
    std::vector<codecs::PropertyInfo> properties_of(u64 material) const {
        if (named_resource(doc_, model::ResourceKind::Material, material) != nullptr) return {};
        const model::Resource* edit = named_resource(doc_, model::ResourceKind::MaterialEdit, material);
        const auto* body = edit != nullptr ? std::get_if<model::MaterialEditBody>(&edit->body) : nullptr;
        std::vector<u8> bytes;
        if (!materials_.fetch(Symbol64{body != nullptr ? static_cast<u64>(body->base) : material}, bytes)) return {};
        if (body != nullptr) {
            Result<std::vector<u8>> lowered = bakes::lower_document_material_edit(doc_, *body, bytes);
            if (!lowered.has_value()) return {};
            bytes = std::move(lowered.value());
        }
        codecs::MaterialReader reader;
        std::string            error;
        if (!reader.decode(bytes, error)) return {};
        return codecs::material_properties(reader.resource(), nullptr);
    }

    const model::Document&                 doc_;
    std::vector<script::LightTarget>       lights_;
    mutable CorpusMaterialProvider         materials_;
    mutable std::mutex                     mutex_;
    mutable std::map<u64, Decoded>         decoded_;
};

}  // namespace

std::shared_ptr<const script::TargetSource> make_target_source(const model::Document& doc, const std::filesystem::path& corpus) {
    return std::make_shared<const ShipTargetSource>(doc, corpus);
}

}  // namespace echo::ui
