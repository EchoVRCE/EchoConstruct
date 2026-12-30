// data/kits/frames.tsv. parse_frames is SEAMS-1's and frozen (FS_SEAMS1.md §4.1); K3 owns frame_for.
#include <echo/document-model/kit.hpp>
#include <echo/document-model/kit_place.hpp>

#include <echo/spec-registry/registry.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <vector>

namespace echo::kits {
namespace {

template <class T>
Result<T> refuse(const char* code, std::string message) {
    return Result<T>(std::vector<Diagnostic>{Diagnostic{Severity::Blocking, code, std::move(message), {}, {}}});
}

std::vector<std::string_view> split_tabs(std::string_view line) {
    std::vector<std::string_view> out;
    for (std::size_t at = 0;;) {
        const std::size_t tab = line.find('\t', at);
        if (tab == std::string_view::npos) {
            out.push_back(line.substr(at));
            return out;
        }
        out.push_back(line.substr(at, tab - at));
        at = tab + 1;
    }
}

std::optional<FieldFrame> frame_word(std::string_view w) {
    if (w == "local") return FieldFrame::Local;
    if (w == "world_point") return FieldFrame::WorldPoint;
    if (w == "world_direction") return FieldFrame::WorldDirection;
    if (w == "KIT.FRAME_UNKNOWN") return FieldFrame::Unknown;
    return std::nullopt;
}

// "component_flags & 0x<lowercase hex> == 0" or "... != 0".
bool flags_condition(std::string_view c, FrameRow& row) {
    constexpr std::string_view head = "component_flags & 0x";
    if (!c.starts_with(head)) return false;
    c.remove_prefix(head.size());
    std::size_t n = 0;
    while (n < c.size() && ((c[n] >= '0' && c[n] <= '9') || (c[n] >= 'a' && c[n] <= 'f'))) ++n;
    if (n == 0 || n > 8) return false;
    const std::string hex(c.substr(0, n));
    const std::string_view tail = c.substr(n);
    if (tail == " == 0") {
        row.condition = FrameCondition::FlagsMaskZero;
    } else if (tail == " != 0") {
        row.condition = FrameCondition::FlagsMaskNonZero;
    } else {
        return false;
    }
    row.flags_mask = static_cast<u32>(std::strtoul(hex.c_str(), nullptr, 16));
    return row.flags_mask != 0;
}

}  // namespace

Result<std::vector<FrameRow>> parse_frames(std::string_view tsv) {
    using Rows = std::vector<FrameRow>;
    constexpr std::string_view header = "field\tcr_type\toffset\tkind\tframe\tcondition\tkits\tevidence_level\tevidence";
    constexpr std::string_view no_parent = "owner has no CTransform parentxf";
    Rows rows;
    std::size_t line_no = 0;
    bool saw_header = false;
    for (std::size_t at = 0; at < tsv.size();) {
        std::size_t end = tsv.find('\n', at);
        if (end == std::string_view::npos) end = tsv.size();
        std::string_view line = tsv.substr(at, end - at);
        at = end + 1;
        ++line_no;
        if (line.ends_with('\r')) line.remove_suffix(1);
        const std::string where = "frames.tsv line " + std::to_string(line_no) + ": ";
        if (!saw_header) {
            if (line != header) return refuse<Rows>("KIT.FRAMES.PARSE", where + "the header is not the frozen one.");
            saw_header = true;
            continue;
        }
        if (line.empty()) continue;
        const std::vector<std::string_view> col = split_tabs(line);
        if (col.size() != 9) return refuse<Rows>("KIT.FRAMES.PARSE", where + "a row needs 9 tab-separated columns.");
        FrameRow row;
        row.field = std::string(col[0]);
        row.cr_type = std::string(col[1]);
        row.offset = std::string(col[2]);
        row.kind = std::string(col[3]);
        row.condition_text = std::string(col[5]);
        row.kits = std::string(col[6]);
        row.evidence_level = std::string(col[7]);
        row.evidence = std::string(col[8]);
        const std::optional<FieldFrame> frame = frame_word(col[4]);
        if (!frame) return refuse<Rows>("KIT.FRAMES.PARSE", where + "unknown frame '" + std::string(col[4]) + "'.");
        row.frame = *frame;
        const std::string_view c = col[5];
        if (c.empty()) {
            row.condition = FrameCondition::Always;
        } else if (c.starts_with("POSE: ")) {
            row.frame = FieldFrame::Pose;
        } else if (c == "only if non-empty") {
            row.condition = FrameCondition::NonEmpty;
        } else if (c == "exact for yaw-only placement") {
            row.condition = FrameCondition::YawOnlyExact;
        } else if (c == no_parent || (c.starts_with(no_parent) && c.substr(no_parent.size()).starts_with(" (") && c.ends_with(')'))) {
            row.condition = FrameCondition::OwnerHasNoParent;
        } else if (c.starts_with("as ")) {
            const std::string_view other = c.substr(3);
            // The earlier row of the same type whose label is <other> or ends in ".<other>" ("as beginpoint"
            // names update.beginpoint); exactly one may match.
            const FrameRow* source = nullptr;
            std::size_t matches = 0;
            for (const FrameRow& r : rows) {
                const std::string_view f = r.field;
                const bool named = f == other || (f.size() > other.size() && f.ends_with(other) && f[f.size() - other.size() - 1] == '.');
                if (named && r.cr_type == row.cr_type) {
                    source = &r;
                    ++matches;
                }
            }
            if (matches != 1) {
                return refuse<Rows>("KIT.FRAMES.PARSE", where + "'as " + std::string(other) + "' must name exactly one earlier row of " + row.cr_type + ".");
            }
            row.condition = source->condition;
            row.flags_mask = source->flags_mask;
        } else if (!flags_condition(c, row)) {
            return refuse<Rows>("KIT.FRAMES.PARSE", where + "unknown condition '" + std::string(c) + "'.");
        }
        rows.push_back(std::move(row));
    }
    if (!saw_header) return refuse<Rows>("KIT.FRAMES.PARSE", "frames.tsv is empty.");
    return Result<Rows>(std::move(rows));
}

namespace {

bool starts_with(std::string_view s, std::string_view p) { return s.substr(0, p.size()) == p; }
bool ends_with(std::string_view s, std::string_view p) { return s.size() >= p.size() && s.substr(s.size() - p.size()) == p; }

// R-K's label as the names it stands for: "update.beginpoint", "centerx/y/z" (centerx, centery, centerz),
// "boxes[]/spheres[] with flag 0x200", "buttonbox (COBB)". Qualifiers after " with " or " (" are evidence.
std::vector<std::string> label_names(std::string_view label) {
    for (std::string_view cut : {" with ", " ("}) {
        if (const std::size_t at = label.find(cut); at != std::string_view::npos) label = label.substr(0, at);
    }
    std::vector<std::string> names;
    for (std::size_t at = 0; at <= label.size();) {
        std::size_t slash = label.find('/', at);
        if (slash == std::string_view::npos) slash = label.size();
        std::string_view alternative = label.substr(at, slash - at);
        // "spline controlpoints/samples/derivatives": leading words describe, the last one is the name
        if (const std::size_t space = alternative.rfind(' '); space != std::string_view::npos) {
            alternative = alternative.substr(space + 1);
        }
        std::string name(alternative);
        if (!names.empty() && name.size() <= 2 && names.front().size() > name.size()) {
            name = names.front().substr(0, names.front().size() - name.size()) + name;
        }
        if (!name.empty()) names.push_back(std::move(name));
        at = slash + 1;
    }
    return names;
}

// "+68,+92", "+0x80 pos, +0x8C quat", "+352 (SUpdateData+48)": every offset the column names.
std::vector<u32> label_offsets(std::string_view column) {
    std::vector<u32> out;
    for (std::size_t at = column.find('+'); at != std::string_view::npos; at = column.find('+', at + 1)) {
        const std::string rest(column.substr(at + 1));
        char* end = nullptr;
        const unsigned long v = std::strtoul(rest.c_str(), &end, 0);
        if (end != rest.c_str()) out.push_back(static_cast<u32>(v));
    }
    return out;
}

std::optional<u32> record_offset(std::string_view cr_type, std::string_view field) {
    for (const registry::CrLayout& layout : registry::cr_layouts()) {
        if (layout.type_name != cr_type || layout.record == nullptr) continue;
        for (const registry::FieldSpec& f : layout.record->fields) {
            if (f.name == field) return f.byte_offset;
        }
    }
    return std::nullopt;
}

bool names_field(const FrameRow& row, std::string_view field) {
    for (const std::string& name : label_names(row.field)) {
        if (name == field || ends_with(name, "." + std::string(field)) || starts_with(field, name + ".")) return true;
        if (field == name + "[]" || starts_with(field, name + "[].")) return true;
    }
    return false;
}

// A row of R-K's applies to a member when its condition holds there; NonEmpty and YawOnlyExact rows always
// apply and are judged by frame_for itself.
bool condition_holds(const FrameRow& row, const FrameContext& ctx) {
    switch (row.condition) {
        case FrameCondition::FlagsMaskZero: return (ctx.component_flags & row.flags_mask) == 0;
        case FrameCondition::FlagsMaskNonZero: return (ctx.component_flags & row.flags_mask) != 0;
        case FrameCondition::OwnerHasNoParent: return !ctx.owner_has_parent;
        default: return true;
    }
}

}  // namespace

// `field` is a record field's registry name ("beginpoint", "goalbox.pos"), or for a row of a nested table
// "<table>[].<field>" ("boxes[].Position"), or "<table>[]" when the element is one value ("controlpoints[]").
// A record field no label names matches a row by byte offset ("half-sizes and radii" lists +68,+92,...),
// never a nested one: their columns give the child descriptor's offset, not the field's.
Result<FieldFrame> frame_for(std::span<const FrameRow> rows, std::string_view cr_type, std::string_view field,
                             const FrameContext& ctx) {
    std::vector<const FrameRow*> named;
    for (const FrameRow& row : rows) {
        if (row.cr_type == cr_type && names_field(row, field)) named.push_back(&row);
    }
    if (named.empty() && field.find("[]") == std::string_view::npos) {
        if (const std::optional<u32> offset = record_offset(cr_type, field)) {
            for (const FrameRow& row : rows) {
                if (row.cr_type != cr_type || row.offset.find("child") != std::string::npos) continue;
                for (const u32 o : label_offsets(row.offset)) {
                    if (o == *offset) { named.push_back(&row); break; }
                }
            }
        }
    }
    const std::string what = std::string(cr_type) + " " + std::string(field);
    for (const FrameRow* row : named) {
        if (!condition_holds(*row, ctx)) continue;
        if (row->frame == FieldFrame::Unknown) {
            if (row->condition == FrameCondition::NonEmpty && ctx.array_empty) return Result<FieldFrame>(FieldFrame::Local);
            if (ctx.host_at_identity) return Result<FieldFrame>(FieldFrame::Local);
            return refuse<FieldFrame>("KIT.FRAME_UNKNOWN", what + ": frames.tsv does not know which frame this value is in ("
                                                               + row->evidence_level + "), so the kit cannot move it.");
        }
        if (row->condition == FrameCondition::YawOnlyExact && !ctx.yaw_only_placement) {
            return refuse<FieldFrame>("KIT.FRAME_UNKNOWN", what + " is exact only for a placement turned about the vertical "
                                                               "axis; this placement also tilts it.");
        }
        return Result<FieldFrame>(row->frame);
    }
    if (!named.empty()) {
        return refuse<FieldFrame>("KIT.FRAME_UNKNOWN", what + ": no row of frames.tsv applies here ('"
                                                           + named.front()->condition_text + "' does not hold).");
    }
    return refuse<FieldFrame>("KIT.FRAME_UNKNOWN", what + " has no row in frames.tsv, so the kit cannot move it.");
}

namespace {

Quat multiply(const Quat& a, const Quat& b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}
Quat conjugate(const Quat& q) { return {-q.x, -q.y, -q.z, q.w}; }
Vec3 rotate(const Quat& q, const Vec3& v) {
    const Quat r = multiply(multiply(q, Quat{v.x, v.y, v.z, 0.f}), conjugate(q));
    return {r.x, r.y, r.z};
}

Status frame_value(model::FieldValue& value, std::span<const FrameRow> frames, std::string_view type,
                   std::string_view field, const FrameContext& ctx, const KitPlacement& place) {
    Vec3* point = std::get_if<Vec3>(&value.v);
    Quat* turn = std::get_if<Quat>(&value.v);
    if (point == nullptr && turn == nullptr) return {};
    Result<FieldFrame> frame = frame_for(frames, type, field, ctx);
    if (!frame.has_value()) return Status(std::vector<Diagnostic>(frame.diagnostics().begin(), frame.diagnostics().end()));
    switch (frame.value()) {
        case FieldFrame::WorldPoint:
            if (point != nullptr) *point = place_point(place, *point);
            else *turn = place_rotation(place, *turn);
            break;
        case FieldFrame::WorldDirection:
            if (point != nullptr) *point = rotate(place.rot, *point);
            else *turn = place_rotation(place, *turn);
            break;
        default: break;
    }
    return {};
}

// Walks a record's flattened tail in the codec's order (nested_access.cpp), framing every Vec3/Quat leaf as
// "<table>[].<field>" ("<table>[]" for a one-value element), prefixed by its enclosing rows' tables.
class TailFramer {
public:
    TailFramer(const registry::CrLayout& layout, std::vector<model::FieldValue*> tail, std::span<const FrameRow> frames,
               const FrameContext& ctx, const KitPlacement& place)
        : layout_(layout), tail_(std::move(tail)), frames_(frames), ctx_(ctx), place_(place) {}

    Status walk(const registry::ElementSpec& spec, const std::string& prefix) {
        for (const registry::ChildTableSpec& child_table : spec.children) {
            if (at_ + 5 > tail_.size()) return broken();
            const u32* count = std::get_if<u32>(&tail_[at_]->v);
            if (count == nullptr) return broken();
            at_ += 5;   // count, capacity, grow_chunk, alignment, flags
            const registry::ElementSpec& child = layout_.elements[child_table.element];
            const std::string table = prefix + std::string(child_table.name) + "[]";
            for (u32 row = 0; row < *count; ++row) {
                if (at_ + child.fields.size() > tail_.size()) return broken();
                for (std::size_t f = 0; f < child.fields.size(); ++f) {
                    const std::string field = child.fields.size() == 1 ? table : table + "." + std::string(child.fields[f].name);
                    Status s = frame_value(*tail_[at_ + f], frames_, layout_.type_name, field, ctx_, place_);
                    if (!s.ok()) return s;
                }
                at_ += child.fields.size();
                if (Status s = walk(child, table + "."); !s.ok()) return s;
            }
        }
        at_ += spec.blocks.size() * 3;
        return at_ <= tail_.size() ? Status{} : broken();
    }

private:
    Status broken() const {
        return Status(std::vector<Diagnostic>{{Severity::Blocking, "KIT.FRAME_UNKNOWN",
            std::string(layout_.type_name) + ": the row's nested tables do not read as its layout says, so the kit cannot move them.", {}, {}}});
    }
    const registry::CrLayout&         layout_;
    std::vector<model::FieldValue*>   tail_;
    std::span<const FrameRow>   frames_;
    const FrameContext&         ctx_;
    const KitPlacement&               place_;
    std::size_t                       at_{};
};

}  // namespace

KitPlacement kit_placement(const Trs& anchor, const Trs& at) {
    KitPlacement p;
    p.rot = multiply(at.rot, conjugate(anchor.rot));
    const Vec3 moved = rotate(p.rot, anchor.pos);
    p.pos = {at.pos.x - moved.x, at.pos.y - moved.y, at.pos.z - moved.z};
    return p;
}

Vec3 place_point(const KitPlacement& p, const Vec3& v) {
    const Vec3 r = rotate(p.rot, v);
    return {r.x + p.pos.x, r.y + p.pos.y, r.z + p.pos.z};
}

Quat place_rotation(const KitPlacement& p, const Quat& q) { return multiply(p.rot, q); }

Status apply_kit_frames(model::ComponentInstance& comp, std::span<const FrameRow> frames, const KitPlacement& place,
                        bool owner_has_parent, bool host_at_identity) {
    const registry::CrLayout* layout = registry::cr_layout_for_system(comp.system);
    if (layout == nullptr || layout->record == nullptr) {
        char type[17];
        std::snprintf(type, sizeof type, "%016llx", static_cast<unsigned long long>(comp.system));
        return Status({Diagnostic{Severity::Warning, "KIT.FRAME_UNREAD",
                                  "A part of this kit (type " + std::string(type) + ") is a kind the editor cannot read, so it keeps "
                                  "the position it had in the kit's source level instead of moving with the kit.", {}, {}}});
    }
    FrameContext ctx;
    ctx.owner_has_parent = owner_has_parent;
    ctx.host_at_identity = host_at_identity && !owner_has_parent;
    ctx.yaw_only_placement = std::abs(place.rot.x) < 1e-5f && std::abs(place.rot.z) < 1e-5f;
    const u32 base = static_cast<u32>(registry::kFieldNestedBase);
    std::vector<std::pair<u32, model::FieldValue*>> nested;
    for (auto& [id, value] : comp.fields) {
        if (static_cast<u32>(id) >= base) { nested.emplace_back(static_cast<u32>(id) - base, &value); continue; }
        for (const registry::FieldSpec& f : layout->record->fields) {
            if (f.id != id || f.name != "component_flags") continue;
            if (const u32* flags = std::get_if<u32>(&value.v)) ctx.component_flags = *flags;
        }
    }
    for (auto& [id, value] : comp.fields) {
        if (static_cast<u32>(id) >= base) continue;
        for (const registry::FieldSpec& f : layout->record->fields) {
            if (f.id != id) continue;
            if (Status s = frame_value(value, frames, layout->type_name, f.name, ctx, place); !s.ok()) return s;
            break;
        }
    }
    if (nested.empty()) return {};
    std::sort(nested.begin(), nested.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<model::FieldValue*> tail;
    tail.reserve(nested.size());
    for (std::size_t i = 0; i < nested.size(); ++i) {
        if (nested[i].first != i) {
            return Status(std::vector<Diagnostic>{{Severity::Blocking, "KIT.FRAME_UNKNOWN",
                std::string(layout->type_name) + ": the row's nested tables have a gap, so the kit cannot move them.", {}, {}}});
        }
        tail.push_back(nested[i].second);
    }
    return TailFramer(*layout, std::move(tail), frames, ctx, place).walk(*layout->record, {});
}

std::string_view cr_type_name(CsNameHash system) noexcept {
    const registry::CrLayout* layout = registry::cr_layout_for_system(system);
    return layout != nullptr ? layout->type_name : std::string_view{};
}

}  // namespace echo::kits
