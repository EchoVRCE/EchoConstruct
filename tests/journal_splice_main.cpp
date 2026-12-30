// journal_splice_tests: an actor-set command holds and journals a table edit as the runs that changed,
// and still undoes, redoes, re-hosts after a reopen and reads journals written with whole tables.
// No corpus: the tables are synthetic, shaped like a duplicate's (an appended pool, sorted rows
// inserted under a count, an untouched field).

#include <echo/codecs/emitters.hpp>
#include <echo/document-model/command_stack.hpp>
#include <echo/document-model/commands.hpp>
#include <echo/document-model/document.hpp>
#include <echo/persistence/project.hpp>
#include <echo/foundation/work_counters.hpp>

#include "../src/persistence/bytes.hpp"
#include "../src/persistence/edit_journal.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <span>
#include <string_view>
#include <random>
#include <string>
#include <vector>

using namespace echo;

namespace {

int g_failures = 0;

void check(bool ok, const std::string& what) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what.c_str());
    if (!ok) ++g_failures;
}

constexpr auto kTableName = static_cast<ResourceNameHash>(0x5e75b8ad6df6e215ull);
constexpr std::size_t kRowBytes = 48;

model::OpaqueBody body_of(std::vector<std::vector<u8>> fields) {
    model::OpaqueBody body;
    body.layout = codecs::kNoSpec;
    for (std::size_t i = 0; i < fields.size(); ++i)
        body.fields.push_back({static_cast<FieldId>(i), registry::ValueKind::U32, std::move(fields[i])});
    return body;
}

model::Document document_holding(const model::OpaqueBody& body) {
    model::Document doc;
    doc.resources.push_back({static_cast<ResourceId>(1), model::ResourceKind::Opaque, kTableName, body});
    return doc;
}

const model::OpaqueBody& table_in(const model::Document& doc) { return std::get<model::OpaqueBody>(doc.resources.front().body); }

model::BodyPatch patch_between(const model::OpaqueBody& before, const model::OpaqueBody& after) {
    model::BodyPatch patch;
    patch.kind = model::ResourceKind::Opaque;
    patch.name = kTableName;
    patch.before = before;
    patch.after = after;
    return patch;
}

persist::AuthoredCommand command_for(const model::Document&, model::BodyPatch patch) {
    std::vector<model::BodyPatch> bodies;
    bodies.push_back(std::move(patch));
    return persist::make_actor_set(model::ActorSetCommand::Direction::Insert, {}, {}, {}, std::move(bodies), "Duplicate");
}

bool same_fields(const model::OpaqueBody& a, const model::OpaqueBody& b) {
    return std::ranges::equal(a.fields, b.fields, [](const auto& x, const auto& y) { return x.id == y.id && x.bytes == y.bytes; });
}

std::vector<u8> random_bytes(std::mt19937& rng, std::size_t n) {
    std::vector<u8> out(n);
    for (u8& b : out) b = static_cast<u8>(rng());
    return out;
}

// Rows of kRowBytes under a u32 count, sorted by their first eight bytes.
std::vector<u8> rows_table(const std::vector<std::vector<u8>>& rows) {
    std::vector<u8> out(4);
    const u32 count = static_cast<u32>(rows.size());
    std::memcpy(out.data(), &count, 4);
    for (const auto& row : rows) out.insert(out.end(), row.begin(), row.end());
    return out;
}

std::vector<std::vector<u8>> sorted_rows(std::mt19937& rng, std::size_t n) {
    std::vector<std::vector<u8>> rows;
    for (std::size_t i = 0; i < n; ++i) rows.push_back(random_bytes(rng, kRowBytes));
    std::sort(rows.begin(), rows.end());
    return rows;
}

// Every random edit shape goes forward and back through the real command and editor.
void fuzz_splices() {
    std::mt19937 rng(20261023);
    int wrong = 0;
    for (int round = 0; round < 300; ++round) {
        std::vector<u8> from = random_bytes(rng, rng() % 6000);
        if (round % 3 == 0) std::fill(from.begin(), from.end(), u8{0});   // repeats defeat naive anchors
        std::vector<u8> to = from;
        const int edits = 1 + static_cast<int>(rng() % 6);
        for (int e = 0; e < edits; ++e) {
            const std::size_t at = to.empty() ? 0 : rng() % (to.size() + 1);
            const std::size_t length = rng() % 300;
            switch (rng() % 4) {
                case 3: {   // a block of rows moves elsewhere
                    const std::size_t end = std::min(to.size(), at + length);
                    std::vector<u8> moved(to.begin() + static_cast<std::ptrdiff_t>(at), to.begin() + static_cast<std::ptrdiff_t>(end));
                    to.erase(to.begin() + static_cast<std::ptrdiff_t>(at), to.begin() + static_cast<std::ptrdiff_t>(end));
                    const std::size_t to_at = to.empty() ? 0 : rng() % (to.size() + 1);
                    to.insert(to.begin() + static_cast<std::ptrdiff_t>(to_at), moved.begin(), moved.end());
                    break;
                }
                case 0: {
                    const std::vector<u8> inserted = random_bytes(rng, length);
                    to.insert(to.begin() + static_cast<std::ptrdiff_t>(at), inserted.begin(), inserted.end());
                    break;
                }
                case 1: to.erase(to.begin() + static_cast<std::ptrdiff_t>(at), to.begin() + static_cast<std::ptrdiff_t>(std::min(to.size(), at + length))); break;
                default:
                    for (std::size_t i = at; i < std::min(to.size(), at + length); ++i) to[i] = static_cast<u8>(rng());
            }
        }
        const model::OpaqueBody before = body_of({from, random_bytes(rng, 64)});
        model::OpaqueBody       after = before;
        after.fields[0].bytes = to;
        model::Document     doc = document_holding(before);
        model::CommandStack stack(doc);
        persist::AuthoredCommand made = command_for(doc, patch_between(before, after));
        stack.apply(std::move(made.command));
        const bool forward = same_fields(table_in(doc), after);
        stack.undo();
        const bool back = same_fields(table_in(doc), before);
        stack.redo();
        if (!forward || !back || !same_fields(table_in(doc), after) || !stack.diagnostics().empty()) ++wrong;
    }
    check(wrong == 0, "300 random edits (inserts, deletes, rewrites, moves, zero-filled repeats) apply, undo and redo exactly ("
                          + std::to_string(wrong) + " wrong)");
}

std::vector<u8> legacy_payload(const model::OpaqueBody& before, const model::OpaqueBody& after) {
    persist::ByteWriter w;
    w.u8v(0);   // Insert
    w.u64v(0);
    w.u64v(0);
    w.u32v(0);
    w.u32v(0);   // images
    w.u32v(0);   // field patches
    w.u32v(1);   // body patches
    w.u32v(static_cast<u32>(model::ResourceKind::Opaque));
    w.u64v(static_cast<u64>(kTableName));
    w.u8v(2);   // the whole `before` body
    w.str({});
    w.u32v(static_cast<u32>(before.fields.size()));
    for (const auto& f : before.fields) {
        w.u32v(static_cast<u32>(f.id));
        w.u8v(static_cast<u8>(f.kind));
        w.blob(f.bytes);
    }
    w.u8v(3);   // `after` as its changed fields, whole
    u32 changed = 0;
    for (std::size_t i = 0; i < after.fields.size(); ++i) changed += after.fields[i].bytes != before.fields[i].bytes;
    w.u32v(changed);
    for (std::size_t i = 0; i < after.fields.size(); ++i) {
        if (after.fields[i].bytes == before.fields[i].bytes) continue;
        w.u32v(static_cast<u32>(i));
        w.blob(after.fields[i].bytes);
    }
    w.str("Duplicate");
    return w.take();
}

void big_duplicate() {
    std::mt19937 rng(7);
    // A 4 MB pool the duplicate appends to, 20k sorted rows it inserts 600 into and reorders, and an
    // untouched 1 MB field.
    std::vector<std::vector<u8>> rows = sorted_rows(rng, 20'000);
    const model::OpaqueBody before = body_of({random_bytes(rng, 4u << 20), rows_table(rows), random_bytes(rng, 1u << 20)});
    model::OpaqueBody after = before;
    const std::vector<u8> appended = random_bytes(rng, 200'000);
    after.fields[0].bytes.insert(after.fields[0].bytes.end(), appended.begin(), appended.end());
    for (auto& row : sorted_rows(rng, 600)) rows.push_back(std::move(row));
    std::sort(rows.begin(), rows.end());
    std::rotate(rows.begin(), rows.begin() + 3000, rows.end());   // and a run of rows moves to the end
    after.fields[1].bytes = rows_table(rows);
    const std::size_t changed_bytes = appended.size() + 600 * kRowBytes;
    std::size_t whole = 0;
    for (const auto& f : before.fields) whole += f.bytes.size();

    model::Document     doc = document_holding(before);
    model::CommandStack stack(doc);
    persist::AuthoredCommand made = command_for(doc, patch_between(before, after));
    const persist::JournaledCommand entry = made.entry;
    std::printf("  payload %zu bytes for %zu changed bytes in a %zu-byte table; command holds ~%zu bytes\n", entry.payload.size(),
                changed_bytes, whole, made.command->approx_bytes());
    check(entry.payload.size() < changed_bytes + 64 * 1024, "the journal entry is the changed bytes, not the table");
    check(made.command->approx_bytes() < changed_bytes + 64 * 1024, "the live command holds the changed bytes, not two tables");
    const persist::JournaledCommand copy = entry;
    check(copy.payload.data() == entry.payload.data(), "copying an entry shares its payload instead of copying it");

    stack.apply(std::move(made.command));
    check(same_fields(table_in(doc), after), "apply turns the table into the edited one");
    stack.undo();
    check(same_fields(table_in(doc), before), "undo restores the table byte for byte");
    stack.redo();
    check(same_fields(table_in(doc), after) && stack.diagnostics().empty(), "redo reapplies it, with no diagnostics");

    Result<persist::AuthoredCommand> rebound = persist::rebind(entry);
    check(rebound.has_value() && rebound.value().entry.payload == entry.payload, "rebind(entry).entry == entry, byte for byte");

    // Reopen: the document is the saved post-edit state and the entry is pushed already applied.
    {
        model::Document     reopened = document_holding(after);
        model::CommandStack again(reopened);
        Result<persist::AuthoredCommand> hosted = persist::rebind_into(entry, reopened);
        check(hosted.has_value(), "the entry re-hosts into a reopened document");
        if (hosted.has_value()) {
            again.push_applied(std::move(hosted.value().command));
            again.undo();
            check(same_fields(table_in(reopened), before), "undo after reopen restores the table");
            again.redo();
            check(same_fields(table_in(reopened), after) && again.diagnostics().empty(), "redo after reopen reapplies it");
        }
    }

    // A journal written before this form holds both whole tables; it reads, compacts and undoes.
    {
        persist::JournaledCommand legacy;
        legacy.kind = entry.kind;
        legacy.payload = legacy_payload(before, after);
        model::Document     reopened = document_holding(after);
        model::CommandStack again(reopened);
        Result<persist::AuthoredCommand> hosted = persist::rebind_into(legacy, reopened);
        check(hosted.has_value(), "a whole-table journal entry still re-hosts");
        if (hosted.has_value()) {
            std::printf("  legacy entry %zu bytes re-encodes to %zu\n", legacy.payload.size(), hosted.value().entry.payload.size());
            check(hosted.value().entry.payload.size() < legacy.payload.size() / 10, "a whole-table entry re-encodes to the compact form");
            Result<persist::AuthoredCommand> round = persist::rebind(hosted.value().entry);
            check(round.has_value() && round.value().entry.payload == hosted.value().entry.payload, "the re-encoded entry is stable");
            again.push_applied(std::move(hosted.value().command));
            again.undo();
            check(same_fields(table_in(reopened), before), "undo of a whole-table entry restores the table");
            again.redo();
            check(same_fields(table_in(reopened), after) && again.diagnostics().empty(), "redo of a whole-table entry reapplies it");
        }
    }

    // A table that is not the one the edit was recorded on is refused and left alone.
    {
        model::OpaqueBody stale = after;
        stale.fields[1].bytes[4] ^= 0xFF;
        model::Document     reopened = document_holding(stale);
        model::CommandStack again(reopened);
        Result<persist::AuthoredCommand> hosted = persist::rebind_into(entry, reopened);
        if (hosted.has_value()) {
            again.push_applied(std::move(hosted.value().command));
            again.undo();
        }
        bool named = false;
        for (const Diagnostic& d : again.diagnostics()) named = named || d.code == "DM.EDIT.SPLICE_STALE";
        check(hosted.has_value() && named && same_fields(table_in(reopened), stale),
              "an edit replayed on a table it was not recorded on is refused by name and changes nothing");
    }
}

// A patch whose body changes shape keeps both bodies and still round-trips.
void shape_change() {
    const model::OpaqueBody before = body_of({std::vector<u8>(100, 1)});
    const model::OpaqueBody after = body_of({std::vector<u8>(100, 1), std::vector<u8>(10, 2)});
    model::Document     doc = document_holding(before);
    model::CommandStack stack(doc);
    persist::AuthoredCommand made = command_for(doc, patch_between(before, after));
    const persist::JournaledCommand entry = made.entry;
    stack.apply(std::move(made.command));
    const bool forward = same_fields(table_in(doc), after);
    stack.undo();
    Result<persist::AuthoredCommand> rebound = persist::rebind(entry);
    check(forward && same_fields(table_in(doc), before) && rebound.has_value() && rebound.value().entry.payload == entry.payload,
          "a body that gains a field keeps the whole-body form and round-trips");
}

bool has_code(std::span<const Diagnostic> diags, std::string_view code) {
    return std::ranges::any_of(diags, [&](const Diagnostic& d) { return d.code == code; });
}

std::vector<u8> filled(std::size_t n, u8 seed) {
    std::vector<u8> out(n);
    for (std::size_t i = 0; i < n; ++i) out[i] = static_cast<u8>(seed + i * 7);
    return out;
}

std::vector<u8> u32_rows(std::initializer_list<u32> words, std::size_t stride) {
    std::vector<u8> out(words.size() * stride, 0xEE);
    std::size_t     row = 0;
    for (const u32 w : words) std::memcpy(out.data() + stride * row++, &w, 4);
    return out;
}

model::OpaqueRawField raw(u32 id, std::vector<u8> bytes) { return {static_cast<FieldId>(id), registry::ValueKind::U32, std::move(bytes)}; }

model::BodyPatch native_patch() {
    model::BodyPatch p;
    p.kind = model::ResourceKind::Opaque;
    p.name = kTableName;
    p.native = true;
    return p;
}

// One hand-built patch with every §3.4 op kind, and the bodies it maps between.
struct NativeCase {
    model::OpaqueBody before, after;
    model::BodyPatch  patch;
};

NativeCase every_kind() {
    NativeCase c;
    const std::vector<u8> a = u32_rows({10, 2, 30, 4, 50, 60, 70, 3}, 8);
    const std::vector<u8> b = filled(100, 1), cc = filled(10, 2), d = filled(20, 3), e = filled(5, 4);
    const std::vector<u8> y = {9, 9, 9, 9, 9, 9}, x = {7, 7, 7};
    c.before.layout = codecs::kNoSpec;
    c.before.fields = {raw(0, a), raw(1, b), raw(2, cc), raw(3, d)};
    std::vector<u8> b2(b.begin(), b.begin() + 10);
    b2.insert(b2.end(), y.begin(), y.end());
    b2.insert(b2.end(), b.begin() + 12, b.begin() + 60);
    b2.insert(b2.end(), x.begin(), x.end());
    b2.insert(b2.end(), b.begin() + 70, b.end());
    c.after.layout = codecs::kNoSpec;
    c.after.fields = {raw(3, d), raw(0, u32_rows({10, 2u - 5u, 30, 4u - 5u, 50, 60, 70, 3u - 5u}, 8)), raw(9, e), raw(1, b2)};
    model::BodyPatch& p = c.patch = native_patch();
    p.field_ops = {{model::FieldOp::Kind::Insert, 1, 0, raw(9, e)},   // [0,9,1,2,3]
                   {model::FieldOp::Kind::Erase, 3, 0, raw(2, cc)},   // [0,9,1,3]
                   {model::FieldOp::Kind::Move, 3, 0, raw(3, {})}};   // [3,0,9,1]
    p.sizes_before = {{0, a.size()}, {1, b.size()}};
    p.adjusts = {{0, 0, 8, 8, {0b1000'1010ull}, -5}};   // rows 1, 3, 7, wrapping below zero
    p.field_splices = {{1, 60, std::vector<u8>(b.begin() + 60, b.begin() + 70), x},
                       {1, 10, std::vector<u8>(b.begin() + 10, b.begin() + 12), y}};
    p.row_notes = {{77, true}};
    return c;
}

void native_edits() {
    const NativeCase c = every_kind();
    model::Document     doc = document_holding(c.before);
    model::CommandStack stack(doc);
    stack.set_verify(true);
    persist::AuthoredCommand made = command_for(doc, c.patch);
    const persist::JournaledCommand entry = made.entry;
    stack.apply(std::move(made.command));
    check(same_fields(table_in(doc), c.after) && stack.diagnostics().empty(),
          "native apply: insert, erase, move, a wrapping adjust and two splices give the edited table");
    stack.undo();
    check(same_fields(table_in(doc), c.before) && stack.diagnostics().empty(), "native revert restores the table byte for byte");
    stack.redo();
    check(same_fields(table_in(doc), c.after) && stack.diagnostics().empty(), "native redo reapplies it");

    Result<persist::AuthoredCommand> rebound = persist::rebind(entry);
    check(rebound.has_value() && rebound.value().entry.payload == entry.payload && entry.payload.size() < 512,
          "tag 5: rebind(entry).entry == entry byte for byte, and the payload is the changed bytes");
    {
        model::Document     fresh = document_holding(c.before);
        model::CommandStack again(fresh);
        again.set_verify(true);
        Result<persist::AuthoredCommand> hosted = persist::rebind_into(entry, fresh);
        if (hosted.has_value()) again.apply(std::move(hosted.value().command));
        check(hosted.has_value() && same_fields(table_in(fresh), c.after) && again.diagnostics().empty(),
              "tag 5: the read-back patch applies to the same table");
    }

    model::OpaqueBody splice_stale = c.before;
    splice_stale.fields[1].bytes[65] ^= 0xFF;   // inside the first splice: field ops and the adjust already ran
    model::OpaqueBody size_stale = c.before;
    size_stale.fields[0].bytes.resize(60);       // the size check fails after the field ops
    for (const model::OpaqueBody* stale : {&splice_stale, &size_stale}) {
        model::Document     sdoc = document_holding(*stale);
        model::CommandStack sstack(sdoc);
        sstack.apply(command_for(sdoc, c.patch).command);
        check(has_code(sstack.diagnostics(), "DM.EDIT.SPLICE_STALE") && same_fields(table_in(sdoc), *stale),
              "a stale native patch refuses and leaves the table unchanged (earlier steps rolled back)");
    }
}

void tokens() {
    const NativeCase    c = every_kind();
    model::Document     doc = document_holding(c.before);
    model::CommandStack stack(doc);
    stack.set_verify(true);
    stack.apply(command_for(doc, c.patch).command);
    // One byte outside every splice, adjust and field-op range: field 0 (index 1 after the move), row 0,
    // byte 4, between two adjusted words.
    model::OpaqueBody outside = table_in(doc);
    outside.fields[1].bytes[4] ^= 0x5A;
    stack.editor().set_resource_body(doc.resources.front().id, outside);
    const bool undone = stack.undo();
    check(!undone && same_fields(table_in(doc), outside) && has_code(stack.diagnostics(), "DM.EDIT.HISTORY_STALE"),
          "an outside write refuses the native undo through its generation token, changing nothing");
}

class KeyedPatch final : public model::Command {
public:
    KeyedPatch(const model::Document& doc, model::BodyPatch patch) : doc_(doc), patch_(std::move(patch)) {}
    void        apply(model::DocumentEditor& e) override { model::write_body_patch(e, doc_, patch_, true); }
    void        revert(model::DocumentEditor& e) override { model::write_body_patch(e, doc_, patch_, false); }
    std::string label() const override { return "Keyed"; }
    CommandId   coalesce_key() const override { return CommandId{42}; }
    std::size_t approx_bytes() const override { return sizeof(*this); }

private:
    const model::Document& doc_;
    model::BodyPatch       patch_;
};

model::BodyPatch one_splice(u32 field, u64 size, u64 at, std::vector<u8> erased, std::vector<u8> inserted) {
    model::BodyPatch p = native_patch();
    p.sizes_before = {{field, size}};
    p.field_splices = {{field, at, std::move(erased), std::move(inserted)}};
    return p;
}

void group_atomicity() {
    const auto              second = static_cast<ResourceNameHash>(0x1234'5678'9abc'def0ull);
    const model::OpaqueBody table = body_of({filled(32, 1)});
    model::Document         doc;
    doc.resources.push_back({static_cast<ResourceId>(1), model::ResourceKind::Opaque, kTableName, table});
    doc.resources.push_back({static_cast<ResourceId>(2), model::ResourceKind::Opaque, second, table});
    model::CommandStack stack(doc);
    stack.set_verify(true);
    const std::vector<u8>& bytes = table.fields[0].bytes;
    for (const ResourceNameHash name : {kTableName, second}) {
        model::BodyPatch p = one_splice(0, 32, 4, std::vector<u8>(bytes.begin() + 4, bytes.begin() + 6), {8, 8});
        p.name = name;
        stack.apply(std::make_unique<KeyedPatch>(doc, std::move(p)));
    }
    const model::OpaqueBody second_after = std::get<model::OpaqueBody>(doc.resources[1].body);
    model::OpaqueBody       outside = std::get<model::OpaqueBody>(doc.resources[0].body);
    outside.fields[0].bytes[20] ^= 0x77;   // outside the splice, on the group's first command only
    stack.editor().set_resource_body(doc.resources[0].id, outside);
    const bool undone = stack.undo();
    check(!undone && stack.undo_depth() == 1 && same_fields(std::get<model::OpaqueBody>(doc.resources[1].body), second_after)
              && has_code(stack.diagnostics(), "DM.EDIT.HISTORY_STALE"),
          "a group with one broken token link refuses whole, before reverting any command");
}

// Two native edits on one table (field 1, then field 2), journaled, and the table after them.
struct TwoEdits {
    model::OpaqueBody         before, after;
    persist::JournaledCommand first, second;
};

TwoEdits two_edits() {
    TwoEdits t;
    t.before = body_of({filled(40, 1), filled(40, 2), filled(40, 3)});
    model::Document     doc = document_holding(t.before);
    model::CommandStack stack(doc);
    const std::vector<u8>& f1 = t.before.fields[1].bytes;
    const std::vector<u8>& f2 = t.before.fields[2].bytes;
    persist::AuthoredCommand a = command_for(doc, one_splice(1, 40, 8, std::vector<u8>(f1.begin() + 8, f1.begin() + 12), {1, 2, 3, 4, 5, 6}));
    t.first = a.entry;
    stack.apply(std::move(a.command));
    persist::AuthoredCommand b = command_for(doc, one_splice(2, 40, 0, std::vector<u8>(f2.begin(), f2.begin() + 2), {}));
    t.second = b.entry;
    stack.apply(std::move(b.command));
    t.after = table_in(doc);
    return t;
}

std::size_t push_all(model::CommandStack& stack, Result<std::vector<persist::BoundEntry>>& bound) {
    if (!bound.has_value()) return 0;
    for (persist::BoundEntry& e : bound.value()) {
        stack.seal();
        stack.push_applied(std::move(e.command));
    }
    return bound.value().size();
}

void open_sequence() {
    const TwoEdits                  t = two_edits();
    const persist::JournaledCommand base = persist::journal_base_entry(document_holding(t.after), std::vector{t.first, t.second});
    {
        model::Document     doc = document_holding(t.after);
        model::CommandStack stack(doc);
        stack.set_verify(true);
        persist::LoadedProject loaded;
        loaded.journal = {t.first, t.second, base};
        Result<std::vector<persist::BoundEntry>> bound = persist::bind_history(loaded, doc, stack, {});
        const std::size_t n = push_all(stack, bound);
        const bool undone = stack.undo() && stack.undo();
        const bool at_before = same_fields(table_in(doc), t.before);
        const bool redone = stack.redo() && stack.redo();
        check(n == 2 && undone && at_before && redone && same_fields(table_in(doc), t.after) && stack.diagnostics().empty(),
              "bind_history binds a native history whole, with tokens that undo and redo it exactly");
    }
    {
        model::Document     doc = document_holding(t.after);
        model::CommandStack stack(doc);
        persist::LoadedProject loaded;
        loaded.journal = {t.first, t.second, base};
        const auto repair = [&](model::DocumentEditor& editor) {
            model::OpaqueBody repaired = table_in(doc);
            repaired.fields[1].bytes[30] ^= 0x11;   // outside the first edit's splice
            editor.set_resource_body(doc.resources.front().id, repaired);
        };
        Result<std::vector<persist::BoundEntry>> bound = persist::bind_history(loaded, doc, stack, repair);
        const bool kept_newer = bound.has_value() && bound.value().size() == 1 && bound.value().front().entry.payload == t.second.payload;
        check(kept_newer && has_code(bound.diagnostics(), "PRJ.JOURNAL.BASE_CHANGED"),
              "section 9 cuts the edit whose field an open repair changed, and every older one");
    }
    {
        model::Document     doc = document_holding(t.after);
        model::CommandStack stack(doc);
        persist::LoadedProject loaded;
        loaded.journal = {t.first, t.second};
        Result<std::vector<persist::BoundEntry>> bound = persist::bind_history(loaded, doc, stack, {});
        check(bound.has_value() && bound.value().empty() && has_code(bound.diagnostics(), "PRJ.JOURNAL.BASE_MISSING"),
              "native history with no section 9 is cut whole");
    }
    {
        model::Document           doc = document_holding(t.after);
        model::CommandStack       stack(doc);
        persist::JournaledCommand unknown;
        unknown.kind = "NoSuchCommandKind";
        persist::LoadedProject loaded;
        loaded.journal = {t.first, unknown, t.second, base};
        Result<std::vector<persist::BoundEntry>> bound = persist::bind_history(loaded, doc, stack, {});
        const bool only_newer = bound.has_value() && bound.value().size() == 1 && bound.value().front().entry.payload == t.second.payload;
        check(only_newer && has_code(bound.diagnostics(), "PRJ.JOURNAL.HISTORY_DROPPED"),
              "a failed rebind drops itself and every older entry");
    }
    {
        const model::OpaqueBody before = body_of({filled(64, 5), filled(64, 6)});
        model::OpaqueBody       after = before;
        after.fields[1].bytes[3] ^= 0xFF;
        const model::Document live = document_holding(before);
        persist::AuthoredCommand made = command_for(live, patch_between(before, after));
        model::Document     doc = document_holding(after);
        model::CommandStack stack(doc);
        persist::LoadedProject loaded;
        loaded.journal = {made.entry};
        Result<std::vector<persist::BoundEntry>> bound = persist::bind_history(loaded, doc, stack, {});
        const std::size_t n = push_all(stack, bound);
        check(n == 1 && stack.undo() && same_fields(table_in(doc), before),
              "a legacy (tag 3/4) history binds and undoes through bind_history");
    }
}

}  // namespace

int main(int argc, char** argv) {
    for (int i = 1; i + 1 < argc; ++i)
        if (std::string_view(argv[i]) == "--mutant") perf::set_mutants(argv[i + 1]);
    fuzz_splices();
    big_duplicate();
    shape_change();
    native_edits();
    tokens();
    group_atomicity();
    open_sequence();
    std::printf("\n%s: %d failure(s)\n", g_failures == 0 ? "PASS" : "FAIL", g_failures);
    return g_failures == 0 ? 0 : 1;
}
