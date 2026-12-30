#pragma once
// FROMSCRATCH K8 (plan §10.7): what the Content panel's Kits category shows and does, kept free of
// ImGui so it runs headless: the kit cards, the ghost box, `--place kit:<key>`, placing with the
// Placed members selected afterwards, and the refusal offer.

#include <echo/document-model/document.hpp>
#include <echo/document-model/kit.hpp>
#include <echo/persistence/kit_insert.hpp>
#include <echo/renderer/camera.hpp>
#include <ui/controller.hpp>

#include <array>
#include <atomic>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace echo::ui {

struct KitCard {
    std::string title;
    std::string mode;          // the chip: "Arena", "Combat", "Social" or "Any mode"
    std::string line;          // the kit's one-line description
    std::string count;         // "84 objects, 12 move to where you drop the kit"
    std::string needs;         // "Needs the Combat weapons kit first." or empty
    std::string parent_line;   // Combat kits: the war-room line
};

struct KitShelfEntry {
    kits::Kit                kit;
    KitCard                  card;
    Aabb                     footprint{};        // the Placed members' positions in the source level, padded; of a capture point its zone's
    bool                     has_footprint{};
    std::size_t              placed{};
    std::vector<u64>         placed_keep;        // Placed Keep members: inserted under their own nodeid
    std::vector<u64>         placed_mint;        // Placed Mint members by mint_key: what their minted copies are named after
    std::vector<u64>         preview_actors;     // drawn together for the tile's picture; empty: the icon
    u64                      preview_key{};
    std::string              problem;            // why the source level could not be read; empty when it was
};

struct KitShelf {
    std::vector<KitShelfEntry> entries;
    std::vector<std::string>   problems;   // one sentence per kit file that could not be read
    double                     load_ms{};  // reading the kit files and their source levels
};

KitCard       kit_card(const kits::Kit&, std::span<const kits::Kit> all);
KitShelfEntry shelf_entry(const kits::Kit&, std::span<const kits::Kit> all, const model::Document* source);
// Reads every kit in `kits_dir` and each kit's source level once (seconds: run it off the UI thread).
// `stop`, once set, ends it after the level it reads; the shelf is then incomplete.
KitShelf      load_kit_shelf(const std::filesystem::path& kits_dir, const std::filesystem::path& corpus,
                             const std::atomic<bool>* stop = nullptr);
// Every kit that reads in available_kits_dir(); empty until the kits are made from the user's game files. The files are
// read again only when that is another folder or a file came or went in it, so a panel may ask every frame. The
// reference stays valid, and each new read has an address of its own.
const std::vector<kits::Kit>& installed_kits();

// The Content panel's level scope: whether an item that comes from `source` shows while `open` is the open level.
enum class LevelScope : int { All, ThisLevel, OtherLevels };
bool in_level_scope(std::string_view source, std::string_view open, LevelScope);

// The placement the ghost previews and the insertion uses: the kit's own rotation, at `point`. A kit that stands alone
// shares the match's anchor, far from its own object, so it needs its source level to put that object on the point.
Trs                 kit_drop_pose(const kits::Kit&, const Vec3& point, const model::Document* source = nullptr);
// `yaw` (radians) turns a kit that stands alone about its own middle; the others keep the match's rotation.
Trs                 kit_drop_pose(const KitShelfEntry&, const Vec3& point, f32 yaw = 0.f);
std::array<Vec3, 8> ghost_corners(const KitShelfEntry&, const Trs& at);

// Where a kit dropped at `at` actually lands. K-14: a kit that needs another kit already in the
// level shares that kit's placement (its latest instance), wherever it is dropped.
struct KitLanding {
    Trs         at;
    std::string follows;   // the needed kit's key when the kit follows it; empty when it lands at `at`
};
// Whether it lands where it is dropped all the same: a capture point is one zone, and the match works with it anywhere;
// one launch tube is an extra beside the match's own ten.
bool       stands_alone(const kits::Kit&);
KitLanding kit_landing(const kits::Kit&, const model::Document&, const Trs& at);
// What to say once a capture point or payload is placed in an arena map; empty when there is nothing to say.
std::string objective_warning(const EditorController&, const kits::Kit&);
// The ghost while dragging: the footprint where the kit will land in `doc`.
std::array<Vec3, 8> kit_ghost(const KitShelfEntry&, const model::Document& doc, const Trs& at);
std::optional<std::array<f32, 2>> project_to_pixel(const render::FlyCamera&, const Vec3& world, u32 width, u32 height);

// "kit:<key>" -> "<key>"; anything else is a prop spec.
std::optional<std::string_view> kit_place_key(std::string_view spec);

// Inserts the kit as one undo entry (the kit files on disk when `data` is null, else `entry.kit` with
// `data`), then selects the inserted Placed members so the gizmo moves the group.
Status place_kit(EditorController&, const KitShelfEntry& entry, const Trs& at, persist::KitFill,
                 const persist::KitData* data = nullptr);
// Several kits as ONE undo entry, in insertion order (a required kit first), every Placed member selected.
Status place_kits(EditorController&, std::span<const KitShelfEntry* const> entries, const Trs& at, persist::KitFill,
                  const persist::KitData* data = nullptr);

// One placement the user asked for: the kits in insertion order (a needed kit first), dropped at
// `point`. The tried_* flags record the offers already taken in this refusal chain, so each offer
// is made at most once and the strip can never send the user round in a loop.
struct KitAttempt {
    std::vector<std::string> kits;
    Vec3                     point{};
    f32                      yaw{};   // radians; see kit_drop_pose
    persist::KitFill        fill{persist::KitFill::All};
    bool                     tried_missing_only{};
    bool                     tried_add_first{};
};

// What a refused placement tells the user and offers to do instead.
struct KitOffer {
    KitAttempt         refused;
    std::string        sentence;
    std::optional<u64> show_me;        // a level object the refusal is about
    bool               missing_only{};
    std::string        add_first;      // a kit the refused ones need
    std::string        add_first_title;
    std::vector<std::string> add_first_kits;   // add_first and, deepest first, the kits it needs that the group lacks
};
std::optional<KitOffer> kit_refusal_offer(const Status&, const KitAttempt& refused, std::span<const KitShelfEntry> shelf);
// Whether adding only what is missing of these kits would add nothing to the open map.
bool nothing_is_missing(const EditorController&, std::span<const std::string> kits);
// The attempt each offer's button makes.
KitAttempt missing_only_attempt(const KitOffer&);
KitAttempt add_first_attempt(const KitOffer&);

struct KitAttemptResult {
    Status                  status;
    std::optional<KitOffer> offer;   // set when the placement was refused
};
// Places the attempt's kits from `shelf` as one undo entry (see place_kits), posed at the first kit's
// drop pose, and builds the offer when it is refused.
KitAttemptResult place_kit_attempt(EditorController&, const KitAttempt&, std::span<const KitShelfEntry> shelf,
                                   const persist::KitData* data = nullptr);

enum class KitUiMutant : u8 { None, GhostIgnoresAt, SelectsFixed, NoWarRoomLine, StagesLive, GhostAtCursor, OffersRepeat, HidesUnreadKits, UnreadKitBlocksAll, ScratchOwnIds, NoAutoRequires };
void        set_kit_ui_mutant(KitUiMutant);
KitUiMutant kit_ui_mutant();

}  // namespace echo::ui
