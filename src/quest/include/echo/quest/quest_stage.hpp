#pragma once
// Plan and stage one Quest level as a PC custom map (QUEST_IMPORT_DESIGN §4.2, §6): every file of the level's
// closure gets one StageItem; converters turn Quest bytes into PC bytes per file, then level passes edit
// across files, then the stage is written in PC extract layout under hash-only paths (§9.4).
#include <array>
#include <atomic>
#include <filesystem>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <vector>

#include <echo/quest/keys.hpp>
#include <echo/quest/quest_source.hpp>
#include <echo/quest/report.hpp>
#include <echo/quest/rules.hpp>

namespace echo::codecs {
struct MaterialFamily;
}

namespace echo::quest {

struct QuestMaterialLayouts;

enum class StageAction : u8 { PcShips, LevelData, Retype, Convert, ForeignCarry, Drop };
enum class ConvertKind : u8 { None, Texture, TexturePack, Material, Physics, LightmapCpu, ProbeCpu, Canvas, Bank, Animset, kCount };

struct StageItem {
    AndroidKey  quest;
    Win10Key    pc;                 // names are equal; type through to_win10
    Family      family{Family::F1};
    StageAction action{StageAction::Drop};
    ConvertKind kind = ConvertKind::None;
    std::string rule, reason;       // rule is a quest_import_rule_codes() code; "" only for PcShips, LevelData and plain Retype
};

struct StagePlan {
    std::string            quest_level, level_name, pc_parent;
    std::string            mode_family;   // as QuestLevelEntry::mode_family
    std::vector<StageItem> items;         // sorted by quest
    u64                    level_hash{};  // the level's archive and level-resource name
    // Keys only the Quest forms of the level's dependency archives load (the PC archives of the same names do not),
    // reached from the level's rows; the PC load list names them itself. Sorted.
    std::vector<AndroidKey> dependency_loads;
};

// --mutant keep-quest-row: the shaderset retarget takes only rows the ranking qualifies, with no QI.MAT.FALLBACK rung.
void set_stage_mutant_keep_quest_row(bool) noexcept;
bool stage_mutant_keep_quest_row() noexcept;
// Its second half: the retarget skips its QI.MAT.QUEST_ROW_LEFT postcondition.
void set_stage_mutant_skip_quest_row_check(bool) noexcept;
bool stage_mutant_skip_quest_row_check() noexcept;
// D3b (QI2c): --mutant no-model-convert sets codecs::g_mutant_no_model_convert, so every model the pass converts stays
// unreadable and is reported QI.MODEL.LEFT; --mutant dynamic-as-static gives a dynamic model the static T1 rule.
void set_stage_mutant_no_model_convert(bool) noexcept;
bool stage_mutant_no_model_convert() noexcept;
void set_stage_mutant_dynamic_as_static(bool) noexcept;
bool stage_mutant_dynamic_as_static() noexcept;
// --mutant no-load-guard: a model whose header already loads takes any tier, not only a flag rewrite (Rev 3a).
void set_stage_mutant_no_load_guard(bool) noexcept;
bool stage_mutant_no_load_guard() noexcept;
// The material phase (D3B_DESIGN C3): --mutant no-material-conform skips the conformance and keeps the postcondition,
// so each failing pair is reported QI.MAT.CONFORM_LEFT; --mutant conform-all conforms a material its rows already accept.
void set_stage_mutant_no_material_conform(bool) noexcept;
bool stage_mutant_no_material_conform() noexcept;
void set_stage_mutant_conform_all(bool) noexcept;
bool stage_mutant_conform_all() noexcept;
// --mutant no-movable-family: the material phase sees no codecs::movable_material_families(), as before D3B-CAT, so a
// dynamic model's staged material on a movable row is left as converted (QI.MAT.CONFORM_LEFT).
void set_stage_mutant_no_movable_family(bool) noexcept;
bool stage_mutant_no_movable_family() noexcept;

Result<StagePlan> plan_quest_level(const QuestSource&, const dist::StockIndex& pc, std::span<const u64> pc_game_levels,
                                   const std::filesystem::path& pc_corpus, const QuestLevelEntry&);

struct NativeOriginal {
    Win10Key            pc;
    std::array<u8, 32>  canonical_sha256{};
    AndroidKey          quest;
    std::vector<u8>     quest_bytes;
};
struct StagedFile {
    Win10Key        pc;
    std::vector<u8> bytes;
    bool            keep_native_original{};
    bool            provisional{};   // an uncompressed stand-in the stage lists in kPendingTexturesFile
};
struct StagedSet {                          // in memory between converters, passes and the write
    std::map<Win10Key, StagedFile> files;    // ordered: the write is deterministic
    std::vector<NativeOriginal>    originals;
    std::set<Win10Key>             loads;   // PC stock files a pass made the level draw with; the load list lists them
};

// Shared with the thread that runs stage_quest_level: it counts the texture conversions and may be asked to stop.
struct StageProgress {
    std::atomic<u32>  textures_total{0};
    std::atomic<u32>  textures_done{0};
    std::atomic<bool> cancel{false};
};
inline constexpr std::string_view kStageCancelledCode = "QUEST.OPEN.CANCELLED";   // stage_quest_level stopped on cancel

class QuestTextureCache;

struct ReverseContext {                     // read-only, built once per import
    const QuestSource&          quest;
    const dist::StockIndex&     pc;
    std::filesystem::path       pc_corpus;
    const QuestMaterialLayouts* quest_layouts{};
    std::filesystem::path       cache_dir;
    StageProgress*              progress{};   // optional; a cancel stops before the stage is written
    QuestTextureCache*          texture_cache{};   // shared by every texture job; null: stage_quest_level opens <cache>/quest_textures
    bool                        defer_texture_encode{};   // stage textures as stand-ins; finish_stage_textures encodes them
};

using ReverseConverter = std::function<Result<std::vector<StagedFile>>(const StageItem&, std::span<const u8> quest_bytes,
                                                                        const ReverseContext&, ConversionReport&)>;

class LevelPass {                           // edits spanning files; runs after every converter
public:
    virtual ~LevelPass() = default;
    virtual std::string_view name() const noexcept = 0;
    virtual Status run(const StagePlan&, StagedSet&, const ReverseContext&, ConversionReport&) const = 0;
};

struct ReverseRegistry {
    std::array<ReverseConverter, std::size_t(ConvertKind::kCount)> converters;   // empty = QI.NOT_BUILT
    std::vector<std::unique_ptr<LevelPass>>                         passes;       // fixed order, §4.2 step 4
};
ReverseRegistry make_reverse_registry();   // reverse_registry.cpp: one append-only line per packet

// QI2c (D3B_DESIGN §4 C3): before the retarget, every staged model whose header the PC loader refuses, or a dynamic
// one whose rows name a Quest-only shaderset, is converted by codecs::convert_model (a dynamic one onto the level's lit
// movable PC row). Each outcome is a Warning entry: QI.MODEL.MESH_FLAGS, REAUTHOR or STAND_IN, or QI.MODEL.LEFT when
// it cannot be made readable (the bytes stay, the open goes on, and the export reports its own refusal).
std::unique_ptr<LevelPass> make_model_convert_pass();

// QI2b (§6.2): every draw site naming a Quest-only shaderset (static-instance run rows, model header rows and
// model scene +2888 rows) moves to the PC row, among `pc_rows`, that draws its material as its own stock materials
// are drawn; a row none matches takes a fallback PC row, reported QI.MAT.FALLBACK. A row even the fallbacks cannot
// draw (each fails its vertex gate) is reported QI.MAT.NO_PC_ROW. A staged draw site still naming a Quest-only shaderset
// after the pass is reported QI.MAT.QUEST_ROW_LEFT (a Warning per row; the open goes on and the export refuses it).
// The ranking per material is cached in the pass, so it is built once per import, not per model.
// The draw sites the PC game reads a shaderset key from, one resource type each, in the order the retarget visits
// them (a static model's header rows follow its run rows). The stock lowspec data names a Quest-only shaderset in
// no other type but the load lists and the shaderset files themselves. The retarget and its QI.MAT.QUEST_ROW_LEFT
// postcondition both walk this list and read the rows through shaderset_site_keys, so the rows the pass moves are
// the rows the check reads.
enum class ShadersetSiteKind : u8 { RunRows, ModelRows, SceneRows };
struct ShadersetSite {
    std::string_view  type;   // the Win10 type name without its suffix
    ShadersetSiteKind kind;
};
inline constexpr ShadersetSite kShadersetSites[] = {
    {"CGStaticInstanceResource", ShadersetSiteKind::RunRows},   // a static model draws by the level's run row
    {"CGInstancedModelResource", ShadersetSiteKind::ModelRows},   // its header's SGMeshShaderSet rows (+0 shaderset, +16 element)
    {"CGSceneResource", ShadersetSiteKind::SceneRows},   // a mesh list's +2888 instance rows
};
// The shaderset key of each row the PC game reads in a file of the site's kind; nullopt when the rows cannot be found.
std::optional<std::vector<u64>> shaderset_site_keys(ShadersetSiteKind, std::span<const u8> bytes);
// Per staged draw-site file still naming one of `shadersets`, where: its rows when they are found, else any byte
// offset (a file whose rows are not found may name one anywhere).
struct ShadersetRowLeft {
    std::string_view type;
    u64              name{};
    std::string      where;   // "row N" or "+offset"
    u64              shaderset{};
};
std::vector<ShadersetRowLeft> shaderset_rows_left(const StagedSet&, const std::unordered_set<u64>& shadersets);

struct ShadersetSites {
    bool run_rows = true, model_rows = true, scene_rows = true;
    bool on(ShadersetSiteKind kind) const noexcept {
        return kind == ShadersetSiteKind::RunRows ? run_rows : kind == ShadersetSiteKind::ModelRows ? model_rows : scene_rows;
    }
};
std::unique_ptr<LevelPass> make_shaderset_retarget_pass(std::span<const codecs::MaterialFamily> pc_rows, ShadersetSites sites = {});
std::unique_ptr<LevelPass> make_shaderset_retarget_pass();   // over codecs::material_families()

// The level passes QI0c builds, in their §4.2 order (after script-id binding and the material retarget).
std::unique_ptr<LevelPass> make_streaming_list_pass();
std::unique_ptr<LevelPass> make_load_list_pass();
std::unique_ptr<LevelPass> make_level_info_pass();

// carchiveresource as the engine reads it: the archives it depends on, (type, name) entries grouped by signed
// type, per-type version stamps, one closing u32.
struct ArchiveStamp {
    u64 type{};
    u32 stamp{}, flag{};
    auto operator<=>(const ArchiveStamp&) const = default;
};
struct ArchiveList {
    std::vector<u64>                 dependencies;
    std::vector<std::pair<u64, u64>> entries;
    std::vector<ArchiveStamp>        stamps;
    u32                              trailer{};
};
std::optional<ArchiveList> decode_archive_list(std::span<const u8>);   // nullopt unless the bytes are exactly one list
std::vector<u8>            encode_archive_list(const ArchiveList&);

// §9.4: true when `path` lies strictly below `root`, both weakly canonical (a planted junction resolves out).
bool stage_path_contained(const std::filesystem::path& root, const std::filesystem::path& path);

struct StagedLevel {
    std::filesystem::path       root;
    std::vector<NativeOriginal> originals;
    bool                        reused{};
    std::size_t                 pending_textures{};   // stand-ins finish_stage_textures has still to replace
};
// Writes the stage under <cache>/quest_stage/<manifest set>/<level hash>/<plan and rule version>, hex names only,
// through a temp folder renamed into place; a complete stage is reused. Refuses QI.NOT_BUILT (before any work),
// QUEST.STAGE.PATH, QUEST.STAGE.WRITE, QI.DECODE and any converter or pass refusal, leaving no folder behind.
// Without ReverseContext::defer_texture_encode a reused stage that still lists stand-ins is finished first.
Result<StagedLevel> stage_quest_level(const StagePlan&, const ReverseContext&, const ReverseRegistry&, ConversionReport&);

// One Quest-only texture's staged files (QI1), its PC resource and gpu stream, converted through `cache` (may be
// null). `provisional`: preview_quest_texture's stand-in when the conversion encodes.
Result<std::vector<StagedFile>> stage_texture_files(const QuestSource&, QuestTextureCache* cache, u64 name,
                                                    std::span<const u8> quest_bytes, bool provisional);

// Open first, encode behind (QOPEN-DIAG P2). A deferred stage lists its stand-in textures in kPendingTexturesFile;
// finish_stage_textures writes each one's stage_texture_files conversion in place, then drops it from the list, so
// a finished stage is byte-identical to one staged without deferral. The list only ever shrinks.
inline constexpr std::string_view kPendingTexturesFile = "pending_textures.tsv";
using StageTextureFinished = std::function<void(u64 texture, std::span<const StagedFile> files)>;
// The native originals a written stage keeps (its native.tsv); refuses QUEST.STAGE.DAMAGED.
Result<std::vector<NativeOriginal>> read_stage_natives(const std::filesystem::path& stage_root);
std::vector<u64> pending_stage_textures(const std::filesystem::path& stage_root);   // sorted; empty when finished
bool             write_pending_stage_textures(const std::filesystem::path& stage_root, std::span<const u64> names);
// `cache_dir` as ReverseContext::cache_dir. `progress` counts and cancels (the list keeps what is left; the code is
// kStageCancelledCode); `finished` runs on a worker once a texture's files are in place, with those files. Refuses
// QUEST.TEXTURE.UNSUPPORTED for a texture the conversion refuses and QUEST.STAGE.WRITE; either stays listed.
// Calls on one stage in a process take turns.
Status finish_stage_textures(const std::filesystem::path& stage_root, const QuestSource&, const std::filesystem::path& cache_dir,
                             StageProgress* = nullptr, const StageTextureFinished& finished = {});

// finish_stage_textures on a thread of its own. The source must outlive it.
class StageTextureEncoder {
public:
    StageTextureEncoder(std::filesystem::path stage_root, const QuestSource&, std::filesystem::path cache_dir,
                        StageTextureFinished finished = {});
    ~StageTextureEncoder();   // cancels, then joins
    StageTextureEncoder(const StageTextureEncoder&)            = delete;
    StageTextureEncoder& operator=(const StageTextureEncoder&) = delete;

    const std::filesystem::path& stage_root() const noexcept { return root_; }
    const StageProgress&         progress() const noexcept { return progress_; }
    void                         cancel() noexcept { progress_.cancel = true; }
    bool                         done() const;
    Status                       wait() const;   // blocks until the thread ends: for job threads, never the UI's

private:
    std::filesystem::path      root_;
    StageProgress              progress_;
    std::shared_future<Status> result_;
    std::jthread               thread_;   // last: joined before the members it uses go
};

// A stage folder's report.tsv: one row per entry, subject_id and subject_kind included. Rows of another
// column count do not parse (nullopt).
std::string stage_report_rows(std::span<const ConversionEntry> entries);
std::optional<std::vector<ConversionEntry>> parse_stage_report_rows(std::string_view text);

}  // namespace echo::quest
