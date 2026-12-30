#pragma once
// Which help page a link or a section of the old single-page guide leads to. A page id is a docs/creator file name
// without .md, with an optional "#<heading slug>": what the Guide's open_guide_anchor takes. The user guide itself,
// docs/USER_GUIDE.md, is the empty id.
#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace echo::ui {

// The page that replaced a heading of the old guide; nothing for a heading it never had.
std::optional<std::string> help_page_for(std::string_view old_heading);

// The page a link in a help page names: "lighting.md", "creator/lighting.md#sky", "../USER_GUIDE.md". Nothing for
// any other target, such as a web address or a file that is no page.
std::optional<std::string> help_page_from_link(std::string_view target);

// One heading of a help page and what stands below it. `heading` and `text` are searched, both made by help_words.
struct HelpSection {
    std::string heading, text;
};

// Lower case, each word with one space before it, "color" as "colour".
std::string help_words(std::string_view text);

// The sections that answer a question such as "How do I add a door?", best first, as places in `sections`: every word
// that matters begins a word of the section. A word in the heading counts most, then how often the words come up.
std::vector<std::size_t> search_help(std::span<const HelpSection> sections, std::string_view question);

}  // namespace echo::ui
