#pragma once
// What the UX packets call from each other. Each function is written by the packet named above it. Every one that
// changes the map is one undo step, or joins the undo step the caller has open.

#include <optional>
#include <span>
#include <string>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::shell {

struct Shell;

// Objects by what they are: lights select beside the actors, not as actors.
struct ObjectIds {
    std::span<const ActorId> actors;
    std::span<const LightId> lights;
    bool                     empty() const noexcept { return actors.empty() && lights.empty(); }
};

// ---- P2 Details

// The Look section's body for one material: picked in the Library (P4), or on the Paint page (P6).
void draw_material_look(Shell&, ResourceId material);

// ---- P3 Map settings and lighting

// Checking: a map just opened and its lighting is still being compared, so ready_lines says nothing about it yet.
enum class LightingStep : u8 { NotDone, Changed, Running, Done, Failed, Checking };
struct LightingState {
    LightingStep step{LightingStep::NotDone};
    std::string  title;    // "Finish lighting", "Finishing the lighting", "Lighting finished"
    std::string  detail;   // "3 things changed since last time": the words the button shows, so nothing can disagree with it
    float        progress{};   // 0 to 1 while Running
    bool         needs_user{};   // there is something to do about it: the button stands out
};
const LightingState& lighting_state(Shell&);   // cached by P3; cheap to ask every frame
void                 finish_lighting(Shell&);

// ---- P4 Scene and Library

// A folder is known by its name, as in the .scene file. "" is no folder.
std::string new_folder(Shell&, const ObjectIds&);   // takes them out of their old folders; returns its name
void        take_out_of_folder(Shell&, const ObjectIds&);
void        select_folder(Shell&, const std::string& folder);
std::string folder_of(Shell&, ActorId);
std::string folder_of(Shell&, LightId);
// Puts copies in the folder of what they copy: `copies[i]` came from `originals[i % originals.size()]`, so a row's
// copies follow its originals round by round. Call it right after the edit that made the copies has committed: it joins
// that undo step.
void        file_copies(Shell&, const ObjectIds& originals, const ObjectIds& copies);
// Starts placing a Library tile, as a click on it does. `tile` is the key P4 put in its search row.
void        place_tile(Shell&, u64 tile);
// Right after the viewport's image item: takes a tile dragged from the Library.
void        accept_library_drop(Shell&);

// ---- P5 Play, Export, Check map

struct Targets {
    bool pc{true};
    bool quest{};
    bool operator==(const Targets&) const = default;
};
struct ReadyLine {
    std::string text;         // one sentence: "Orange needs 1 more spawn point."
    std::string fix_label;    // "Add it"; "" when there is nothing to press
    void        (*fix)(Shell&, u64){};
    u64         arg{};
    bool        stops_it{};   // the file can't be made at all; everything else only informs
    bool        to_place{};   // something a new map still waits for, not a mistake
    bool        in_vain{};    // the map runs, but something its maker built does nothing in the game
};
// Every line of what isn't ready (UX.md section 8), worst first. The status bar, Play, Export and Check map all read
// this list. Cached until the map, the lighting or a setting changes; valid until the next call.
std::span<const ReadyLine> ready_lines(Shell&, Targets);

// Details > Quest for the selected objects: Show on Quest, Keep separate on Quest. `actor` is the last picked one.
void draw_object_quest(Shell&, ActorId actor);

// ---- P6 Screens and scripts

void draw_screen_texts(Shell&, ActorId screen);     // the page box and one text box for each text
// The scripts all of these objects run, the last picked object first: Edit, and each script's values on the objects,
// changed for all of them in one undo step. For one object also Take it off and Add script.
void draw_object_scripts(Shell&, std::span<const ActorId> objects, bool locked);

struct ScriptRow {
    u64                    key{};    // open_workspace(s, "script", key)
    std::string            name;
    std::optional<ActorId> runs_on;  // empty: the whole map
};
std::span<const ScriptRow> list_scripts(Shell&);   // cached until a script changes; valid until the next call

struct ScriptStarter {
    std::string key;
    std::string name;
    std::string hint;     // one line: what it does
    const char* icon{};
};
std::span<const ScriptStarter> script_starters(Shell&);

// Makes a script, puts it on `object` or on the whole map, and opens it. "" starts with On Start only. False, after
// saying why, when the object is locked or already has a script.
bool create_script_for(Shell&, std::optional<ActorId> object, const std::string& starter = {});

}  // namespace echo::shell
