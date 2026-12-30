#pragma once
// The heavy half of a split (MATERIALS_SPLITTER §6.10, §6.11): the new models, the collision soups and the
// lightmap spans, computed off the UI thread from copies, so the command that installs them stays inside 8 ms.

#include <array>
#include <chrono>
#include <future>
#include <memory>
#include <optional>
#include <vector>

#include <echo/codecs/collision_model.hpp>
#include <echo/persistence/project.hpp>
#include <echo/codecs/mesh_surgery.hpp>
#include <echo/document-model/document.hpp>
#include <echo_contracts.hpp>

namespace echo::render {
struct MeshBlobs;
}

namespace echo::ui {

// A triangle of the model a prop draws, as a face pick names it: its mesh-table row and its index in that row.
struct FaceRef {
    u32 mesh_row{};
    u32 triangle{};
    bool operator==(const FaceRef&) const = default;
};

// Split off or delete faces of a prop (§6.10). With `every_copy`, every prop whose model has the same root
// loses the same faces; props that cannot be split are skipped and named.
struct SplitRequest {
    ActorId              actor{};
    std::vector<FaceRef> faces;
    bool                 every_copy{};
    bool                 delete_faces{};
    bool                 cut_collision{true};   // Delete faces: also cut the collision no prop owns in front/behind
    f32                  cut_depth{};           // metres each side; 0 is auto (codecs::face_cut)
    // Box Cut (BOXCUT): remove everything inside `box`, in the selected prop's model space, from the model (from every
    // copy's with `every_copy`), with caps where the cut closes; `faces` is not used. The collision becomes the cut
    // model's own faces, and with `cut_collision` the unowned collision inside the box is cut too.
    std::optional<Obb>   box;
    bool                 caps{true};
    // Slice, keep both halves: `box` cuts the prop's half and `piece_box` the other half, which becomes a new prop
    // beside each prop, in the same undo step. Nothing is removed, so no unowned collision is cut.
    std::optional<Obb>   piece_box;
};

// The props drawing one model, and what they become.
struct SplitGroup {
    u64                                 model{};       // what the props draw now
    std::vector<u64>                    props;         // nodeids
    std::vector<Trs>                    poses;         // per prop
    std::vector<u64>                    pieces;        // per prop: the piece's nodeid (empty for Delete faces)
    std::optional<model::ModelEditBody> recipe;        // a derived model's recipe; nullopt for a stock root
    std::optional<model::MeshBody>      mesh;          // an import: its body
    std::optional<ResourceId>           mesh_id;       // an import: its resource, the split_root of a first cut
    u64                                 rest_key{};    // == model when the group's model is changed in place
    u64                                 piece_key{};
    std::optional<codecs::CarriedCollision> soup;      // its collision now, in model space (see soups_from_tables)
};

struct SplitInputs {
    std::vector<FaceRef>                     faces;           // on the selected prop's drawn model
    std::optional<model::ModelEditBody>      selected_recipe; // the selected prop's recipe; nullopt: a stock root or an import
    u64                                      root{};          // the stock root; 0 for an import
    std::shared_ptr<const render::MeshBlobs> root_bytes;
    std::array<u8, 32>                       root_sha{};      // sha256(header || gpu): a stock root's recipes carry it
    std::vector<SplitGroup>                  groups;          // the selected prop's group first
    bool                                     delete_piece{};
    bool                                     cut_collision{};   // see SplitRequest
    f32                                      cut_depth{};
    std::optional<Obb>                       box;               // see SplitRequest
    std::optional<Obb>                       piece_box;         // see SplitRequest
    bool                                     caps{true};
    // The static-instance table (with the new models' asset rows), the lightmap pool and the collision model.
    model::Document                          tables;
    // Each group's soup is read from the collision model in `tables` (its carried soup, else the root's stock
    // soup), not taken from SplitGroup::soup.
    bool                                     soups_from_tables{};
    // Author the changed tables' set-body commands (SplitResult::body_commands) under `label`, against `tables`;
    // the static-instance table against `static_instances_before` when `tables` holds it with new rows.
    bool                                     author_bodies{};
    std::string                              label;
    std::optional<model::OpaqueBody>         static_instances_before;
};

struct SplitPart {
    std::optional<model::ModelEditBody> edit;   // a stock or derived source
    std::optional<model::MeshBody>      mesh;   // an import
};

struct SplitGroupResult {
    bool      skipped{};      // the group's model keeps none of the taken faces
    SplitPart rest, piece;    // piece is empty for Delete faces
};

struct SplitResult {
    Status                          status;
    std::vector<SplitGroupResult>   groups;    // parallel to SplitInputs::groups
    std::optional<model::OpaqueBody> static_instances, lightmap_pool, collision;   // changed bodies only
    std::vector<persist::AuthoredCommand> body_commands;   // with author_bodies, in place of the three bodies
    u32                             taken_triangles{};
    u32                             open_chains{};   // Box Cut: crossings left open (the surface there is not closed)
    std::chrono::microseconds       elapsed{};
};

// A split part's soup, re-made from its root's stock soup: the collision under the faces `kept` keeps, cut at
// the faces it lost (split_soup), or exactly those faces' render triangles ("Match visible faces").
std::optional<codecs::CarriedCollision> part_soup(const render::MeshBlobs& root, const codecs::KeepSet& kept,
                                                  const codecs::CarriedCollision& root_soup, bool visible_faces);

// Must-fail lever for split_tests (M8): every_copy reaches only the props drawing the selected prop's own model,
// not every prop sharing its root. Production never sets it.
void set_split_count_by_asset(bool) noexcept;

// Must-fail lever for split_tests (SL): a Box Cut (or Slice) leaves the prop's stock collision in place instead of
// re-making it from the cut model. Production never sets it.
void set_split_box_cut_keeps_soup(bool) noexcept;
// Must-fail lever for split_tests (IR): a piece split off an import gets no static-instance row. Production never sets it.
void set_split_import_pieces_rowless(bool) noexcept;
// Must-fail lever for fw_models_slice_both (models-slice-one): Slice, keep both halves keeps one half only.
// Production never sets it.
void set_split_slice_keeps_one(bool) noexcept;
bool split_slice_keeps_one() noexcept;
// Must-fail lever for fw_models_slice_both (models-slice-two-steps, FWR-65): Slice, keep both halves records the kept
// half's prop as an undo step of its own. Production never sets it.
void set_split_slice_two_steps(bool) noexcept;
bool split_slice_two_steps() noexcept;

// Must-fail lever for split_tests (I): an import cut in place records itself as its own split_root.
void set_split_rest_names_itself(bool) noexcept;
bool split_count_by_asset() noexcept;

// The job's work, run on the calling thread.
SplitResult run_split(const SplitInputs&);

class SplitJob {
public:
    explicit SplitJob(SplitInputs inputs);
    bool        ready() const;
    SplitResult wait();

private:
    std::future<SplitResult>           result_;
};

}  // namespace echo::ui
