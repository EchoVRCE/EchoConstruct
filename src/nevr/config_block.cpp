// §4.6: the config.yaml managed blocks, as pure text functions over a line structure we control. The text outside
// our blocks is kept byte for byte (BOM, per-line endings, a missing final newline); validate_block_merge checks that.
#include "local_internal.hpp"

#include <cctype>

namespace echo::nevr {

using namespace detail;

namespace {

constexpr std::string_view kBom = "\xEF\xBB\xBF";
constexpr std::string_view kPluginBeginPrefix = "# >>> EchoConstruct: EchoMapLoader";
constexpr std::string_view kPluginBegin =
    "# >>> EchoConstruct: EchoMapLoader (managed by the editor; edits inside this block are replaced)";
constexpr std::string_view kPluginEnd = "# <<< EchoConstruct: EchoMapLoader";
constexpr std::string_view kPauseBegin = "# >>> EchoConstruct: update pause";
constexpr std::string_view kPauseEnd = "# <<< EchoConstruct: update pause";
constexpr std::string_view kNewFileHeader = "# nevr-runtime configuration. EchoConstruct manages only its marked blocks.";

struct Line { std::string body, eol; };

struct Doc {
    bool              bom = false;
    std::string       eol = "\n";   // for lines we add: the file's first line ending
    std::vector<Line> lines;
    bool final_newline() const { return lines.empty() || !lines.back().eol.empty(); }
};

Doc parse(std::string_view text) {
    Doc doc;
    if (text.substr(0, kBom.size()) == kBom) {
        doc.bom = true;
        text.remove_prefix(kBom.size());
    }
    bool eol_seen = false;
    std::size_t at = 0;
    while (at < text.size()) {
        const std::size_t nl = text.find('\n', at);
        if (nl == std::string_view::npos) {
            doc.lines.push_back({std::string(text.substr(at)), {}});
            break;
        }
        const bool crlf = nl > at && text[nl - 1] == '\r';
        const std::size_t body_end = crlf ? nl - 1 : nl;
        doc.lines.push_back({std::string(text.substr(at, body_end - at)), crlf ? "\r\n" : "\n"});
        if (!eol_seen) {
            doc.eol = doc.lines.back().eol;
            eol_seen = true;
        }
        at = nl + 1;
    }
    return doc;
}

std::string render(const Doc& doc) {
    std::string out;
    if (doc.bom) out += kBom;
    for (const Line& line : doc.lines) out += line.body + line.eol;
    return out;
}

std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
    return s;
}

std::size_t indent_of(std::string_view body) {
    std::size_t n = 0;
    while (n < body.size() && body[n] == ' ') ++n;
    return n;
}

bool tab_in_indent(std::string_view body) {
    for (char c : body) {
        if (c == '\t') return true;
        if (c != ' ') return false;
    }
    return false;
}

bool blank_or_comment(std::string_view body) {
    const std::string_view t = trim(body);
    return t.empty() || t.front() == '#';
}

// "key: value # comment" -> value without the comment; for a top-level or child mapping line.
std::string_view value_after_colon(std::string_view body) {
    const std::size_t colon = body.find(':');
    if (colon == std::string_view::npos) return {};
    std::string_view value = body.substr(colon + 1);
    const std::size_t hash = value.find(" #");
    if (hash != std::string_view::npos) value = value.substr(0, hash);
    value = trim(value);
    if (!value.empty() && value.front() == '#') return {};
    return value;
}

std::string_view key_of(std::string_view body) {
    std::string_view t = trim(body);
    if (t.substr(0, 2) == "- ") t = trim(t.substr(2));
    const std::size_t colon = t.find(':');
    if (colon == std::string_view::npos) return {};
    return trim(t.substr(0, colon));
}

bool is_top_level_key(std::string_view body) {
    return !body.empty() && body.front() != ' ' && body.front() != '#' && body.front() != '-' &&
           body.find(':') != std::string_view::npos;
}

std::string unquote_lower(std::string_view v) {
    if (v.size() >= 2 && (v.front() == '"' || v.front() == '\'') && v.back() == v.front()) v = v.substr(1, v.size() - 2);
    std::string out(v);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

std::vector<std::string> plugin_block_bodies(std::size_t indent) {
    const std::string pad(indent, ' ');
    return {pad + std::string(kPluginBegin), pad + "- name: " + std::string(nevr_layout::kPluginEntryName),
            pad + "  file: " + std::string(nevr_layout::kPluginEntryName) + ".dll", pad + "  enabled: true",
            pad + "  early: true", pad + std::string(kPluginEnd)};
}

std::vector<std::string> pause_block_bodies() {
    return {std::string(kPauseBegin), "update:", "  enabled: false", std::string(kPauseEnd)};
}

std::string lines_to_add_by_hand() {
    std::string text = "add these lines under plugins: by hand:";
    for (const std::string& body : plugin_block_bodies(2)) text += "\n" + body;
    return text;
}

struct Span { std::size_t first = 0, last = 0; bool found = false; };

struct Analysis {
    ConfigBlockState refusal = ConfigBlockState::Current;   // Current = no refusal
    std::string      detail;
    Span             plugin_block, pause_block;
    std::vector<char> managed;   // 1 for lines inside one of our blocks
    std::optional<std::size_t> plugins_line;
    bool        plugins_empty_flow = false;
    std::size_t item_indent = 2;
    std::optional<std::size_t> update_line;
    std::optional<bool>        update_enabled;
};

bool find_block(const Doc& doc, std::string_view begin_prefix, std::string_view end, Span& span, std::string& error) {
    for (std::size_t i = 0; i < doc.lines.size(); ++i) {
        if (trim(doc.lines[i].body).substr(0, begin_prefix.size()) != begin_prefix) continue;
        if (span.found) {
            error = "config.yaml holds two blocks marked '" + std::string(begin_prefix) + "'";
            return false;
        }
        std::size_t j = i + 1;
        while (j < doc.lines.size() && trim(doc.lines[j].body) != end) ++j;
        if (j == doc.lines.size()) {
            error = "the block marked '" + std::string(begin_prefix) + "' has no end marker";
            return false;
        }
        span = {i, j, true};
        i = j;
    }
    return true;
}

Analysis analyse(const Doc& doc) {
    Analysis a;
    a.managed.assign(doc.lines.size(), 0);
    std::string error;
    if (!find_block(doc, kPluginBeginPrefix, kPluginEnd, a.plugin_block, error) ||
        !find_block(doc, kPauseBegin, kPauseEnd, a.pause_block, error)) {
        a.refusal = ConfigBlockState::Unmergeable;
        a.detail = error;
        return a;
    }
    for (const Span* s : {&a.plugin_block, &a.pause_block}) {
        if (!s->found) continue;
        for (std::size_t i = s->first; i <= s->last; ++i) a.managed[i] = 1;
    }
    for (std::size_t i = 0; i < doc.lines.size(); ++i) {
        if (a.managed[i]) continue;
        const std::string& body = doc.lines[i].body;
        if (tab_in_indent(body)) {
            a.refusal = ConfigBlockState::Unmergeable;
            a.detail = "line " + std::to_string(i + 1) + " is indented with a tab; " + lines_to_add_by_hand();
            return a;
        }
        if (!is_top_level_key(body)) continue;
        const std::string_view key = key_of(body);
        if (key == "plugins") {
            if (a.plugins_line) {
                a.refusal = ConfigBlockState::Unmergeable;
                a.detail = "config.yaml has two top-level plugins: keys";
                return a;
            }
            a.plugins_line = i;
            const std::string_view value = value_after_colon(body);
            if (value == "[]") {
                a.plugins_empty_flow = true;
            } else if (!value.empty()) {
                a.refusal = ConfigBlockState::Unmergeable;
                a.detail = "plugins: is written as '" + std::string(value) + "' (only an empty [] flow list can be merged); " +
                           lines_to_add_by_hand();
                return a;
            }
        } else if (key == "update") {
            a.update_line = i;
        }
    }
    const auto section_end = [&](std::size_t start) {
        std::size_t j = start + 1;
        while (j < doc.lines.size()) {
            const std::string& b = doc.lines[j].body;
            if (!a.managed[j] && !blank_or_comment(b) && indent_of(b) == 0 && b.front() != '-') break;
            ++j;
        }
        return j;
    };
    if (a.plugins_line) {
        bool indent_found = false;
        for (std::size_t j = *a.plugins_line + 1, end = section_end(*a.plugins_line); j < end; ++j) {
            if (a.managed[j] || blank_or_comment(doc.lines[j].body)) continue;
            const std::string& body = doc.lines[j].body;
            const std::string_view t = trim(body);
            if (!indent_found && (t == "-" || t.substr(0, 2) == "- ")) {
                a.item_indent = indent_of(body);
                indent_found = true;
            }
            const std::string_view key = key_of(body);
            const std::string value = unquote_lower(value_after_colon(t.substr(0, 2) == "- " ? t.substr(2) : t));
            const std::string entry = unquote_lower(nevr_layout::kPluginEntryName);
            if ((key == "name" && value == entry) || (key == "file" && value == entry + ".dll")) {
                a.refusal = ConfigBlockState::ForeignEntry;
                a.detail = "line " + std::to_string(j + 1) + " already names EchoMapLoader outside the editor's block ('" +
                           std::string(t) + "'); remove that entry, or keep it and leave the editor's block out";
                return a;
            }
        }
    }
    if (a.update_line) {
        for (std::size_t j = *a.update_line + 1, end = section_end(*a.update_line); j < end; ++j) {
            if (a.managed[j] || blank_or_comment(doc.lines[j].body) || key_of(doc.lines[j].body) != "enabled") continue;
            const std::string value = unquote_lower(value_after_colon(doc.lines[j].body));
            if (value == "true" || value == "false") a.update_enabled = value == "true";
            break;
        }
    }
    return a;
}

// Lines [first, last] leave the document; when they ended it without a final newline, the new last line loses its
// ending too, so a remove undoes an append exactly.
void erase_lines(Doc& doc, std::size_t first, std::size_t last) {
    const bool was_final = last + 1 == doc.lines.size();
    const bool final_newline = doc.final_newline();
    doc.lines.erase(doc.lines.begin() + static_cast<std::ptrdiff_t>(first), doc.lines.begin() + static_cast<std::ptrdiff_t>(last) + 1);
    if (was_final && !final_newline && !doc.lines.empty()) doc.lines.back().eol.clear();
}

void insert_lines(Doc& doc, std::size_t at, const std::vector<std::string>& bodies) {
    const bool at_end = at == doc.lines.size();
    const bool final_newline = doc.final_newline();
    if (at_end && !doc.lines.empty()) doc.lines.back().eol = doc.eol;
    std::vector<Line> added;
    for (const std::string& body : bodies) added.push_back({body, doc.eol});
    if (at_end && !final_newline) added.back().eol.clear();
    doc.lines.insert(doc.lines.begin() + static_cast<std::ptrdiff_t>(at), added.begin(), added.end());
}

struct MergeOutcome { ConfigBlockState state = ConfigBlockState::Current; std::string text, detail; };

MergeOutcome merge_plugin(std::string_view text) {
    Doc doc = parse(text);
    if (doc.lines.empty()) {
        std::vector<std::string> bodies = {std::string(kNewFileHeader), "version: 1", "plugins:"};
        for (std::string& b : plugin_block_bodies(2)) bodies.push_back(std::move(b));
        insert_lines(doc, 0, bodies);
        return {ConfigBlockState::Current, render(doc), {}};
    }
    const Analysis a = analyse(doc);
    if (a.refusal != ConfigBlockState::Current) return {a.refusal, {}, a.detail};
    std::size_t plugins_line = a.plugins_line.value_or(0);
    if (a.plugin_block.found) {
        erase_lines(doc, a.plugin_block.first, a.plugin_block.last);
        if (a.plugins_line && *a.plugins_line > a.plugin_block.last) plugins_line -= a.plugin_block.last - a.plugin_block.first + 1;
    }
    if (!a.plugins_line) {
        std::vector<std::string> bodies = {"plugins:"};
        for (std::string& b : plugin_block_bodies(2)) bodies.push_back(std::move(b));
        insert_lines(doc, doc.lines.size(), bodies);
        return {ConfigBlockState::Current, render(doc), {}};
    }
    if (a.plugins_empty_flow) {
        std::string& body = doc.lines[plugins_line].body;
        const std::size_t flow = body.find("[]");
        body = "plugins:" + body.substr(flow + 2);
    }
    insert_lines(doc, plugins_line + 1, plugin_block_bodies(a.item_indent));
    return {ConfigBlockState::Current, render(doc), {}};
}

Diagnostic config_refusal(ConfigBlockState state, const std::string& detail) {
    return refusal(state == ConfigBlockState::ForeignEntry ? "CONFIG.FOREIGN_ENTRY" : "CONFIG.UNMERGEABLE",
                   "EchoConstruct could not add its map loader to the game's config.yaml, so the file was left as it was. Fix or remove the part named here, then try again: " + detail, "config.yaml");
}

}  // namespace

Result<std::string> merge_plugin_block(std::string_view yaml_text) {
    MergeOutcome merged = merge_plugin(yaml_text);
    if (merged.state != ConfigBlockState::Current) return std::vector{config_refusal(merged.state, merged.detail)};
    return std::move(merged.text);
}

Result<std::string> remove_plugin_block(std::string_view yaml_text) {
    Doc doc = parse(yaml_text);
    const Analysis a = analyse(doc);
    if (a.refusal == ConfigBlockState::Unmergeable && !a.plugin_block.found) return std::vector{config_refusal(a.refusal, a.detail)};
    if (a.plugin_block.found) erase_lines(doc, a.plugin_block.first, a.plugin_block.last);
    return render(doc);
}

Result<std::string> merge_update_pause(std::string_view yaml_text, bool paused) {
    Doc doc = parse(yaml_text);
    const Analysis a = analyse(doc);
    if (a.refusal == ConfigBlockState::Unmergeable) return std::vector{config_refusal(a.refusal, a.detail)};
    if (paused && a.update_line) {
        return std::vector{refusal("CONFIG.UPDATE_KEY",
                                   "The game's config.yaml already has its own update: section (line " + std::to_string(*a.update_line + 1) +
                                       "), so EchoConstruct left the file as it was. To pause nevr's self-update, open config.yaml and set 'enabled: false' under that section.",
                                   "config.yaml")};
    }
    if (a.pause_block.found) erase_lines(doc, a.pause_block.first, a.pause_block.last);
    if (paused) insert_lines(doc, doc.lines.size(), pause_block_bodies());
    return render(doc);
}

ConfigState inspect_config(std::string_view yaml_text) {
    ConfigState state;
    const Doc      doc = parse(yaml_text);
    const Analysis a = analyse(doc);
    state.pause_block = a.pause_block.found;
    state.update_enabled = a.update_enabled;
    if (doc.lines.empty()) {
        state.plugin_block = ConfigBlockState::Absent;
        return state;
    }
    const MergeOutcome merged = merge_plugin(yaml_text);
    if (merged.state != ConfigBlockState::Current) {
        state.plugin_block = merged.state;
        state.detail = merged.detail;
    } else if (!a.plugin_block.found) {
        state.plugin_block = ConfigBlockState::Absent;
    } else {
        state.plugin_block = merged.text == yaml_text ? ConfigBlockState::Current : ConfigBlockState::Stale;
    }
    return state;
}

Status validate_block_merge(std::string_view before, std::string_view after) {
    const Doc b = parse(before), a = parse(after);
    if (!b.lines.empty() && b.bom != a.bom) return refused("CONFIG.VALIDATE", "EchoConstruct\'s own change to config.yaml failed its check and was not written; the file is as it was. Copy details and report it. The check: " "the byte-order mark changed", "config.yaml");
    if (!b.lines.empty() && b.final_newline() != a.final_newline()) {
        return refused("CONFIG.VALIDATE", "EchoConstruct\'s own change to config.yaml failed its check and was not written; the file is as it was. Copy details and report it. The check: " "the final newline changed", "config.yaml");
    }
    const Analysis aa = analyse(a), ba = analyse(b);
    if (aa.refusal == ConfigBlockState::Unmergeable && !aa.plugin_block.found) {
        return refused("CONFIG.VALIDATE", "EchoConstruct\'s own change to config.yaml failed its check and was not written; the file is as it was. Copy details and report it. The check: " "the merged text is not mergeable: " + aa.detail, "config.yaml");
    }
    const auto block_is = [&](const Span& span, const std::vector<std::string>& bodies) {
        if (span.last - span.first + 1 != bodies.size()) return false;
        for (std::size_t i = 0; i < bodies.size(); ++i) {
            const Line& line = a.lines[span.first + i];
            if (line.body != bodies[i]) return false;
            if (line.eol != a.eol && !(line.eol.empty() && span.first + i + 1 == a.lines.size())) return false;
        }
        return true;
    };
    if (aa.plugin_block.found) {
        if (!aa.plugins_line || aa.plugin_block.first <= *aa.plugins_line ||
            !block_is(aa.plugin_block, plugin_block_bodies(aa.item_indent))) {
            return refused("CONFIG.VALIDATE",
                           "EchoConstruct\'s own change to config.yaml failed its check and was not written; the file is as it was. Copy details and report it. The check: " "the EchoMapLoader block is not the canonical block at indent " + std::to_string(aa.item_indent) +
                               " under plugins:",
                           "config.yaml");
        }
    }
    if (aa.pause_block.found && !block_is(aa.pause_block, pause_block_bodies())) {
        return refused("CONFIG.VALIDATE", "EchoConstruct\'s own change to config.yaml failed its check and was not written; the file is as it was. Copy details and report it. The check: " "the update pause block is not the canonical block", "config.yaml");
    }

    const auto outside = [](const Doc& d, const Analysis& an) {
        std::vector<std::string> out;
        for (std::size_t i = 0; i < d.lines.size(); ++i) {
            if (!an.managed.empty() && an.managed[i]) continue;
            out.push_back(d.lines[i].body + d.lines[i].eol);
        }
        if (!out.empty()) {
            std::string& last = out.back();
            while (!last.empty() && (last.back() == '\n' || last.back() == '\r')) last.pop_back();
        }
        return out;
    };
    std::vector<std::string> before_out = outside(b, ba), after_out = outside(a, aa);
    if (b.lines.empty()) {
        std::erase_if(after_out, [](const std::string& line) {
            const std::string_view body = trim(std::string_view(line).substr(0, line.find_first_of("\r\n")));
            return body.empty() || body.front() == '#' || body == "version: 1" || body == "plugins:";
        });
    } else {
        for (std::string& line : before_out) {
            if (line.substr(0, 8) == "plugins:" && trim(line.substr(8)).substr(0, 2) == "[]") {
                const std::size_t flow = line.find("[]");
                line = "plugins:" + line.substr(flow + 2);
            }
        }
        if (!ba.plugins_line) {
            const auto it = std::find_if(after_out.begin(), after_out.end(), [](const std::string& line) {
                return line.substr(0, line.find_first_of("\r\n")) == "plugins:";
            });
            if (it != after_out.end()) after_out.erase(it);
        }
    }
    if (before_out != after_out) {
        std::size_t i = 0;
        while (i < before_out.size() && i < after_out.size() && before_out[i] == after_out[i]) ++i;
        const std::string seen = i < after_out.size() ? after_out[i] : std::string("(end of file)");
        return refused("CONFIG.VALIDATE", "EchoConstruct\'s own change to config.yaml failed its check and was not written; the file is as it was. Copy details and report it. The check: " "a line outside the managed blocks changed: '" + seen + "'", "config.yaml");
    }
    return {};
}

}  // namespace echo::nevr
