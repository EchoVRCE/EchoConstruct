#pragma once

// The adapter behind the `LiftFacts` seam: one shipped script's lifted facts, read out of the two
// JSON files the FREEZE-B spikes emit (`recon/script_lift/graphs/<asset>.json` for the execution
// edges, `recon/script_data_edges/graphs/<asset>.json` for everything else).
//
// It refuses an unknown key, an unknown place tag and an unknown record shape rather than skipping
// them, which is what makes "nothing was silently dropped" a checked property of a corpus sweep
// instead of a claim. What it deliberately does NOT model is recorded in `Residue` and published,
// because an unmodelled fact that nobody counts is indistinguishable from one that does not exist.

#include <echo/scripting/lift_facts.hpp>

#include <filesystem>
#include <string>

namespace scr {

struct Residue {
    echo::u32 bodies_with_anonymous_slots{};   // bodies carrying a `pins` frame map
    echo::u32 anonymous_typed_slots{};         // typed frame slots in those maps, with no node name
    echo::u32 wired_port_records{};            // the PDB's own authored-wired-port list (oracle arm)
    echo::u32 summary_mismatches{};            // the file's own counts vs the lists it carries
};

struct IngestResult {
    echo::script::LiftFacts facts;
    Residue                 residue;
    echo::Status            status;
};

IngestResult ingest_script(const std::filesystem::path& exec_json,
                           const std::filesystem::path& data_json);

// The PDB's independent list of authored wired ports, as (node, port) pairs with the source tag the
// lifter assigned. An arm the reconstruction never reads, so it can disagree with it.
struct WiredPortRecord {
    std::string dst_node;
    std::string dst_port;
    std::string src_tag;
};
std::vector<WiredPortRecord> read_wired_ports(const std::filesystem::path& data_json,
                                              echo::Status& status);

}  // namespace scr
