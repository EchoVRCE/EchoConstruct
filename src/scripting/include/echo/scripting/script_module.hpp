#pragma once

// STAGE 1 + the input half of STAGE 2 (06 s6.2.6), in the product.
//
// `SCR-Reconstruct` stage 1 is "container -> the DLL and its PDB, byte-exact"; stage 2 is a CODE
// LIFT over that DLL. Until now this tree could do neither: the harness fed `LiftFacts` from JSON a
// Python spike had written. This reads the shipped bytes.
//
// A StreamingScriptWin10 container is not compressed, not encrypted and has no per-file key:
//
//     +0   u64 pkg_id_lo   \  "%016x%016x" is literally the basename of the PDB the script
//     +8   u64 pkg_id_hi   /  compiler emitted
//     +16  u32 dll_size
//     +20      dll_size bytes -- a PE32+ DLL, one export: `setup_bindings`
//     +X   u32 pdb_size       (X = 20 + dll_size)
//     +X+4     pdb_size bytes -- an MSF 7.00 PDB
//     EOF                     -- exact closure
//
// ★ CLOSURE TO EOF AND A BYTE-EXACT ROUND-TRIP ARE TWO SEPARATE NUMBERS and this header claims only
//   the first: `open()` refuses a container whose declared sizes do not consume the file exactly. It
//   does not re-emit anything, so nothing here may be cited as a round-trip.
//
// Every failure is a Blocking Diagnostic naming the asset and the structure that did not hold. There
// is no path through this file that returns a partially-parsed module.

#include <echo_contracts.hpp>

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace echo::script {

struct PeSection {
    std::string name;
    u32 virtual_address{};
    u32 virtual_size{};
    u32 raw_pointer{};
    u32 raw_size{};
};

struct ModuleReadOptions {
    bool frame_locals = true;   // false only for the harness mutant that drops the S_REGREL32 route
};

class ScriptModule {
public:
    // Takes the container bytes by value and keeps them: every span this returns points into them.
    static Result<ScriptModule> open(std::vector<u8> container, std::string asset, ModuleReadOptions options = {});

    const std::string& asset() const noexcept { return asset_; }
    std::span<const u8> dll() const noexcept { return {bytes_.data() + dll_off_, dll_size_}; }
    std::span<const u8> pdb() const noexcept { return {bytes_.data() + pdb_off_, pdb_size_}; }
    const std::string& pdb_stem() const noexcept { return pdb_stem_; }

    std::span<const PeSection> sections() const noexcept { return sections_; }
    const std::vector<std::string>& exports() const noexcept { return exports_; }

    // name -> RVA, from the PDB's S_PUB32 records plus every module stream's S_GPROC32/S_LPROC32.
    // The procs are the useful half: only `setup_bindings` is a public, and PROCSYM32 carries the
    // proc's own LENGTH as well as its address.
    const std::unordered_map<std::string, u32>& symbols() const noexcept { return symbols_; }
    const std::unordered_map<std::string, u32>& data_symbols() const noexcept { return data_; }
    // name -> PROCSYM32 length, for the procs only.
    const std::unordered_map<std::string, u32>& proc_lengths() const noexcept { return proc_len_; }
    // RUNTIME_FUNCTION[] begin RVA -> end RVA.
    const std::unordered_map<u32, u32>& function_bounds() const noexcept { return pdata_; }

    // Every symbol, proc length, data symbol and .pdata bound as sorted text lines
    // (`sym|len|data|func <TAB> key <TAB> value`), the form recon/script_lift/sldb_dump.py prints.
    std::string symbol_dump() const;

    // The bytes of a named function. Bounds come from the PE's OWN RUNTIME_FUNCTION[] (.pdata),
    // which is authoritative and needs no "next symbol" guessing; PROCSYM32's length is the
    // fallback, and a symbol with neither is a refusal rather than a guess.
    Result<std::span<const u8>> function_body(std::string_view name) const;

    // A 32-bit value at an RVA, as it sits ON DISK. Absent when the RVA is outside every section's
    // raw data -- a .bss-style slot has no bytes in the file, and reporting a zero for one would be
    // inventing a measurement.
    std::optional<u32> read_u32_at_rva(u32 rva) const;

    // A PDB symbol's RVA, or absent when the PDB names no such symbol.
    std::optional<u32> symbol_rva(std::string_view name) const;

    // The bytes from an RVA to the end of its section's raw data, or absent when the RVA has none.
    // Used to read a string constant a function points at, without guessing where it ends.
    std::optional<std::span<const u8>> bytes_at_rva(u32 rva) const;

    // `execute_node_<hex>` -> the node id, sorted. This is the PDB's own instance list.
    std::vector<u64> node_ids() const;
    // `expression_<nodehex>_<port>` -> (node id, port name).
    std::vector<std::pair<u64, std::string>> wired_ports() const;

    // node id -> class, from the S_REGREL32 frame locals that name a node instance (`node_<hex>` in any
    // body, `node` inside execute_node_<hex>) typed through the TPI. A node the compiler reduced to code
    // with no class-typed local (most flow nodes: 872 of 1185 such bodies in 156208a7 are `return 0`,
    // ret` or one byte store) is absent, because the PDB names no class for it.
    const std::unordered_map<u64, std::string>& node_classes() const noexcept { return node_classes_; }

    // The PDB's MSF streams, kept for the data-edge lift (TPI is stream 2), and the DBI module list's
    // symbol-stream indices in module order.
    std::span<const u8> pdb_stream(u32 index) const noexcept {
        return index < pdb_streams_.size() ? std::span<const u8>(pdb_streams_[index]) : std::span<const u8>{};
    }
    const std::vector<u32>& module_streams() const noexcept { return module_streams_; }

private:
    Status parse_pe();
    Status parse_pdb();

    std::vector<u8> bytes_;
    std::string     asset_;
    std::string     pdb_stem_;
    std::size_t     dll_off_{}, dll_size_{}, pdb_off_{}, pdb_size_{};

    std::vector<PeSection>              sections_;
    std::vector<std::string>            exports_;
    std::unordered_map<u32, u32>        pdata_;     // begin RVA -> end RVA
    std::unordered_map<std::string, u32> symbols_;
    std::unordered_map<std::string, u32> proc_len_;
    // Every symbol RVA, sorted. The THIRD bounds source: a leaf function has no unwind data, so it
    // has no RUNTIME_FUNCTION[] row, and some carry a public symbol with no PROCSYM32 length either
    // -- 3,349 of them in this corpus. Such a body is bounded by the next symbol AND VALIDATED
    // (see `function_body`), which is what makes it a reading rather than a guess.
    std::vector<u32> symbol_rvas_;
    std::unordered_map<std::string, u32> data_;
    std::unordered_map<u64, std::string> node_classes_;
    std::vector<std::vector<u8>>         pdb_streams_;
    std::vector<u32>                     module_streams_;
    ModuleReadOptions                    options_;

    std::optional<std::size_t> rva_to_offset(u32 rva) const;
};

// The node id digits of a node's Execute body: `execute_node_<hex>`, or `execute_timeline_<hex>_node`,
// the body a timeline clip runs while its window is open. Absent for any other name.
std::optional<std::string_view> node_body_digits(std::string_view proc);

}  // namespace echo::script
