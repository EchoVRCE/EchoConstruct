// CDN E5: Document::derived_marks, its journal step (which the snapshot's marks section shares) and the Duplicate
// asset authoring call.
#include <echo/persistence/derived_marks.hpp>

#include <echo/persistence/edit_ops.hpp>

#include <array>
#include <memory>
#include <utility>
#include <vector>

#include "journal_entry.hpp"

namespace echo::persist {
namespace {

constexpr std::string_view kSetDerivedMarks = "SetDerivedMarks";
constexpr std::size_t      kMarkBytes       = 1 + 8 + 8 + 8 + 32;

class SetDerivedMarksCommand final : public model::Command {
public:
    SetDerivedMarksCommand(std::vector<model::DerivedMark> next, std::vector<model::DerivedMark> previous, std::string label)
        : next_(std::move(next)), previous_(std::move(previous)), label_(std::move(label)) {}

    void        apply(model::DocumentEditor& e) override { e.set_derived_marks(next_); }
    void        revert(model::DocumentEditor& e) override { e.set_derived_marks(previous_); }
    std::string label() const override { return label_; }
    CommandId   coalesce_key() const override { return CommandId{0}; }
    std::size_t approx_bytes() const override {
        return sizeof(*this) + label_.size() + (next_.size() + previous_.size()) * sizeof(model::DerivedMark);
    }

private:
    std::vector<model::DerivedMark> next_;
    std::vector<model::DerivedMark> previous_;
    std::string                     label_;
};

AuthoredCommand make_step(std::vector<model::DerivedMark> next, std::vector<model::DerivedMark> previous, std::string label) {
    ByteWriter w;
    journal::write_derived_marks(w, next);
    journal::write_derived_marks(w, previous);
    w.str(label);
    AuthoredCommand out;
    out.entry.kind    = std::string(kSetDerivedMarks);
    out.entry.payload = w.take();
    out.command       = std::make_unique<SetDerivedMarksCommand>(std::move(next), std::move(previous), std::move(label));
    return out;
}

AuthoredCommand read_step(ByteReader& r, const model::Document*, bool*) {
    std::vector<model::DerivedMark> next, previous;
    if (!journal::read_derived_marks(r, next) || !journal::read_derived_marks(r, previous)) return {};
    std::string label = r.str();
    if (!r.ok()) return {};
    return make_step(std::move(next), std::move(previous), std::move(label));
}

AuthoredCommand sample_step() {
    model::DerivedMark mark;
    mark.kind       = model::ResourceKind::Texture;
    mark.name       = ResourceNameHash{0x1122334455667788ull};
    mark.stock_type = 0x4A4C32C49300B8A0ull;
    mark.stock_name = 0x0123456789ABCDEFull;
    for (std::size_t i = 0; i < mark.stock_sha256.size(); ++i) mark.stock_sha256[i] = static_cast<u8>(i * 7 + 1);
    return make_step({mark}, {}, "Duplicate asset");
}

}  // namespace

namespace journal {

void write_derived_marks(ByteWriter& w, const std::vector<model::DerivedMark>& marks) {
    w.u32v(static_cast<u32>(marks.size()));
    for (const model::DerivedMark& mark : marks) {
        w.u8v(static_cast<u8>(mark.kind));
        w.u64v(static_cast<u64>(mark.name));
        w.u64v(mark.stock_type);
        w.u64v(mark.stock_name);
        for (const u8 b : mark.stock_sha256) w.u8v(b);
    }
}

bool read_derived_marks(ByteReader& r, std::vector<model::DerivedMark>& out) {
    out.clear();
    const u32 count = r.u32v();
    if (!r.plausible(count, kMarkBytes)) return false;
    out.reserve(count);
    for (u32 i = 0; i < count && r.ok(); ++i) {
        model::DerivedMark mark;
        const u8 kind = r.u8v();
        if (kind > static_cast<u8>(model::ResourceKind::ParticleEffectEdit)) return false;
        mark.kind       = static_cast<model::ResourceKind>(kind);
        mark.name       = static_cast<ResourceNameHash>(r.u64v());
        mark.stock_type = r.u64v();
        mark.stock_name = r.u64v();
        for (u8& b : mark.stock_sha256) b = r.u8v();
        if (!out.empty() && !model::derived_mark_less(out.back(), mark)) return false;   // sorted and unique
        out.push_back(mark);
    }
    return r.ok();
}

std::span<const Entry> derived_mark_journal_entries() noexcept {
    static const std::array<Entry, 1> kEntries{{{kSetDerivedMarks, &read_step, &sample_step}}};
    return kEntries;
}

}  // namespace journal

Result<AuthoredCommand> author_duplicate_asset(const model::Document& doc, const model::DuplicatePlan& plan, std::string label) {
    if (plan.renames.empty()) {
        return Result<AuthoredCommand>(std::vector<Diagnostic>{
            {Severity::Blocking, "PRJ.DUPLICATE.EMPTY", "Duplicate asset has nothing to change.", label, {}}});
    }
    std::vector<ResourceMove>        moves;
    std::vector<ResourceChange>      rewrites;
    std::vector<model::DerivedMark>  marks;
    for (const model::RowRename& rename : plan.renames) {
        moves.push_back({rename.id, rename.name});
        model::DerivedMark mark = rename.mark;
        mark.name               = rename.name;
        marks.push_back(mark);
    }
    for (const model::BodyRewrite& rewrite : plan.rewrites) rewrites.push_back({rewrite.id, rewrite.body});
    Result<AuthoredCommand> rows = author_resource_moves(doc, moves, rewrites, label);
    if (!rows.has_value()) return rows;
    std::vector<AuthoredCommand> parts;
    parts.push_back(std::move(rows.value()));
    parts.push_back(make_step(model::with_derived_marks(doc.derived_marks, marks), doc.derived_marks, label));
    return author_compound(std::move(parts), std::move(label));
}

AuthoredCommand author_derived_marks(const model::Document& doc, std::span<const model::DerivedMark> added, std::string label) {
    return make_step(model::with_derived_marks(doc.derived_marks, added), doc.derived_marks, std::move(label));
}

AuthoredCommand author_forget_derived_mark(const model::Document& doc, model::ResourceKind kind, ResourceNameHash name, std::string label) {
    std::vector<model::DerivedMark> marks = doc.derived_marks;
    std::erase_if(marks, [&](const model::DerivedMark& mark) { return mark.kind == kind && mark.name == name; });
    return make_step(std::move(marks), doc.derived_marks, std::move(label));
}

}  // namespace echo::persist
