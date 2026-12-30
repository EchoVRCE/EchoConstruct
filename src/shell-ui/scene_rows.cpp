#include <ui/scene_rows.hpp>

#include <algorithm>
#include <tuple>
#include <numeric>

#include <ui/object_names.hpp>

namespace echo::ui {
namespace {

char lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }

// Runs for every object at each letter typed, so the first letter is compared before anything else is set up.
bool has_word(std::string_view text, std::string_view word) {
    if (word.empty()) return true;
    const char first = lower(word.front());
    for (std::size_t at = 0; at + word.size() <= text.size(); ++at) {
        if (lower(text[at]) != first) continue;
        std::size_t same = 1;
        while (same < word.size() && lower(text[at + same]) == lower(word[same])) ++same;
        if (same == word.size()) return true;
    }
    return false;
}

// Calls `keep(word)` for each word until one returns false.
template <class Keep>
bool every_word(std::string_view words, Keep keep) {
    while (true) {
        const std::size_t start = words.find_first_not_of(' ');
        if (start == std::string_view::npos) return true;
        words.remove_prefix(start);
        const std::size_t end = std::min(words.find(' '), words.size());
        if (!keep(words.substr(0, end))) return false;
        words.remove_prefix(end);
    }
}

// The kinds with a header even when nothing is in them, so a map with folders always has a place to drag a row out of one.
bool always_listed(SceneKind kind) {
    return kind != SceneKind::Sounds && kind != SceneKind::Effects && kind != SceneKind::Helpers && kind != SceneKind::BakeHelpers;
}

}  // namespace

bool text_has_words(std::string_view text, std::string_view words) {
    return every_word(words, [text](std::string_view word) { return has_word(text, word); });
}

std::string alike_key(const SceneItem& item, std::span<const std::string> folders) {
    std::string key = item.folder < folders.size() ? folders[item.folder] : std::string(kSceneKindNames[static_cast<std::size_t>(item.kind)]);
    return key.append("/").append(numbered_name(item.name).base);
}

NameOrder order_names(std::span<const std::string> names) {
    std::vector<std::string_view>             bases;   // the distinct ones; far fewer than names on a real level
    std::unordered_map<std::string_view, u32> base_of;
    std::vector<u64>                          numbers(names.size());
    NameOrder                                 out;
    out.alike.resize(names.size());
    base_of.reserve(names.size());
    for (std::size_t i = 0; i < names.size(); ++i) {
        const NumberedName name = numbered_name(names[i]);
        const auto [base, added] = base_of.try_emplace(name.base, static_cast<u32>(bases.size()));
        if (added) bases.push_back(name.base);
        out.alike[i] = base->second;
        numbers[i] = name.number;
    }
    std::vector<u32> by_name(bases.size()), rank(bases.size());
    std::iota(by_name.begin(), by_name.end(), 0u);
    std::ranges::sort(by_name, [&](u32 a, u32 b) { return natural_less(bases[a], bases[b]) || (!natural_less(bases[b], bases[a]) && bases[a] < bases[b]); });
    for (u32 i = 0; i < by_name.size(); ++i) rank[by_name[i]] = i;
    for (u32& alike : out.alike) alike = rank[alike];
    out.order.resize(names.size());
    std::iota(out.order.begin(), out.order.end(), 0u);
    std::ranges::sort(out.order, {}, [&](u32 i) { return std::tuple(out.alike[i], numbers[i], i); });
    return out;
}

void build_scene_rows(std::span<const SceneItem> items, std::span<const std::string> folders, const SceneFolds& folds, std::string_view search,
                      SceneRows& out, std::span<const std::string, kSceneKindCount> kind_words) {
    out.rows.clear();
    const bool searching = search.find_first_not_of(' ') != std::string_view::npos;
    const auto group_of = [&](const SceneItem& item) {
        return item.folder < folders.size() ? std::size_t{item.folder} : folders.size() + static_cast<std::size_t>(item.kind);
    };
    const auto group_name = [&](std::size_t group) -> std::string_view {
        return group < folders.size() ? std::string_view(folders[group]) : std::string_view(kSceneKindNames[group - folders.size()]);
    };
    const std::size_t groups = folders.size() + kSceneKindCount;
    struct Word {
        std::string_view  text;
        std::vector<bool> in_group;   // the word is in the group's own name
    };
    std::vector<Word> words;
    every_word(search, [&](std::string_view word) {
        words.push_back({word, std::vector<bool>(groups)});
        for (std::size_t group = 0; group < groups; ++group) words.back().in_group[group] = has_word(group_name(group), word);
        return true;
    });
    // Nothing when a word is found nowhere.
    const auto match = [&](const SceneItem& item, std::string_view other_words) -> std::optional<SceneMatch> {
        const std::size_t group = group_of(item), kind = folders.size() + static_cast<std::size_t>(item.kind);
        SceneMatch        why = SceneMatch::Name;
        for (const Word& word : words) {
            if (has_word(item.name, word.text)) continue;
            SceneMatch by;
            if (word.in_group[group]) by = SceneMatch::Group;
            else if (word.in_group[kind] || has_word(other_words, word.text)) by = SceneMatch::Kind;
            else if (has_word(item.also, word.text)) by = SceneMatch::GameName;
            else if (has_word(item.scripts, word.text)) by = SceneMatch::Script;
            else if (item.found) return SceneMatch::Material;
            else return std::nullopt;
            if (why == SceneMatch::Name) why = by;
        }
        return why;
    };

    std::vector<std::optional<SceneMatch>> matches(items.size());
    std::array<bool, kSceneKindCount>      kind_found{};
    bool                                   filtered = false;
    for (u32 i = 0; i < items.size(); ++i) {
        filtered |= items[i].left_out;
        if (!items[i].left_out) matches[i] = match(items[i], {});
        if (matches[i]) kind_found[static_cast<std::size_t>(items[i].kind)] = true;
    }
    std::vector<u32> counts(groups);
    std::vector<u32> kept;
    kept.reserve(items.size());
    for (u32 i = 0; i < items.size(); ++i) {
        const std::size_t kind = static_cast<std::size_t>(items[i].kind);
        if (!items[i].left_out && !kind_found[kind] && !kind_words[kind].empty()) matches[i] = match(items[i], kind_words[kind]);
        if (!matches[i]) continue;
        kept.push_back(i);
        ++counts[group_of(items[i])];
    }
    // Sorted by group, in the given order within each.
    std::vector<u32> next(groups);
    std::exclusive_scan(counts.begin(), counts.end(), next.begin(), 0u);
    std::vector<u32>& sorted = out.shown;
    sorted.resize(kept.size());
    const bool each_match = searching && kept.size() <= kFewMatches;
    for (u32 item : kept) sorted[next[group_of(items[item])]++] = item;

    std::size_t at = 0;
    for (std::size_t group = 0; group < groups; ++group) {
        const u32         count = counts[group];
        const std::size_t first = at;
        at += count;
        SceneRow header;
        header.count = count;
        if (group < folders.size()) {
            header.type = SceneRow::Type::Folder;
            header.value = static_cast<u32>(group);
            header.open = searching || folds.folders.contains(folders[group]);
            if (count == 0 && (filtered || (searching && !text_has_words(folders[group], search)))) continue;
        } else {
            const std::size_t kind = group - folders.size();
            header.type = SceneRow::Type::Kind;
            header.value = static_cast<u32>(kind);
            header.open = searching || folds.kinds[kind];
            if (count == 0 && (searching || filtered || folders.empty() || !always_listed(static_cast<SceneKind>(kind)))) continue;
        }
        out.rows.push_back(header);
        if (!header.open) continue;
        for (std::size_t from = first; from < at;) {
            std::size_t to = from + 1;
            while (to < at && items[sorted[to]].alike == items[sorted[from]].alike) ++to;
            bool inner = false, open = true;
            if (to - from >= kAlikeRows) {
                inner = true;
                open = each_match || folds.alike.contains(alike_key(items[sorted[from]], folders));
                out.rows.push_back({SceneRow::Type::Alike, sorted[from], static_cast<u32>(to - from), open, false, static_cast<u32>(from), *matches[sorted[from]]});
            }
            for (std::size_t i = from; open && i < to; ++i) out.rows.push_back({SceneRow::Type::Item, sorted[i], 0, false, inner, 0, *matches[sorted[i]]});
            from = to;
        }
    }
}

std::vector<u32> scene_range(std::span<const SceneRow> rows, std::size_t from, std::size_t to) {
    std::vector<u32> items;
    if (from >= rows.size() || to >= rows.size()) return items;
    if (rows[from].type != SceneRow::Type::Item || rows[to].type != SceneRow::Type::Item) return items;
    if (from > to) std::swap(from, to);
    for (std::size_t i = from; i <= to; ++i) {
        if (rows[i].type == SceneRow::Type::Item) items.push_back(rows[i].value);
    }
    return items;
}

}  // namespace echo::ui
