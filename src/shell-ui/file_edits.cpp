#include <ui/file_edits.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/foundation/data_overlay.hpp>

#include <algorithm>
#include <memory>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <system_error>

#include <echo/document-model/commands.hpp>
#include <echo/persistence/project.hpp>
#include <ui/session.hpp>

namespace echo::ui {
namespace {

Diagnostic refusal(std::string code, std::string message, std::string subject = {}) {
    return {Severity::Blocking, std::move(code), std::move(message), std::move(subject), {}};
}

void (*g_file_edit_handler)(u64) = nullptr;

class JsonReader {
public:
    explicit JsonReader(std::string_view text) : s_(text) {}

    JsonCheck run() {
        space();
        if (at_ == s_.size()) {
            fail("the text is empty; a JSON file holds one value");
        } else if (value(0)) {
            space();
            if (at_ != s_.size()) fail("extra text after the end of the JSON value");
        }
        JsonCheck out;
        if (message_.empty()) return out;
        out.ok = false;
        out.message = message_;
        out.line = 1;
        std::size_t line_start = 0;
        for (std::size_t i = 0; i < error_at_; ++i) {
            if (s_[i] != '\n') continue;
            ++out.line;
            line_start = i + 1;
        }
        out.column = static_cast<int>(error_at_ - line_start) + 1;
        return out;
    }

private:
    static constexpr int kMaxDepth = 256;

    bool fail(std::string message) {
        if (message_.empty()) {
            message_ = std::move(message);
            error_at_ = at_;
        }
        return false;
    }
    bool more() const { return at_ < s_.size(); }
    char peek() const { return s_[at_]; }
    void space() {
        while (more() && (peek() == ' ' || peek() == '\t' || peek() == '\n' || peek() == '\r')) ++at_;
    }
    static bool digit(char c) { return c >= '0' && c <= '9'; }
    static bool hex(char c) { return digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }

    bool value(int depth) {
        space();
        if (!more()) return fail("the text ends where a value should be");
        if (depth > kMaxDepth) return fail("nested deeper than 256 levels");
        const char c = peek();
        if (c == '{') return container(depth, '}');
        if (c == '[') return container(depth, ']');
        if (c == '"') return string();
        if (c == 't') return word("true");
        if (c == 'f') return word("false");
        if (c == 'n') return word("null");
        if (c == '-' || digit(c)) return number();
        if (c == '}' || c == ']') return fail(std::string("a value is missing before '") + c + "'");
        return fail(std::string("unexpected character '") + c + "'");
    }

    bool container(int depth, char close) {
        const bool object = close == '}';
        ++at_;
        space();
        if (more() && peek() == close) {
            ++at_;
            return true;
        }
        for (;;) {
            space();
            if (object) {
                if (!more() || peek() != '"') {
                    if (more() && peek() == '}') return fail("a comma before '}' with no member after it");
                    return fail("expected a quoted key");
                }
                if (!string()) return false;
                space();
                if (!more() || peek() != ':') return fail("expected ':' after the key");
                ++at_;
            } else if (more() && peek() == ']') {
                return fail("a comma before ']' with no value after it");
            }
            if (!value(depth + 1)) return false;
            space();
            if (more() && peek() == ',') {
                ++at_;
                continue;
            }
            if (more() && peek() == close) {
                ++at_;
                return true;
            }
            return fail(std::string("expected ',' or '") + close + "'");
        }
    }

    bool string() {
        ++at_;
        while (more()) {
            const char c = peek();
            if (c == '"') {
                ++at_;
                return true;
            }
            if (static_cast<unsigned char>(c) < 0x20) return fail("a line break or control character inside a string");
            if (c == '\\') {
                ++at_;
                if (!more()) break;
                const char e = peek();
                if (e == 'u') {
                    for (int k = 1; k <= 4; ++k) {
                        if (at_ + k >= s_.size() || !hex(s_[at_ + k])) return fail("\\u needs four hex digits");
                    }
                    at_ += 4;
                } else if (std::string_view("\"\\/bfnrt").find(e) == std::string_view::npos) {
                    return fail(std::string("unknown escape '\\") + e + "'");
                }
            }
            ++at_;
        }
        return fail("a string that never closes");
    }

    bool word(std::string_view w) {
        if (s_.substr(at_, w.size()) != w) return fail("unexpected word; JSON knows true, false and null");
        at_ += w.size();
        return true;
    }

    bool number() {
        if (peek() == '-') ++at_;
        if (!more() || !digit(peek())) return fail("a number needs a digit");
        if (peek() == '0') {
            ++at_;
        } else {
            while (more() && digit(peek())) ++at_;
        }
        if (more() && peek() == '.') {
            ++at_;
            if (!more() || !digit(peek())) return fail("a number needs a digit after '.'");
            while (more() && digit(peek())) ++at_;
        }
        if (more() && (peek() == 'e' || peek() == 'E')) {
            ++at_;
            if (more() && (peek() == '+' || peek() == '-')) ++at_;
            if (!more() || !digit(peek())) return fail("a number needs a digit in its exponent");
            while (more() && digit(peek())) ++at_;
        }
        return true;
    }

    std::string_view s_;
    std::size_t      at_{};
    std::string      message_;
    std::size_t      error_at_{};
};

std::size_t first_bad_utf8(std::string_view s) {
    std::size_t i = 0;
    while (i < s.size()) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x80) {
            ++i;
            continue;
        }
        const std::size_t len = (c >= 0xC2 && c <= 0xDF) ? 2 : (c >= 0xE0 && c <= 0xEF) ? 3 : (c >= 0xF0 && c <= 0xF4) ? 4 : 0;
        if (len == 0 || i + len > s.size()) return i;
        for (std::size_t k = 1; k < len; ++k) {
            if ((static_cast<unsigned char>(s[i + k]) & 0xC0) != 0x80) return i;
        }
        i += len;
    }
    return std::string_view::npos;
}

constexpr std::string_view kSidecarHeader = "echo-file-edits 1\n";

}  // namespace

Result<codecs::JsonResource> read_stock_json(const std::filesystem::path& corpus, u64 hash, std::string_view name) {
    const std::filesystem::path path = data_file(corpus, codecs::kJsonResourceType, name, hash);
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        const std::string shown = name.empty() ? foundation::id_name(hash, foundation::IdKind::Asset) : std::string(name);
        return std::vector{refusal("FILES.STOCK.MISSING", "The game's copy of '" + shown + "' is not in the game's level files. Check the game folder in Settings, or repair the game install, then try again.", shown)};
    }
    Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(path);
    if (!bytes.has_value()) return std::vector<Diagnostic>(bytes.diagnostics().begin(), bytes.diagnostics().end());
    return codecs::decode_json_resource(bytes.value());
}

std::optional<std::string> unreadable_text(std::string_view text) {
    if (text.size() > kFileEditMaxBytes) {
        return "This file is " + std::to_string(text.size() >> 20) + " MB; the file editor opens files up to " +
               std::to_string(kFileEditMaxBytes >> 20) + " MB.";
    }
    if (const std::size_t zero = text.find('\0'); zero != std::string_view::npos) {
        return "This file holds binary data (a zero byte at offset " + std::to_string(zero) + "), so it cannot be edited as text.";
    }
    if (const std::size_t bad = first_bad_utf8(text); bad != std::string_view::npos) {
        return "This file is not UTF-8 text (a stray byte at offset " + std::to_string(bad) + "), so it cannot be edited as text.";
    }
    return std::nullopt;
}

JsonCheck check_json(std::string_view text) { return JsonReader(text).run(); }

std::string pretty_json(std::string_view s) {
    std::string out;
    out.reserve(s.size() + s.size() / 4);
    std::size_t depth = 0;
    const auto newline = [&] {
        out += '\n';
        out.append(depth * 4, ' ');
    };
    const auto is_space = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; };
    std::size_t i = 0;
    while (i < s.size()) {
        const char c = s[i];
        if (is_space(c)) {
            ++i;
        } else if (c == '"') {
            const std::size_t start = i++;
            while (i < s.size() && s[i] != '"') i += s[i] == '\\' ? 2 : 1;
            i = std::min(i + 1, s.size());
            out.append(s.substr(start, i - start));
        } else if (c == '{' || c == '[') {
            const char close = c == '{' ? '}' : ']';
            std::size_t next = i + 1;
            while (next < s.size() && is_space(s[next])) ++next;
            out += c;
            if (next < s.size() && s[next] == close) {
                out += close;
                i = next + 1;
            } else {
                ++depth;
                newline();
                ++i;
            }
        } else if (c == '}' || c == ']') {
            if (depth > 0) --depth;
            newline();
            out += c;
            ++i;
        } else if (c == ',') {
            out += ',';
            newline();
            ++i;
        } else if (c == ':') {
            out += ": ";
            ++i;
        } else {
            const std::size_t start = i;
            while (i < s.size() && !is_space(s[i]) && std::string_view(",:{}[]\"").find(s[i]) == std::string_view::npos) ++i;
            out.append(s.substr(start, i - start));
        }
    }
    out += '\n';
    return out;
}

// Format: the header line, then per file "0x<hash> <path bytes> <body bytes>\n<path><body>\n".
FileEdits read_file_edits(const std::filesystem::path& sidecar) {
    FileEdits edits;
    std::ifstream in(sidecar, std::ios::binary);
    if (!in) return edits;
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (!text.starts_with(kSidecarHeader)) return edits;
    std::size_t at = kSidecarHeader.size();
    while (at < text.size()) {
        const std::size_t eol = text.find('\n', at);
        if (eol == std::string::npos) break;
        unsigned long long hash = 0, path_size = 0, body_size = 0;
        const std::string line = text.substr(at, eol - at);
        if (std::sscanf(line.c_str(), "0x%llx %llu %llu", &hash, &path_size, &body_size) != 3) break;
        const std::size_t start = eol + 1;
        if (path_size > text.size() - start || body_size > text.size() - start - path_size) break;
        edits[hash] = FileEdit{text.substr(start, path_size), text.substr(start + path_size, body_size)};
        at = start + path_size + body_size + 1;
    }
    return edits;
}

bool write_file_edits(const std::filesystem::path& sidecar, const FileEdits& edits) {
    std::error_code ec;
    if (edits.empty()) {
        std::filesystem::remove(sidecar, ec);
        return !ec;
    }
    std::filesystem::path temp = sidecar;
    temp += ".tmp";
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        out << kSidecarHeader;
        for (const auto& [hash, edit] : edits) {
            char line[80];
            std::snprintf(line, sizeof line, "0x%016llX %llu %llu\n", static_cast<unsigned long long>(hash),
                          static_cast<unsigned long long>(edit.source_path.size()),
                          static_cast<unsigned long long>(edit.body.size()));
            out << line << edit.source_path << edit.body << '\n';
        }
        if (!out.flush()) {
            out.close();
            std::filesystem::remove(temp, ec);
            return false;
        }
    }
    std::filesystem::rename(temp, sidecar, ec);
    if (ec) std::filesystem::remove(temp, ec);
    return !ec;
}

Status apply_file_edits(std::vector<RulesRow>& rows, const FileEdits& edits, const model::Document& doc,
                        const std::filesystem::path& corpus, std::string_view level) {
    namespace rules = model::rules;
    Status status;
    if (edits.empty()) return status;
    Result<StockRules> stock = stock_rules(read_balance_list(doc), corpus, level);
    if (!stock.has_value()) {
        for (const Diagnostic& d : stock.diagnostics()) status.add(d);
        return status;
    }
    const u64 json_type = static_cast<u64>(rad_hash(codecs::kJsonResourceType));
    const u64 listed_arena = static_cast<u64>(rad_hash(rules::kArenaRulesName));
    const StockRulesFile* map_settings = stock.value().file(rules::File::MapSettings);
    const StockRulesFile* arena = stock.value().file(rules::File::ArenaRules);
    for (const auto& [hash, edit] : edits) {
        // export_rules took the rules files' text as its base, checked it and built their rows.
        if (map_settings != nullptr && map_settings->hash == hash) continue;
        if (arena != nullptr && (arena->hash == hash || hash == listed_arena)) continue;
        bool shipped = false;
        for (RulesRow& row : rows) {
            if (row.type != json_type || (row.name != hash && row.replaces != hash && row.answers_for != hash)) continue;
            // export_rules may ship the file under the map's own name; its header path stays the row's.
            Result<codecs::JsonResource> row_file = codecs::decode_json_resource(row.bytes);
            Result<std::vector<u8>> bytes =
                codecs::encode_json_resource({row_file.has_value() ? row_file.value().source_path : edit.source_path, edit.body});
            if (!bytes.has_value()) {
                for (const Diagnostic& d : bytes.diagnostics()) status.add(d);
                continue;
            }
            row.bytes = std::move(bytes.value());
            shipped = true;
        }
        if (shipped) continue;
        Result<std::vector<u8>> bytes = codecs::encode_json_resource({edit.source_path, edit.body});
        if (!bytes.has_value()) {
            for (const Diagnostic& d : bytes.diagnostics()) status.add(d);
            continue;
        }
        // A settings-file copy is a key the game does not have: it ships as an addition, not an override.
        std::error_code ec;
        const bool      game_has_file = std::filesystem::exists(data_file(corpus, codecs::kJsonResourceType, {}, hash), ec);
        rows.push_back({json_type, hash, std::move(bytes.value()), game_has_file ? dist::RowRole::Override : dist::RowRole::Add, 0, 0, false});
    }
    return status;
}

namespace {

// The session outlives every command on its stack: a reset or reopen replaces the stack with it.
class FileEditCommand final : public model::Command {
public:
    FileEditCommand(EditorSession& session, u64 hash, std::optional<FileEdit> before, std::optional<FileEdit> after, std::string label)
        : session_(&session), hash_(hash), before_(std::move(before)), after_(std::move(after)), label_(std::move(label)) {}
    void        apply(model::DocumentEditor&) override { session_->set_file_edit(hash_, after_); }
    void        revert(model::DocumentEditor&) override { session_->set_file_edit(hash_, before_); }
    std::string label() const override { return label_; }
    CommandId   coalesce_key() const override { return CommandId{0}; }
    std::size_t approx_bytes() const override {
        const auto size = [](const std::optional<FileEdit>& e) { return e ? e->source_path.size() + e->body.size() : 0; };
        return sizeof(*this) + label_.size() + size(before_) + size(after_);
    }

private:
    EditorSession*          session_;
    u64                     hash_;
    std::optional<FileEdit> before_;
    std::optional<FileEdit> after_;
    std::string             label_;
};

}  // namespace

persist::AuthoredCommand file_edit_command(EditorSession& session, u64 hash, std::optional<FileEdit> before, std::optional<FileEdit> after,
                                           std::string label) {
    // No payload: <project>.files holds the text, and the journal never replays this kind.
    return {std::make_unique<FileEditCommand>(session, hash, std::move(before), std::move(after), std::move(label)),
            persist::JournaledCommand{std::string(kFileEditKind), {}}};
}

void request_file_edit(u64 hash) {
    if (g_file_edit_handler != nullptr) g_file_edit_handler(hash);
}

void set_file_edit_handler(void (*handler)(u64)) { g_file_edit_handler = handler; }

}  // namespace echo::ui
