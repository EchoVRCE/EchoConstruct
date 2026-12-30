// The scene-rows command kind.
#include <echo/persistence/scene_rows.hpp>

#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "journal_entry.hpp"

namespace echo::persist {
namespace {

constexpr std::string_view kSetSceneRows = "SetSceneRows";

class SetSceneRowsCommand final : public model::Command {
public:
    SetSceneRowsCommand(ActorId actor, std::vector<model::ScenePropRow> next,
                        std::vector<model::ScenePropRow> previous, std::string label)
        : actor_(actor), next_(std::move(next)), previous_(std::move(previous)), label_(std::move(label)) {}

    void        apply(model::DocumentEditor& editor) override { editor.set_actor_scene_rows(actor_, next_); }
    void        revert(model::DocumentEditor& editor) override { editor.set_actor_scene_rows(actor_, previous_); }
    std::string label() const override { return label_; }
    CommandId   coalesce_key() const override { return CommandId{0}; }
    std::size_t approx_bytes() const override {
        std::size_t bytes = sizeof(*this) + label_.size();
        for (const auto* rows : {&next_, &previous_}) {
            for (const model::ScenePropRow& row : *rows) bytes += sizeof(row) + row.bytes.size();
        }
        return bytes;
    }

private:
    ActorId                          actor_{};
    std::vector<model::ScenePropRow> next_;
    std::vector<model::ScenePropRow> previous_;
    std::string                      label_;
};

bool row_offsets_fit(const model::ScenePropRow& row) noexcept {
    const std::size_t size = row.bytes.size();
    if (size < sizeof(u64) || row.owner_offset > size - sizeof(u64)) return false;
    return !row.pose_offset.has_value() || row.pose_offset.value() < size;
}

void write_rows(ByteWriter& w, const std::vector<model::ScenePropRow>& rows) {
    w.u32v(static_cast<u32>(rows.size()));
    for (const model::ScenePropRow& row : rows) {
        w.u32v(row.table);
        w.blob(row.bytes);
        w.u32v(row.owner_offset);
        w.boolv(row.pose_offset.has_value());
        w.u32v(row.pose_offset.value_or(0));
    }
}

// Empty optional when the payload is malformed; an empty vector is a valid "no rows".
std::optional<std::vector<model::ScenePropRow>> read_rows(ByteReader& r) {
    constexpr std::size_t kMinRowBytes = 4 + 8 + 4 + 1 + 4;
    const u32 count = r.u32v();
    if (!r.plausible(count, kMinRowBytes)) return std::nullopt;
    std::vector<model::ScenePropRow> rows(count);
    for (model::ScenePropRow& row : rows) {
        row.table = r.u32v();
        row.bytes = r.blob();
        row.owner_offset = r.u32v();
        const bool has_pose = r.boolv();
        const u32  pose = r.u32v();
        if (has_pose) row.pose_offset = pose;
        if (!r.ok() || !row_offsets_fit(row)) return std::nullopt;
    }
    return rows;
}

AuthoredCommand make_set_scene_rows(ActorId actor, ActorNameHash nodeid, std::vector<model::ScenePropRow> next,
                                    std::vector<model::ScenePropRow> previous, std::string label) {
    ByteWriter w;
    w.u32v(static_cast<u32>(actor));
    w.u64v(static_cast<u64>(nodeid));
    write_rows(w, next);
    write_rows(w, previous);
    w.str(label);

    AuthoredCommand out;
    out.entry.kind = std::string(kSetSceneRows);
    out.entry.payload = w.take();
    out.command = std::make_unique<SetSceneRowsCommand>(actor, std::move(next), std::move(previous), std::move(label));
    return out;
}

AuthoredCommand read_set_scene_rows(ByteReader& r, const model::Document* doc, bool* unresolved) {
    const auto stored = static_cast<ActorId>(r.u32v());
    const auto nodeid = static_cast<ActorNameHash>(r.u64v());
    auto       next = read_rows(r);
    if (!next.has_value()) return {};
    auto previous = read_rows(r);
    if (!previous.has_value()) return {};
    std::string label = r.str();
    if (!r.ok()) return {};
    ActorId actor = stored;
    if (doc != nullptr) {
        const model::Actor* found = model::find_actor_by_nodeid(*doc, nodeid);
        if (found == nullptr) {
            if (unresolved != nullptr) *unresolved = true;
            return {};
        }
        actor = found->id;
    }
    return make_set_scene_rows(actor, nodeid, std::move(next.value()), std::move(previous.value()), std::move(label));
}

AuthoredCommand sample_set_scene_rows() {
    model::ScenePropRow row;
    row.table = 2008;
    row.bytes = {0x18, 0x07, 0xF6, 0xE5, 0xD4, 0xC3, 0xB2, 0xA1, 0x2A, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00};
    row.owner_offset = 0;
    model::ScenePropRow posed = row;
    posed.pose_offset = 8;
    return make_set_scene_rows(ActorId{11}, static_cast<ActorNameHash>(0xA1B2C3D4E5F60718ull), {row, posed}, {row},
                               "sample scene rows");
}

constexpr journal::Entry kSceneEntries[] = {
    {kSetSceneRows, &read_set_scene_rows, &sample_set_scene_rows},
};

}  // namespace

Result<AuthoredCommand> author_set_scene_rows(ActorId actor, ActorNameHash nodeid,
                                              std::vector<model::ScenePropRow> next,
                                              std::vector<model::ScenePropRow> previous, std::string label) {
    for (const auto* rows : {&next, &previous}) {
        for (const model::ScenePropRow& row : *rows) {
            if (row_offsets_fit(row)) continue;
            return Result<AuthoredCommand>(std::vector<Diagnostic>{Diagnostic{Severity::Blocking, "SCN.ROWS.BAD_OFFSET",
                "a scene prop row's owner nodeid or pose offset lies outside its bytes, so emit_scene could not "
                "write the owner into it.", label, {}}});
        }
    }
    return Result<AuthoredCommand>(make_set_scene_rows(actor, nodeid, std::move(next), std::move(previous),
                                                       std::move(label)));
}

namespace journal {
std::span<const Entry> scene_journal_entries() noexcept { return kSceneEntries; }
}  // namespace journal

}  // namespace echo::persist
