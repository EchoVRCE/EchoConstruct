#pragma once
// The text the generator can write, read from its own source: every string in codegen*.cpp that holds C++. Each has to turn
// up in the text of a script that exports, so a new line in the generator is red until a graph has it and the exporter reads it.
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace generator_text {

namespace fs = std::filesystem;

struct Piece {
    std::string where, text;   // `$1` in an operator's form stands for a value's name
};

inline bool in_name(char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_'; }

inline char escaped(std::string_view source, std::size_t& at) {   // `at` on the character after the backslash
    const char c = source[at];
    if (c == 'x') {
        unsigned v = 0;
        while (std::isxdigit(static_cast<unsigned char>(source[at + 1])) != 0) v = v * 16 + static_cast<unsigned>(std::stoi(std::string(1, source[++at]), nullptr, 16));
        return static_cast<char>(v);
    }
    if (c >= '0' && c <= '7') {
        unsigned v = static_cast<unsigned>(c - '0');
        while (source[at + 1] >= '0' && source[at + 1] <= '7') v = v * 8 + static_cast<unsigned>(source[++at] - '0');
        return static_cast<char>(v);
    }
    return c == 'n' ? '\n' : c == 't' ? '\t' : c == 'r' ? '\r' : c;
}

inline void add_piece(const std::string& where, std::string_view text, std::vector<Piece>& out) {
    for (std::size_t from = 0; from <= text.size();) {
        const std::size_t end = std::min(text.find('\n', from), text.size());
        std::string_view line = text.substr(from, end - from);
        from = end + 1;
        while (!line.empty() && line.front() == ' ') line.remove_prefix(1);
        const auto note = line.find("//");
        if (note != std::string_view::npos) line = line.substr(0, note);
        while (!line.empty() && line.back() == ' ') line.remove_suffix(1);
        if (line.size() > 3 && line.find_first_of("(){}[];=<>&*") != std::string_view::npos) out.push_back({where, std::string(line)});
    }
}

// Strings of C++ in one source file; what stands inside a call of refuse(), block() or one of the other readers is no output.
inline void read_source(const fs::path& file, std::vector<Piece>& out) {
    std::ifstream in(file, std::ios::binary);
    const std::string s{std::istreambuf_iterator<char>(in), {}};
    static const std::set<std::string, std::less<>> readers = {"refuse", "block", "blocking", "value", "shape", "variable", "pooled", "lift_kind_off", "mutant",
                                                               "find", "count", "contains", "starts_with", "ends_with", "rfind", "find_first_of", "find_last_of"};
    std::string word, before;
    int line = 1, depth = 0, closed_at = -1;   // closed_at: the depth at which a reader's call ends
    std::string joined;                        // strings that stand side by side are one
    int joined_line = 0;
    const auto flush = [&] {
        if (!joined.empty()) add_piece(file.filename().string() + ":" + std::to_string(joined_line), joined, out);
        joined.clear();
    };
    for (std::size_t at = 0; at < s.size(); ++at) {
        const char c = s[at];
        if (c == '\n') ++line;
        if (std::isspace(static_cast<unsigned char>(c)) != 0) continue;
        if (c == '/' && at + 1 < s.size() && s[at + 1] == '/') {
            at = std::min(s.find('\n', at), s.size()) - 1;
            continue;
        }
        if (c == '\'') {
            at += s[at + 1] == '\\' ? 3 : 2;
            while (at < s.size() && s[at] != '\'') ++at;
            flush();
            continue;
        }
        if (c == '"') {
            std::string text;
            const int from_line = line;
            if (at > 0 && s[at - 1] == 'R') {
                const std::size_t open = s.find('(', at);
                const std::string close = ")" + s.substr(at + 1, open - at - 1) + "\"";
                const std::size_t end = s.find(close, open);
                text = s.substr(open + 1, end - open - 1);
                line += static_cast<int>(std::count(text.begin(), text.end(), '\n'));
                std::erase(text, '\r');
                at = end + close.size() - 1;
            } else {
                for (++at; s[at] != '"'; ++at) text += s[at] == '\\' ? escaped(s, ++at) : s[at];
            }
            if (joined.empty()) joined_line = from_line;
            if (closed_at < 0) joined += text;
            word.clear();
            continue;
        }
        if (in_name(c)) {
            const std::size_t from = at;
            while (at + 1 < s.size() && in_name(s[at + 1])) ++at;
            word = s.substr(from, at - from + 1);
            if (word != "R") flush();
            continue;
        }
        flush();
        if (c == '(') {
            if (closed_at < 0 && readers.contains(word)) closed_at = depth;
            ++depth;
        } else if (c == ')') {
            if (--depth == closed_at) closed_at = -1;
        }
        word.clear();
    }
    flush();
}

inline std::vector<Piece> pieces(const fs::path& src) {
    std::vector<Piece> all;
    for (const auto& e : fs::directory_iterator(src / "src" / "scripting"))
        if (e.path().filename().string().starts_with("codegen") && e.path().extension() == ".cpp") read_source(e.path(), all);
    std::set<std::string> seen;
    std::erase_if(all, [&](const Piece& p) { return !seen.insert(p.text).second; });
    return all;
}

inline bool stands_in(const std::string& piece, std::string_view text) {
    if (piece.find('$') == std::string::npos) return text.find(piece) != std::string_view::npos;
    const std::string first = piece.substr(0, piece.find('$'));
    for (std::size_t at = text.find(first); at != std::string_view::npos; at = text.find(first, at + 1)) {
        std::size_t here = at, k = 0;
        while (k < piece.size() && here < text.size()) {
            if (piece[k] == '$') {
                if (!in_name(text[here])) break;
                while (here < text.size() && in_name(text[here])) ++here;
                k += 2;
            } else if (piece[k++] != text[here++]) {
                k = 0;
                break;
            }
        }
        if (k == piece.size()) return true;
    }
    return false;
}

}  // namespace generator_text
