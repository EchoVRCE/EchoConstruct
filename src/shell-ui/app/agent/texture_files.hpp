#pragma once
// AIP-C: the agent's texture and mesh file round trip. ec_job texture_prepare decodes and encodes a Replace (or
// Reload) file off the UI thread into a small cache; texture.import and texture.reload install from it inside a
// batch, so the encode never blocks a frame and the install is part of the batch's one undo step.
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include <echo/mcp/json.hpp>
#include <ui/controller.hpp>

#include "op_registry.hpp"

namespace echo::agent {

// A level material and one of its overridable texture inputs, as the Material panel lists them.
struct SlotTarget {
    codecs::MaterialRef ref;
    Symbol64            input{};
    codecs::InputRole   role{};
};
// `material` is "mat:<hex>" drawn by the level's static props; `input` is the input's hex symbol, or a role name
// (albedo, normal, surface, emissive, opacity) the material has exactly one input of. Refusals list the inputs.
Result<SlotTarget> resolve_slot(const ui::EditorController&, const mcp::Json& material, const mcp::Json& input);

// Where texture.export and mesh.export write when no path is given (ContentServices::work_dir, else a temp folder).
std::filesystem::path agent_work_dir();
// A file an export may write: a full local path ending in `extension`, whose folder exists, outside the game
// install, the corpus and the project's folder. A file that is there is E_EXISTS unless `replace`.
Result<std::filesystem::path> checked_output_file(const std::string& path, std::string_view extension, bool replace);
// Ok once the user said yes to `question`. Otherwise it asks him and refuses with E_NEEDS_USER; the same call is sent
// again after the yes, which holds for one try while `files` are as they were.
Status user_says_yes(const std::string& what, const std::string& question, std::span<const std::filesystem::path> files, bool danger);
// The same before an op replaces or deletes what `file` holds for the user; ok too when he lets the assistant replace
// files without asking.
Status user_lets_replace(const OpContext&, const std::string& op, const std::filesystem::path& file, const std::string& question);
// The same for a file an export writes; ok when nothing is there yet.
Status user_lets_overwrite(const OpContext&, const std::string& op, const std::filesystem::path& file);
// The part of it that share.* and version.save_copy need too, as their files may go beside the project.
Result<std::filesystem::path> checked_write_path(const std::string& path, std::string_view what);

struct TexturePrepare {
    SlotTarget                             target;
    std::filesystem::path                  file;
    u32                                    format{};
    std::optional<importers::CensusSlot>   census;
    std::string                            job;   // the ec_job that encodes it, named if the cache evicts it
};
// Main thread. args {material, input, file?}: without `file`, the file the slot was imported from (Reload).
Result<TexturePrepare> texture_prepare_request(const ui::EditorController&, const mcp::Json& args);
// Any thread: decodes and encodes the file for the slot and caches the result; returns its size and format.
Result<mcp::Json> run_texture_prepare(const TexturePrepare&);
// Main thread: a copy of the cached encode, while the file on disk still matches what was encoded.
std::optional<ui::EditorController::SlotImport> prepared_texture(const TexturePrepare&);
// The job whose encode for `request` the cache dropped for its byte budget, if it did.
std::optional<std::string> prepared_texture_evicted(const TexturePrepare&);
void forget_prepared_texture(const TexturePrepare&);
void clear_prepared_textures();

// The Material panel's texture colour: a tint of a slot's STOCK map (never of its current tint), encoded by ec_job
// texture_prepare {material, input, mode, srgb?, hue?} and installed by texture.tint.
struct TintPrepare {
    SlotTarget                       target;
    ui::EditorController::TintTarget tint;
    std::optional<model::TintMode>   mode;   // nullopt: auto, default_tint_mode of the base
    Rgb                              linear{1.f, 1.f, 1.f};
    model::HueShift                  hue{};
    std::string                      job;
};
struct PreparedTint {
    model::TintMode    mode{};
    model::TextureBody body;
};
// A texture_prepare request is a tint when it names a `mode`.
bool is_tint_request(const mcp::Json& args);
// Main thread. `input` may be "auto": the material's albedo slot, else its emissive one.
Result<TintPrepare> texture_tint_request(const ui::EditorController&, const mcp::Json& args);
// Any thread: tints `base` (decode_tint_base of the request's target) and caches the encode.
Result<mcp::Json> run_texture_tint(const TintPrepare&, const importers::DecodedChain& base);
std::optional<PreparedTint> prepared_tint(const TintPrepare&);
std::optional<std::string> prepared_tint_evicted(const TintPrepare&);
void forget_prepared_tint(const TintPrepare&);

inline std::size_t           g_test_prepared_bytes = 0;     // tests: a byte budget for the prepared encodes, 0 the real one
inline std::function<void()> g_test_prepare_hold;              // tests: run_texture_prepare waits on it first
inline bool g_mutant_texture_path_unchecked = false;           // checked_output_file accepts any path
inline bool g_mutant_texture_prepare_ignores_stamp = false;    // a file changed since its encode still installs

// An op's file argument as a path: full and local, no UNC or device path, no "..".
Result<std::filesystem::path> checked_local_path(const std::string& path, std::string_view what);

}  // namespace echo::agent
