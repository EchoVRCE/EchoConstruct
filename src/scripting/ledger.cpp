#include <echo/scripting/ledger.hpp>

#include <set>

namespace echo::script {
namespace {

Diagnostic block(std::string code, std::string subject, std::string message) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = std::move(code);
    d.subject = std::move(subject);
    d.message = std::move(message);
    return d;
}

}  // namespace

void CoverageLedger::record(CatalogEntry e) {
    const auto it = by_type_.find(e.type_class);
    if (it != by_type_.end()) {
        entries_[it->second] = std::move(e);
        return;
    }
    by_type_.emplace(e.type_class, entries_.size());
    entries_.push_back(std::move(e));
}

const CatalogEntry* CoverageLedger::find(std::string_view type_class) const {
    const auto it = by_type_.find(std::string(type_class));
    return it == by_type_.end() ? nullptr : &entries_[it->second];
}

LedgerCounts CoverageLedger::counts() const noexcept {
    LedgerCounts c;
    c.rows = static_cast<u32>(entries_.size());
    for (const CatalogEntry& e : entries_) {
        c.typehash_locked += e.typehash_locked ? 1u : 0u;
        c.schema_locked += e.schema_locked ? 1u : 0u;
        c.palette_usable += e.palette_usable() ? 1u : 0u;
        c.round_trips += e.round_trips ? 1u : 0u;
        c.in_engine_proven += e.in_engine_proven ? 1u : 0u;
    }
    return c;
}

Status CoverageLedger::check_offerable(std::string_view type_class) const {
    Status st;
    const CatalogEntry* e = find(type_class);
    if (e && e->palette_usable()) return st;

    std::string why;
    if (!e) why = "the catalogue has no row for it";
    else if (!e->typehash_locked && !e->schema_locked) why = "neither its typehash nor its schema is LOCKED";
    else if (!e->typehash_locked) why = "its typehash is not LOCKED";
    else why = "its pin/property schema is not LOCKED";

    st.add(block("SCR.PALETTE.NOT_OFFERABLE", std::string(type_class),
                 "type `" + std::string(type_class) + "` may not be offered in the palette: " + why +
                     ". A type is palette-usable only when BOTH are LOCKED (06 s3) -- emitting an "
                     "unregistered typehash is fatal in-engine, so this is a safety gate, not a "
                     "convenience. Published against SR-SCRIPT-CATALOG (913)."));
    return st;
}

Status CoverageLedger::check_editable(const ScriptGraph& g) const {
    Status st;
    std::set<std::string> unlocked;
    u32 untyped = 0;
    for (const NodeInstance& n : g.nodes) {
        // A node nothing in the DLL types is not a CATALOGUE question -- no row could cover it --
        // but it is still not editable, and it must be refused HERE and not only at emit. Skipping
        // it reported eleven shipped graphs, every node of which is untyped, as editable while
        // emit_script_dll refused all eleven: two gates disagreeing about one graph.
        if (n.type_class.empty()) {
            ++untyped;
            continue;
        }
        const CatalogEntry* e = find(n.type_class);
        if (!e || !e->palette_usable()) unlocked.insert(n.type_class);
    }
    if (untyped > 0) {
        st.add(block("SCR.GRAPH.UNTYPED_NODE", g.asset,
                     "graph `" + g.asset + "` places " + std::to_string(untyped) +
                         " node(s) whose type nothing in the DLL states. They are carried and "
                         "flagged (06 s6.1: placed, never dropped, never a blank graph); editing "
                         "and emitting are both refused until the lift recovers the type."));
    }
    for (const std::string& t : unlocked) {
        st.add(block("SCR.GRAPH.NOT_EDITABLE", g.asset,
                     "graph `" + g.asset + "` places nodes of type `" + t +
                         "`, whose typehash and schema are not both LOCKED. The nodes are carried "
                         "and flagged; editing the graph is refused until SCR-Catalog LOCKs the "
                         "type. This is a coverage burndown against SR-SCRIPT-CATALOG (913) and it "
                         "never makes a gate pass (13 s6.2)."));
    }
    return st;
}

}  // namespace echo::script
