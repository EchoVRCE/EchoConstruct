#pragma once
// Reading a column of a table nested inside a component record -- a CScriptCR row's per-actor
// variable overrides (`intdata`, `real4data`, ...) -- by name, for consumers that must not see the
// registry (the same rule as FieldAccess, 14 s12). The rows live in the record's flattened tail
// (registry::kFieldNestedBase); this walks that tail in the codec's own order.

#include <echo_contracts.hpp>

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace echo::model {

class NestedFieldRef {
public:
    NestedFieldRef() = default;
    bool is_null() const noexcept { return table_ == ~0u; }

private:
    NestedFieldRef(CsNameHash system, u32 table, u32 field) noexcept
        : system_(system), table_(table), field_(field) {}
    CsNameHash system_{};
    u32        table_{~0u};   // index into the record's children
    u32        field_{};      // index into that child element's fields
    friend struct NestedAccess;
};

// The kind a component's own field has. Empty for an unknown field and for a value of the nested tables.
std::optional<registry::ValueKind> field_kind(CsNameHash system, FieldId field);

struct NestedAccess {
    // Refuses an unknown (system, table, field), naming all three.
    static Result<NestedFieldRef> resolve(CsNameHash system, std::string_view table, std::string_view field);
    // The column, one value per row of that nested table in row order. Empty when the instance is of
    // another system, carries no tail, or its tail does not walk to the end (never a partial column).
    static std::vector<const FieldValue*> read(const ComponentInstance&, NestedFieldRef);
    // One display name per tail value, in tail order ("controlpoints count", "controlpoints[0]").
    // Empty when the instance carries no tail or its tail does not walk to the end.
    static std::vector<std::string> labels(const ComponentInstance&);
};

}  // namespace echo::model
