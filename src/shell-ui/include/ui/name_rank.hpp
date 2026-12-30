// How well a name answers a typed search, so that every search box lists its finds in the same order.
#pragma once

#include <algorithm>
#include <cstddef>
#include <string_view>

namespace echo::ui {

enum NameRank : int { kExactName, kNameBegins, kWordsBegin, kOtherMatch };

namespace detail {

inline char folded(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }

inline bool begins_with(std::string_view text, std::string_view start) {
    return text.size() >= start.size() && std::ranges::equal(text.substr(0, start.size()), start, {}, folded, folded);
}

inline bool has_word_beginning(std::string_view text, std::string_view start) {
    const auto in_word = [](char c) { return (folded(c) >= 'a' && folded(c) <= 'z') || (c >= '0' && c <= '9'); };
    for (std::size_t at = 0; at < text.size(); ++at)
        if ((at == 0 || !in_word(text[at - 1])) && begins_with(text.substr(at), start)) return true;
    return false;
}

}  // namespace detail

// Sort by it with a stable sort. kOtherMatch says nothing about whether the name matches at all.
inline NameRank name_rank(std::string_view name, std::string_view typed) {
    typed.remove_prefix(std::min(typed.find_first_not_of(' '), typed.size()));
    typed = typed.substr(0, typed.find_last_not_of(' ') + 1);
    if (detail::begins_with(name, typed)) return name.size() == typed.size() ? kExactName : kNameBegins;
    while (!typed.empty()) {
        const std::size_t end = std::min(typed.find(' '), typed.size());
        if (!detail::has_word_beginning(name, typed.substr(0, end))) return kOtherMatch;
        typed.remove_prefix(std::min(typed.find_first_not_of(' ', end), typed.size()));
    }
    return kWordsBegin;
}

struct StepNames {
    std::string_view shown;         // on the Script page
    std::string_view game;          // the game's own
    std::string_view words;         // the shown name and what else a maker may type for it
    bool             has_plain{};   // false: the shown name is the game's
};

struct StepRank {
    bool     raw{};   // sorts first: a step without a plain name comes after those with one, unless its name was typed exactly
    NameRank name{};
};

// `asked` is `typed` without its filler words; the shown name of "Wait a random time" holds one.
inline StepRank step_rank(const StepNames& step, std::string_view typed, std::string_view asked) {
    NameRank       rank = std::min(name_rank(step.shown, typed), name_rank(step.shown, asked));
    const NameRank game = name_rank(step.game, typed);
    if (game == kExactName) rank = kExactName;
    else if (game != kOtherMatch || name_rank(step.words, asked) != kOtherMatch) rank = std::min(rank, kWordsBegin);
    return {!step.has_plain && rank != kExactName, rank};
}

}  // namespace echo::ui
