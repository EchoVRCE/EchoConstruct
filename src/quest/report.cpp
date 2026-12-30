#include <echo/document-model/minted_name.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/quest/report.hpp>

#include <echo/quest/rules.hpp>
#include <echo/quest/rules_import.hpp>

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <fstream>
#include <tuple>

namespace echo::quest {
namespace {

// The export (QR0) and import (QI) codes are disjoint, so one report type carries either direction.
const RuleCode* any_rule_code(std::string_view code) noexcept {
    const RuleCode* rule = find_rule_code(code);
    return rule ? rule : find_import_rule_code(code);
}

bool any_family_has_code(Family f, std::string_view code) noexcept { return family_has_code(f, code) || import_family_has_code(f, code); }

Status refused(std::string code, std::string message, std::string subject) {
    Status status;
    status.add(Diagnostic{Severity::Blocking, std::move(code), std::move(message), std::move(subject), std::nullopt});
    return status;
}

std::string_view severity_name(Severity s) noexcept {
    switch (s) {
        case Severity::Info: return "Info";
        case Severity::Warning: return "Warning";
        case Severity::Blocking: return "Blocking";
    }
    return "?";
}

std::string hex16(u64 v) {
    char buf[20];
    std::snprintf(buf, sizeof buf, "%016llX", static_cast<unsigned long long>(v));
    return buf;
}

constexpr std::string_view kNoName = " (no name in the project or the editor's name table)";

bool is_hex_digit(char c) noexcept { return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f'); }
bool is_word_char(char c) noexcept { return is_hex_digit(c) || (c >= 'G' && c <= 'Z') || (c >= 'g' && c <= 'z') || c == '_'; }

// Replaces each named "0x" + 16-digit id in `text` with 'name'; true when an id with no name is left.
bool name_ids(std::string& text, const std::function<std::string(u64)>& name_of) {
    constexpr std::size_t kIdLength = 18;
    if (text.find("0x") == std::string::npos) return false;
    bool unnamed = false;
    std::string out;
    out.reserve(text.size());
    std::size_t from = 0;
    for (std::size_t at = text.find("0x"); at != std::string::npos; at = text.find("0x", from)) {
        const std::size_t end = at + kIdLength;
        const bool id = end <= text.size() && (at == 0 || !is_word_char(text[at - 1])) && (end == text.size() || !is_word_char(text[end])) &&
                        std::all_of(text.begin() + static_cast<std::ptrdiff_t>(at + 2), text.begin() + static_cast<std::ptrdiff_t>(end), is_hex_digit);
        out.append(text, from, at - from);
        if (!id) {
            out.append(text, at, 2);
            from = at + 2;
            continue;
        }
        u64 value = 0;
        std::from_chars(text.data() + at + 2, text.data() + end, value, 16);
        const std::string name = name_of(value);
        if (name.empty()) {
            out.append(text, at, kIdLength);
            unnamed = true;
        } else {
            out += "'" + name + "'";
        }
        from = end;
    }
    out.append(text, from);
    text = std::move(out);
    return unnamed;
}

void name_subject(std::string& subject, const std::function<std::string(u64)>& name_of) {
    if (name_ids(subject, name_of) && !subject.ends_with(kNoName)) subject += kNoName;
}

std::size_t family_order(const std::string& family) {
    const std::optional<Family> f = family_from_name(family);
    return f ? static_cast<std::size_t>(*f) : kFamilyCount;
}

// That a map can't be played on Quest comes before everything else the export did.
auto sort_key(const ConversionEntry& e) {
    return std::make_tuple(e.rule != "QS.F4.COMBAT_WALK_ONLY", family_order(e.family), e.step, std::cref(e.rule), std::cref(e.subject), e.type, e.name,
                           std::cref(e.original), std::cref(e.replacement), std::cref(e.reason), e.unverified,
                           e.severity, std::cref(e.go_to), e.actor);
}

std::vector<const ConversionEntry*> sorted_entries(const std::vector<ConversionEntry>& entries) {
    std::vector<const ConversionEntry*> out;
    out.reserve(entries.size());
    for (const ConversionEntry& e : entries) out.push_back(&e);
    std::ranges::sort(out, [](const ConversionEntry* a, const ConversionEntry* b) { return sort_key(*a) < sort_key(*b); });
    return out;
}

std::vector<const Diagnostic*> sorted_stops(const std::vector<Diagnostic>& stops) {
    std::vector<const Diagnostic*> out;
    for (const Diagnostic& d : stops) out.push_back(&d);
    std::ranges::sort(out, [](const Diagnostic* a, const Diagnostic* b) {
        return std::tie(a->code, a->subject, a->message) < std::tie(b->code, b->subject, b->message);
    });
    return out;
}

void append_json_string(std::string& out, std::string_view s) {
    out += '"';
    for (const char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof buf, "\\u%04x", static_cast<unsigned>(static_cast<unsigned char>(c)));
                    out += buf;
                } else {
                    out += c;
                }
        }
    }
    out += '"';
}

void append_field(std::string& out, std::string_view key, std::string_view value, bool last = false) {
    append_json_string(out, key);
    out += ": ";
    append_json_string(out, value);
    out += last ? "" : ", ";
}

Status write_atomically(const std::filesystem::path& target, const std::string& bytes) {
    std::filesystem::path temp = target;
    temp += ".tmp";
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        if (!out.flush())
            return refused("QUEST.REPORT.WRITE", "could not write " + echo::path_utf8(temp) + "; check the export folder", echo::path_utf8(target));
    }
    std::error_code ec;
    std::filesystem::rename(temp, target, ec);
    if (ec) {
        std::filesystem::remove(temp, ec);
        return refused("QUEST.REPORT.WRITE", "could not rename the report into " + echo::path_utf8(target) + "; check the export folder",
                       echo::path_utf8(target));
    }
    return {};
}

}  // namespace

std::string_view step_name(Step s) noexcept {
    switch (s) {
        case Step::Same: return "Same";
        case Step::Converted: return "Converted";
        case Step::Dropped: return "Dropped";
        case Step::Override: return "Override";
    }
    return "?";
}

std::string render_entry(const ConversionEntry& e) {
    const RuleCode* rule = any_rule_code(e.rule);
    if (!rule) return e.rule;
    const std::string_view tmpl = rule->report_template;
    std::string out;
    for (std::size_t at = 0; at < tmpl.size();) {
        const std::size_t open = tmpl.find('{', at);
        out.append(tmpl.substr(at, open - at));
        if (open == std::string_view::npos) break;
        const std::size_t close = tmpl.find('}', open);
        const std::string_view key = tmpl.substr(open, close == std::string_view::npos ? close : close - open + 1);
        if (key == "{subject}") out += persistence::shown_actor_view(e.subject).view();
        else if (key == "{original}") out += e.original;
        else if (key == "{replacement}") out += e.replacement;
        else if (key == "{reason}") out += e.reason;
        else out += key;
        at = open + key.size();
    }
    return out;
}

Status ConversionReport::add(ConversionEntry e) {
    const RuleCode* rule = any_rule_code(e.rule);
    if (!rule) return refused("QUEST.REPORT.UNKNOWN_RULE", "rule " + e.rule + " is not in the Quest rules table", e.subject);
    if (e.severity == Severity::Blocking)
        return refused("QUEST.REPORT.BLOCKING", e.rule + ": a conversion entry is Info or Warning; hard stops go through hard_stop",
                       e.subject);
    if (e.step != rule->step)
        return refused("QUEST.REPORT.STEP", e.rule + " is a " + std::string(step_name(rule->step)) + " rule, not " +
                                                std::string(step_name(e.step)), e.subject);
    if (e.severity != rule->severity)
        return refused("QUEST.REPORT.SEVERITY", e.rule + " is reported as " + std::string(severity_name(rule->severity)), e.subject);
    if (e.step == Step::Same && !e.unverified)
        return refused("QUEST.REPORT.SAME_VERIFIED", e.rule + ": a verified (a) carry is not reported", e.subject);
    if (e.step == Step::Override) {
        if (!e.family.empty())
            return refused("QUEST.REPORT.FAMILY", e.rule + ": an override entry has no family", e.subject);
    } else {
        const std::optional<Family> family = family_from_name(e.family);
        if (!family || !any_family_has_code(*family, e.rule))
            return refused("QUEST.REPORT.FAMILY", e.rule + " is not a rule of family '" + e.family + "'", e.subject);
    }
    entries_.push_back(std::move(e));
    return {};
}

void ConversionReport::assign_ids() {
    std::ranges::stable_sort(entries_, [](const ConversionEntry& a, const ConversionEntry& b) { return sort_key(a) < sort_key(b); });
    for (std::size_t i = 0; i < entries_.size(); ++i) entries_[i].id = static_cast<u32>(i + 1);
}

void ConversionReport::key_level_wide(u64 level_type, u64 level_name) {
    for (ConversionEntry& e : entries_)
        if (e.type == 0 && e.name == 0) e.type = level_type, e.name = level_name;
}

void ConversionReport::name_subjects(const std::function<std::string(u64)>& name_of) {
    if (!name_of) return;
    for (ConversionEntry& e : entries_) {
        name_ids(e.original, name_of);
        name_ids(e.replacement, name_of);
        name_subject(e.subject, name_of);
    }
    for (Diagnostic& d : stops_) name_subject(d.subject, name_of);
}

void ConversionReport::hard_stop(Diagnostic d) {
    d.severity = Severity::Blocking;
    stops_.push_back(std::move(d));
}

std::string ConversionReport::json() const {
    std::string out = "{\n  \"hard_stops\": [";
    const auto stops = sorted_stops(stops_);
    for (std::size_t i = 0; i < stops.size(); ++i) {
        out += i ? ",\n    {" : "\n    {";
        append_field(out, "code", stops[i]->code);
        append_field(out, "subject", stops[i]->subject);
        append_field(out, "message", stops[i]->message, true);
        out += "}";
    }
    out += stops.empty() ? "],\n  \"entries\": [" : "\n  ],\n  \"entries\": [";
    const auto entries = sorted_entries(entries_);
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const ConversionEntry& e = *entries[i];
        out += i ? ",\n    {" : "\n    {";
        out += "\"id\": " + std::to_string(i + 1) + ", ";
        append_field(out, "family", e.family);
        append_field(out, "rule", e.rule);
        append_field(out, "step", step_name(e.step));
        append_field(out, "severity", severity_name(e.severity));
        out += e.unverified ? "\"unverified\": true, " : "\"unverified\": false, ";
        append_field(out, "subject", e.subject);
        append_field(out, "type", hex16(e.type));
        append_field(out, "name", hex16(e.name));
        append_field(out, "actor", hex16(e.actor));
        append_field(out, "original", e.original);
        append_field(out, "replacement", e.replacement);
        append_field(out, "reason", e.reason);
        append_field(out, "go_to", e.go_to);
        append_field(out, "message", render_entry(e), true);
        out += "}";
    }
    out += entries.empty() ? "]\n}\n" : "\n  ]\n}\n";
    return out;
}

Status ConversionReport::write(const std::filesystem::path& export_dir) const {
    std::error_code ec;
    std::filesystem::create_directories(export_dir, ec);
    if (ec)
        return refused("QUEST.REPORT.WRITE", "could not create " + echo::path_utf8(export_dir) + "; check the export folder",
                       echo::path_utf8(export_dir));
    return write_atomically(export_dir / kQuestReportList, json());
}

}  // namespace echo::quest
