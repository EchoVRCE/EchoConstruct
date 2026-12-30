#pragma once
// Every file a save writes beside <name>.ecproj, as values, and the one function that writes them (FW 2.7, K1).
// Save, the session's save and the 0.2 copy all go through write_project_sidecars.
#include <echo_contracts.hpp>

#include <filesystem>
#include <optional>
#include <string>

#include <echo/document-model/game_rules.hpp>
#include <echo/document-model/mode_spec.hpp>
#include <ui/custom_sounds.hpp>
#include <ui/file_edits.hpp>
#include <ui/project_assets.hpp>
#include <ui/views.hpp>

namespace echo::ui {

class EditorController;

// What EditorSession::save_project writes: `.mode`, `.rules`, `.files`, `.sounds`.
struct SessionSidecars {
    // The mode write_mode writes, rules and family folded in. nullopt: the open project's `.mode` did not load, so the file is
    // left exactly as it is and PROJ.MODE.KEPT names `mode_kept_why`.
    std::optional<model::mode::ModeSpec> mode;
    std::string                          mode_kept_why;
    std::filesystem::path                mode_kept_from;   // that file: another place gets a copy of it, byte for byte
    model::rules::Edits                  rule_edits;
    FileEdits                            file_edits;
    CustomSoundSet                       custom_sounds;   // its WAV files are copied by the session, not here
};

// What EditorController::save_project writes: the material ledger, import sources, texture sources, material layers,
// labels and agent keys.
struct EditorSidecars {
    MaterialLedger             ledger;
    ImportSources              import_sources;
    TextureSources             texture_sources;
    const EditorController*    materials{};   // mated::write_sidecar's input: the controller's material layers. Only
                                              // safe if the write follows the capture on the UI thread, no edit between
    EditorLabels               labels;
    std::optional<std::string> agent_keys;   // nullopt: no agent layer is installed, so the file is left as it is
    std::filesystem::path      store_owner;  // the project whose `.materials.d` takes the layers' pictures; empty: the one written
};

// Writes every member of each non-null group to its file beside `project`, with the existing Warning code and text
// for each outcome (UI.SAVE.LEDGER ... UI.SAVE.AGENTKEYS, PROJ.MODE.WRITE, PROJ.MODE.KEPT, UI.SAVE.RULES,
// UI.SAVE.FILES, UI.SAVE.SOUNDS, UI.SAVE.CARRY). A member with nothing to hold removes its file if one is there. Touches no
// controller or session state.
// (rev 7, L1) `carry_from`: when non-null and not equal to `project`, also carries every path in
// ui::project_sidecars(*carry_from) whose name starts with the project's full file name and a dot, except the ten
// member-owned names, persist::level_data_dir, `<name>.writing` and (rev 7.1, M1) the bake cache `<name>.bake`.
// Each carried path replaces the target's entry of the same name (remove_all, then a recursive copy). A failed
// carry is Warning UI.SAVE.CARRY. The ten member-owned files are each written from their member's value or removed,
// never copied. The target's `.materials.d` is removed when the source has none; an unknown prefix match in the target
// folder is never deleted (it may be a separate project, "map.v2.ecproj"). The carry runs before the mated member is
// written. FEATURES_MASTER_DESIGN 2.7 is the contract; this comment summarises it.
Status write_project_sidecars(const std::filesystem::path& project, const SessionSidecars*, const EditorSidecars*,
                              const std::filesystem::path* carry_from);

// A save counts once all of the open map is on disk: what write_project_sidecars could not write comes back as one Blocking
// sentence. What it only copied from another file is still there and stays a warning.
Status parts_not_saved(const Status& written);

// For Save As: copies the files beside `from` that no member above writes (saved prefabs, rulers, bake times...) beside
// `project`. The source keeps its own; autosaves, the bake cache and the material store are left to those who move them.
Status carry_other_files(const std::filesystem::path& project, const std::filesystem::path& from);

// F, test only: the mutants of v02-copy-drops-sidecars (no carry_from; the stem rule un-narrowed, so a separate
// "map.v2.ecproj" is carried; the `.bake` exclusion dropped) and save-mode-kept-removed (a nullopt `.mode` removes
// the file) (2.7 must-fails, rev 7 L1, L4).
namespace detail {
enum class SidecarMutant : u8 { None, NoCarryFrom, CarryWholeStem, CarryBake, ModeKeptRemoves };
void set_sidecar_mutant(SidecarMutant) noexcept;
}  // namespace detail

// The writers and paths whose formats live with their readers (session.cpp, controller.cpp).
bool                  write_mode_sidecar(const std::filesystem::path& project, const model::mode::ModeSpec&);
bool                  write_rules_sidecar(const std::filesystem::path& project, const model::rules::Edits&);
std::filesystem::path session_sidecar_path(const std::filesystem::path& project, const char* suffix);
bool                  write_project_labels(const std::filesystem::path& project, const EditorLabels&);
EditorLabels          read_project_labels(const std::filesystem::path& project);
std::filesystem::path project_labels_path(const std::filesystem::path& project);
bool                  write_project_agent_keys(const std::filesystem::path& project, const std::string& text);
std::filesystem::path project_agent_keys_path(const std::filesystem::path& project);
std::optional<std::string> agent_keys_text(const EditorController&);   // nullopt: no agent layer installed

}  // namespace echo::ui
