#pragma once

// The coverage ledger (06 s3) and the palette gate it drives.
//
// It is a category-(B) ACCUMULATOR (13 s6.2): a burndown published as a fraction of 913, and IT CAN
// NEVER MAKE A GATE PASS. If a stock map's script needs a node whose schema is not LOCKED, gate (a)
// is RED for that map -- the ledger records that, it does not excuse it.
//
// The gate it DOES drive is a safety one: emitting a typehash the engine has not registered is fatal
// in-engine, so the palette offers a type only when its typehash AND its schema are both LOCKED.

#include <echo/scripting/graph.hpp>

#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace echo::script {

// SR-SCRIPT-CATALOG. 450 nodes + 463 expressions registered by the two registrars called from
// R15RegisterScriptTypes. This is the AUTHORING denominator (06 s6.2.7) and it is
// REGISTRATION-bounded: counting the types the shipped DLLs happen to USE is the historically-fatal
// mistake that produced a 40-80 type "catalogue" out of 913, because registered-but-unused types are
// invisible to a usage-bounded harvest.
inline constexpr u32 kScriptCatalogSize = 913;

struct CatalogEntry {
    std::string type_class;
    bool typehash_locked{};
    bool schema_locked{};
    bool round_trips{};
    bool in_engine_proven{};

    // The palette gate. BOTH halves, because they are two independent unknowns (06 s2.1) and a type
    // with a known hash and an unknown schema cannot be parameterised.
    bool palette_usable() const noexcept { return typehash_locked && schema_locked; }
};

struct LedgerCounts {
    u32 denominator{kScriptCatalogSize};
    u32 rows{};               // types the ledger has ANY row for
    u32 typehash_locked{};
    u32 schema_locked{};
    u32 palette_usable{};
    u32 round_trips{};
    u32 in_engine_proven{};
};

class CoverageLedger {
public:
    void record(CatalogEntry);
    const CatalogEntry* find(std::string_view type_class) const;
    LedgerCounts counts() const noexcept;
    std::span<const CatalogEntry> entries() const noexcept { return entries_; }

    // Blocking unless the type is palette-usable. This is what stops the authoring surface offering
    // a node whose typehash the engine would reject.
    Status check_offerable(std::string_view type_class) const;

    // Blocking for every node in the graph whose type is not palette-usable, each named. An imported
    // graph is still PLACED and FLAGGED (06 s6.1) -- this refuses EDITING it, not carrying it.
    Status check_editable(const ScriptGraph&) const;

private:
    // Indexed rather than scanned: the emit gate asks about every node of a graph, so a linear find
    // makes that check quadratic in node count and mp_spectator alone has 1,981 nodes.
    std::vector<CatalogEntry>                    entries_;
    std::unordered_map<std::string, std::size_t> by_type_;
};

}  // namespace echo::script
