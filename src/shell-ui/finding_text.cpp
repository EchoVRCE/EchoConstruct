#include <ui/finding_text.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <fstream>
#include <map>
#include <regex>
#include <utility>
#include <ui/object_names.hpp>
#include <ui/names.hpp>
#include <ui/stock_scripts.hpp>

#include <echo/foundation/primitives.hpp>

namespace echo::ui {

// The wording fragments (WAVE7 5.3 item 6), shared with load_ui_text (app/theme.cpp), which declares them itself.
// The *.tsv files of the folder `<table stem>.d` beside `table`, sorted by name; none when the folder is missing.
std::vector<std::filesystem::path> text_fragments(const std::filesystem::path& table);
// Why a fragment row is refused, or "": wording names things by their real names, never "0x1234abcd" or "#3".
std::string fragment_row_problem(std::string_view line);
// w7_seam_tests' must-fail arms: "fragment-duplicate-accepted", "hex-row-accepted"; "" turns them off.
void set_text_fragment_mutant(std::string_view arm);
bool text_fragment_mutant(std::string_view arm);

namespace {

struct Row {
    std::string title;      // empty = none
    std::string go_to;      // empty = none
    bool        has_go_to{};  // the row names a go_to, "-" included: a shorter family's is not inherited
    bool        internal{};
    bool        note{};
    bool        log_only{};
    bool        neutral{};
    bool        shipped_data{};
    bool        reopen{};
    std::string doc;   // empty = none
};

std::map<std::string, Row, std::less<>> g_rows;

constexpr std::array<std::string_view, 9> kGoToTargets{"map_name", "Gamemode", "LevelRules", "Graph",
                                                       "Material", "Inspector", "Content",    "Select", "Visibility"};

constexpr std::array<std::string_view, 8> kModeFamilies{"MODE.", "GM.", "VAL.MODE.", "VAL.SPAWN.", "VAL.GOAL.",
                                                        "VAL.DISC.","VAL.COMBAT.", "RULES."};

// What no title of a problem may say either: the words of the game's insides (check_finding_text.py, F8).
constexpr std::array<std::string_view, 17> kBannedProblemWords{
    R"([Cc]omponents?\b)", R"(\b[Aa]ctors?\b)", R"(\b[Ss]tock\b)", R"(\b[Bb]anks?\b)", R"([Ll]owspec)", R"(\b[Ss]ymbols?\b)", R"(\b[Gg]raphs?\b)",
    R"([Rr]ebind)", R"(need_pick)", R"(\b(mpl|mnu|r14|r15)_)", R"([Uu]nnamed)", R"(\b[Mm]esh)", R"(\b[Ss]hader)", R"([Ii]nternal id)", R"([Cc]ulling)",
    R"(\bNDK\b)", R"(\b[Nn]odes?\b)"};

constexpr std::array<std::string_view, 9> kBannedUserWords{
    "PVS", "CGVisibility", "R15Net", R"(\bCR[A-Z])", R"(\b0x[0-9A-Fa-f])", "[Hh]ash", "[Rr]esource", "[Aa]sset pool",
    "[Nn]ode [0-9]+"};

std::vector<std::string_view> split_tabs(std::string_view line) {
    std::vector<std::string_view> fields;
    for (std::size_t start = 0;;) {
        const std::size_t tab = line.find('\t', start);
        fields.push_back(line.substr(start, tab == std::string_view::npos ? std::string_view::npos : tab - start));
        if (tab == std::string_view::npos) return fields;
        start = tab + 1;
    }
}

// The row's problem, or empty when it is well formed.
std::string parse_row(std::string_view line, std::string& key, Row& row) {
    const std::vector<std::string_view> fields = split_tabs(line);
    if (fields.size() < 2 || fields.size() > 4) return "expected key<TAB>title[<TAB>goto[<TAB>flags]]";
    key = std::string(fields[0]);
    if (key.empty()) return "the key is empty";
    const std::string_view title = fields[1];
    const std::string_view go_to = fields.size() > 2 ? fields[2] : std::string_view{};
    const std::string_view flags_column = fields.size() > 3 ? fields[3] : std::string_view{};
    if (title.empty()) return "the title is empty; write - for none";
    std::string_view flags;
    for (std::size_t at = 0; at < flags_column.size();) {
        const std::size_t space = flags_column.find(' ', at);
        const std::string_view token =
            flags_column.substr(at, space == std::string_view::npos ? std::string_view::npos : space - at);
        at = space == std::string_view::npos ? flags_column.size() : space + 1;
        if (token.empty()) return "the flags column has an empty token; separate tokens with one space";
        if (token.starts_with("doc=")) {
            const std::string_view anchor = token.substr(4);
            const std::size_t hash = anchor.find('#');
            if (hash == 0 || hash == std::string_view::npos || hash + 1 == anchor.size())
                return "doc=" + std::string(anchor) + " is not <page>#<heading>";
            if (!row.doc.empty()) return "more than one doc= token";
            row.doc = std::string(anchor);
        } else if (!flags.empty()) {
            return "more than one flag ('" + std::string(flags) + "' and '" + std::string(token) + "')";
        } else {
            flags = token;
        }
    }
    const bool exact_only_flag = flags == "neutral" || flags == "shipped_data" || flags == "reopen";
    if (!flags.empty() && flags != "internal" && flags != "note" && flags != "log" && !exact_only_flag) return "unknown flag '" + std::string(flags) + "'";
    // These flags are read from exact rows only (WAVE5 3.3): on a family row they would silently do nothing.
    if (exact_only_flag && key.back() == '.')
        return "the " + std::string(flags) + " flag goes on an exact code, not a family";
    if (!go_to.empty() && go_to != "-" && std::ranges::find(kGoToTargets, go_to) == kGoToTargets.end())
        return "unknown goto '" + std::string(go_to) + "'";
    if (title != "-") row.title = std::string(title);
    row.has_go_to = !go_to.empty();
    if (go_to != "-") row.go_to = std::string(go_to);
    row.internal = flags == "internal";
    row.note = flags == "note";
    row.log_only = flags == "log";
    row.neutral = flags == "neutral";
    row.shipped_data = flags == "shipped_data";
    row.reopen = flags == "reopen";
    return {};
}

void apply_text(std::string_view code, bool acknowledge, std::string& message, std::vector<std::string>& details,
                std::string& go_to) {
    const FindingText text = finding_text(code);
    go_to = text.go_to.empty() && is_mode_family(code) ? std::string("Gamemode") : std::string(text.go_to);
    if ((acknowledge && !detail::g_retitle_acknowledge) || text.title.empty() || message == text.title) return;
    details.insert(details.begin(), std::move(message));
    message = std::string(text.title);
}

}  // namespace

std::string without_missing_names(std::string text) {
    constexpr std::string_view kPlain = "an object without a name";
    for (const std::string_view missing : {"unnamed actor", "unnamed reference"}) {
        for (std::size_t at = 0; (at = text.find(missing, at)) != std::string::npos; at += kPlain.size()) {
            std::size_t end = at + missing.size();
            if (text.compare(end, 2, " #") == 0) end = std::min(text.find_first_not_of("0123456789", end + 2), text.size());
            text.replace(at, end - at, kPlain);
        }
    }
    return text;
}

namespace {

// Carrier text from any producer reads names, never ids: script names first, then the display gate.
std::string named(std::string text) {
    text = without_missing_names(name_scripts_in(std::move(text)));
    if (!has_id_token(text)) return text;
    static const NameTable kNoNames;
    const DisplayRefs refs = display_refs();
    return ui::user_text(text, refs.names != nullptr ? *refs.names : kNoNames, refs.document).str();
}


void name_scripts(std::string& message, std::vector<std::string>& details) {
    message = named(std::move(message));
    for (std::string& line : details) line = named(std::move(line));
}

std::string g_fragment_mutant;

// One table file into `rows`. A fragment (a file of the table's .d folder) is also held to fragment_row_problem.
bool read_rows(const std::filesystem::path& file, bool fragment, std::map<std::string, Row, std::less<>>& rows, std::string& error) {
    std::ifstream in(file);
    if (!in) {
        error = "Finding text table " + echo::path_utf8(file) + " could not be read; findings show their producers' words.";
        return false;
    }
    std::string line;
    for (int number = 1; std::getline(in, line); ++number) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line.front() == '#') continue;
        std::string key;
        Row row;
        std::string problem = parse_row(line, key, row);
        if (problem.empty() && fragment) problem = fragment_row_problem(line);
        if (problem.empty()) {
            const bool keep_first = fragment && text_fragment_mutant("fragment-duplicate-accepted");
            if (!rows.emplace(key, std::move(row)).second && !keep_first) problem = "duplicate key '" + key + "'";
        }
        if (!problem.empty() && !detail::g_accept_malformed_rows) {
            error = "Finding text table " + echo::path_utf8(file) + " line " + std::to_string(number) + ": " + problem +
                    ". No finding is reworded.";
            return false;
        }
    }
    return true;
}

}  // namespace

std::string shown_symbol(u64 hash, const model::Document* doc) {
    static const NameTable no_names;
    const DisplayRefs      refs = display_refs();
    return display_symbol(refs.names != nullptr ? *refs.names : no_names, doc != nullptr ? doc : refs.document, hash);
}

std::vector<std::filesystem::path> text_fragments(const std::filesystem::path& table) {
    std::vector<std::filesystem::path> files;
    std::filesystem::path folder = table;
    folder.replace_extension(".d");
    std::error_code none;
    for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(folder, none)) {
        if (entry.is_regular_file(none) && entry.path().extension() == ".tsv") files.push_back(entry.path());
    }
    std::ranges::sort(files);
    return files;
}

void set_text_fragment_mutant(std::string_view arm) { g_fragment_mutant = arm; }
bool text_fragment_mutant(std::string_view arm) { return !arm.empty() && g_fragment_mutant == arm; }

std::string fragment_row_problem(std::string_view line) {
    if (text_fragment_mutant("hex-row-accepted")) return {};
    const auto is_hex = [](char c) { return std::isxdigit(static_cast<unsigned char>(c)) != 0; };
    for (std::size_t i = 0; i + 1 < line.size(); ++i) {
        if (line[i] == '#' && std::isdigit(static_cast<unsigned char>(line[i + 1])) != 0)
            return "the text names something by a number (#N); use its real name";
        if (line[i] != '0' || line[i + 1] != 'x') continue;
        std::size_t digits = 0;
        while (i + 2 + digits < line.size() && is_hex(line[i + 2 + digits])) ++digits;
        if (digits >= 4) return "the text names something by a hex id; use its real name";
    }
    return {};
}

bool load_finding_text(const std::filesystem::path& file, std::string& error) {
    g_rows.clear();
    std::map<std::string, Row, std::less<>> rows;
    if (!read_rows(file, false, rows, error)) return false;
    for (const std::filesystem::path& fragment : text_fragments(file)) {
        if (!read_rows(fragment, true, rows, error)) return false;
    }
    g_rows = std::move(rows);
    return true;
}

void clear_finding_text() { g_rows.clear(); }

FindingText finding_text(std::string_view code) {
    FindingText out;
    bool worded = false;   // the title and flag are settled: an exact row's always are, even with no title
    bool routed = false;
    bool documented = false;
    if (const auto exact = g_rows.find(code); exact != g_rows.end()) {
        out.title = exact->second.title;
        out.internal = exact->second.internal;
        out.note = exact->second.note;
        out.log_only = exact->second.log_only;
        out.neutral = exact->second.neutral;
        out.shipped_data = exact->second.shipped_data;
        out.reopen = exact->second.reopen;
        out.doc = exact->second.doc;
        documented = !out.doc.empty();
        worded = true;
        if (exact->second.has_go_to) {
            out.go_to = exact->second.go_to;
            routed = true;
        }
    }
    for (std::size_t end = code.size(); end > 0 && !(worded && routed && documented);) {
        const std::size_t dot = code.rfind('.', end - 1);
        if (dot == std::string_view::npos) break;
        if (const auto family = g_rows.find(code.substr(0, dot + 1)); family != g_rows.end()) {
            const Row& row = family->second;
            if (!worded && !detail::g_family_titles_off && (!row.title.empty() || row.internal || row.note || row.log_only)) {
                out.title = row.title;
                out.internal = row.internal;
                out.note = row.note;
                out.log_only = row.log_only;
                worded = true;
            }
            if (!routed && row.has_go_to) {
                out.go_to = row.go_to;
                routed = true;
            }
            if (!documented && !row.doc.empty()) {
                out.doc = row.doc;
                documented = true;
            }
        }
        end = dot;
    }
    return out;
}

bool is_mode_family(std::string_view code) {
    return std::ranges::any_of(kModeFamilies, [code](std::string_view family) { return code.starts_with(family); });
}

std::span<const std::string_view> finding_go_to_targets() { return kGoToTargets; }

void apply_finding_text(std::vector<PreflightFinding>& findings) {
    for (PreflightFinding& f : findings) {
        name_scripts(f.message, f.details);
        f.hint = named(std::move(f.hint));
        apply_text(f.code, f.acknowledge, f.message, f.details, f.go_to);
    }
}

void name_objects(PreflightFinding& finding, const model::Document& doc) {
    constexpr std::string_view kSlot = "{object}";
    const std::size_t          at = finding.message.find(kSlot);
    if (at == std::string::npos) return;
    std::string who = "An object";
    std::size_t others = 0;
    bool        named_one = false;
    for (ActorId id : finding.actors) {
        const model::Actor* actor = model::find_actor(doc, id);
        if (actor == nullptr) continue;
        if (!std::exchange(named_one, true)) who = shown_object_name(*actor);
        else ++others;
    }
    if (others > 0) who += " and " + std::to_string(others) + " more";
    if (!named_one && at > 0) who = "an object";
    finding.message.replace(at, kSlot.size(), who);
}

void apply_finding_text(Issue& issue) {
    name_scripts(issue.message, issue.details);
    apply_text(issue.code, false, issue.message, issue.details, issue.go_to);
}

std::string finding_line(const Issue& issue) {
    Issue worded = issue;
    apply_finding_text(worded);
    std::string line = worded.code + ": " + worded.message;
    for (const std::string& detail : worded.details) line += "\n" + detail;
    return line;
}

std::span<const std::string_view> banned_user_words() { return kBannedUserWords; }

namespace {

std::vector<std::regex> patterns_of(std::span<const std::string_view> words) {
    std::vector<std::regex> out;
    for (std::string_view word : words) out.emplace_back(word.begin(), word.end());
    return out;
}

bool any_match(const std::vector<std::regex>& patterns, std::string_view text) {
    return std::ranges::any_of(patterns, [text](const std::regex& pattern) { return std::regex_search(text.begin(), text.end(), pattern); });
}

}  // namespace

bool has_banned_user_word(std::string_view text) {
    static const std::vector<std::regex> patterns = patterns_of(kBannedUserWords);
    return any_match(patterns, text);
}

bool has_banned_problem_word(std::string_view text, std::span<const std::string> given_names) {
    static const std::vector<std::regex> patterns = patterns_of(kBannedProblemWords);
    // The maker chose his files' names himself, "mpl_..." too, and has to read which file a sentence is about.
    static const std::regex files(R"([A-Za-z]:\\(?:[^:*?"<>|\n]*?\.[A-Za-z0-9]{2,6}\b|\S+)|\S+\.(?:kfclvl|emk2)\b)");
    const auto banned = [](std::string_view words) { return has_banned_user_word(words) || any_match(patterns, words); };
    std::string rest = std::regex_replace(std::string(text), files, "");
    if (!banned(rest)) return false;

    const auto in_word = [&rest](std::size_t at) { return at < rest.size() && (std::isalnum(static_cast<unsigned char>(rest[at])) != 0 || rest[at] == '_'); };
    for (const std::string& name : given_names) {
        if (name.empty()) continue;
        for (std::size_t at = rest.find(name); at != std::string::npos; at = rest.find(name, at)) {
            if ((at > 0 && in_word(at - 1)) || in_word(at + name.size())) ++at;
            else rest.replace(at, name.size(), "-");
        }
    }
    return banned(rest);
}

}  // namespace echo::ui
