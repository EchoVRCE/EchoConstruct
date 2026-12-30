#pragma once
// A model File > Import Model has loaded and not yet placed. Its lightmap unwrap may still be
// running on its own thread; Place waits for it, so no placed mesh lacks its final lightmap UVs.
#include <chrono>
#include <optional>

#include <echo/importers/model_import.hpp>
#include <ui/session.hpp>

namespace echo::ui {

class PendingImport {
public:
    enum class State { None, Unwrapping, Ready };

    // `level_generation` is the session's generation when the load started.
    void hold(importers::ImportedModel model, u64 level_generation);
    // Discards the import, running or finished, once the level or project it was loaded under has
    // closed: a result never carries into the next one. True when it did.
    bool follow(const EditorSession& session);
    // Cancels a running unwrap and joins its thread before returning.
    void discard();

    State state() const;
    double unwrap_seconds() const;   // since the import was held
    const importers::ImportedModel* model() const { return model_ ? &*model_ : nullptr; }
    // Takes the finished unwrap's parts and lightmap fields. False while none is held or it is running.
    bool finish();

private:
    std::optional<importers::ImportedModel> model_;
    u64                                     generation_{};
    std::chrono::steady_clock::time_point   held_at_{};
};

}  // namespace echo::ui
