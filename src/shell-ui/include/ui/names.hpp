#pragma once

// Plaintext for a 64-bit hash.
//
// The engine ships a debug symbol pool — `<hash le64>"OlPrEfIx"<name>\0` — and `recon` has already
// extracted and verified it (8,062 entries, every one satisfying rad_hash(name) == stored hash).
// This is the consumer side of that: a hash -> name map the shell uses to show `ncaTransform`
// instead of `0xABFE651C8D260515`.
//
// ★ THE FILE IS EVIDENCE, NOT AUTHORITY. Every row is re-verified here with OUR rad_hash, and a row
//   that does not verify is dropped and counted. That makes a corrupted or hand-edited pool
//   incapable of putting a wrong name in front of the user, and it incidentally checks our
//   rad_hash against 8,062 independent samples every time the editor starts.
//
// It is a DISPLAY aid and nothing else. No decode, no export and no identity decision reads it: the
// export path may not even link it (layers.txt `!forbid ... symbol:registry::symbol_pool_lookup`),
// and a name that fails to resolve costs the reader an "unnamed <kind> #n", never a wrong byte.

#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::model { struct Document; struct Actor; }
namespace echo::foundation { class KeyText; }

namespace echo::ui {

class EditorSession;
class EditorController;

class NameTable {
public:
    Status load(const std::filesystem::path&);

    // ★ The engine's pool holds only the level names the engine itself shipped as symbols — 14 of
    //   the 32. The other 18 were RECOVERED by preimage (`recon/name_recovery`), and without them a
    //   level whose parent is one of the 18 cannot mint a parent token and therefore cannot be
    //   opened at all. This ADDS a `{hash: {"name": ...}}` roster to the same table, through the
    //   same rad_hash check, so a recovered name is admitted on exactly the evidence a shipped one
    //   is. The parse is deliberately loose because the VERIFICATION is exact: a mis-paired row
    //   cannot survive rad_hash(name) == hash.
    Status add_roster(const std::filesystem::path&);

    // The NameRecovery ledger (`names.json`: `{"names": {"0x…": {"name", "status", …}}}`). Only the
    // approved tiers, KNOWN and RECOVERED, are admitted; a CANDIDATE is hash-exact but not approved
    // and is skipped. Each admitted name passes the same rad_hash check, and never replaces a name
    // the engine's own pool already gave the hash (the pool keeps the shipped capitalisation).
    Status add_recovered(const std::filesystem::path&);

    // echo-symbols' community table (data/echo_symbols.tsv, CC0 1.0, tools/import_echo_symbols.py). It is the
    // lowest-priority source: lookup() consults it only for a hash none of the sources above name. Rows are
    // re-verified with rad_hash like every other source; a call replaces the previously added table.
    Status add_echo_symbols(const std::filesystem::path&);
    std::size_t from_echo_symbols() const noexcept { return fallback_.size(); }
    // The shown name is echo-symbols' and its verdict is UNCONFIRMED: the id is real, the spelling unproven.
    bool unconfirmed(u64 hash) const noexcept;

    // Empty when the hash is not in the pool. The returned view is valid until the next load().
    std::string_view lookup(u64 hash) const noexcept;
    bool             knows(u64 hash) const noexcept { return !lookup(hash).empty(); }
    // Every hash whose shown name starts with `prefix`, ordered by that name (the cosmetic pickers' item lists).
    std::vector<u64> with_prefix(std::string_view prefix) const;

    std::size_t entries()  const noexcept { return by_hash_.size(); }
    std::size_t rejected() const noexcept { return rejected_; }
    std::size_t from_roster() const noexcept { return from_roster_; }
    // A level the game ships is one the roster admitted. The symbol pool also holds words such as
    // "arena" and "Lobby", so knows() is no evidence that a name is a game level.
    bool             in_roster(u64 hash) const noexcept { return roster_.contains(hash); }
    std::vector<u64> roster_levels() const;   // sorted
    std::size_t from_recovered() const noexcept { return from_recovered_; }
    const std::filesystem::path& source() const noexcept { return source_; }

private:
    bool admit(u64 hash, std::string name, bool replace = true);

    struct FallbackName {
        u64  hash;
        u32  offset;   // into fallback_text_
        u32  length;
        bool unconfirmed;
    };
    const FallbackName* find_fallback(u64 hash) const noexcept;

    std::unordered_map<u64, std::string> by_hash_;
    std::filesystem::path                source_;
    std::size_t                          rejected_{};
    std::size_t                          from_roster_{};
    std::unordered_set<u64>              roster_;
    std::size_t                          from_recovered_{};
    std::string                          fallback_text_;
    std::vector<FallbackName>            fallback_;   // sorted by hash
};

// Naming (display_symbol, unnamed_symbol, user_text, user_label, number_unnamed) reads the live document
// and assigns numbers, so it is MAIN-THREAD ONLY, enforced by a debug assert. Worker code (an agent read, a job) is
// handed names made on the main thread, at snapshot build for example. resolve_unnamed() alone runs on any thread.

bool on_naming_thread() noexcept;

// "<name>" when the hash resolves ("~<name>" when the name is unconfirmed()), else unnamed_symbol(). Never hex: one
// rule, used everywhere a hash is shown, so the reader can always tell a recovered name from an unrecovered one.
std::string display_symbol(const NameTable&, u64 hash);

// The real name of a key a map authors itself (a cosmetic copy...), or empty when the key is not one of the namer's.
// The packet that mints such keys registers its namer.
using MapKeyNamer = std::string (*)(const model::Document&, u64 key);
struct MapKeyNamerRegistration { explicit MapKeyNamerRegistration(MapKeyNamer); };
// display_symbol for any key the open map may hold: the game's name, else a registered map-key namer's, else the
// object's own name in the document (an actor's), else unnamed_symbol(). Every key shown to the user or the agent
// goes through this, so the map's own keys never read as hex. A candidate name that itself holds an id token
// (has_id_token) is skipped, so a hex-shaped name never shows either.
std::string display_symbol(const NameTable&, const model::Document*, u64 hash);

// The display form of a hash no source names: "unnamed <kind> #<n>". A number is assigned
// once, the first time the hash needs one, appended to its table's file before it is shown (until a flush writes it,
// the hash shows as "unnamed <kind>" with no number), and never reused or
// shifted: deleting other objects renumbers nothing, a deleted object's number stays retired (a stale handle names the
// gone object, never another one), and neither an unsaved session nor a crash renumbers anything. The project's own
// objects (actor, component, resource) number in the project's table, <project>.unnamed. The game's ids (component
// type, reference, and "id" for a hash the document does not hold: materials, palette types, levels) number in ONE
// per-user table keyed by the id, in the app's per-user folder, so a game id has one number in every project and
// session. The kind is where the numbering walks saw the hash, else "id", looked up in O(1): a first display never
// walks the document. So the GUI, the agent's reads and handles, and the logs all use the same name. Without a
// document the open one (set_display_source) is used.
std::string unnamed_symbol(const NameTable&, u64 hash);
std::string unnamed_symbol(const NameTable&, const model::Document*, u64 hash);
// The same, with the kind given by the caller, so a stale id is named by its kind (FW-HEXFIX 1.1).
std::string unnamed_symbol(const NameTable&, const model::Document*, u64 hash, foundation::IdKind kind);
// A signing key the user gave no name: "unnamed signing key #<n>", numbered once in the per-user table and keyed by
// the key's id, as a game id is (FWR-102); "unnamed signing key" until a flush has written its number (FWR-97).
std::string unnamed_signing_key(u64 key_id);
// The hash behind an "unnamed <kind> #<n>" handle, the inverse of unnamed_symbol(). Empty when the text is not such
// a handle or the number was never assigned. It needs no document and is safe on any thread (an agent read holds a
// snapshot, not the document). Every agent id parser calls it before its own syntax (AI parity).
std::optional<u64> resolve_unnamed(std::string_view handle);

// Numbers, in the document's canonical order (actor nodeids; then each actor's components: system, instance name,
// Symbol64 field values; then resources), every hash that no name covers and that holds no number yet, and indexes the
// kind of every hash it sees. Numbers already held keep theirs. O(document): the controller calls it after a document
// replacement and a Reset.
void number_unnamed(const NameTable&, const model::Document&);
// The per-edit forms: one added or edited actor, O(actor); the resources, O(resources).
void number_unnamed(const NameTable&, const model::Actor&);
void number_unnamed_resources(const NameTable&, const model::Document&);

// The project's table. load replaces it with <project>.unnamed's (none for an empty path or a missing file) and
// appends each new number to that file from then on; it also reads the per-user table if that is not read yet, and
// returns its warnings too. follow loads only when `project` is not the project they were loaded for or saved to. save
// writes the project's numbers whole (it removes the file when there are none), for a first save or a new path, and
// they follow `project` from then on. A file that cannot be read or written is a Warning.
Status load_unnamed_numbers(const std::filesystem::path& project);
Status follow_project_numbers(const std::filesystem::path& project);
Status save_unnamed_numbers(const std::filesystem::path& project);
// Replaces the per-user table with `file`'s, in place of the app's, and appends to it from then on (the rows).
Status load_game_numbers(const std::filesystem::path& file);
// Forgets every number, the per-user table's too, and keeps new ones in memory only until a load (the rows).
void   clear_unnamed_numbers();
// Rises with every load or clear of the number tables above, never with a flush (a flush only writes what naming
// queued). A sliced naming pass restarts when it moves (OWNERFIX6 F3). Any thread.
u64    name_table_epoch() noexcept;
// The app's opt-in, before any naming: the per-user table is the file in the app's per-user folder. Without it that
// table has no file and lives in memory, so tests and tools never touch the user's table; the rows give it
// an isolated file with load_game_numbers().
void   use_user_game_numbers();
// Numbers the hashes queued since the last flush and writes them, one append per table; only then do they show with
// a number. The per-user table's lock is tried for a few ms and let go before this returns, so it is never held
// across frames; while another editor holds it the game ids stay unnumbered and the next flush tries again. The app
// calls it once every main-loop iteration, minimised or not.
void   flush_unnamed_numbers();
// Changes whenever a shown name may change with no document edit: a flush wrote pending numbers, or the
// numbers were loaded or cleared. A cache of shown names keys on it (the app's Shell::shown_revision()).
u64    naming_generation() noexcept;
void   shown_names_changed() noexcept;   // shown names come out different from now on

// The controller calls this on every structure edit, not on a transform: it ends the cached namer results.
void note_document_edited() noexcept;

namespace detail {
std::size_t document_walks() noexcept;   // walks of a whole document so far, for the fw_ux_2 rows
// Called in place of the debug assert when naming runs off the main thread (the fw_ux_2 rows); null restores it.
void set_off_thread_hook(void (*hook)(std::string_view call)) noexcept;
std::size_t number_file_writes() noexcept;   // appends and rewrites of a number table's file so far (R3-M2)
bool        game_numbers_in_user_folder();   // the per-user table would read and write the user's own file
// EditorSession's constructor and destructor. Without set_display_source, display_refs() is the oldest open session
// built on the main thread. When the host installed no namer, the first such session installs app_id_name and its
// namer sources, and the last one to close takes them out: a test, tool or agent host that opens a session names ids
// the way the app does, with nothing to remember.
void session_opened(const EditorSession&);
void session_closed(const EditorSession&) noexcept;
// EditorController's constructor: its session's document is labelled with its renames (document_editor).
void session_edited_by(const EditorSession&, const EditorController&);
}

// The open document and its name table, for code that draws without them in hand (the kit's sinks, the no-document
// display_symbol). Set once by the app; without it, the oldest open EditorSession's (detail::session_opened).
struct DisplayRefs {
    const NameTable*       names{};
    const model::Document* document{};
};
void        set_display_source(std::function<DisplayRefs()>);
DisplayRefs display_refs();

// The editor whose session holds `doc`, for the user's renames and the validation mode the Hierarchy labels it
// with. Its renames are read only on the thread that built it: elsewhere `editor` is null and `edited` stays true.
struct DocumentEditor {
    const EditorController* editor{};
    bool                    edited{};
};
DocumentEditor document_editor(const model::Document&);

class UserText;
// Text from a carrier (Diagnostic, Status, Result, what(), op results) as the user may see it: each id token becomes
// display_symbol's real name. Bounded by non-alphanumerics, a token is 0x + 1-16 hex digits, or bare 8-16 hex digits
// with at least one a-f letter, or exactly 16 bare hex digits. Glued to other characters (FWR-145), 0x + 8 or more
// hex digits is a token wherever it sits and ends at the first non-hex character (`0x...ULL`), and so is any bare run
// of 16 or more digits. A run too long for one u64 shows each 16-digit window the namer knows, and only when none is
// known splits by position into 16-digit keys (FWR-146); no hex is drawn. Everything else is unchanged.
// O(n) in one pass, no regex. The whole text is scanned, "##" included: a text sink draws all it is given.
// A label ImGui hashes into an id goes through user_label() instead.
UserText user_text(std::string_view text, const NameTable&, const model::Document* = nullptr);
// The same gate for a C string. It borrows `text` when it holds no token, so `text` must outlive the result.
UserText user_text(const char* text, const NameTable&, const model::Document* = nullptr);
// True when user_text() would change `text`.
bool has_id_token(std::string_view text) noexcept;
// user_text() of a text with no id token, which names nothing and so runs on any thread; empty for a text with one.
std::optional<UserText> token_free_text(std::string_view text);
// user_text() against the open document and its table (display_refs), for runtime text a kit slot draws. A null C
// string stays null, the slot's "no text". A C string with no token is borrowed, as by user_text().
UserText shown_text(std::string_view text);
UserText shown_text(const char* text);
// The ONE display path of a KeyText (FW-HEXFIX F6): each key part is id_name(value, kind), and each text part goes
// through user_text, so residue in a text form is renamed too. Never hex.
std::string shown_key_text(const foundation::KeyText&, const NameTable&, const model::Document* = nullptr);

// Text cleared for display: the output of user_text(), or a string literal the author wrote. Nothing else converts to
// it, so a kit sink that takes UserText cannot be handed raw carrier text, and a runtime buffer is a compile error.
class UserText {
public:
    // MSVC 14.38 rejects a consteval constructor called inside a lambda (C7595), so a literal converts through a
    // constexpr one, and the deleted overload below keeps a writable buffer, which is runtime text, out.
    template <std::size_t N>
    constexpr UserText(const char (&literal)[N]) noexcept : borrowed_(literal) {}   // NOLINT(google-explicit-constructor)
    template <std::size_t N>
    UserText(char (&buffer)[N]) = delete;
    // No text: a kit slot left empty, such as a button's disabled reason. c_str() is then null.
    constexpr UserText(std::nullptr_t) noexcept : null_(true) {}   // NOLINT(google-explicit-constructor)

    bool             is_null() const noexcept { return null_; }
    const char*      c_str() const noexcept { return null_ ? nullptr : borrowed_ != nullptr ? borrowed_ : owned_.c_str(); }
    std::string_view view() const noexcept {
        if (null_) return {};
        return borrowed_ != nullptr ? std::string_view(borrowed_) : std::string_view(owned_);
    }
    std::string      str() const { return std::string(view()); }
    bool             empty() const noexcept { return view().empty(); }
    operator std::string_view() const noexcept { return view(); }   // NOLINT(google-explicit-constructor)
    operator std::string() const { return str(); }                  // NOLINT(google-explicit-constructor)

private:
    struct Borrow {};
    explicit UserText(std::string text) noexcept : owned_(std::move(text)) {}
    UserText(Borrow, const char* text) noexcept : borrowed_(text) {}
    friend UserText user_text(std::string_view, const NameTable&, const model::Document*);
    friend UserText user_text(const char*, const NameTable&, const model::Document*);
    friend std::optional<UserText> token_free_text(std::string_view);

    const char* borrowed_{};
    std::string owned_;
    bool        null_ = false;
};

class UserLabel;
// The label for an ImGui widget that hashes its label into the widget's id. The drawn part (before the first "##")
// passes user_text(); the rest is the id, which ImGui never draws. imgui() is what to pass to the widget: the
// caller's label when its drawn part holds no token, else the gated part, "###" and the caller's label, so the
// widget keeps one id. The caller's label must outlive the result.
UserLabel user_label(const char* label, const NameTable&, const model::Document* = nullptr);

// Made only by user_label(), so a kit label sink cannot be handed a label whose drawn part skipped the gate.
class UserLabel {
public:
    const char*      imgui() const noexcept { return borrowed_ != nullptr ? borrowed_ : owned_.c_str(); }
    std::string_view shown() const noexcept { return std::string_view(imgui(), shown_size_); }

private:
    struct Borrow {};
    UserLabel(std::string text, std::size_t shown_size) noexcept : owned_(std::move(text)), shown_size_(shown_size) {}
    UserLabel(Borrow, const char* text, std::size_t shown_size) noexcept : borrowed_(text), shown_size_(shown_size) {}
    friend UserLabel user_label(const char*, const NameTable&, const model::Document*);

    const char* borrowed_{};
    std::string owned_;
    std::size_t shown_size_{};
};

}  // namespace echo::ui
