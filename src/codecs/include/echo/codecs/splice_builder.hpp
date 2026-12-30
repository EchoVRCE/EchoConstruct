#pragma once

// Collects byte edits of one field in its ORIGINAL coordinates and emits the FieldSplices that
// make them, highest offset first, with edits that touch merged into one splice.

#include <optional>
#include <span>
#include <vector>

#include <echo/document-model/commands.hpp>

namespace echo::codecs {

class SpliceBuilder {
public:
    SpliceBuilder(u32 field_id, std::span<const u8> original) : field_id_(field_id), original_(original) {}

    // `bytes` go in before original offset `at`; inserts at one offset keep their call order.
    void insert(u64 at, std::span<const u8> bytes);
    void erase(u64 at, u64 size);
    void replace(u64 at, std::span<const u8> bytes);   // same-size overwrite; a no-op is dropped

    bool empty() const noexcept { return edits_.empty(); }

    // nullopt when two erased ranges overlap or a range runs past the field.
    std::optional<std::vector<model::FieldSplice>> finish() &&;

private:
    struct Edit {
        u64             at{};
        u64             erase{};
        std::vector<u8> bytes;
    };
    u32                 field_id_;
    std::span<const u8> original_;
    std::vector<Edit>   edits_;
};

}  // namespace echo::codecs
