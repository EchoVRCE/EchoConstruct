#include <ui/help_pages.hpp>

#include <algorithm>
#include <functional>
#include <utility>

namespace echo::ui {
namespace {

constexpr std::pair<std::string_view, std::string_view> kOldHeadings[] = {
    {"Install and first run", "#install"},
    {"Make a map", "#make-your-first-map"},
    {"Place, edit and select", "place-and-arrange"},
    {"Inspector", "place-and-arrange"},
    {"Import meshes and materials", "import-your-own"},
    {"Rules and modes", "teams-and-rules"},
    {"Scripts and graphs", "first-script"},
    {"Lighting and bake", "lighting"},
    {"Play and Export", "play"},
};

// Words of a question that say nothing about what is asked.
constexpr std::string_view kFillers[] = {"a",  "an", "and", "am",  "are", "at",  "can", "do", "does", "for", "from", "how", "i",    "in",   "is",    "it",
                                         "me", "my", "of",  "on",  "or",  "the", "to",  "up", "want", "was", "we",   "what", "when", "where", "which", "why",
                                         "will", "with", "you", "your"};

bool in_word(char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '\'' || static_cast<unsigned char>(c) >= 0x80; }

std::size_t times(std::string_view text, std::string_view word) {
    std::size_t n = 0;
    for (std::size_t at = text.find(word); at != std::string_view::npos; at = text.find(word, at + word.size())) ++n;
    return n;
}

// Each with its leading space, so that it only matches where a word begins.
std::vector<std::string> question_words(std::string_view question) {
    const std::string        text = help_words(question);
    std::vector<std::string> all, matter;
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t next = std::min(text.find(' ', at + 1), text.size());
        std::string       word = text.substr(at, next - at);
        const bool        filler = std::ranges::find(kFillers, std::string_view(word).substr(1)) != std::end(kFillers);
        if (word.size() > 4 && word.ends_with('s') && !word.ends_with("ss")) word.pop_back();   // "doors" finds "door"
        if (!filler) matter.push_back(word);
        all.push_back(std::move(word));
        at = next;
    }
    return matter.empty() ? all : matter;
}

}  // namespace

std::string help_words(std::string_view text) {
    std::string out;
    bool        inside = false;
    for (char c : text) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        if (!in_word(c)) {
            inside = false;
            continue;
        }
        if (!inside) out += ' ';
        inside = true;
        out += c;
        if (out.ends_with(" color")) out.replace(out.size() - 1, 1, "ur");
    }
    return out;
}

std::vector<std::size_t> search_help(std::span<const HelpSection> sections, std::string_view question) {
    constexpr std::size_t                            kInHeading = 1000;
    std::vector<std::pair<std::size_t, std::size_t>> found;   // points, place
    const std::vector<std::string>                   words = question_words(question);
    if (words.empty()) return {};
    for (std::size_t i = 0; i < sections.size(); ++i) {
        std::size_t points = 0;
        for (const std::string& word : words) {
            const std::size_t here = kInHeading * std::min<std::size_t>(times(sections[i].heading, word), 1) + times(sections[i].text, word);
            points = here == 0 ? 0 : points + here;
            if (here == 0) break;
        }
        if (points > 0) found.emplace_back(points, i);
    }
    std::ranges::stable_sort(found, std::ranges::greater{}, &std::pair<std::size_t, std::size_t>::first);
    std::vector<std::size_t> places;
    for (const auto& [points, place] : found) places.push_back(place);
    return places;
}

std::optional<std::string> help_page_for(std::string_view old_heading) {
    const auto found = std::ranges::find(kOldHeadings, old_heading, &std::pair<std::string_view, std::string_view>::first);
    if (found == std::end(kOldHeadings)) return std::nullopt;
    return std::string(found->second);
}

std::optional<std::string> help_page_from_link(std::string_view target) {
    const std::size_t hash = target.find('#');
    const std::string slug(hash == std::string_view::npos ? std::string_view() : target.substr(hash));
    std::string_view  file = target.substr(0, hash);
    for (const std::string_view folder : {"./", "../", "docs/", "creator/"})
        if (file.starts_with(folder)) file.remove_prefix(folder.size());
    if (!file.ends_with(".md") || file.find_first_of("/\\:") != std::string_view::npos) return std::nullopt;
    file.remove_suffix(3);
    return (file == "USER_GUIDE" ? std::string() : std::string(file)) + slug;
}

}  // namespace echo::ui
