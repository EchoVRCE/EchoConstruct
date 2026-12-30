#pragma once
// CDN E5 (CDN_DESIGN 10.3): what Duplicate asset changes, as data. codecs::plan_duplicate builds the plan from the
// document, and persist::author_duplicate_asset turns it into one journaled undo step, so the edit takes the same
// single apply path as every other edit.
#include <optional>
#include <span>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::model {

// A stock-keyed row that moves to its map-owned name. It keeps its body, which is the document's (possibly
// changed) bytes, or takes its rewrite when it is also a referrer of another moved row.
struct RowRename {
    ResourceId       id{};
    ResourceNameHash name{};
    DerivedMark      mark;
};

// A referrer's body with its name references re-pointed at a moved row. References by id keep naming the moved
// row's old id: the author step moves every id reference to the fresh id.
struct BodyRewrite {
    ResourceId    id{};
    ModelFragment body;
};

struct DuplicatePlan {
    std::vector<RowRename>    renames;
    std::vector<BodyRewrite>  rewrites;
    std::optional<ResourceId> reused;   // the asset was duplicated before: nothing changes, open this resource
};

bool               derived_mark_less(const DerivedMark&, const DerivedMark&) noexcept;
const DerivedMark* find_derived_mark(const Document&, ResourceKind, ResourceNameHash) noexcept;
// The two resources draw alike: meshes of one shape or model copies of one model, whose materials have the same values,
// whatever they are called. False for any other kind.
bool draws_alike(const Document&, const Resource& a, const Resource& b);
// `marks` with each of `added` inserted, replacing a mark of the same (kind, name); sorted and unique.
std::vector<DerivedMark> with_derived_marks(std::vector<DerivedMark> marks, std::span<const DerivedMark> added);

}  // namespace echo::model
