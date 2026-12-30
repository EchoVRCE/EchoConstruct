#include <echo/document-model/nested_access.hpp>
#include <echo/document-model/nested_edit.hpp>

#include <echo/spec-registry/registry.hpp>

#include <algorithm>
#include <limits>
#include <optional>
#include <span>
#include <string>

namespace echo::model {

namespace {

constexpr u32 kTableHeaderValues = 5;   // count, capacity, grow_chunk, alignment, flags
constexpr u32 kBlockValues = 3;         // alignment, flags, bytes

// Walks one element's tail from `at`, recording the requested column when `want` is this element's
// child `table`. Returns false when the stream runs out or a count is not a u32.
class TailWalk {
public:
    TailWalk(std::span<const registry::ElementSpec> elements, std::span<const FieldValue* const> tail)
        : elements_(elements), tail_(tail) {}

    bool walk(const registry::ElementSpec& spec, u32 table, u32 field, std::vector<const FieldValue*>* column) {
        for (u32 c = 0; c < spec.children.size(); ++c) {
            if (at_ + kTableHeaderValues > tail_.size()) return false;
            const u32* count = std::get_if<u32>(&tail_[at_]->v);
            if (count == nullptr) return false;
            at_ += kTableHeaderValues;
            const registry::ElementSpec& child = elements_[spec.children[c].element];
            for (u32 row = 0; row < *count; ++row) {
                if (at_ + child.fields.size() > tail_.size()) return false;
                if (column != nullptr && c == table) column->push_back(tail_[at_ + field]);
                at_ += static_cast<u32>(child.fields.size());
                if (!walk(child, ~0u, 0, nullptr)) return false;
            }
        }
        at_ += static_cast<u32>(spec.blocks.size()) * kBlockValues;
        return at_ <= tail_.size();
    }

    bool at_end() const noexcept { return at_ == tail_.size(); }

private:
    std::span<const registry::ElementSpec> elements_;
    std::span<const FieldValue* const>     tail_;
    std::size_t                            at_{};
};

// Names each tail value as the inspector shows it: "controlpoints count", "lods[2].component",
// "controlpoints[0]" for a one-value element. Same walk as TailWalk.
class TailLabeler {
public:
    TailLabeler(std::span<const registry::ElementSpec> elements, std::span<const FieldValue* const> tail)
        : elements_(elements), tail_(tail) {}

    bool walk(const registry::ElementSpec& spec, const std::string& prefix) {
        for (const registry::ChildTableSpec& table : spec.children) {
            if (at_ + kTableHeaderValues > tail_.size()) return false;
            const u32* count = std::get_if<u32>(&tail_[at_]->v);
            if (count == nullptr) return false;
            const std::string name = prefix + std::string(table.name);
            for (const char* part : {" count", " capacity", " grow chunk", " alignment", " flags"}) {
                labels_.push_back(name + part);
            }
            at_ += kTableHeaderValues;
            const registry::ElementSpec& child = elements_[table.element];
            const bool single_value = child.fields.size() == 1 && child.fields[0].name == "value";
            for (u32 row = 0; row < *count; ++row) {
                if (at_ + child.fields.size() > tail_.size()) return false;
                const std::string element = name + "[" + std::to_string(row) + "]";
                for (const registry::FieldSpec& field : child.fields) {
                    labels_.push_back(single_value ? element : element + "." + std::string(field.name));
                }
                at_ += static_cast<u32>(child.fields.size());
                if (!walk(child, element + ".")) return false;
            }
        }
        for (const registry::MemBlockSpec& block : spec.blocks) {
            const std::string name = prefix + std::string(block.name);
            for (const char* part : {" alignment", " flags", " bytes"}) labels_.push_back(name + part);
            at_ += kBlockValues;
        }
        return at_ <= tail_.size();
    }

    bool at_end() const noexcept { return at_ == tail_.size(); }
    std::vector<std::string> take() { return std::move(labels_); }

private:
    std::span<const registry::ElementSpec> elements_;
    std::span<const FieldValue* const>     tail_;
    std::size_t                            at_{};
    std::vector<std::string>               labels_;
};

// The tail in walk order. It is sequential from kFieldNestedBase, but an edit appends fields, so sort
// a copy rather than trust the member's order; a gap means the stream is not one a walk can read.
std::vector<const FieldValue*> ordered_tail(const ComponentInstance& instance) {
    std::vector<std::pair<u32, const FieldValue*>> ordered;
    const u32 base = static_cast<u32>(registry::kFieldNestedBase);
    for (const auto& [id, value] : instance.fields) {
        if (static_cast<u32>(id) >= base) ordered.emplace_back(static_cast<u32>(id) - base, &value);
    }
    std::sort(ordered.begin(), ordered.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<const FieldValue*> tail;
    tail.reserve(ordered.size());
    for (std::size_t i = 0; i < ordered.size(); ++i) {
        if (ordered[i].first != i) return {};
        tail.push_back(ordered[i].second);
    }
    return tail;
}

}  // namespace

Result<NestedFieldRef> NestedAccess::resolve(CsNameHash system, std::string_view table, std::string_view field) {
    const auto refuse = [&](std::string why) {
        return Result<NestedFieldRef>(std::vector<Diagnostic>{
            {Severity::Blocking, "DM.NESTED.UNRESOLVED", std::move(why),
             std::string(table) + "." + std::string(field), {}}});
    };
    const registry::CrLayout* layout = registry::cr_layout_for_system(system);
    if (layout == nullptr || layout->record == nullptr) {
        return refuse("no component system in this build with a record layout has that key.");
    }
    const registry::ElementSpec& record = *layout->record;
    for (u32 c = 0; c < record.children.size(); ++c) {
        if (record.children[c].name != table) continue;
        const registry::ElementSpec& child = layout->elements[record.children[c].element];
        for (u32 f = 0; f < child.fields.size(); ++f) {
            if (child.fields[f].name == field) return Result<NestedFieldRef>(NestedFieldRef(system, c, f));
        }
        return refuse("'" + std::string(child.name) + "' has no field named '" + std::string(field) + "'.");
    }
    return refuse("'" + std::string(layout->type_name) + "' nests no table named '" + std::string(table) + "'.");
}

std::vector<const FieldValue*> NestedAccess::read(const ComponentInstance& instance, NestedFieldRef ref) {
    std::vector<const FieldValue*> column;
    if (ref.is_null() || instance.system != ref.system_) return column;
    const registry::CrLayout* layout = registry::cr_layout_for_system(ref.system_);
    if (layout == nullptr || layout->record == nullptr) return column;

    const std::vector<const FieldValue*> tail = ordered_tail(instance);
    TailWalk walk(layout->elements, tail);
    if (!walk.walk(*layout->record, ref.table_, ref.field_, &column) || !walk.at_end()) column.clear();
    return column;
}

std::vector<std::string> NestedAccess::labels(const ComponentInstance& instance) {
    const registry::CrLayout* layout = registry::cr_layout_for_system(instance.system);
    if (layout == nullptr || layout->record == nullptr) return {};
    const std::vector<const FieldValue*> tail = ordered_tail(instance);
    TailLabeler labeler(layout->elements, tail);
    if (!labeler.walk(*layout->record, {}) || !labeler.at_end()) return {};
    return labeler.take();
}

}  // namespace echo::model

namespace echo::model {

namespace {

using registry::ElementSpec;

struct ParsedTail {
    std::vector<NestedTable> tables;
    std::vector<FieldValue>  blocks;
};

template <class T>
Result<T> refuse_nested(std::string code, std::string why, std::string_view subject) {
    return Result<T>(std::vector<Diagnostic>{
        {Severity::Blocking, std::move(code), std::move(why), std::string(subject), {}}});
}

template <class T, class U>
Result<T> forward_refusal(const Result<U>& refused) {
    return Result<T>(std::vector<Diagnostic>(refused.diagnostics().begin(), refused.diagnostics().end()));
}

// The rows of `spec`'s child tables, then its blocks, from `at`: the order TailWalk reads.
bool parse_tail(std::span<const ElementSpec> elements, const ElementSpec& spec,
                std::span<const FieldValue* const> tail, std::size_t& at, std::vector<NestedTable>& tables,
                std::vector<FieldValue>& blocks) {
    for (const registry::ChildTableSpec& child_table : spec.children) {
        if (at + kTableHeaderValues > tail.size()) return false;
        const u32* count = std::get_if<u32>(&tail[at]->v);
        if (count == nullptr || *count > tail.size()) return false;
        NestedTable table{std::string(child_table.name), {}, {}};
        for (u32 i = 0; i < kTableHeaderValues; ++i) table.header.push_back(*tail[at + i]);
        at += kTableHeaderValues;
        const ElementSpec& child = elements[child_table.element];
        table.rows.reserve(*count);
        for (u32 r = 0; r < *count; ++r) {
            if (at + child.fields.size() > tail.size()) return false;
            NestedRow row;
            row.leaves.reserve(child.fields.size());
            for (std::size_t f = 0; f < child.fields.size(); ++f) {
                row.leaves.emplace_back(std::string(child.fields[f].name), *tail[at + f]);
            }
            at += child.fields.size();
            if (!parse_tail(elements, child, tail, at, row.children, row.blocks)) return false;
            table.rows.push_back(std::move(row));
        }
        tables.push_back(std::move(table));
    }
    const std::size_t block_values = spec.blocks.size() * kBlockValues;
    if (at + block_values > tail.size()) return false;
    for (std::size_t i = 0; i < block_values; ++i) blocks.push_back(*tail[at + i]);
    at += block_values;
    return true;
}

const registry::CrLayout* record_layout(const ComponentInstance& instance) {
    const registry::CrLayout* layout = registry::cr_layout_for_system(instance.system);
    return layout != nullptr && layout->record != nullptr ? layout : nullptr;
}

std::optional<std::size_t> table_index(const registry::CrLayout& layout, std::string_view name) {
    const std::span<const registry::ChildTableSpec> children = layout.record->children;
    for (std::size_t c = 0; c < children.size(); ++c) {
        if (children[c].name == name) return c;
    }
    return std::nullopt;
}

Result<ParsedTail> parse_record(const ComponentInstance& instance, const registry::CrLayout& layout,
                                std::string_view table) {
    const std::vector<const FieldValue*> tail = ordered_tail(instance);
    ParsedTail parsed;
    std::size_t at = 0;
    if (!parse_tail(layout.elements, *layout.record, tail, at, parsed.tables, parsed.blocks) || at != tail.size()) {
        return refuse_nested<ParsedTail>("DM.NESTED.NO_WALK",
                                         "this '" + std::string(layout.type_name)
                                             + "' row's nested tail does not walk, so its tables cannot be edited.",
                                         table);
    }
    return Result<ParsedTail>(std::move(parsed));
}

bool complete_row(const ElementSpec& element, const NestedRow& row) {
    return row.children.size() == element.children.size()
        && row.blocks.size() == element.blocks.size() * kBlockValues;
}

// One table in walk order. `previous` gives the header words a hand-built table lacks, and the donor row
// whose child tables and blocks a row built without them takes.
bool emit_table(std::span<const ElementSpec> elements, const registry::ChildTableSpec& spec,
                const NestedTable& table, const NestedTable* previous, std::vector<FieldValue>& out,
                std::string& why) {
    const std::string name(spec.name);
    const std::vector<FieldValue>* header =
        table.header.size() == kTableHeaderValues ? &table.header
        : previous != nullptr && previous->header.size() == kTableHeaderValues ? &previous->header
                                                                              : nullptr;
    if (header == nullptr) {
        why = "table '" + name + "' has no header words to keep.";
        return false;
    }
    if (table.rows.size() > std::numeric_limits<u32>::max()) {
        why = "table '" + name + "' has more rows than a u32 count holds.";
        return false;
    }
    const u32 count = static_cast<u32>(table.rows.size());
    FieldValue count_value = (*header)[0];
    count_value.v = count;
    FieldValue capacity_value = (*header)[1];
    if (u32* capacity = std::get_if<u32>(&capacity_value.v)) {
        *capacity = std::max(*capacity, count);
    } else if (u64* wide = std::get_if<u64>(&capacity_value.v)) {
        *wide = std::max<u64>(*wide, count);
    } else {
        why = "table '" + name + "' has a capacity that is neither a u32 nor a u64.";
        return false;
    }
    out.push_back(std::move(count_value));
    out.push_back(std::move(capacity_value));
    out.insert(out.end(), header->begin() + 2, header->end());

    const ElementSpec& element = elements[spec.element];
    const NestedRow* donor = nullptr;
    for (const NestedRow& row : table.rows) {
        if (complete_row(element, row)) {
            donor = &row;
            break;
        }
    }
    if (donor == nullptr && previous != nullptr) {
        for (const NestedRow& row : previous->rows) {
            if (complete_row(element, row)) {
                donor = &row;
                break;
            }
        }
    }
    for (std::size_t r = 0; r < table.rows.size(); ++r) {
        const NestedRow& row = table.rows[r];
        const std::string where = name + "[" + std::to_string(r) + "]";
        if (row.leaves.size() != element.fields.size() || row.children.size() > element.children.size()) {
            why = where + " has " + std::to_string(row.leaves.size()) + " leaves and "
                + std::to_string(row.children.size()) + " child tables; '" + std::string(element.name)
                + "' declares " + std::to_string(element.fields.size()) + " and "
                + std::to_string(element.children.size()) + ".";
            return false;
        }
        for (std::size_t f = 0; f < element.fields.size(); ++f) {
            const auto& [leaf, value] = row.leaves[f];
            if (leaf != element.fields[f].name) {
                why = where + " leaf " + std::to_string(f) + " is '" + leaf + "'; '" + std::string(element.name)
                    + "' declares '" + std::string(element.fields[f].name) + "' there.";
                return false;
            }
            out.push_back(value);
        }
        const NestedRow* source = complete_row(element, row) ? &row : donor;
        for (std::size_t c = 0; c < element.children.size(); ++c) {
            const NestedTable* given = c < row.children.size() ? &row.children[c] : nullptr;
            const NestedTable* fallback =
                source != nullptr && c < source->children.size() ? &source->children[c] : nullptr;
            if (given != nullptr && given->name != element.children[c].name) {
                why = where + " child table " + std::to_string(c) + " is '" + given->name + "'; '"
                    + std::string(element.name) + "' nests '" + std::string(element.children[c].name) + "' there.";
                return false;
            }
            const NestedTable empty{std::string(element.children[c].name), {}, {}};
            if (!emit_table(elements, element.children[c], given != nullptr ? *given : empty, fallback, out, why)) {
                return false;
            }
        }
        const std::size_t block_values = element.blocks.size() * kBlockValues;
        const std::vector<FieldValue>* blocks = row.blocks.size() == block_values ? &row.blocks
                                              : row.blocks.empty() && source != nullptr ? &source->blocks
                                                                                         : nullptr;
        if (blocks == nullptr) {
            why = where + " has " + std::to_string(row.blocks.size()) + " block words; '"
                + std::string(element.name) + "' needs " + std::to_string(block_values) + ".";
            return false;
        }
        out.insert(out.end(), blocks->begin(), blocks->end());
    }
    return true;
}

}  // namespace

Result<NestedTable> read_nested(const ComponentInstance& instance, std::string_view table) {
    const registry::CrLayout* layout = record_layout(instance);
    if (layout == nullptr) {
        return refuse_nested<NestedTable>(
            "DM.NESTED.UNRESOLVED", "no component system in this build with a record layout has that key.", table);
    }
    const std::optional<std::size_t> index = table_index(*layout, table);
    if (!index) {
        return refuse_nested<NestedTable>("DM.NESTED.UNRESOLVED",
                                          "'" + std::string(layout->type_name) + "' nests no table named '"
                                              + std::string(table) + "'.",
                                          table);
    }
    Result<ParsedTail> parsed = parse_record(instance, *layout, table);
    if (!parsed.has_value()) return forward_refusal<NestedTable>(parsed);
    return Result<NestedTable>(std::move(parsed.value().tables[*index]));
}

Result<ComponentInstance> write_nested(const ComponentInstance& instance, const NestedTable& table) {
    const registry::CrLayout* layout = record_layout(instance);
    if (layout == nullptr) {
        return refuse_nested<ComponentInstance>(
            "DM.NESTED.UNRESOLVED", "no component system in this build with a record layout has that key.",
            table.name);
    }
    const std::optional<std::size_t> index = table_index(*layout, table.name);
    if (!index) {
        return refuse_nested<ComponentInstance>("DM.NESTED.UNRESOLVED",
                                                "'" + std::string(layout->type_name) + "' nests no table named '"
                                                    + table.name + "'.",
                                                table.name);
    }
    Result<ParsedTail> parsed = parse_record(instance, *layout, table.name);
    if (!parsed.has_value()) return forward_refusal<ComponentInstance>(parsed);

    std::vector<FieldValue> tail;
    tail.reserve(instance.fields.size());
    std::string why;
    const std::span<const registry::ChildTableSpec> children = layout->record->children;
    for (std::size_t c = 0; c < children.size(); ++c) {
        const NestedTable& stored = parsed.value().tables[c];
        if (!emit_table(layout->elements, children[c], c == *index ? table : stored, &stored, tail, why)) {
            return refuse_nested<ComponentInstance>("DM.NESTED.ROW_SHAPE", std::move(why), table.name);
        }
    }
    tail.insert(tail.end(), parsed.value().blocks.begin(), parsed.value().blocks.end());

    const u32 base = static_cast<u32>(registry::kFieldNestedBase);
    ComponentInstance next = instance;
    next.fields.clear();
    next.fields.reserve(instance.fields.size() + tail.size());
    for (const auto& field : instance.fields) {
        if (static_cast<u32>(field.first) < base) next.fields.push_back(field);
    }
    for (std::size_t i = 0; i < tail.size(); ++i) {
        next.fields.emplace_back(FieldId{base + static_cast<u32>(i)}, std::move(tail[i]));
    }
    return Result<ComponentInstance>(std::move(next));
}

}  // namespace echo::model
