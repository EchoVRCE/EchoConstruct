// BACKDROP: the hidden backdrop list's command and byte layout, which the snapshot's backdrop section shares.
#include <echo/persistence/backdrop_edits.hpp>

#include <echo/document-model/commands.hpp>
#include <echo/foundation/outside_name.hpp>

#include <algorithm>
#include <array>
#include <iterator>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "journal_entry.hpp"

namespace echo::persist {
namespace {

constexpr std::string_view kSetHiddenBackdrop = "SetHiddenBackdrop";
constexpr std::string_view kSetBackdropMaterials = "SetBackdropMaterials";
constexpr std::string_view kSetBackdropSource = "SetBackdropSource";
constexpr std::string_view kSetDeletedBackdrop = "SetDeletedBackdrop";

enum class PieceList : u8 { Hidden, Deleted };

void put_pieces(model::DocumentEditor& e, PieceList list, std::vector<model::BackdropPiece> pieces) {
    if (list == PieceList::Hidden) e.set_hidden_backdrop(std::move(pieces));
    else e.set_deleted_backdrop(std::move(pieces));
}

class SetBackdropPiecesCommand final : public model::Command {
public:
    SetBackdropPiecesCommand(PieceList list, std::vector<model::BackdropPiece> next, std::vector<model::BackdropPiece> previous,
                             std::string label)
        : list_(list), next_(std::move(next)), previous_(std::move(previous)), label_(std::move(label)) {}
    void        apply(model::DocumentEditor& e) override { put_pieces(e, list_, next_); }
    void        revert(model::DocumentEditor& e) override { put_pieces(e, list_, previous_); }
    std::string label() const override { return label_; }
    CommandId   coalesce_key() const override { return CommandId{0}; }   // every click is its own undo step
    std::size_t approx_bytes() const override {
        return sizeof(*this) + (next_.size() + previous_.size()) * sizeof(model::BackdropPiece) + label_.size();
    }

private:
    PieceList                         list_;
    std::vector<model::BackdropPiece> next_;
    std::vector<model::BackdropPiece> previous_;
    std::string                       label_;
};

AuthoredCommand make_step(PieceList list, std::vector<model::BackdropPiece> next, std::vector<model::BackdropPiece> previous,
                          std::string label) {
    std::sort(next.begin(), next.end());
    next.erase(std::unique(next.begin(), next.end()), next.end());
    ByteWriter w;
    journal::write_backdrop_pieces(w, next);
    journal::write_backdrop_pieces(w, previous);
    w.str(label);
    AuthoredCommand out;
    out.entry.kind = std::string(list == PieceList::Hidden ? kSetHiddenBackdrop : kSetDeletedBackdrop);
    out.entry.payload = w.take();
    out.command = std::make_unique<SetBackdropPiecesCommand>(list, std::move(next), std::move(previous), std::move(label));
    return out;
}

AuthoredCommand read_pieces_step(PieceList list, ByteReader& r) {
    std::vector<model::BackdropPiece> next, previous;
    if (!journal::read_backdrop_pieces(r, next) || !journal::read_backdrop_pieces(r, previous)) return {};
    std::string label = r.str();
    if (!r.ok()) return {};
    return make_step(list, std::move(next), std::move(previous), std::move(label));
}

AuthoredCommand read_step(ByteReader& r, const model::Document*, bool*) { return read_pieces_step(PieceList::Hidden, r); }
AuthoredCommand read_deleted_step(ByteReader& r, const model::Document*, bool*) { return read_pieces_step(PieceList::Deleted, r); }

AuthoredCommand sample_step() { return make_step(PieceList::Hidden, {{2, 0}, {5, 384}}, {{2, 0}}, "Hide backdrop piece"); }
AuthoredCommand sample_deleted_step() { return make_step(PieceList::Deleted, {{3, 96}, {7, 0}}, {{7, 0}}, "Delete backdrop pieces"); }

class SetBackdropMaterialsCommand final : public model::Command {
public:
    SetBackdropMaterialsCommand(std::vector<model::BackdropMaterial> next, std::vector<model::BackdropMaterial> previous, std::string label)
        : next_(std::move(next)), previous_(std::move(previous)), label_(std::move(label)) {}
    void        apply(model::DocumentEditor& e) override { e.set_backdrop_materials(next_); }
    void        revert(model::DocumentEditor& e) override { e.set_backdrop_materials(previous_); }
    std::string label() const override { return label_; }
    CommandId   coalesce_key() const override { return CommandId{0}; }
    std::size_t approx_bytes() const override {
        return sizeof(*this) + (next_.size() + previous_.size()) * sizeof(model::BackdropMaterial) + label_.size();
    }

private:
    std::vector<model::BackdropMaterial> next_;
    std::vector<model::BackdropMaterial> previous_;
    std::string                          label_;
};

AuthoredCommand make_material_step(std::vector<model::BackdropMaterial> next, std::vector<model::BackdropMaterial> previous, std::string label) {
    std::stable_sort(next.begin(), next.end(), [](const model::BackdropMaterial& x, const model::BackdropMaterial& y) { return x.piece < y.piece; });
    for (std::size_t i = 1; i < next.size();) {
        if (next[i - 1].piece == next[i].piece) next.erase(next.begin() + static_cast<std::ptrdiff_t>(i - 1));
        else ++i;
    }
    ByteWriter w;
    journal::write_backdrop_materials(w, next);
    journal::write_backdrop_materials(w, previous);
    w.str(label);
    AuthoredCommand out;
    out.entry.kind = std::string(kSetBackdropMaterials);
    out.entry.payload = w.take();
    out.command = std::make_unique<SetBackdropMaterialsCommand>(std::move(next), std::move(previous), std::move(label));
    return out;
}

AuthoredCommand read_material_step(ByteReader& r, const model::Document*, bool*) {
    std::vector<model::BackdropMaterial> next, previous;
    if (!journal::read_backdrop_materials(r, next) || !journal::read_backdrop_materials(r, previous)) return {};
    std::string label = r.str();
    if (!r.ok()) return {};
    return make_material_step(std::move(next), std::move(previous), std::move(label));
}

AuthoredCommand sample_material_step() {
    return make_material_step({{{1, 0}, 0x1122334455667788ull, 0x0A0B0C0D0E0F1011ull, 3}}, {}, "Swap backdrop material");
}

struct BackdropState {
    model::BackdropSource                source;
    std::vector<model::BackdropPiece>    hidden;
    std::vector<model::BackdropMaterial> materials;
    std::vector<model::BackdropPiece>    deleted;
};

class SetBackdropSourceCommand final : public model::Command {
public:
    SetBackdropSourceCommand(BackdropState next, BackdropState previous, std::string label)
        : next_(std::move(next)), previous_(std::move(previous)), label_(std::move(label)) {}
    void        apply(model::DocumentEditor& e) override { put(e, next_); }
    void        revert(model::DocumentEditor& e) override { put(e, previous_); }
    std::string label() const override { return label_; }
    CommandId   coalesce_key() const override { return CommandId{0}; }
    std::size_t approx_bytes() const override { return sizeof(*this) + bytes(next_) + bytes(previous_) + label_.size(); }

private:
    static void put(model::DocumentEditor& e, const BackdropState& s) {
        e.set_backdrop_source(s.source);
        e.set_hidden_backdrop(s.hidden);
        e.set_backdrop_materials(s.materials);
        e.set_deleted_backdrop(s.deleted);
    }
    static std::size_t bytes(const BackdropState& s) {
        return s.source.level.size() + s.source.rows.size() * sizeof(model::BackdropSourceRow) + s.source.draws.size() * 20
               + (s.hidden.size() + s.deleted.size()) * sizeof(model::BackdropPiece)
               + s.materials.size() * sizeof(model::BackdropMaterial);
    }
    BackdropState next_;
    BackdropState previous_;
    std::string   label_;
};

AuthoredCommand make_source_step(BackdropState next, BackdropState previous, std::string label) {
    std::sort(next.hidden.begin(), next.hidden.end());
    next.hidden.erase(std::unique(next.hidden.begin(), next.hidden.end()), next.hidden.end());
    next.materials.clear();
    next.deleted.clear();
    ByteWriter w;
    journal::write_backdrop_source(w, next.source);
    journal::write_backdrop_pieces(w, next.hidden);
    journal::write_backdrop_source(w, previous.source);
    journal::write_backdrop_pieces(w, previous.hidden);
    journal::write_backdrop_materials(w, previous.materials);
    w.str(label);
    // BACKDEL1: trailing, so entries journaled before deletes existed still read.
    journal::write_backdrop_pieces(w, previous.deleted);
    AuthoredCommand out;
    out.entry.kind = std::string(kSetBackdropSource);
    out.entry.payload = w.take();
    out.command = std::make_unique<SetBackdropSourceCommand>(std::move(next), std::move(previous), std::move(label));
    return out;
}

AuthoredCommand read_source_step(ByteReader& r, const model::Document*, bool*) {
    BackdropState next, previous;
    if (!journal::read_backdrop_source(r, next.source) || !journal::read_backdrop_pieces(r, next.hidden)
        || !journal::read_backdrop_source(r, previous.source) || !journal::read_backdrop_pieces(r, previous.hidden)
        || !journal::read_backdrop_materials(r, previous.materials)) return {};
    std::string label = r.str();
    if (r.ok() && !r.exhausted() && !journal::read_backdrop_pieces(r, previous.deleted)) return {};
    if (!r.ok()) return {};
    return make_source_step(std::move(next), std::move(previous), std::move(label));
}

AuthoredCommand sample_source_step() {
    BackdropState next;
    next.source.level = "mpl_lobby_b2";
    next.source.mesh_rows = 2;
    next.source.rows = {{0x0A0B0C0D0E0F1011ull, 0x1122334455667788ull, 3}, {0x0A0B0C0D0E0F1011ull, 0x2233445566778899ull, 1}};
    next.source.draws = {{0, model::BackdropSource::kNoRow, model::BackdropSource::kNoRow, model::BackdropSource::kNoRow, model::BackdropSource::kNoRow},
                         {1, 0, model::BackdropSource::kNoRow, model::BackdropSource::kNoRow, model::BackdropSource::kNoRow}};
    next.hidden = {{1, 0}};
    BackdropState previous;
    previous.hidden = {{2, 0}};
    previous.materials = {{{1, 0}, 0x1122334455667788ull, 0x0A0B0C0D0E0F1011ull, 3}};
    previous.deleted = {{4, 0}};
    return make_source_step(std::move(next), std::move(previous), "Backdrop: mpl_lobby_b2");
}

}  // namespace

namespace journal {

void write_backdrop_source(ByteWriter& w, const model::BackdropSource& source) {
    w.str(source.level);
    w.u32v(source.mesh_rows);
    w.u32v(static_cast<u32>(source.rows.size()));
    for (const model::BackdropSourceRow& row : source.rows) {
        w.u64v(row.shaderset);
        w.u64v(row.material);
        w.u32v(row.element);
    }
    w.u32v(static_cast<u32>(source.draws.size()));
    for (const std::array<u32, 5>& draw : source.draws) {
        for (const u32 slot : draw) w.u32v(slot);
    }
}

// Refuses a draw slot past the rows, an own-backdrop source that carries rows, and a level name that can't be a file's.
bool read_backdrop_source(ByteReader& r, model::BackdropSource& source) {
    source = {};
    source.level = r.str();
    source.mesh_rows = r.u32v();
    const u32 rows = r.u32v();
    if (!r.plausible(rows, 20)) return false;
    source.rows.resize(rows);
    for (model::BackdropSourceRow& row : source.rows) {
        row.shaderset = r.u64v();
        row.material = r.u64v();
        row.element = r.u32v();
    }
    const u32 draws = r.u32v();
    if (!r.plausible(draws, 20)) return false;
    source.draws.resize(draws);
    for (std::array<u32, 5>& draw : source.draws) {
        for (u32& slot : draw) {
            slot = r.u32v();
            if (slot != model::BackdropSource::kNoRow && slot >= rows) return false;
        }
    }
    if (source.level.empty() ? source.mesh_rows != 0 || rows != 0 || draws != 0 : !is_plain_file_name(source.level)) return false;
    return r.ok();
}


void write_backdrop_pieces(ByteWriter& w, const std::vector<model::BackdropPiece>& pieces) {
    w.u32v(static_cast<u32>(pieces.size()));
    for (const model::BackdropPiece& p : pieces) {
        w.u32v(p.mesh_row);
        w.u32v(p.first_index);
    }
}

// Refuses a list that is not sorted and unique, the only form Document::hidden_backdrop holds.
bool read_backdrop_pieces(ByteReader& r, std::vector<model::BackdropPiece>& pieces) {
    const u32 count = r.u32v();
    if (!r.plausible(count, 8)) return false;
    pieces.clear();
    pieces.reserve(count);
    for (u32 i = 0; i < count; ++i) {
        model::BackdropPiece p;
        p.mesh_row = r.u32v();
        p.first_index = r.u32v();
        if (!pieces.empty() && !(pieces.back() < p)) return false;
        pieces.push_back(p);
    }
    return r.ok();
}

void write_backdrop_materials(ByteWriter& w, const std::vector<model::BackdropMaterial>& swaps) {
    w.u32v(static_cast<u32>(swaps.size()));
    for (const model::BackdropMaterial& m : swaps) {
        w.u32v(m.piece.mesh_row);
        w.u32v(m.piece.first_index);
        w.u64v(m.material);
        w.u64v(m.shaderset);
        w.u32v(m.element);
    }
}

// Refuses rows not sorted by a unique piece, the only form Document::backdrop_materials holds.
bool read_backdrop_materials(ByteReader& r, std::vector<model::BackdropMaterial>& swaps) {
    const u32 count = r.u32v();
    if (!r.plausible(count, 28)) return false;
    swaps.clear();
    swaps.reserve(count);
    for (u32 i = 0; i < count; ++i) {
        model::BackdropMaterial m;
        m.piece.mesh_row = r.u32v();
        m.piece.first_index = r.u32v();
        m.material = r.u64v();
        m.shaderset = r.u64v();
        m.element = r.u32v();
        if (!swaps.empty() && !(swaps.back().piece < m.piece)) return false;
        swaps.push_back(m);
    }
    return r.ok();
}

std::span<const Entry> backdrop_journal_entries() noexcept {
    static const std::array<Entry, 4> kEntries{{{kSetHiddenBackdrop, &read_step, &sample_step},
                                                {kSetBackdropMaterials, &read_material_step, &sample_material_step},
                                                {kSetBackdropSource, &read_source_step, &sample_source_step},
                                                {kSetDeletedBackdrop, &read_deleted_step, &sample_deleted_step}}};
    return kEntries;
}

}  // namespace journal

AuthoredCommand author_set_hidden_backdrop(const model::Document& doc, std::vector<model::BackdropPiece> next, std::string label) {
    return make_step(PieceList::Hidden, std::move(next), doc.hidden_backdrop, std::move(label));
}

AuthoredCommand author_set_deleted_backdrop(const model::Document& doc, std::vector<model::BackdropPiece> next, std::string label) {
    return make_step(PieceList::Deleted, std::move(next), doc.deleted_backdrop, std::move(label));
}

bool is_deleted(const model::Document& doc, model::BackdropPiece piece) {
    return std::ranges::binary_search(doc.deleted_backdrop, piece);
}

std::vector<model::BackdropPiece> undrawn_backdrop(const model::Document& doc) {
    std::vector<model::BackdropPiece> out;
    out.reserve(doc.hidden_backdrop.size() + doc.deleted_backdrop.size());
    std::ranges::set_union(doc.hidden_backdrop, doc.deleted_backdrop, std::back_inserter(out));
    return out;
}

AuthoredCommand author_set_backdrop_materials(const model::Document& doc, std::vector<model::BackdropMaterial> next, std::string label) {
    return make_material_step(std::move(next), doc.backdrop_materials, std::move(label));
}

AuthoredCommand author_set_backdrop_source(const model::Document& doc, model::BackdropSource next,
                                           std::vector<model::BackdropPiece> hidden, std::string label) {
    return make_source_step({std::move(next), std::move(hidden), {}, {}},
                            {doc.backdrop_source, doc.hidden_backdrop, doc.backdrop_materials, doc.deleted_backdrop}, std::move(label));
}

}  // namespace echo::persist
