#include <ui/pending_import.hpp>

namespace echo::ui {

void PendingImport::hold(importers::ImportedModel model, u64 level_generation) {
    discard();
    model_ = std::move(model);
    generation_ = level_generation;
    held_at_ = std::chrono::steady_clock::now();
}

bool PendingImport::follow(const EditorSession& session) {
    if (session.generation() == generation_ || state() == State::None) return false;
    discard();
    return true;
}

void PendingImport::discard() {
    if (!model_) return;
    importers::cancel_lightmap_uv(*model_);
    model_.reset();
}

PendingImport::State PendingImport::state() const {
    if (!model_) return State::None;
    return importers::lightmap_uv_ready(*model_) ? State::Ready : State::Unwrapping;
}

double PendingImport::unwrap_seconds() const {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - held_at_).count();
}

bool PendingImport::finish() {
    return state() == State::Ready && importers::finish_lightmap_uv(*model_);
}

}  // namespace echo::ui
