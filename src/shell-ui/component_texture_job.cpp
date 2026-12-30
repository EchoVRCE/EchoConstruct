#include <ui/component_texture_job.hpp>
#include <ui/app_jobs.hpp>

#include <chrono>
#include <utility>

namespace echo::ui {

namespace {
const model::ComponentInstance* component_at(const model::Document& doc, ActorId actor, int index) {
    const model::Actor* a = model::find_actor(doc, actor);
    if (a == nullptr || index < 0 || static_cast<std::size_t>(index) >= a->components.size()) return nullptr;
    return &a->components[static_cast<std::size_t>(index)];
}

Status status_of(std::span<const Diagnostic> diagnostics) {
    return Status(std::vector<Diagnostic>(diagnostics.begin(), diagnostics.end()));
}
}  // namespace

ComponentTextureJob::ComponentTextureJob(const EditorController& c, ActorId actor, int component_index, FieldId field, codecs::InputRole role,
                                         std::filesystem::path file)
    : actor_(actor), component_index_(component_index), field_(field), generation_(c.session().generation()) {
    const std::u8string shown = file.filename().u8string();
    file_name_.assign(shown.begin(), shown.end());
    const model::ComponentInstance* comp = component_at(c.document(), actor, component_index);
    if (comp == nullptr) return;   // poll reads Stale
    system_        = comp->system;
    instance_name_ = comp->instance_name;
    if (mutant_encode_inline) {
        std::promise<Encoded> done;
        done.set_value(EditorController::encode_component_texture(role, file));
        encode_ = done.get_future();
        return;
    }
    encode_ = ui::app_async([role, file = std::move(file)] { return EditorController::encode_component_texture(role, file); });
}

ComponentTextureJob::Step ComponentTextureJob::poll(EditorController& c) {
    // Stale waits for the encode to return too, so dropping the job never blocks the frame on it.
    if (encode_.valid() && encode_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return Step::Encoding;
    const model::ComponentInstance* comp = component_at(c.document(), actor_, component_index_);
    if (!encode_.valid() || c.session().generation() != generation_ || comp == nullptr || comp->system != system_ ||
        comp->instance_name != instance_name_) {
        encode_ = {};
        return Step::Stale;
    }
    // A sliced agent batch holds the level (MCP_DESIGN 8.3 item 6): applying now would join its undo step.
    if (c.edit_locked()) return Step::Encoding;
    Encoded encoded = encode_.get();
    if (!encoded.has_value()) {
        status_ = status_of(encoded.diagnostics());
        return Step::Failed;
    }
    for (const Diagnostic& note : encoded.value().texture.notes) status_.add(note);
    Result<u64> applied = c.apply_component_texture(actor_, component_index_, field_, std::move(encoded.value()));
    if (!applied.has_value()) {
        status_ = status_of(applied.diagnostics());
        return Step::Failed;
    }
    texture_ = applied.value();
    return Step::Applied;
}

}  // namespace echo::ui
