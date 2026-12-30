#pragma once
// S3 P3: what each node type does, for people writing new scripts. Every catalogue type gets a category from
// rules on its name's words (data/scripts/node_docs/categories.tsv); hand-written rows (node_docs/docs.tsv) add
// a summary, a typical use and a line per pin. The pins and their types are never stored here: they are the live
// catalogue's, and a written pin line names one of them. Examples are stock scripts that name the class
// (node_classes.tsv), read at load.
#include <echo/scripting/graph_commands.hpp>
#include <echo_contracts.hpp>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace echo::script {

namespace detail {
struct DocsMutant {
    std::string drop_rule;            // a categories.tsv rule left out
    bool        drop_exit_sentence{}; // the M8 sentence left off every class
    bool        stale_pin{};          // every written row's first pin read under an old name
};
}  // namespace detail

inline constexpr std::string_view kOtherCategory = "Other";
// M8: on every class whose exits are not proven complete. No source proves a class's exits complete yet.
inline constexpr std::string_view kExitSentence = "Other outcomes end the thread (never routed in stock).";
inline constexpr std::size_t      kMaxExamples  = 3;

struct PinDoc {
    std::string name;   // a live port name, or `prefix.*` for every port named `prefix.<x>`
    std::string text;
    bool covers(std::string_view port) const noexcept;
};

struct CategoryRule {
    std::string              name, category;
    std::vector<std::string> words;   // a trailing * matches any name word it starts
};

struct NodeDoc {
    std::string         category;
    std::string         summary;     // empty: no written doc
    std::string         use;
    std::vector<PinDoc> pins;
    std::string         exit_note;   // kExitSentence or empty
    std::vector<u64>    examples;    // stock scripts naming the class, rules scripts first
    bool          written() const noexcept { return !summary.empty(); }
    const PinDoc* pin(std::string_view port) const noexcept;
};

class NodeDocs {
public:
    // `scripts_dir` is data/scripts: node_docs/*.tsv, node_classes.tsv and stock_script_roles.tsv. Missing files
    // leave the docs empty, never fail: the palette works without them.
    static NodeDocs load(const std::filesystem::path& scripts_dir, const NodeCatalog&, const detail::DocsMutant& = {});

    const NodeDoc*                 find(std::string_view type) const;
    std::span<const CategoryRule>  rules() const noexcept { return rules_; }
    // A written row that names no catalogue type or a pin the type does not have, a duplicate row, a bad rule.
    std::span<const std::string>   problems() const noexcept { return problems_; }

private:
    struct Hash {
        using is_transparent = void;
        std::size_t operator()(std::string_view s) const noexcept { return std::hash<std::string_view>{}(s); }
    };
    std::unordered_map<std::string, NodeDoc, Hash, std::equal_to<>> docs_;
    std::vector<CategoryRule>                                       rules_;
    std::vector<std::string>                                        problems_;
};

// "R15NetIsServerNode" -> r15 net is server node; "inttostring" -> inttostring.
std::vector<std::string> name_words(std::string_view type_name);
std::string_view         rule_category(std::span<const CategoryRule>, std::string_view type_name);
// Execution classes of the game: their stock wiring shows only the outcomes stock scripts routed.
bool exits_unproven(const NodeTypeInfo&) noexcept;

}  // namespace echo::script
