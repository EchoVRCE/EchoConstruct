#pragma once
// F14 P14-3 (D-SHEET): the two-player test sheet the map's author follows on two real headsets. Built from the mode's parts,
// the thread split of its graphs and the findings the mode checks already produced; it recomputes none of them.
#include <echo/document-model/mode_spec.hpp>
#include <echo/foundation/hex_key.hpp>
#include <ui/net_split.hpp>
#include <iosfwd>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace echo::ui::net {

// Plain text: package hash ("export first" if empty), host and join steps, one row per score part, clock, round end,
// button pattern ("Client B presses <button>: only B's screen changes"), press entry (N6), one row per thread naming
// what only the host runs, and every NET.* and MODE.NET.* finding as a "known risk" row. Finding titles come from the
// wording table (finding_text.hpp) when it names the code. Pure.
void mp_checklist(std::ostream& sheet, const model::mode::ModeSpec&, std::span<const ThreadSplit>, std::span<const NetFinding>,
                  const std::optional<foundation::HexKey>& package_digest, std::string_view map_name);

// The findings the sheet lists as known risks: NET.* and MODE.NET.*.
bool is_net_finding(std::string_view code) noexcept;


namespace detail {
enum class SheetMutant : u8 { None, DropFindings };
void set_sheet_mutant(SheetMutant) noexcept;
}  // namespace detail

}  // namespace echo::ui::net
