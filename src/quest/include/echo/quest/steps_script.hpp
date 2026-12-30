#pragma once
// The Quest script step: each authored script built as an Android module (QUEST_EXPORT_DESIGN §12.3). P4 implements.
#include <atomic>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <echo/quest/emit_quest.hpp>
#include <echo/quest/quest_preflight.hpp>
#include <echo/quest/steps_material.hpp>

namespace echo { struct ScriptStageInput; }
namespace echo::model { struct Document; }
namespace echo::script { class GraphStore; class ScriptSoCache; }

namespace echo::quest {

// Whether a map's own scripts and its rebuilt level loaders go into its headset pack. The Quest game alone opens only the
// libraries of its app; EVR-Runtime also opens those of a pack, by its code (docs/QUEST_SCRIPTS.md). On, unless
// ECHO_QUEST_MAP_SCRIPTS=0 brings back the map without scripts.
bool app_runs_map_scripts();
// Whether a headset pack holds the map's scripts as checked programs, as a PC map does, instead of Android libraries. Off
// unless ECHO_QUEST_SCRIPT_PROGRAMS=1: EVR-Runtime up to 1.0.7 takes only libraries, the one with the script host only programs.
bool scripts_as_programs();
// Why the Quest game's script host would refuse a program, as a sentence; empty when it takes it.
std::string quest_program_refusal(std::span<const u8> program);

// The first of `steps` that no script of the Quest game uses, so nothing shows the game has it; null when it has them all.
const NeededStep* missing_step(std::span<const NeededStep> steps, const QuestExportContext& game);

namespace detail {
// Test-only defects, each one a must-fail in quest_script_step_tests.
enum class ScriptStepMutant : u8 { None, MissingNdkSilent, PortWitnessOff, MissingNdkStops, NoSourceBlocks };
}  // namespace detail

struct QuestScriptModule {
    u64             asset{};
    std::vector<u8> resource;      // StreamingScriptAndroid bytes
    bool            from_game{};   // the Quest game's own module with this map's name and values, not one the editor compiled
    std::vector<u8> program;       // scripts_as_programs(): what the pack holds; `resource` then names no library
};
// The program of the game's script `source` as its changed copy `dll` runs it.
using ChangedProgram = std::function<Result<std::vector<u8>>(u64 source, std::span<const u8> dll)>;
struct QuestScriptOptions {
    std::filesystem::path    ndk_root;
    EmitMode                 mode = EmitMode::Full;
    std::atomic<bool>*       cancel = nullptr;
    const ScriptStageInput*  stage = nullptr;   // the PC script stage's input: each graph's TU is regenerated from it
    script::ScriptSoCache*   cache = nullptr;   // null: ScriptSoCache::shared()
    detail::ScriptStepMutant mutant{};
    // The stock Quest level the map takes the place of: it runs under that level's name, so stock scripts name it.
    std::optional<std::string> replace_level;
    ChangedProgram             changed_program;   // for scripts_as_programs()
};
// The objects the scripts' target sets list, by material and shown name: MaterialStepInputs::script_objects.
std::vector<ScriptObjectRow> script_object_rows(std::span<const CompiledScript>, const script::GraphStore&, const model::Document&);
// The engine ids the scripts' level_light literals name (P-LIGHTREF), sorted and unique; a port a target set fills or a
// wire feeds is left out, as its literal is never read. scene_light_origins ranks these lights in the Quest light cap.
std::vector<u64> script_light_ids(std::span<const CompiledScript>, const script::GraphStore&);
// One module per authored script and per stock script re-keyed for the map's name, or QS.F4.SCRIPT_DROPPED; QS.F4.PORT_UNWITNESSED from ctx.quest_ports.
// Refuses with script::kScriptTimedOut, one line per script with its graph as the subject, when a build ran out of time.
Result<std::vector<QuestScriptModule>> build_quest_scripts(std::span<const CompiledScript>, const script::GraphStore&,
                                                           const QuestExportContext&, const QuestScriptOptions&,
                                                           ConversionReport&);

}  // namespace echo::quest
