#pragma once

// PERF_TABLES s3.5: the table edits of one command, composed per resource from the producers in today's order.

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <echo/document-model/commands.hpp>
#include <echo/document-model/document.hpp>

namespace echo::persist {

class PatchSet {
public:
    explicit PatchSet(const model::Document& doc);
    bool is_legacy(model::ResourceKind, ResourceNameHash) const;
    // A native producer's edits, in the ORIGINAL body's coordinates. On overlap with edits already held for that
    // resource, the resource turns legacy (fallback "compose_overlap") and the edits are folded into its working body.
    void add_native(model::BodyPatch edits, std::string_view producer);
    // A legacy producer's turn, or a closure patch from `extra`: returns the working body = original + every pending
    // native edit for that resource applied to a copy (O(body) once; fallback "compose_legacy:<reason>").
    model::OpaqueBody& legacy_body(model::ResourceKind, ResourceNameHash, std::string_view reason);
    void set_legacy_after(model::ResourceKind, ResourceNameHash, model::OpaqueBody after);
    std::vector<model::BodyPatch> finish() &&;   // one patch per resource, in first-touch order

    // The first fallback this set took, if any. A caller that needs the whole command native reruns today's chain.
    const std::optional<std::string>& fallback() const noexcept { return fallback_; }

private:
    struct Entry {
        model::ResourceKind      kind{};
        ResourceNameHash         name{};
        const model::OpaqueBody* original{};
        model::BodyPatch         native;
        bool                     has_native{};
        bool                     legacy{};
        model::OpaqueBody        working;
    };
    Entry* find(model::ResourceKind, ResourceNameHash);
    Entry& touch(model::ResourceKind, ResourceNameHash);
    void   fall_back(std::string reason);

    const model::Document&     doc_;
    std::vector<Entry>         entries_;
    std::optional<std::string> fallback_;
};

// Applies a native patch forward to `body` in the s3.4 order with the s3.4 checks; false leaves `body` unspecified.
bool apply_native_forward(model::OpaqueBody& body, const model::BodyPatch& patch);

// Registers the DocIndex schema (codec keys and the SI row reader) and the SI rows resource with document-model.
// document-model links no codecs, so persistence does this, once per process; later calls are free.
void register_doc_index_schema_once();

}  // namespace echo::persist
