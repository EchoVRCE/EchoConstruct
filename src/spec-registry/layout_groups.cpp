// The layout-group list, the part appender and the actor-reference declarations.
#include "layout_groups.hpp"

#include <algorithm>
#include <array>
#include <vector>

namespace echo::registry {
namespace detail {

std::span<const LayoutGroup> layout_groups() noexcept {
    static const std::array<LayoutGroup, 4> groups = [] {
        std::array<LayoutGroup, 4> g{layout_group_k1b_a(), layout_group_k1b_b(), layout_group_k1b_c(), layout_group_kt()};
        std::sort(g.begin(), g.end(), [](const LayoutGroup& a, const LayoutGroup& b) { return a.ordinal < b.ordinal; });
        return g;
    }();
    return groups;
}

std::vector<AppendedTable> append_flat_part(const FlatTableGroup& part, FlatTableSink sink) {
    const auto base = static_cast<u32>(sink.elements.size());
    const auto rebased = [&](const ElementSpec& element) {
        std::vector<ChildTableSpec>& children = sink.children.emplace_back(element.children.begin(), element.children.end());
        for (ChildTableSpec& child : children) child.element += base;
        ElementSpec copy = element;
        copy.children = children;
        return copy;
    };
    for (const ElementSpec& e : part.child_elements) sink.elements.push_back(rebased(e));
    std::vector<AppendedTable> out;
    out.reserve(part.tables.size());
    for (const FlatTable& table : part.tables) {
        const ElementSpec& record = sink.records.emplace_back(rebased(*table.record));
        out.push_back({&table, static_cast<u32>(sink.elements.size()), &record});
        sink.elements.push_back(record);
    }
    return out;
}

}  // namespace detail

std::span<const ActorRefDecl> actor_reference_decls() noexcept {
    static const std::vector<ActorRefDecl> decls = [] {
        std::vector<ActorRefDecl> out;
        for (const detail::LayoutGroup& g : detail::layout_groups()) out.insert(out.end(), g.actor_refs.begin(), g.actor_refs.end());
        return out;
    }();
    return decls;
}

}  // namespace echo::registry
