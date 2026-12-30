#include <echo/foundation/id_name.hpp>
#include <echo/foundation/document_names.hpp>
#include <echo/foundation/scoped_key_names.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <charconv>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <shared_mutex>
#include <thread>
#include <unordered_map>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace echo::foundation {

namespace {

bool is_alnum(char c) noexcept { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
bool is_hex(char c) noexcept { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }

// ui::has_id_token's rule for a bounded token: 0x and hex digits, or 8+ hex digits with a letter, or exactly 16.
bool reads_as_id(std::string_view name) noexcept {
    for (std::size_t at = 0; at < name.size();) {
        if (!is_alnum(name[at])) {
            ++at;
            continue;
        }
        std::size_t end = at;
        while (end < name.size() && is_alnum(name[end])) ++end;
        const std::string_view token = name.substr(at, end - at);
        at = end;
        const bool prefixed = token.size() > 2 && token[0] == '0' && (token[1] == 'x' || token[1] == 'X');
        const std::string_view digits = prefixed ? token.substr(2) : token;
        if (!std::ranges::all_of(digits, is_hex)) continue;
        const bool has_letter = std::ranges::any_of(digits, [](char c) { return c > '9'; });
        if (prefixed || (digits.size() >= 8 && (has_letter || digits.size() == 16))) return true;
    }
    return false;
}

std::optional<u64> parse_id(std::string_view text) noexcept {   // "0x" and exactly 16 hex digits
    u64 id = 0;
    if (text.size() != 18 || text[0] != '0' || (text[1] != 'x' && text[1] != 'X')) return std::nullopt;
    if (std::from_chars(text.data() + 2, text.data() + 18, id, 16).ptr != text.data() + 18) return std::nullopt;
    return id;
}

// A name a person may read for `id`: it hashes back to the id, and it is neither a handle nor an id token.
bool showable(u64 id, std::string_view name) {
    return !name.empty() && static_cast<u64>(rad_hash(name)) == id && !name.starts_with("unnamed ") && !reads_as_id(name);
}

std::filesystem::path exe_dir() {
    std::wstring path(32768, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (length == 0 || length >= path.size()) return {};
    path.resize(length);
    return std::filesystem::path(path).parent_path();
}

// The game's names from the tables the build deploys beside every exe, the ones ui::NameTable loads: the engine's
// symbol pool, the approved level names, then echo-symbols (lowest, "~" when its spelling is unconfirmed). Read once,
// on the first id that no scope and no namer names, so a test, CLI tool, worker or agent host names every game id
// with nothing to install. A row shows only when rad_hash(name) reproduces its id. Display only: no key or saved byte
// reads it (FWR-172).
class DeployedGameNames final : public IdNameSource {
public:
    DeployedGameNames() {
        const std::filesystem::path dir = exe_dir();
        if (dir.empty()) return;
        read_rows(dir / "symbol_pool.txt", 0);
        read_levels(dir / "level_names.json");
        read_rows(dir / "echo_symbols.tsv", 2);
        // By id, then by source rank: the first row of an id is the one shown.
        std::ranges::sort(rows_, [](const Row& a, const Row& b) { return a.id != b.id ? a.id < b.id : a.rank < b.rank; });
        rows_.erase(std::unique(rows_.begin(), rows_.end(), [](const Row& a, const Row& b) { return a.id == b.id; }),
                    rows_.end());
        rows_.shrink_to_fit();
    }

    std::optional<std::string_view> find(u64 id) const noexcept override {
        const Row* row = row_of(id);
        if (row == nullptr) return std::nullopt;
        return std::string_view(text_).substr(row->at, row->size);
    }
    bool unconfirmed(u64 id) const noexcept override {
        const Row* row = row_of(id);
        return row != nullptr && row->unconfirmed;
    }

private:
    struct Row {
        u64  id;
        u32  at;
        u32  size;
        u8   rank;
        bool unconfirmed;
    };

    const Row* row_of(u64 id) const noexcept {
        const auto it = std::ranges::lower_bound(rows_, id, {}, &Row::id);
        return it != rows_.end() && it->id == id ? &*it : nullptr;
    }

    std::size_t append_file(const std::filesystem::path& path) {
        const std::size_t start = text_.size();
        std::ifstream in(path, std::ios::binary);
        if (in) text_.append(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        return start;
    }

    void admit(u64 id, std::size_t at, std::string_view name, u8 rank, bool unconfirmed) {
        if (!showable(id, name)) return;
        rows_.push_back({id, static_cast<u32>(at), static_cast<u32>(name.size()), rank, unconfirmed});
    }

    // "0x<16 hex>\t<name>" (symbol pool) or "0x<16 hex>\t<name>\t<flag>" (echo-symbols, flag "~" = unconfirmed).
    void read_rows(const std::filesystem::path& path, u8 rank) {
        std::size_t line_start = append_file(path);
        while (line_start < text_.size()) {
            std::size_t line_end = text_.find('\n', line_start);
            if (line_end == std::string::npos) line_end = text_.size();
            std::string_view line = std::string_view(text_).substr(line_start, line_end - line_start);
            const std::size_t at = line_start;
            line_start = line_end + 1;
            if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
            const std::size_t name_tab = line.find('\t');
            if (name_tab == std::string_view::npos) continue;
            const std::optional<u64> id = parse_id(line.substr(0, name_tab));
            if (!id) continue;
            const std::size_t flag_tab = line.find('\t', name_tab + 1);
            const std::string_view name = line.substr(name_tab + 1, flag_tab == std::string_view::npos ? std::string_view::npos
                                                                                                          : flag_tab - name_tab - 1);
            const bool unconfirmed = flag_tab != std::string_view::npos && line.substr(flag_tab + 1) == "~";
            admit(*id, at + name_tab + 1, name, rank, unconfirmed);
        }
    }

    // level_names.json: "levels": {"0x<16 hex>": {"name": "...", "status": "KNOWN" | "RECOVERED" | ...}}. A loose
    // read, as NameTable::add_recovered's is, because rad_hash makes the admission exact.
    void read_levels(const std::filesystem::path& path) {
        const std::size_t start = append_file(path);
        const std::string_view text = std::string_view(text_).substr(start);
        const auto string_after = [&](std::size_t from, std::size_t end, std::string_view field) -> std::optional<std::size_t> {
            const std::size_t key = text.find(field, from);
            if (key >= end) return std::nullopt;
            const std::size_t open = text.find('"', text.find(':', key + field.size()));
            if (open >= end) return std::nullopt;
            return open + 1;
        };
        for (std::size_t key = text.find("\"0x"); key != std::string_view::npos; key = text.find("\"0x", key + 1)) {
            const std::optional<u64> id = parse_id(text.substr(key + 1, 18));
            if (!id || text.substr(key + 19, 1) != "\"") continue;
            const std::size_t end = std::min(text.find('}', key), text.size());
            const std::optional<std::size_t> name_at   = string_after(key, end, "\"name\"");
            const std::optional<std::size_t> status_at = string_after(key, end, "\"status\"");
            if (!name_at || !status_at) continue;
            const std::string_view name   = text.substr(*name_at, text.find('"', *name_at) - *name_at);
            const std::string_view status = text.substr(*status_at, text.find('"', *status_at) - *status_at);
            if (status == "KNOWN" || status == "RECOVERED") admit(*id, start + *name_at, name, 1, false);
        }
    }

    std::string      text_;
    std::vector<Row> rows_;   // sorted by id, one per id
};

// Built on first use, so a host that never misses a name never reads the tables; immutable after construction.
const std::shared_ptr<const IdNameSource>& deployed_game_names() {
    static const std::shared_ptr<const IdNameSource> names = std::make_shared<const DeployedGameNames>();
    return names;
}

std::atomic<std::optional<std::string> (*)(u64)>                 g_live_document_name{nullptr};
std::atomic<std::vector<std::pair<u64, std::string>> (*)()>       g_document_name_rows{nullptr};

// A launch's copy of its thread's document names. Rows keep the provider's order for an id held twice.
class DocumentNameSnapshot final : public IdNameSource {
public:
    explicit DocumentNameSnapshot(std::vector<std::pair<u64, std::string>> rows) : rows_(std::move(rows)) {
        std::erase_if(rows_, [](const std::pair<u64, std::string>& row) { return !showable(row.first, row.second); });
        std::ranges::stable_sort(rows_, {}, &std::pair<u64, std::string>::first);
    }
    std::optional<std::string_view> find(u64 id) const noexcept override {
        const auto it = std::ranges::lower_bound(rows_, id, {}, &std::pair<u64, std::string>::first);
        if (it == rows_.end() || it->first != id) return std::nullopt;
        return std::string_view(it->second);
    }

private:
    std::vector<std::pair<u64, std::string>> rows_;
};

std::optional<std::string> live_document_name(u64 id) {
    const auto live = g_live_document_name.load(std::memory_order_acquire);
    if (live == nullptr) return std::nullopt;
    std::optional<std::string> name = live(id);
    if (!name || !showable(id, *name)) return std::nullopt;
    return name;
}

// Grows only: a map has a few hundred scripts and resources, and a removed graph's key still names its script row.
class ScopedKeyNames {
public:
    void note(u64 id, std::string_view local_name) {
        {
            const std::shared_lock read(lock_);
            if (names_.contains(id)) return;
        }
        const std::unique_lock write(lock_);
        names_.try_emplace(id, local_name);
    }
    std::optional<std::string> find(u64 id) const {
        const std::shared_lock read(lock_);
        const auto it = names_.find(id);
        if (it == names_.end()) return std::nullopt;
        return it->second;
    }

private:
    mutable std::shared_mutex            lock_;
    std::unordered_map<u64, std::string> names_;
};

// Never destroyed: keys are minted during static teardown too.
ScopedKeyNames& scoped_key_names() {
    static ScopedKeyNames* names = new ScopedKeyNames;
    return *names;
}

std::shared_ptr<const IdNameSource> document_name_snapshot() {
    const auto rows = g_document_name_rows.load(std::memory_order_acquire);
    if (rows == nullptr) return nullptr;
    std::vector<std::pair<u64, std::string>> taken = rows();
    if (taken.empty()) return nullptr;
    return std::make_shared<const DocumentNameSnapshot>(std::move(taken));
}

constexpr std::array<std::string_view, 20> kKindWords{"object", "actor",  "model", "material", "texture", "mesh",
                                                      "event",  "graph",  "script", "level",   "layer",   "asset",
                                                      "shaderset", "element", "pin", "sound",  "prefab",  "kit",
                                                      "field",  "rule"};
static_assert(kKindWords.size() == static_cast<std::size_t>(IdKind::Rule) + 1, "one word per IdKind");

std::string_view kind_word(IdKind kind) noexcept {
    const auto at = static_cast<std::size_t>(kind);
    return at < kKindWords.size() ? kKindWords[at] : std::string_view("id");
}

std::atomic<IdNamer>         g_namer{nullptr};
std::atomic<std::thread::id> g_namer_thread{};
std::atomic<u64>             g_misses{0};

// "Installed" is any source or the names-nothing mark: a thread with none of them has no scope.
thread_local IdNamerSources t_sources;

// Only the installing thread reads main_sources(); the others compare thread ids and never touch it. A function
// static, because an EditorSession built during another file's static initialisation installs it (ui::names).
std::function<IdNamerSources()>& main_sources() {
    static std::function<IdNamerSources()> provider;
    return provider;
}
std::atomic<std::thread::id>    g_main_sources_thread{};

bool scoped(const IdNamerSources& s) noexcept { return s.document || s.game || s.names_nothing; }

bool on_namer_thread() noexcept {
    return g_namer.load(std::memory_order_acquire) != nullptr && std::this_thread::get_id() == g_namer_thread.load();
}

std::string unnamed(IdKind kind) { return "unnamed " + std::string(kind_word(kind)); }

std::string missed(IdKind kind) {
    g_misses.fetch_add(1, std::memory_order_relaxed);
    std::fprintf(stderr, "ID_NAME.MISS %.*s\n", static_cast<int>(kind_word(kind).size()), kind_word(kind).data());
    return unnamed(kind);
}

std::optional<std::string> from_source(const std::shared_ptr<const IdNameSource>& source, u64 id) {
    if (!source) return std::nullopt;
    const std::optional<std::string_view> name = source->find(id);
    if (!name || name->empty()) return std::nullopt;
    return source->unconfirmed(id) ? "~" + std::string(*name) : std::string(*name);
}

std::optional<std::string> from_sources(const IdNamerSources& s, u64 id) {
    if (std::optional<std::string> name = from_source(s.document, id)) return name;
    if (std::optional<std::string> name = map_scoped_name(id)) return name;
    if (std::optional<std::string> name = from_source(s.game, id)) return name;
    // A session worker's game source is its NameTable, which only the app fills from echo_symbols.
    return from_source(deployed_game_names(), id);
}

// A job that declared it names nothing, or a worker that never installed a namer: both are defects the debug
// build stops on and every build counts.
std::string named_without_namer(IdKind kind) {
    assert(false && "naming on a thread with no namer (ScopedIdNamer, FW-HEXFIX rule W)");
    return missed(kind);
}

void expect_namer_thread() {
    assert((g_namer.load() == nullptr || on_namer_thread()) && "fill_names is main-thread only (FWR-85)");
}

}  // namespace

void set_id_namer(IdNamer namer) noexcept {
    g_namer_thread.store(std::this_thread::get_id());
    g_namer.store(namer, std::memory_order_release);
}

IdNamer id_namer() noexcept { return g_namer.load(std::memory_order_acquire); }

void set_document_name_provider(DocumentNameProvider provider) noexcept {
    g_document_name_rows.store(provider.snapshot, std::memory_order_release);
    g_live_document_name.store(provider.live, std::memory_order_release);
}

static ScopedKeyNames& scoped_key_locals() {
    static ScopedKeyNames* locals = new ScopedKeyNames;
    return *locals;
}

void note_map_scoped_name(u64 id, std::string_view local_name) {
    if (local_name.empty()) return;
    scoped_key_locals().note(id, local_name);
    if (local_name.starts_with("unnamed ") || reads_as_id(local_name)) return;
    scoped_key_names().note(id, local_name);
}

std::optional<std::string> map_scoped_name(u64 id) { return scoped_key_names().find(id); }

std::optional<std::string> map_scoped_local_name(u64 id) { return scoped_key_locals().find(id); }

std::optional<std::string> deployed_game_name(u64 id) { return from_source(deployed_game_names(), id); }

std::string id_name(u64 id, IdKind kind) {
    const IdNamerSources& s = t_sources;
    if (s.names_nothing) return named_without_namer(kind);
    if (scoped(s))
        if (std::optional<std::string> name = from_sources(s, id)) return std::move(*name);
    if (on_namer_thread()) return g_namer.load(std::memory_order_acquire)(id, kind);
    if (scoped(s)) return missed(kind);
    if (g_namer.load(std::memory_order_acquire) != nullptr) return named_without_namer(kind);
    if (std::optional<std::string> name = live_document_name(id)) return std::move(*name);
    if (std::optional<std::string> name = map_scoped_name(id)) return std::move(*name);
    if (std::optional<std::string> name = from_source(deployed_game_names(), id)) return std::move(*name);
    return missed(kind);
}

ScopedIdNamer::ScopedIdNamer(std::shared_ptr<const IdNameSource> document, std::shared_ptr<const IdNameSource> game) noexcept
    : ScopedIdNamer(IdNamerSources{std::move(document), std::move(game), false}) {}

void set_main_thread_namer_sources(std::function<IdNamerSources()> provider) {
    g_main_sources_thread.store(std::thread::id{});
    main_sources() = std::move(provider);
    if (main_sources()) g_main_sources_thread.store(std::this_thread::get_id());
}

ScopedIdNamer::ScopedIdNamer(IdNamerSources taken) noexcept : outer_(std::move(t_sources)) {
    if (taken.empty()) {
        assert(false && "a job installed an empty namer: its launch took no sources (FWR-140)");
        g_misses.fetch_add(1, std::memory_order_relaxed);
        std::fprintf(stderr, "ID_NAME.EMPTY_NAMER\n");
    }
    t_sources = std::move(taken);
}

ScopedIdNamer ScopedIdNamer::none() noexcept { return ScopedIdNamer(IdNamerSources{nullptr, nullptr, true}); }

IdNamerSources ScopedIdNamer::current() noexcept {
    if (scoped(t_sources)) return t_sources;
    if (g_main_sources_thread.load() == std::this_thread::get_id()) return main_sources()();
    // A host with no namer launches its jobs with its documents' names and the game's, so a worker names what
    // this thread names.
    if (g_namer.load(std::memory_order_acquire) == nullptr) return {document_name_snapshot(), deployed_game_names(), false};
    return t_sources;
}

ScopedIdNamer::~ScopedIdNamer() { t_sources = std::move(outer_); }

u64 id_name_misses() noexcept { return g_misses.load(std::memory_order_relaxed); }

NamedText& NamedText::operator<<(std::string_view literal) {
    text_.append(literal);
    return *this;
}

NamedText& NamedText::name(u64 id, IdKind kind) {
    const IdNamerSources& s = t_sources;
    if (s.names_nothing) {
        text_ += named_without_namer(kind);
        return *this;
    }
    if (scoped(s))
        if (std::optional<std::string> found = from_sources(s, id)) {
            text_ += *found;
            return *this;
        }
    if (on_namer_thread()) {
        text_ += g_namer.load(std::memory_order_acquire)(id, kind);
        return *this;
    }
    if (!scoped(s)) {
        // A worker naming outside any scope is a defect; it still carries the id back so the main thread can name it.
        if (g_namer.load(std::memory_order_acquire) != nullptr) (void)named_without_namer(kind);
        else {
            std::optional<std::string> found = live_document_name(id);
            if (!found) found = map_scoped_name(id);
            if (!found) found = from_source(deployed_game_names(), id);
            if (found) {
                text_ += *found;
                return *this;
            }
        }
    }
    holes_.push_back(NameHole{static_cast<u32>(text_.size()), id, kind});
    return *this;
}

bool NamedText::complete() const noexcept { return holes_.empty(); }

std::string NamedText::take_complete() && {
    assert(holes_.empty() && "take_complete with holes left: hand the text to a record with into()");
    for (auto it = holes_.rbegin(); it != holes_.rend(); ++it)
        text_.insert(std::min<std::size_t>(it->at, text_.size()), missed(it->kind));
    holes_.clear();
    return std::move(text_);
}

void NamedText::into(std::string& text, std::vector<NameHole>& holes, u8 field) && {
    text = std::move(text_);
    std::erase_if(holes, [field](const NameHole& h) { return h.field == field; });
    for (NameHole& hole : holes_) {
        hole.field = field;
        holes.push_back(hole);
    }
    holes_.clear();
}

void fill_names(std::string& text, std::vector<NameHole>& holes) {
    expect_namer_thread();
    // Back to front keeps every earlier offset valid. Holes at one offset keep their order: the later one is
    // inserted first, so it ends up after.
    std::stable_sort(holes.begin(), holes.end(), [](const NameHole& a, const NameHole& b) { return a.at < b.at; });
    for (auto it = holes.rbegin(); it != holes.rend(); ++it) {
        assert(it->at <= text.size() && "a name hole past the end of its text");
        text.insert(std::min<std::size_t>(it->at, text.size()), id_name(it->id, it->kind));
    }
    holes.clear();
}

namespace {

// Holes are grouped by the text they index, so a field number the record lacks (which reads as field 0) fills in
// the same pass as field 0 itself and no offset goes stale (FWR-116 m-R2-1).
template <class Record>
void fill_record(Record& record) {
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

}  // namespace

void fill_diagnostic_names(std::span<Diagnostic> diagnostics) {
    for (Diagnostic& d : diagnostics) fill_record(d);
}

void fill_names(Status& status) { fill_diagnostic_names(status.diags_); }

}  // namespace echo::foundation
