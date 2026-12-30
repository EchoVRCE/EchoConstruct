#include <echo/document-model/duplicate_resource.hpp>

#include <algorithm>

namespace echo::model {

bool derived_mark_less(const DerivedMark& a, const DerivedMark& b) noexcept {
    if (a.kind != b.kind) return a.kind < b.kind;
    return static_cast<u64>(a.name) < static_cast<u64>(b.name);
}

const DerivedMark* find_derived_mark(const Document& doc, ResourceKind kind, ResourceNameHash name) noexcept {
    const DerivedMark key{kind, name, 0, 0, {}};
    const auto at = std::lower_bound(doc.derived_marks.begin(), doc.derived_marks.end(), key, derived_mark_less);
    return at != doc.derived_marks.end() && at->kind == kind && at->name == name ? &*at : nullptr;
}

std::vector<DerivedMark> with_derived_marks(std::vector<DerivedMark> marks, std::span<const DerivedMark> added) {
    for (const DerivedMark& mark : added) {
        const auto at = std::lower_bound(marks.begin(), marks.end(), mark, derived_mark_less);
        if (at != marks.end() && !derived_mark_less(mark, *at)) {
            *at = mark;
        } else {
            marks.insert(at, mark);
        }
    }
    return marks;
}

}  // namespace echo::model
