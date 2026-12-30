#pragma once
// How every picker, card and agent read names an object that a field refers to: the Hierarchy's label plus the
// object's kind ("Door 2 (blue) · Model"). An unnamed object reads as its generated Hierarchy label and where it
// sits ("Prop 3 · in Door frame"). No reference label shows the editor's actor index or a raw hash.
#include <ui/views.hpp>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace echo::ui {

struct ObjectRef {
    ActorId     actor{};
    u64         nodeid{};
    std::string label;
    std::string folded;   // the label in lower case, for search
};

class ObjectRefIndex {
public:
    // Labels for every actor of `doc`, which `outline` was rebuilt from; once per outline rebuild, never per frame.
    void rebuild(const model::Document& doc, const ActorOutline& outline);
    bool describes(const model::Document& doc) const noexcept { return doc_ == &doc && refs_.size() == doc.actors.size(); }
    // Bumped by every rebuild: what a caller that caches a label keys on.
    u64                        generation() const noexcept { return generation_; }
    std::span<const ObjectRef> refs() const noexcept { return refs_; }
    const ObjectRef*           by_nodeid(u64 nodeid) const;
    const ObjectRef*           by_actor(ActorId id) const;
    // The refs whose label holds every space-separated word of `query`, ignoring case, in level order.
    void search(std::string_view query, std::vector<u32>& out) const;

private:
    const model::Document*       doc_ = nullptr;
    u64                          generation_ = 0;
    std::vector<ObjectRef>       refs_;
    std::unordered_map<u64, u32> by_nodeid_;
    std::unordered_map<u32, u32> by_actor_;
};

// One outline row's reference label; `parent` is its parent's row, nullptr for a root.
std::string object_ref_label(const OutlineEntry& entry, const OutlineEntry* parent);

// The index the shell publishes after each outline rebuild (app_main), read by every picker and the agent.
const ObjectRefIndex& object_refs();
void                  publish_object_refs(const model::Document&, const ActorOutline&);

// An actor's label: from the published index when it describes `doc`, else (a headless caller with no outline)
// its recovered name and kind, or its kind and its parent's name. `renames` (the editor's, by nodeid) win over
// the recovered names, the actor's own and its parent's.
std::string object_ref_label(const model::Document& doc, const model::Actor& actor, const NameTable& names,
                             const EditorLabels* renames = nullptr);
// The headless form with the parent already found (nullptr for a root), for callers labelling many actors.
std::string object_ref_label(const model::Actor& actor, const model::Actor* parent, const NameTable& names,
                             const EditorLabels* renames = nullptr);
// A stored reference by nodeid: "None" for 0, "Missing object" when no actor of `doc` carries it.
std::string object_ref_label_of(const model::Document& doc, u64 nodeid, const NameTable& names);

// True when `text` names an object by its index the way the old pickers did: "Object #12", "Object 12",
// "Actor #12", "(actor 12)". No reference label may.
bool reads_as_raw_index(std::string_view text) noexcept;

// What a picker asks the viewport to show. A picker whose list is open calls hover_object every frame, with the
// entry under the mouse, if any: the viewport outlines and frames that entry, and puts its camera back when the
// list closes. show_object (a Show press or a choice) frames the object for good and flashes its outline.
struct ObjectFocus {
    bool                   list_open = false;
    std::optional<ActorId> hovered;
    std::optional<ActorId> shown;
};
void        hover_object(std::optional<ActorId> hovered);
void        show_object(ActorId);
ObjectFocus take_object_focus();   // the viewport, once per frame

}  // namespace echo::ui
