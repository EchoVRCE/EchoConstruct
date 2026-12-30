#pragma once

#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <echo/assembler/stock_files.hpp>
#include <echo/codecs/visibility_resource.hpp>

namespace echo::model { struct Document; }

namespace echo {
struct ScriptReach;

// F12 fallback: the level's stock PVS was baked for the level as imported, and no generated PVS culls safely
// enough yet (F12_P0). A level whose every visibility input is as imported ships the stock bytes; any other
// ships the all-visible PVS, which never culls wrongly and costs frame rate.
enum class VisibilityInput : unsigned char {
    CarriedPvs,      // the level's own PVS file, readable
    Placements,      // every actor's pose, and no actor added or deleted
    StaticInstances, // the static-instance rows category 6 indexes
    Geometry,        // cut props, swapped models
    Models,          // imported or edited models, materials and textures
    Lights,          // the scene's light rows (category 1)
    Volumes,         // the volumetric light rows (category 2)
    Backdrop,        // grafted, blanked, hidden, deleted or re-materialed backdrop
    Collision,       // authored collision, which moves where the camera can stand
    ActorState,      // every actor's components, scene rows and node exactly as the import recorded them, so an
                     // edit no check above names still ships all-visible
    Count
};
std::string_view visibility_input_name(VisibilityInput) noexcept;

struct VisibilityEdit {
    VisibilityInput input{};
    std::string     why;     // completes "the level ships without culling because ..."
};

// The first visibility input that differs from what the level imported (visibility_edits().front()), or nullopt
// when the document is provably the imported level.
std::optional<VisibilityEdit> visibility_edit(const model::Document&);

// VISZONES 5.5a / 6.5. Local names the actors and carried rows an edit touched; OpenEveryCell is a difference the
// gather cannot localize; ForeignWorld is a grafted or cleared world.
enum class VisEditScope : unsigned char { Local, OpenEveryCell, ForeignWorld };
struct VisEditFact {
    VisibilityInput                       input{};
    VisEditScope                          scope{};
    std::vector<ActorNameHash>            actors;   // non-Baked from here on; their stock rows vacated (except adds)
    std::vector<codecs::VisibilityObject> rows;     // carried rows vacated directly (backdrop pieces, freed slots)
    bool                                  added{};  // actors are additions: Always, no vacate
    std::string                           why;
};
// Every differing input, each with one or more facts; empty = provably the imported level. An unreadable
// carried PVS yields the single CarriedPvs fact and nothing else (there is no stock to compare against).
// `files` reads the scripts whose stored values changed: one that moves and hides nothing leaves every stock cell as it
// is, in a fact without actors. Null: such a value may reach any object.
std::vector<VisEditFact> visibility_edits(const model::Document&, const StockFileFetch* files = nullptr);

// VISZONES 5.10: what Play and Export ship as the level's PVS. One function decides it for both, and the preflight
// asks the same function, so its note always describes the bytes that ship.
enum class VisShipKind : unsigned char {
    None,         // the PVS cannot be read, or a level with none has no countable rows (VIS.NO_PVS): nothing is written
    Stock,        // provably the imported level with no zone or rule edits: the carried bytes verbatim
    Built,        // the zones were planned and encoded (VIS.BUILT)
    AllVisible,   // the build refused: all_visible_safe (VIS.ALL_VISIBLE)
};
struct VisShipFinding {   // a VIS.* code of 5.12
    Severity                   severity{};
    std::string                code;
    std::string                text;
    std::vector<ActorNameHash> actors;
    std::vector<u64>           zones;   // VisZoneId
    std::string                suggestion;   // VZ4-checks: the plain-language fix
    std::string                fix;          // VZ4-checks: visbuild::check_fix_id
    std::vector<std::string>   details;      // VZ4-checks: the witness segment
    std::array<f32, 6>         area{};       // fix vis_add_zone: centre xyz, half xyz
};
// One volume of the shipped PVS, in volume order: the zone it came from (0: a fill box or slab), what the user calls that
// place, and the user's zones it lies in, wholly or partly. One zone may be cut into several volumes.
struct VisShipVolume {
    model::VisZoneId              zone{};
    std::string                   name;
    std::vector<model::VisZoneId> in;
};
// One category 0/4/6 row the shipped PVS gates and the actor that owns it (0: none, a scene mesh row).
struct VisShipRow {
    u8            category{};
    u32           index{};
    ActorNameHash actor{};
};
struct VisShipReport {
    VisShipKind                               kind{};
    std::string                               why;        // AllVisible: completes "... because ..."
    std::vector<VisShipFinding>               findings;
    std::optional<codecs::VisibilityResource> pvs;        // what ships, unless kind == None
    std::vector<Diagnostic>                   errors;     // None, or a refusal that stops the PVS being written
    std::vector<VisShipVolume>                volumes;    // per PVS volume (Stock and Built); empty when all-visible
    u32                                       objects_bounded{};      // actor rows located by what they draw
    u32                                       objects_everywhere{};   // actor rows whose bounds are unknown
};
// `files` are the game files the export reads; the preflight must pass the same ones to predict its bytes. `scripts`
// (objects_scripts_change) says which objects may be placed in a zone: null hides only what a rule ties.
VisShipReport plan_shipped_pvs(const model::Document&, const StockFileFetch* files = nullptr, const ScriptReach* scripts = nullptr);
// VZ9: the Document carries no PVS and the export writes one for it, named after the level. The level's load list
// must then name it, as every stock level's names its own.
bool vis_ships_new_pvs(const model::Document&);
// True when the user hid one of their own zones from another zone: only then do still objects matter to the export.
bool vis_hides_drawn_zone(const model::VisZoneModel&);
// The rows the export's PVS gates (gather's objects, in its order); empty when the level cannot be gathered.
std::vector<VisShipRow> vis_shipped_rows(const model::Document&);

}  // namespace echo
