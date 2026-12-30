#pragma once
// The name a person reads for an id (FW-HEXFIX section 1.1, FWR-79/85/113). IdKind and NameHole are defined in
// echo_contracts.hpp, beside Diagnostic, the record that carries them.

#include <algorithm>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::foundation {

// A known name, else "unnamed <kind> #n" (FWR-79/85). Never hex, never decimal.
std::string id_name(u64 id, IdKind kind);
using IdNamer = std::string (*)(u64 id, IdKind kind);
void set_id_namer(IdNamer) noexcept;   // app_main, once, on the main thread (next to set_display_source)
IdNamer id_namer() noexcept;           // the installed namer; null when none is

// The deployed tables' name for `id` (symbol pool, level names, echo-symbols beside the exe), "~" when its spelling is
// unconfirmed. Display only; any thread; the tables load once, on the first call.
std::optional<std::string> deployed_game_name(u64 id);

class IdNameSource {   // immutable after construction; find() is thread-safe, a pure read, never numbers
public:
    virtual ~IdNameSource() = default;
    virtual std::optional<std::string_view> find(u64 id) const noexcept = 0;
    virtual bool unconfirmed(u64) const noexcept { return false; }   // "~<name>", the display_symbol rule
};

// A thread's namer by value. A launch takes it on the parent with ScopedIdNamer::current() and installs it as the
// first statement of each child job (run_on_workers): `ScopedIdNamer scope(names);`.
struct IdNamerSources {
    std::shared_ptr<const IdNameSource> document, game;
    bool names_nothing = false;
    // No source and no names-nothing mark: a launch that took no namer. Worker requests refuse it (FWR-140).
    bool empty() const noexcept { return !document && !game && !names_nothing; }
};

// The main thread names through set_id_namer, so it has no scope of its own. This provider gives it one: on the thread
// that installed it, ScopedIdNamer::current() with no scope installed returns provider(), a fresh snapshot each call
// (FWR-140). app_main installs it once, beside set_id_namer; an empty function removes it. It must not throw.
void set_main_thread_namer_sources(std::function<IdNamerSources()> provider);

class [[nodiscard]] ScopedIdNamer {   // first statement of every REACHES job body (rule W, 2.1)
public:
    ScopedIdNamer(std::shared_ptr<const IdNameSource> document,   // the launch snapshot (ids the doc holds)
                  std::shared_ptr<const IdNameSource> game) noexcept;   // ui::game_name_source (FWR-113)
    // An empty `taken` (IdNamerSources::empty) is a launch that took no namer: debug asserts, every build counts a miss.
    explicit ScopedIdNamer(IdNamerSources taken) noexcept;   // a child job's first statement
    [[nodiscard]] static ScopedIdNamer none() noexcept;   // "this job names nothing": any naming on it asserts and counts
    // On the thread that installed set_main_thread_namer_sources, with no scope installed: the provider's sources.
    [[nodiscard]] static IdNamerSources current() noexcept;   // this thread's sources, taken on the parent's thread
    ~ScopedIdNamer();
    ScopedIdNamer(const ScopedIdNamer&) = delete;
    ScopedIdNamer& operator=(const ScopedIdNamer&) = delete;

private:
    IdNamerSources outer_;   // the thread's sources before this scope; the destructor puts them back
};

u64 id_name_misses() noexcept;   // process-wide count of plain id_name calls answered without a name

class NamedText {   // text with names, built on any thread
public:
    NamedText& operator<<(std::string_view literal);
    NamedText& name(u64 id, IdKind kind);   // a found name, or, on a worker with no name, a hole at the current offset
    bool complete() const noexcept;          // no holes
    std::string take_complete() &&;          // holes left: debug assert, one miss each, and "unnamed <kind>" filled in
    // Hands the text to one field of a record: `text` is replaced, the holes of `field` already in `holes` are
    // dropped, and this text's holes are appended tagged with `field` (the record's Field numbering).
    void into(std::string& text, std::vector<NameHole>& holes, u8 field = 0) &&;

private:
    std::string           text_;
    std::vector<NameHole> holes_;
};

// Main thread only (asserts expect_naming_thread). It inserts id_name(id, kind) at each hole, back to front, and
// clears the holes. Every hole in `holes` indexes `text`; its field is not read.
void fill_names(std::string& text, std::vector<NameHole>& holes);
// The record form: Diagnostic and quest::ConversionEntry. name_hole_text(record, field), found by ADL beside each
// record type, is the text a hole with that field indexes. Holes are grouped by that text, not by field, so two fields
// that index one text fill in one back-to-front pass and no offset goes stale (FWR-116 m-R2-1).
template <class Record>
void fill_names(std::span<Record> records) {
    for (Record& record : records) {
        std::vector<NameHole>& holes = record.name_holes;
        while (!holes.empty()) {
            std::string& text  = name_hole_text(record, holes.front().field);
            const auto   other = std::stable_partition(holes.begin(), holes.end(), [&](const NameHole& h) {
                return &name_hole_text(record, h.field) == &text;
            });
            std::vector<NameHole> same_text(holes.begin(), other);
            holes.erase(holes.begin(), other);
            fill_names(text, same_text);
        }
    }
}
template <class Record>
void fill_names(std::vector<Record>& records) {   // a vector does not deduce Record for the span form
    fill_names(std::span<Record>(records));
}

// Worker order: (1) the document source, then (2) the game source; a hit gives the name ("~" prefix when
// unconfirmed). Neither: NamedText::name leaves a hole; a plain id_name() counts a miss, logs "ID_NAME.MISS <kind>"
// (no id) and returns "unnamed <kind>". On the namer's thread: the app namer. Never hex, and no number table is
// touched off-main. A worker never writes "unnamed <kind>" for an id that has a document or game name.

}  // namespace echo::foundation
