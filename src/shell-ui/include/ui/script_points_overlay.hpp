#pragma once
// The "Script points" viewport overlay (S5b): every vector position a level's stock scripts bake into their
// DLLs, drawn as a draggable handle. A drag writes model::ScriptConstEdit rows through
// persist::author_set_script_const (one undo entry, exported); moving the actor a point is tied to carries
// the point in the same undo entry through the move hook.

#include <echo/document-model/document.hpp>
#include <echo/scripting/script_points.hpp>

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace echo::ui {

// One stock script's lifted constants and points, read from <corpus>/StreamingScriptWin10.
struct StockScriptPoints {
    u64                              asset{};
    script::LiftFacts                facts;
    std::vector<script::ScriptPoint> points;
};

// Lifted once per (asset, file size, write time); a script that cannot be lifted is remembered with its reason.
std::shared_ptr<const StockScriptPoints> stock_script_points(const std::filesystem::path& corpus, u64 asset,
                                                             std::string* why_not = nullptr);

// Lifts the scripts the level runs on workers; a game level's take seconds. Called when a script may have been added.
void prepare_script_points(const model::Document&);

struct ScriptPointView {
    u64                                      asset{};
    std::shared_ptr<const StockScriptPoints> script;
    script::ScriptPoint                      point;      // value and bits with the document's edits applied
    std::optional<ActorId>                   host;       // set for a local offset: the first actor running the script
    Trs                                      frame;      // identity, or the host's world transform for a local offset
    Vec3                                     world{};    // where it is drawn: frame applied to point.value
    bool                                     editable{};
    std::optional<ActorId>                   tie;        // the single parentless actor at the point
    std::string                              label;      // "<script title> node_x.port: tied to <actor> | untied | follows <host> | read-only (why)"
};

// The points of every script the level runs, in (asset, facts) order. Empty until a corpus is set.
std::vector<ScriptPointView> script_point_views(const model::Document&);
u32 script_point_handle_id(const ScriptPointView&);   // the id the overlay draws the point's handle under

void set_script_points_corpus(std::filesystem::path corpus);
void set_script_points_visible(bool on);
bool script_points_visible();

enum class ScriptPointsMutant : u8 { None, SkipFirstScript, EveryLane, NoTieHook, KeepRotations };   // tests only
void set_script_points_mutant(ScriptPointsMutant);

}  // namespace echo::ui
