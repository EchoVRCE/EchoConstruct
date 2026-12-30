#pragma once
// One-click fixes by registration (WAVE3 3.2), so a packet adds a fix from its own file instead of the shared switch.
// Two tables, each filled by static registration objects:
// - a handler per PreflightFix. apply_fix runs the fixes its own switch knows; any other value runs the handler
//   registered for it, or is refused in words (PRE.FIX.UNREGISTERED).
// - a known fix per finding code. A finding, or a reported Issue, whose producer set no fix gets the one registered
//   for its code. preflight() and the Issues panel attach them, so Problems, Issues, the Play/Export gate and the
//   agent's validate / validate.fix all offer it with no code of their own.
// Register only from static initialisers; look up from any thread once main runs. A registration must sit in a TU the
// link keeps: src/shell-ui/app/*.cpp (the editor) or a test's own sources. One alone in a src/shell-ui/*.cpp library
// file that nothing calls into is dropped by the linker, and its fix silently disappears.
#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <ui/preflight.hpp>

namespace echo::ui {

using FixHandler = Status (*)(EditorController&, const PreflightFinding&);

// Safe fixes join "Fix all safe" (fix_is_safe). A fix that deletes or replaces something the user made is never Safe.
enum class FixSafety : u8 { Unsafe, Safe };

struct FixHandlerRegistration {
    FixHandlerRegistration(PreflightFix, FixHandler, FixSafety = FixSafety::Unsafe);
};
// nullptr: nothing registered for the fix.
FixHandler fix_handler(PreflightFix) noexcept;
bool       registered_fix_is_safe(PreflightFix) noexcept;

struct KnownFix {
    std::string  code;    // a finding code, or a family prefix ending in '*' ("IMP.GLTF.*")
    PreflightFix fix{PreflightFix::None};
    std::string  label;   // the button's text; empty = the fix's own (ui_text "fix.<id>")
};
struct KnownFixRegistration {
    KnownFixRegistration(std::string_view code, PreflightFix, std::string_view label = {});
};
// The exact row for `code`, else the longest prefix row that matches it; nullptr when none does.
const KnownFix* known_fix(std::string_view code) noexcept;
// Each finding whose fix is None and whose code has a known fix gets that fix and label; a producer's own fix always
// stays. Only the fix is set: a fix that needs the finding's actors, graph or material refuses when they are missing.
// Returns how many findings it gave a fix. O(findings x prefix rows).
std::size_t attach_registered_fixes(std::span<PreflightFinding>);
// FW-FIXES (FW design 3.9): a known fix that only some findings of its code can take. `applies` decides per finding
// against the document, so a fix is never offered where it cannot fix. A finding whose producer already set a fix
// (a Restore from kit) keeps it and gets this narrower one as its alt_fix. Exact codes only.
using FixApplies = bool (*)(const model::Document&, const PreflightFinding&);
struct NarrowFixRegistration {
    NarrowFixRegistration(std::string_view code, PreflightFix, std::string_view label, FixApplies);
};
// Gives each finding a narrow row of its code accepts that row's fix: as `fix` when it has none, else as `alt_fix`
// when that is free and differs from `fix`. Run again, it changes nothing. O(findings x log rows).
std::size_t attach_narrow_fixes(std::span<PreflightFinding>, const model::Document&);
// A reported Issue (a failed job's refusal) as a finding carrying its code's known fix; nullopt when there is none.
std::optional<PreflightFinding> known_fix_finding(const Issue&);

// One line per registration that was not taken: a second handler for one fix, a second row for one code, a row or
// handler for PreflightFix::None or a null handler. The first registration stays. Must be empty in every build.
std::vector<std::string> fix_registry_errors();

// W3-PROBLEMS' table (ER-13), in fix_catalog.cpp: preflight() calls it once on its final list, after the registered
// fixes, for attachments that need the Document (filling the actors or graph a fix acts on).
void attach_known_fixes(std::vector<PreflightFinding>&, const model::Document&);

namespace detail {
// W3-SETUP's must-fail arms (fix_registry_tests): apply_fix ignores the registry; known_fix takes the first prefix row
// that matches instead of the longest.
// FW-FIXES' arm (fw_fixes_tests): attach_narrow_fixes skips `applies`.
enum class FixRegistryMutant : u8 { None, NoDispatch, FirstPrefix, NarrowIgnoresApplies };
inline FixRegistryMutant g_fix_registry_mutant = FixRegistryMutant::None;
}  // namespace detail

}  // namespace echo::ui
