#pragma once
// FW-ORIGIN rev 5, J2 (FEATURES_MASTER_DESIGN 2.7): File > "Save a copy for EchoConstruct 0.2..." and the agent op
// `version.save_copy` both call save_v02_copy. Rev 6, K2: the mode half of the copy.
#include <echo/document-model/mode_spec.hpp>
#include <echo/persistence/project.hpp>
#include <echo_contracts.hpp>

#include <filesystem>
#include <span>
#include <string>
#include <vector>

namespace echo::script { class GraphStore; }

namespace echo::ui {

class EditorController;
class EditorSession;

// `without` is the copy's ModeSpec with the left-out parts taken out. The rebuilder returns, for each graph in
// `graphs`, the graph Build would make from `without` (plan_mode_graph), or refuses with a reason naming the graph:
// one whose body was edited by hand after Build, or one the planner refuses. (Rev 7, L2.) `graphs` is at most one
// name: the spec's mode graph, when a live ModeGraph record is on it. FW-PARTS registers the one rebuilder
// (gamemode_build.cpp). With none registered and anything to rebuild, the copy refuses with
// UI.V02COPY.NO_REBUILDER (fail closed). (Rev 7, L3.) The copy does not trust the returned hashes: step 4's check
// uses the copy's own plan and the seam's scan; `rebuilt_body_hashes` stays only for the rebuilder's own row.
struct ModeCopy { std::vector<persist::ScriptGraphText> rebuilt; std::vector<u64> rebuilt_body_hashes; };
using ModeCopyRebuilder = Result<ModeCopy> (*)(const model::mode::ModeSpec& without, const model::Document& copy_doc,
                                               const script::GraphStore&, std::span<const std::string> graphs);
struct ModeCopyRebuilderRegistration { explicit ModeCopyRebuilderRegistration(ModeCopyRebuilder); };
// A test replaces the registered rebuilder; nullptr restores it.
namespace detail { void set_mode_copy_rebuilder_for_test(ModeCopyRebuilder); }
// F, test only: the mutants of v02-copy-rebuilder-passthrough (rev 7 L3: the first three), v02-copy-keeps-use
// (KeepUsesUnscanned), v02-copy-stamped-4 (KeepRecordsUnstamped) and v02-copy-edits-open-project (EditsOpenProject: the leave-outs
// are deleted in the open project too) (2.7 must-fails).
namespace detail {
// KeepUsesUnscanned and KeepRecordsUnstamped also skip the final scan or the STAMP check, and SkipStampCheck pairs
// with persist's KeepWholeHistory, so each must-fail reddens the check it is named for, not a later defence.
// CopiesDamaged: no FWR-4 refusal. KeepsHistoryOnModeCut: a left-out mode part keeps the history.
enum class V02CopyUiMutant : u8 {
    None, TrustRebuilderHash, EmptyRecordsBeforeScan, DischargeSkipsHash, KeepUsesUnscanned, KeepRecordsUnstamped,
    SkipStampCheck, EditsOpenProject, CopiesDamaged, KeepsHistoryOnModeCut
};
void set_v02_copy_ui_mutant(V02CopyUiMutant) noexcept;
}  // namespace detail

// What the dialog and the agent's result show: left_out (objects, resources and mode parts, by real name and feature
// title), plain (Verified FW items kept as plain objects), history_cut, parts (mode parts left out, by title).
// (rev 7.1, M1) When the open project has a `<name>.bake` folder, left_out also holds the baked-lighting line.
struct V02CopyReport { std::vector<std::string> left_out, plain, parts; std::string history_cut; };
std::filesystem::path v02_copy_name(const EditorSession&);   // the copy's file name inside `folder`
Status save_v02_copy(EditorController&, const std::filesystem::path& folder, bool dry_run, bool replace,
                     V02CopyReport* out);   // a scanner use whose `parts` is empty cannot be removed, so step 4
                                            // refuses it (UI.V02COPY.LEFT_IN): fail closed

}  // namespace echo::ui
