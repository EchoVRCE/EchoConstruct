#include <echo/document-model/game_rules.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cmath>

namespace echo::model::rules {
namespace {

using enum File;
using enum Kind;

// Where each range comes from. echovr.exe hashes a key from its string at run time,
// so every key the exe reads is in its string table. Of these fields only zone_*_point_value is:
// It reads it with the Int getter, which returns the stored value unclamped.
// The rest are read only by the rules scripts, so the game states no limit for any field and every
// range below is an editor bound set from the stock spread (6 map_settings files, mp_arena_rules):
//
//   field                          stock        bound       why
//   points_to_win                  75           1-999       0 wins at once; 999 = 13x stock
//   time_to_capture                4            0.5-60      a capture takes some time; 15x stock
//   capture_point_lock_time        45           0-300       0 = no lock; under 7x stock
//   unclaimed_accrual_multiplier   0.5          0-1         a fraction of the claimed rate
//   round_timers|start             180-4000     30-3600     4000 = untimed (stock); the scripts' test
//                                                           for it is unknown, so 3601-3999 stay out
//   round_timers|pre_launch        40-99        0-300       3x the stock maximum
//   checkpoint_1/2                 0-120        0-600       5x the stock maximum
//   overtime                       0-4          0-600       up to the checkpoint bound
//   payload_speed_max_mps          1.25-1.8     0.1-5       the payload must move; under 3x stock
//   payload_speed_multi_attacker_* 1.2-1.35     0.5-3       about 2x stock either way
//   spawn_timers|*                 0-12 (68)    0-60        5x the stock maximum
//   mercy_win_point_spread(_priv.) 12, 20       1-99        0 would end every match at once; off = 999: the arena
//                                                           script compares |blue - orange| >= lead as whole
//                                                           numbers, so a lead no match reaches never ends one
//   zone_0/1/2_point_value         2, 3, 3      0-10        about 3x stock; 0 = zone scores nothing
//   round_time(_private)           300, 600     60-3600     one minute to one hour; off = 4000, the length the
//                                                           game gives its combat maps without a time limit. The
//                                                           arena script counts the number down frame by frame
//   round_count(_private)          1, 3         1-9         3x the stock maximum
//   rounds_played(_private)        1            0-1         a switch written as a number: the arena script plays every
//                                                           round at 0, else stops at half of them, rounded up
//   sudden_death_round_time        120          0-600       5x stock
constexpr std::array kFields{
    Field{MapSettings, "capture_point|points_to_win", "Capture point", "Points to win",
          "The score a team needs to win the round.", Int, 1, 999, 0},
    Field{MapSettings, "capture_point|time_to_capture", "Capture point", "Capture time (s)",
          "Seconds a team must hold the point to capture it.", Real, 0.5, 60, 0},
    Field{MapSettings, "capture_point|capture_point_lock_time", "Capture point", "Lock after capture (s)",
          "Seconds the point stays locked after it is captured.", Real, 0, 300, 0},
    Field{MapSettings, "capture_point|point_accrual_requires_claim", "Capture point", "Score only when claimed",
          "When on, a team scores only while it holds a claimed point.", Bool, 0, 1, 0},
    Field{MapSettings, "capture_point|unclaimed_accrual_multiplier", "Capture point", "Unclaimed scoring rate",
          "How fast an unclaimed point scores, as a fraction of the claimed rate (0 to 1).", Real, 0, 1, 0},
    Field{MapSettings, "round_timers|start", "Round", "Time limit (s)",
          "Seconds in a round, 30 to 3600. Off: a round ends on score, or after 67 minutes.", Real, 30, 3600, 4000},
    Field{MapSettings, "round_timers|pre_launch", "Round", "Wait before launch (s)",
          "Seconds players wait in the spawn room before the round starts.", Real, 0, 300, 0},
    Field{MapSettings, "round_timers|checkpoint_1", "Round", "Time added at checkpoint 1 (s)",
          "Seconds added to the clock when the payload reaches its first checkpoint.", Real, 0, 600, 0},
    Field{MapSettings, "round_timers|checkpoint_2", "Round", "Time added at checkpoint 2 (s)",
          "Seconds added to the clock when the payload reaches its second checkpoint.", Real, 0, 600, 0},
    Field{MapSettings, "round_timers|overtime", "Round", "Overtime (s)",
          "Seconds of overtime while the attackers still contest the payload.", Real, 0, 600, 0},
    Field{MapSettings, "payload|payload_speed_max_mps", "Payload", "Payload top speed (m/s)",
          "The payload's speed with one attacker beside it.", Real, 0.1, 5, 0},
    Field{MapSettings, "payload|payload_speed_multi_attacker_2", "Payload", "Speed with 2 attackers (x)",
          "Speed multiplier with two attackers beside the payload.", Real, 0.5, 3, 0},
    Field{MapSettings, "payload|payload_speed_multi_attacker_3", "Payload", "Speed with 3 attackers (x)",
          "Speed multiplier with three attackers; not below the two-attacker value.", Real, 0.5, 3, 0},
    Field{MapSettings, "payload|payload_speed_multi_attacker_4", "Payload", "Speed with 4 attackers (x)",
          "Speed multiplier with four attackers; not below the three-attacker value.", Real, 0.5, 3, 0},
    Field{MapSettings, "spawn_timers|*", "Respawn", "Respawn delay (s)",
          "Seconds a player waits to respawn at this spawn group, for this objective and role.", Real, 0, 60, 0},

    Field{ArenaRules, "mercy_win_point_spread", "Score", "Ends early at a lead of",
          "A team this many points ahead wins at once. Off: a lead never ends the match.", Int, 1, 99, 999},
    Field{ArenaRules, "mercy_win_point_spread_private", "Score", "Ends early at a lead of, private",
          "The same in private matches; at least the public one.", Int, 1, 99, 999},
    Field{ArenaRules, "mercy_rule_private_enabled", "Score", "A lead can end private matches",
          "When off, private matches never end early on a lead.", Bool, 0, 1, 0},
    Field{ArenaRules, "zone_0_point_value", "Score", "Goal points, score zone 1",
          "Points for a goal thrown from the goal's score zone 1, the nearest. 0: such a goal gives none.", Int, 0, 10, 0},
    Field{ArenaRules, "zone_1_point_value", "Score", "Goal points, score zone 2",
          "Points for a goal thrown from the goal's score zone 2, outside zone 1. 0: such a goal gives none.", Int, 0, 10, 0},
    Field{ArenaRules, "zone_2_point_value", "Score", "Goal points, score zone 3",
          "Points for a goal thrown from farther away than the goal's score zone 2. 0: such a goal gives none.", Int, 0, 10, 0},
    Field{ArenaRules, "round_rules|round_time", "Round", "Time limit (s)",
          "Seconds in a round, 60 to 3600. Off: a round ends only on score.", Real, 60, 3600, 4000},
    Field{ArenaRules, "round_rules|round_time_private", "Round", "Time limit, private (s)",
          "Seconds in a round of a private match, 60 to 3600.", Real, 60, 3600, 4000},
    Field{ArenaRules, "round_rules|round_count", "Round", "Rounds",
          "Rounds in a public match.", Int, 1, 9, 0},
    Field{ArenaRules, "round_rules|round_count_private", "Round", "Rounds, private",
          "Rounds in a private match.", Int, 1, 9, 0},
    Field{ArenaRules, "round_rules|rounds_played", "Round", "Over once a team has half the rounds",
          "On, as in the game: a match of 2 rounds is over after the first round somebody wins, one of 3 or 4 after a team's "
          "second win. Off: every round is played.", Int, 0, 1, 0},
    Field{ArenaRules, "round_rules|rounds_played_private", "Round", "Over once a team has half the rounds, private",
          "The same in private matches.", Int, 0, 1, 0},
    Field{ArenaRules, "round_rules|enable_sudden_death", "Round", "Sudden death",
          "When on, a tied round goes to sudden death.", Bool, 0, 1, 0},
    Field{ArenaRules, "round_rules|sudden_death_round_time", "Round", "Sudden death length (s)",
          "Seconds of sudden death, 0 to 600.", Real, 0, 600, 0},
};

constexpr std::string_view kSpawnWildcard = "spawn_timers|*";
constexpr std::string_view kSpawnPrefix = "spawn_timers|";

Diagnostic blocking(std::string code, std::string message, std::string subject) {
    return {Severity::Blocking, std::move(code), std::move(message), std::move(subject), {}};
}

class Scanner {
public:
    Scanner(std::string_view text, std::vector<Scalar>& out) : s_(text), out_(out) {}

    bool run() {
        skip_ws();
        if (!value({}, 0, true)) return false;
        skip_ws();
        return i_ == s_.size();
    }

private:
    static constexpr int kMaxDepth = 64;

    bool at_end() const { return i_ >= s_.size(); }

    void skip_ws() {
        while (!at_end() && (s_[i_] == ' ' || s_[i_] == '\t' || s_[i_] == '\n' || s_[i_] == '\r')) ++i_;
    }

    bool string(std::string* text) {
        if (at_end() || s_[i_] != '"') return false;
        const std::size_t start = ++i_;
        while (!at_end() && s_[i_] != '"') {
            if (static_cast<unsigned char>(s_[i_]) < 0x20) return false;
            i_ += s_[i_] == '\\' ? 2 : 1;
        }
        if (at_end()) return false;
        if (text) text->assign(s_.substr(start, i_ - start));
        ++i_;
        return true;
    }

    bool number() {
        const std::size_t start = i_;
        while (!at_end() && std::string_view("0123456789.eE+-").find(s_[i_]) != std::string_view::npos) ++i_;
        double ignored = 0;
        const auto [end, ec] = std::from_chars(s_.data() + start, s_.data() + i_, ignored);
        return i_ > start && ec == std::errc() && end == s_.data() + i_;
    }

    bool word(std::string_view w) {
        if (s_.substr(i_, w.size()) != w) return false;
        i_ += w.size();
        return true;
    }

    void record(const std::string& path, std::size_t start, ScalarKind kind, bool keyed) {
        if (keyed && !path.empty()) out_.push_back({path, start, i_ - start, kind});
    }

    bool value(const std::string& path, int depth, bool keyed) {
        if (depth > kMaxDepth || at_end()) return false;
        const std::size_t start = i_;
        ScalarKind kind = ScalarKind::Number;
        switch (s_[i_]) {
            case '{': return object(path, depth);
            case '[': return array(depth);
            case '"':
                if (!string(nullptr)) return false;
                kind = ScalarKind::String;
                break;
            case 't':
            case 'f':
                if (!word("true") && !word("false")) return false;
                kind = ScalarKind::Bool;
                break;
            case 'n':
                if (!word("null")) return false;
                kind = ScalarKind::Null;
                break;
            default:
                if (!number()) return false;
        }
        record(path, start, kind, keyed);
        return true;
    }

    bool object(const std::string& path, int depth) {
        ++i_;
        skip_ws();
        if (!at_end() && s_[i_] == '}') return ++i_, true;
        for (;;) {
            std::string key;
            skip_ws();
            if (!string(&key)) return false;
            skip_ws();
            if (at_end() || s_[i_] != ':') return false;
            ++i_;
            skip_ws();
            if (!value(path.empty() ? key : path + "|" + key, depth + 1, true)) return false;
            skip_ws();
            if (at_end()) return false;
            if (s_[i_] == '}') return ++i_, true;
            if (s_[i_] != ',') return false;
            ++i_;
        }
    }

    bool array(int depth) {
        ++i_;
        skip_ws();
        if (!at_end() && s_[i_] == ']') return ++i_, true;
        for (;;) {
            skip_ws();
            if (!value({}, depth + 1, false)) return false;
            skip_ws();
            if (at_end()) return false;
            if (s_[i_] == ']') return ++i_, true;
            if (s_[i_] != ',') return false;
            ++i_;
        }
    }

    std::string_view     s_;
    std::size_t          i_{};
    std::vector<Scalar>& out_;
};

std::string number_text(double value) {
    char buffer[64];
    const auto [end, ec] = std::to_chars(buffer, buffer + sizeof buffer, value);
    return ec == std::errc() ? std::string(buffer, end) : std::string("0");
}

std::string field_name(const Field& f, std::string_view path) {
    if (f.path == kSpawnWildcard) return spawn_timer_label(path.substr(kSpawnPrefix.size()));
    return std::string(f.label);
}

template <class T>
std::vector<Diagnostic> diagnostics_of(const T& result) {
    return {result.diagnostics().begin(), result.diagnostics().end()};
}

}  // namespace

std::string_view file_key(File file) noexcept { return file == MapSettings ? "map_settings" : "arena_rules"; }

std::optional<File> file_from_key(std::string_view key) noexcept {
    if (key == "map_settings") return MapSettings;
    if (key == "arena_rules") return ArenaRules;
    return std::nullopt;
}

std::span<const Field> fields() noexcept { return kFields; }

namespace {
std::string g_forgotten_field;
}  // namespace

namespace detail {
void plant_forgotten_field_for_test(std::string path) { g_forgotten_field = std::move(path); }
}  // namespace detail

const Field* field_for(File file, std::string_view path) noexcept {
    if (!g_forgotten_field.empty() && path == g_forgotten_field) return nullptr;
    for (const Field& f : kFields) {
        if (f.file != file) continue;
        if (f.path == path) return &f;
        if (f.path == kSpawnWildcard && path.size() > kSpawnPrefix.size() && path.starts_with(kSpawnPrefix) &&
            path.find('|', kSpawnPrefix.size()) == std::string_view::npos) {
            return &f;
        }
    }
    return nullptr;
}

std::string spawn_timer_label(std::string_view key) {
    // orb_<group>_obj_<n>_<role>_time
    if (key.size() > 16 && key.starts_with("orb_") && key.substr(5, 5) == "_obj_" && key.ends_with("_time")) {
        const char group = static_cast<char>(std::toupper(static_cast<unsigned char>(key[4])));
        return "Group " + std::string(1, group) + ", objective " + std::string(1, key[10]) + ", " +
               std::string(key.substr(12, key.size() - 12 - 5)) + " (s)";
    }
    return std::string(key);
}

Result<std::vector<Scalar>> scan_json(std::string_view body) {
    std::vector<Scalar> out;
    if (!Scanner(body, out).run()) {
        return std::vector{blocking("RULES.JSON.MALFORMED",
                                    "The rules file is not well-formed JSON, so the editor cannot read its settings to show or change "
                                    "them. Nothing is written to it.", {})};
    }
    return out;
}

Result<std::string> apply_edits(std::string_view stock_body, File file, const Edits& edits) {
    Result<std::vector<Scalar>> scanned = scan_json(stock_body);
    if (!scanned.has_value()) return diagnostics_of(scanned);
    const std::vector<Scalar>& scalars = scanned.value();
    std::vector<std::pair<const Scalar*, const std::string*>> replacements;
    for (auto it = edits.lower_bound({file, std::string()}); it != edits.end() && it->first.first == file; ++it) {
        const std::string& path = it->first.second;
        const auto found = std::find_if(scalars.begin(), scalars.end(), [&](const Scalar& s) { return s.path == path; });
        if (found == scalars.end() || (found->kind != ScalarKind::Number && found->kind != ScalarKind::Bool)) {
            return std::vector{blocking("RULES.EDIT.NO_KEY",
                                        "A rule edit names '" + path + "', which this map's " + std::string(file_key(file)) +
                                            " file does not hold as a number or a switch.",
                                        path)};
        }
        replacements.emplace_back(&*found, &it->second);
    }
    std::sort(replacements.begin(), replacements.end(), [](const auto& a, const auto& b) { return a.first->offset > b.first->offset; });
    std::string body(stock_body);
    for (const auto& [scalar, literal] : replacements) body.replace(scalar->offset, scalar->length, *literal);
    return body;
}

bool has_edits(const Edits& edits, File file) {
    const auto it = edits.lower_bound({file, std::string()});
    return it != edits.end() && it->first.first == file;
}

std::optional<double> parse_literal(std::string_view literal) {
    if (literal == "true") return 1.0;
    if (literal == "false") return 0.0;
    double value = 0;
    const auto [end, ec] = std::from_chars(literal.data(), literal.data() + literal.size(), value);
    if (literal.empty() || ec != std::errc() || end != literal.data() + literal.size() || !std::isfinite(value)) return std::nullopt;
    return value;
}

Result<std::vector<Value>> known_values(File file, std::string_view body) {
    Result<std::vector<Scalar>> scanned = scan_json(body);
    if (!scanned.has_value()) return diagnostics_of(scanned);
    std::vector<Value> out;
    for (const Scalar& s : scanned.value()) {
        const Field* field = field_for(file, s.path);
        if (field == nullptr || (s.kind != ScalarKind::Number && s.kind != ScalarKind::Bool)) continue;
        std::string literal(body.substr(s.offset, s.length));
        const std::optional<double> number = parse_literal(literal);
        if (!number) continue;
        out.push_back({field, s.path, std::move(literal), *number});
    }
    return out;
}

std::string format_literal(const Field& field, double value, std::string_view stock_literal) {
    if (field.kind == Bool) return value != 0 ? "true" : "false";
    const bool real_style = stock_literal.find_first_of(".eE") != std::string_view::npos;
    if (!real_style && value == std::floor(value) && std::abs(value) < 1e15) return std::to_string(static_cast<long long>(value));
    std::string text = number_text(value);
    if (text.find_first_of(".eE") == std::string::npos) text += ".0";
    return text;
}

std::vector<Diagnostic> check_value(const Field& field, std::string_view path, double value) {
    if (field.kind == Bool || (field.untimed != 0 && value == field.untimed)) return {};
    const bool fits = std::isfinite(value) && value >= field.min && value <= field.max &&
                      (field.kind != Int || value == std::floor(value));
    if (fits) return {};
    std::string message = field_name(field, path) + " must be " + (field.kind == Int ? "a whole number from " : "from ") +
                          number_text(field.min) + " to " + number_text(field.max) + " (it is " + number_text(value) + ").";
    if (field.untimed != 0) message += " Or turn it off.";
    return {blocking("RULES.RANGE", std::move(message), std::string(path))};
}

std::vector<Diagnostic> validate(File file, std::string_view body) {
    Result<std::vector<Value>> scanned = known_values(file, body);
    if (!scanned.has_value()) return diagnostics_of(scanned);
    const std::vector<Value>& values = scanned.value();
    std::vector<Diagnostic> out;
    for (const Value& v : values) {
        std::vector<Diagnostic> d = check_value(*v.field, v.path, v.number);
        out.insert(out.end(), d.begin(), d.end());
    }
    const auto at = [&](std::string_view path) -> std::optional<double> {
        for (const Value& v : values) {
            if (v.path == path) return v.number;
        }
        return std::nullopt;
    };
    if (file == ArenaRules) {
        const std::optional<double> mercy = at("mercy_win_point_spread");
        const std::optional<double> mercy_private = at("mercy_win_point_spread_private");
        if (mercy && mercy_private && *mercy_private < *mercy) {
            out.push_back(blocking("RULES.MERCY_ORDER",
                                   "The lead that ends a private match (" + number_text(*mercy_private) + ") must be at least the public one (" +
                                       number_text(*mercy) + ").",
                                   "mercy_win_point_spread_private"));
        }
        double top_zone = 0;
        for (std::string_view zone : {"zone_0_point_value", "zone_1_point_value", "zone_2_point_value"}) {
            if (const std::optional<double> v = at(zone)) top_zone = std::max(top_zone, *v);
        }
        const std::pair<std::string_view, std::optional<double>> leads[] = {{"mercy_win_point_spread", mercy},
                                                                             {"mercy_win_point_spread_private", mercy_private}};
        for (const auto& [path, lead] : leads) {
            if (!lead || *lead >= top_zone) continue;
            out.push_back(blocking("RULES.MERCY_ZONE",
                                   "Ending early at a lead of " + number_text(*lead) + " is smaller than one " + number_text(top_zone) +
                                       "-point goal, so a single goal would end the match. Raise it to at least " + number_text(top_zone) +
                                       ", or lower the goal's points.",
                                   std::string(path)));
        }
        return out;
    }
    std::optional<double> fewer;
    for (std::string_view path : {"payload|payload_speed_multi_attacker_2", "payload|payload_speed_multi_attacker_3",
                                  "payload|payload_speed_multi_attacker_4"}) {
        const std::optional<double> v = at(path);
        if (v && fewer && *v < *fewer) {
            out.push_back(blocking("RULES.PAYLOAD_SPEED_ORDER",
                                   std::string(field_for(file, path)->label) +
                                       " is below the value for one attacker fewer (" + number_text(*fewer) +
                                       "); more attackers must not move the payload slower. Raise it to at least " + number_text(*fewer) + ".",
                                   std::string(path)));
        }
        if (v) fewer = v;
    }
    return out;
}

std::string encode_edits(const Edits& edits) {
    std::string out;
    for (const auto& [key, literal] : edits) {
        out.append(file_key(key.first)).append(1, '|').append(key.second).append(1, '\t').append(literal).append(1, '\n');
    }
    return out;
}

Edits decode_edits(std::string_view text) {
    Edits edits;
    while (!text.empty()) {
        const std::size_t eol = text.find('\n');
        std::string_view line = text.substr(0, eol);
        text = eol == std::string_view::npos ? std::string_view() : text.substr(eol + 1);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        const std::size_t bar = line.find('|');
        const std::size_t tab = line.find('\t');
        if (bar == std::string_view::npos || tab == std::string_view::npos || tab < bar) continue;
        const std::optional<File> file = file_from_key(line.substr(0, bar));
        const std::string_view path = line.substr(bar + 1, tab - bar - 1);
        const std::string_view literal = line.substr(tab + 1);
        if (!file || field_for(*file, path) == nullptr || !parse_literal(literal)) continue;
        edits[{*file, std::string(path)}] = std::string(literal);
    }
    return edits;
}

}  // namespace echo::model::rules
