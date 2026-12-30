#pragma once
// S4P: a script constant edit as the project stores it, and its application at export. The stored row
// carries the constant's site, located against the script's full lift when the edit is authored, so the
// export needs no lift, and the refusal of a load that feeds several ports (which needs every constant of
// the script) has already run.
#include <echo/document-model/document.hpp>
#include <echo/scripting/const_overlay.hpp>
#include <echo/scripting/script_rekey.hpp>
#include <filesystem>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace echo::script {

std::vector<u8>          encode_const_site(const ConstSite&);
std::optional<ConstSite> decode_const_site(std::span<const u8>);   // nullopt unless a whole Imm or Rdata site

// author_const_edit with the constant's site attached; its SCR.PATCH.* refusals pass through.
Result<model::ScriptConstEdit> script_const_edit(const LiftFacts&, u64 asset, std::string_view node,
                                                 std::string_view port, u64 new_bits);

enum class ConstExportMutant : u8 { None, SkipApply };   // SkipApply (tests): the edits never reach a DLL

// Patches the document's constant edits into the scripts the map ships. A script `shipped` already holds
// (re-keyed, kit or carried) is patched in place; otherwise the level's DLL is patched and appended under
// map_scoped(map_name, "patched/<hex>"), so the export re-points the rows to it and the stock DLL stays
// unchanged for every other level. Refuses, Blocking: SCR.CONST.NOT_RUN (no row of the level runs the
// script), SCR.CONST.SITE (a stored site does not decode), SCR.CONST.NO_DLL, and every SCR.PATCH.* refusal.
Status apply_script_const_edits(const model::Document&, const std::filesystem::path& corpus, std::string_view map_name,
                                std::vector<ShippedScript>& shipped, ConstExportMutant = ConstExportMutant::None);
// The same over canonical-order edits, given the assets the level's rows run (sorted).
Status apply_script_const_edits(std::span<const model::ScriptConstEdit>, std::span<const u64> running,
                                const std::filesystem::path& corpus, std::string_view map_name,
                                std::vector<ShippedScript>& shipped, ConstExportMutant = ConstExportMutant::None);

}  // namespace echo::script
