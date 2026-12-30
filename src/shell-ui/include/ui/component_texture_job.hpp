#pragma once
// A component card's Import image... off the UI thread. The frame holds the driver lock, under which a worker pool
// runs on one thread, so the decode and encode run as a job and the encoder gets its workers. The texture and the
// field write land as one undo step once the encode is done, and only on the level and the component it was
// started for.
#include <filesystem>
#include <future>
#include <string>

#include <ui/controller.hpp>

namespace echo::ui {

class ComponentTextureJob {
public:
    enum class Step {
        Encoding,   // the file is decoding and encoding, or an agent batch holds the level
        Stale,      // the level, the object or its component changed since the start; nothing was applied
        Failed,     // the encode failed or the controller refused it: status() says why
        Applied,
    };

    ComponentTextureJob(const EditorController&, ActorId, int component_index, FieldId, codecs::InputRole, std::filesystem::path file);

    // Never blocks. Every step but Encoding is final: drop the job.
    Step poll(EditorController&);

    const std::string& file_name() const { return file_name_; }
    const Status&      status() const& { return status_; }
    Status             status() const&& { return status_; }
    u64                texture() const { return texture_; }   // Applied: the new texture's name

    // Must-fail switch for decal_import_tests: the encode runs on the starting thread, as the card did before.
    static inline bool mutant_encode_inline = false;

private:
    using Encoded = Result<EditorController::SlotImport>;

    ActorId                                     actor_;
    int                                         component_index_;
    FieldId                                     field_;
    decltype(model::ComponentInstance::system)  system_{};
    decltype(model::ComponentInstance::instance_name) instance_name_{};
    u64                                         generation_{};
    std::string                                 file_name_;
    std::future<Encoded>                        encode_;
    Status                                      status_;
    u64                                         texture_{};
};

}  // namespace echo::ui
