#pragma once
// S3 P4: the node palette behind the Node Library panel and the Graph panel's Add popup. Every catalogue type,
// indexed once (lowercase words of its names, category, family, doc and pin types) so a search allocates nothing;
// the F9 families (data/scripts/f9_families.tsv) come first, the badge is node_type_proof against the ledger, and
// a wire dragged from a pin lists only the types that can take it.
#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/node_docs.hpp>
#include <echo/scripting/proof_ledger.hpp>
#include <echo_contracts.hpp>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace echo::script {

namespace detail {
// Must-fail arms (node_palette_tests). CompatibleIgnoresType lists every type with a port on the pin's side;
// BadgeFromType gives a placed node its type's palette badge instead of the placement's proof; NetFirst puts every
// R15/Net type outside the Add menu groups back in Multiplayer; HideUnavailable makes node_list_query drop Unavailable types again.
enum class PaletteMutant : u8 { None, CompatibleIgnoresType, BadgeFromType, FollowNeverRebadges, FollowAlwaysRebadges,
                                NetFirst, HideUnavailable };
// Arms node_list_query for every caller in the process (the editor selftests' --palette-mutant hide-unavailable).
void set_node_list_mutant(PaletteMutant);
}  // namespace detail

struct PaletteEntry {
    const NodeTypeInfo* info{};
    const NodeDoc*      doc{};      // never null once built (P3's docs)
    std::string         category;   // the doc's: written, else the Add menu group, else the name rules, else Other
    std::string         summary;    // the written doc's summary; empty without one
    std::string         family;     // the F9 family ("Gamemode essentials"); empty for the rest
    u32                 stock_uses{};   // stock gamemode scripts naming the type (palette.tsv)
    Proof               badge{Proof::Unchecked};
    std::string         words;      // lowercase haystack: names, category, family, summary, `in:<type>`, `out:<type>`
};

enum class PaletteKind : u8 { All, Steps, Values, Flow };

struct PaletteQuery {
    std::string_view text;              // whitespace-separated words; every one must match
    bool             proven_only{};
    bool             show_unavailable{true};   // no node is hidden unless the user filters it
    PaletteKind      kind{PaletteKind::All};
};

// The filters a user set on a node list; the defaults list every node.
struct NodeListFilters {
    bool        proven_only{};
    bool        show_unavailable{true};
    PaletteKind kind{PaletteKind::All};
};

// The one query every node list (the Add popup, a wire's drop list, the Node Library) searches with.
PaletteQuery node_list_query(std::string_view text, const NodeListFilters& user = {});

// What a badge means, as every node list shows it.
std::string_view proof_reason(Proof);

// The line a type with no written summary shows when no stock script uses it; empty otherwise.
inline constexpr std::string_view kUnusedNote = "Not used by any stock script.";
std::string_view entry_note(const PaletteEntry&);

// The category above a "Parent/Child" sub-category; the category itself without a slash.
std::string_view category_parent(std::string_view category);

// GUX-01: the node types placed last, most recent first, at most kMax and each once.
class NodeRecents {
public:
    static constexpr std::size_t kMax = 10;
    void note(std::string_view type);
    std::span<const std::string> types() const noexcept { return types_; }
    std::string        save() const;   // comma-separated, most recent first
    static NodeRecents load(std::string_view saved);

private:
    std::vector<std::string> types_;
};

// The pin a wire is dragged from. A data pin carries its type and port; an exec pin its exit.
struct DragPin {
    enum class Kind : u8 { ExecOut, ExecIn, DataOut, DataIn };
    u32         node{};
    Kind        kind{Kind::DataOut};
    PinType     type{};
    u32         exit{};
    std::string port;
    int         numbers{};   // a vector pin's numbers (vector_numbers); a vector pin with 0 fits no port
};

// connect_data's rule for a wire between `pin` and port `p` of a new `e` node: the types fit, a vector's numbers
// match, and a whole-vector input's components (set numbers) take no wire.
bool port_takes_pin(const NodeTypeInfo& e, const CatalogPort& p, const DragPin& pin);
// The new node's port a wire from `pin` lands on: the first that fits; nullopt for exec pins or when none fits.
std::optional<std::string> first_compatible_port(const NodeTypeInfo&, const DragPin&,
                                                 detail::PaletteMutant = detail::PaletteMutant::None);

class NodePalette {
public:
    // `scripts_dir` is data/scripts: palette.tsv, f9_families.tsv and P3's node docs (NodeDocs::load, used when
    // `docs` is null). Missing files leave those fields empty.
    static NodePalette build(const NodeCatalog&, const ProofLedger&, const std::filesystem::path& scripts_dir,
                             detail::PaletteMutant = detail::PaletteMutant::None, std::shared_ptr<const NodeDocs> docs = nullptr);

    std::span<const PaletteEntry> entries() const noexcept { return entries_; }
    const NodeDocs&               docs() const noexcept { return *docs_; }
    const PaletteEntry*           find(std::string_view type) const noexcept;
    // Re-badges every entry (a newly loaded ledger).
    void rebadge(const ProofLedger&);
    // Rebadges only when `ledger` is another generation than the badges came from; true when it did.
    bool        follow(const ProofLedger& ledger);
    u64         badged_generation() const noexcept { return badged_generation_; }
    std::size_t rebadges() const noexcept { return rebadges_; }

    // Indices into entries(), name and friendly-name prefix matches first, else in entries() order.
    // Reuses `out`'s capacity: no allocation once it has held ~entries().size() rows.
    void search(const PaletteQuery&, std::vector<u32>& out) const;
    // search() restricted to the types a wire from `pin` can reach.
    void compatible(const DragPin&, const PaletteQuery&, std::vector<u32>& out) const;

private:
    bool accepts(const PaletteEntry&, const PaletteQuery&) const;
    bool reaches(const PaletteEntry&, const DragPin&) const;
    void collect(const DragPin*, const PaletteQuery&, std::vector<u32>& out) const;

    std::vector<PaletteEntry> entries_;
    std::shared_ptr<const NodeDocs> docs_;   // shared: entries point into it, and copies keep it alive
    std::vector<u32>          by_name_;   // indices sorted by info->name, for find()
    std::vector<u32>          name_at_;   // per entry: where the lowercase registered name starts in words
    detail::PaletteMutant     mutant_{};
    u64                       badged_generation_{};
    std::size_t               rebadges_{};
};

// Adds `type` at (x, y) and wires it to `pin`, as one edit (one undo step). The new node's first compatible port
// takes a data wire; an exec-out pin runs the new node; an exec-in pin is run by the new node's first exit.
Edit add_connected(const AuthoredGraph&, const NodeCatalog&, std::string_view type, float x, float y, const DragPin&,
                   detail::PaletteMutant = detail::PaletteMutant::None);

// The node header's badge: the exact placement (Unchecked when a proof gap names the node), never the type summary.
// `gap_nodes` are the nodes proof_report (or the editor's ScriptProof) names, sorted; null when no report was made
// (no ledger): every node is then Unchecked. Unavailable for a type codegen refuses.
Proof placement_badge(const GraphNode&, const NodeCatalog&, const std::vector<u32>* gap_nodes, const ProofLedger&,
                      detail::PaletteMutant = detail::PaletteMutant::None);

}  // namespace echo::script
