#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "shell.hpp"

namespace echo::shell {

// The Guide panel: docs/USER_GUIDE.md beside the editor, rendered in place (headings, paragraphs, lists, tables, mono spans).
enum class GuideStyle : std::uint8_t { Plain, Bold, Mono };

struct GuideWord {
    std::string text;
    GuideStyle  style{GuideStyle::Plain};
    bool        space_before{};   // false: drawn flush against the previous word ("`.kfclvl`," is two words)
    std::string link{};           // where a click goes, as written: "lighting.md", "#sky"; empty: not a link to a help page
};

enum class GuideBlockKind : std::uint8_t { Title, Section, Subsection, Paragraph, ListItem, Table };

struct GuideBlock {
    GuideBlockKind         kind{GuideBlockKind::Paragraph};
    std::string            heading;   // headings only: the text after the hashes, as written ("3. Make a map")
    std::string            marker;    // list items only: "-" or "3."
    int                    depth{};   // list items only: 1 when the line is indented under another item
    std::vector<GuideWord> words;
    std::size_t            columns{};                 // tables only
    std::vector<std::vector<GuideWord>> cells;        // tables only: row by row, the header first
};

struct GuideDoc {
    std::vector<GuideBlock>  blocks;
    std::vector<std::size_t> sections;   // indexes into blocks of the `## ` headings, in file order
};

// --guide-mutant no-headings: `## ` lines parse as paragraphs, so the selftest's section count must fail.
enum class GuideMutant : std::uint8_t { None, NoHeadings };
extern GuideMutant g_guide_mutant;

GuideDoc parse_guide(std::string_view markdown, GuideMutant mutant = GuideMutant::None);

// The guide beside the editor, parsed again only when the file's mtime changes. Empty when the file is missing.
const GuideDoc& guide_document();

// Opens the Guide panel scrolled to the `## ` section titled `heading` ("Make a map" or "3. Make a map", any case).
// Returns false, and opens the panel at the top, when no section has that title.
bool show_guide_section(std::string_view heading);

// The same, for the selftest: false when the page or the heading is not there (the page still opens when it exists).
bool             open_guide_anchor(std::string_view anchor);
void             show_user_guide();   // back from an anchor's page
std::string      heading_slug(std::string_view heading);   // "Fix buttons" -> "fix-buttons"
// Guide search: every docs/creator heading (title, ## and ###), indexed once on first use.
struct GuideHeading {
    std::string page, heading, slug;
};
std::span<const GuideHeading> guide_heading_index();
void guide_search(std::string_view query, std::vector<const GuideHeading*>& hits);   // the best twelve, best first

}  // namespace echo::shell
