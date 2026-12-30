#pragma once
// F11 custom materials: the material API (F11_DESIGN §4.3, frozen). No ImGui; the Surface UI, preflight and the MCP
// ops call it. Undo and atomicity: §4.5.
#include <ui/controller.hpp>
#include <echo/document-model/socket_id.hpp>

#include <array>
#include <cstddef>
#include <iosfwd>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace echo::ui {

enum class MaterialPass : u8 { Opaque, Cutout, Translucent, Additive, Glass, Other };
MaterialPass pass_of(u16 blendmode, u16 mattype) noexcept;          // alpha_class + blend 12 -> Glass
// The renderer's draws_blended (preview_d3d12.cpp) for the material `ref` names: a transparent material type, or a
// blend state that turns blending on. False when its bytes can't be read.
bool material_draws_blended(const EditorController&, const codecs::MaterialRef& ref);

enum class BaseReach : u8 { ThisLevel, OtherLevels, NotIndexed };
// ThisLevel: in level_materials() (non-movable); OtherLevels: only in the ResourceCatalog; NotIndexed: neither
// (drawn only by movables/backdrops anywhere): creatable, never assignable to a static slot.

struct MaterialSource {                       // exactly one
    std::optional<u64>          stock;        // a stock material key
    std::optional<ResourceId>   custom;       // a custom material to clone
    std::optional<MaterialPass> preset;       // §5.2
};
struct CreateMaterial { MaterialSource from; std::string label; };

enum class MaterialOrigin : u8 { Custom, Imported, Converted };   // provenance line and backend switch only (I-a)
struct MaterialSummary {
    ResourceId id; u64 key; std::string label; u64 base; BaseReach reach; MaterialPass pass;
    std::optional<importers::ShadersetRow> display_row;   // §4.4
    u32 users{};            // prop slots + import submeshes drawing `key`
    bool preview_exact{};   // shader_program(display_row) != nullptr
    std::string note;       // "" | another level's shader | NotIndexed sentence
    MaterialOrigin origin{};
};

enum class SocketKind : u8 { Colour, Scalar, Texture, Pass, Flag };
// Row 72's socket keys: the contract's types (FWR-135) and document-model's text form, parse and order.
using model::edited_socket;
using model::EditedSocket;
using model::key_value;
using model::parse_socket_id;
using model::saved_text;
using model::SocketId;
using model::SocketKeyKind;
using model::spells;
struct Socket {
    EditedSocket id;        // "colour","glow_colour","glow_strength","roughness","metal","bump","see_through","cutoff",
                            // "double_sided","pass", or a key: {Tex, shader input}, {Param, handle}
    std::string label; SocketKind kind{};
    bool enabled{}; std::string why; std::string backing;   // I-1 / I-2
    std::array<f32, 4> value{}; u8 count{}; f32 min{}, max{}; bool log_scale{};
    std::optional<SocketId> bound;   // a Texture socket's map: {Tex, Document texture name} or {Map, game map}; none = the shader's own
    codecs::InputRole role{codecs::InputRole::Unknown}; bool advanced{};
    bool edited{};          // the material sets it itself: a param or a bound map (P1 caps_in_use)
};
struct MaterialGraph {
    MaterialSummary summary; std::vector<Socket> sockets;
    std::vector<MaterialPass> passes;   // passes a stock material on the display row uses (rebase targets)
    std::string shader_line, preview_note, row_note;   // row_note: users draw rows whose input names differ
};

struct SocketWrite {
    EditedSocket id; std::optional<std::array<f32, 4>> value;
    std::optional<std::string> texture;   // agent text: "tex:<doc>", "map:<hex>", or "default" for the shader's own
    std::optional<u64> texture_key;       // a game map by its key; read before `texture`
    std::optional<SocketId> bound;        // a typed map, as Socket::bound; read first

    SocketWrite() = default;
    SocketWrite(EditedSocket socket, std::optional<std::array<f32, 4>> v = {}, std::optional<std::string> map_text = {},
                std::optional<u64> map_key = {}, std::optional<SocketId> map = {})
        : id(std::move(socket)), value(v), texture(std::move(map_text)), texture_key(map_key), bound(map) {}
    // A socket named by text ("colour", or an agent's "param:<hex>") is parsed once, here.
    SocketWrite(std::string_view socket, std::optional<std::array<f32, 4>> v = {}, std::optional<std::string> map_text = {},
                std::optional<u64> map_key = {}, std::optional<SocketId> map = {})
        : SocketWrite(edited_socket(socket), v, std::move(map_text), map_key, map) {}
};
struct AssignTarget {   // exactly one form
    std::optional<ActorId> prop; std::optional<u32> slot;         // static prop + slot index
    std::optional<u64> slot_material;                             // ... or every slot of `prop` drawing this material
    std::optional<ResourceId> mesh; std::optional<u32> submesh;   // a Document mesh submesh
};
struct TargetFit {                    // pure read; what assign_material would do per target
    std::size_t target{}; bool fits{};
    std::optional<importers::ShadersetRow> row;   // the row the existing gates choose
    std::string code, why;                        // existing MAT.SLOT.* / MAT.CUSTOM.CONVERTS when !fits
};

// from.stock naming an imported (Document) material copies it, maps included.
Result<ResourceId>           create_material(EditorController&, const CreateMaterial&);
inline bool                  g_mutant_copy_imported_refused = false;   // must-fail: an imported material is looked up as a game file
Result<MaterialGraph>        material_graph(const EditorController&, ResourceId);
Status                       set_material(EditorController&, ResourceId, std::span<const SocketWrite>);
Status                       rebase_material(EditorController&, ResourceId, MaterialPass, bool drop = false);
std::vector<TargetFit>       assignment_fit(const EditorController&, std::span<const AssignTarget>, ResourceId);
Status                       assign_material(EditorController&, std::span<const AssignTarget>, ResourceId, codecs::EditScope);
// The selected objects where they wear `worn`, without the locked ones. An imported model's copies share their
// materials, and Everywhere changes every object of a model: refused when that reaches an object it must not.
struct WornTargets {
    enum class Refusal : u8 { None, NoneFits, AllLocked, LockedCopy, SharedImport };
    std::vector<AssignTarget> targets;   // empty when refused
    std::size_t               locked{};  // selected wearers left out
    Refusal                   refusal{Refusal::None};
};
// The picture that gives an object its colour. A place is one material the picture goes into.
struct PicturePlace {
    codecs::MaterialRef                  ref;
    codecs::EditScope                    scope{codecs::EditScope::Everywhere};
    Symbol64                             input{};
    u32                                  format{};   // with `role` and `census`: what EditorController::import_slot_file takes
    codecs::InputRole                    role{};
    std::optional<importers::CensusSlot> census;
    u64                                  picture{};   // the texture it shows now; 0: none
};
Result<PicturePlace>              picture_place(const EditorController&, u64 material);
// Those that draw something: for an import that moves, the parts under it.
std::vector<ActorId>              drawing_objects(const EditorController&, std::span<const ActorId>);
// A picture dropped on the maker's own box, import or copied prop goes on it; on what came with the level it hangs.
bool                              wears_dropped_picture(const EditorController&, ActorId);
// `part`: one of prop_material_slots; none: every part. Refused when none of them can show a picture.
Result<std::vector<PicturePlace>> picture_places(const EditorController&, std::span<const ActorId>, std::optional<u32> part);
// One undo step, and the objects are selected. `pictures`: one for each place.
Status                            put_picture(EditorController&, std::span<const ActorId>, std::span<const PicturePlace>,
                                              std::vector<EditorController::SlotImport> pictures, const std::string& label);
WornTargets                  targets_wearing(const EditorController&, u64 worn, codecs::EditScope);
std::optional<ResourceId>    import_mesh_of(const EditorController&, ActorId prop);   // the mesh form's `mesh` for an imported prop
Status                       rename_material(EditorController&, ResourceId, std::string label);
Status                       delete_material(EditorController&, ResourceId);   // MAT.CUSTOM.IN_USE when users > 0
Status                       delete_unused_materials(EditorController&);       // the MAT.CUSTOM.UNUSED fix
std::vector<MaterialSummary> project_materials(const EditorController&);       // custom materials only
std::size_t                  project_material_count(const EditorController&);  // of those; reads no game file
// "Copy of Wall A 3" -> "Wall A 2": the name with the first number that is in none of `taken`.
std::string                  numbered_material_name(std::string name, std::span<const std::string> taken);
std::string                  free_material_name(const EditorController&, std::string name);   // `taken`: the map's own materials
std::vector<MaterialSummary> stock_material_catalog(const EditorController&, std::string_view query, std::size_t limit,
                                                    std::optional<MaterialPass> pass = {}, std::optional<u64> only = {});

// One undo entry, all or nothing, for several API calls (UI compound actions). Joins an open group.
// F11 v2.1 P2. material_graph, set_material, rebase_material, rename_material and project_materials also take a Document
// MaterialBody (imported or converted). The socket material_graph gives a property of this label and handle, as
// MaterialBody::user_edited records it: its curated name, or SocketId{Param, handle}.
EditedSocket socket_id_of(std::string_view property_label, Symbol64 handle);
EditedSocket edited_socket_of(const Socket&);   // how user_edited records this socket
const Socket* find_socket(const MaterialGraph&, const EditedSocket&);   // null when the graph has no such socket
const Socket* find_socket(const MaterialGraph&, std::string_view name);   // a curated socket: "colour", "pass", ...
std::string   shown_socket(const EditedSocket&);   // on screen with no Socket at hand: the name, or the key's real name
std::string   map_text(const std::optional<SocketId>& bound);   // the agent's text for Socket::bound: "tex:", "map:" or "default"
inline bool g_mutant_body_colour_to_params = false;   // must-fail body_colour_to_params: a body's colour edit goes to params
inline bool g_mutant_faces_run_extra_row = false;      // must-fail: assign_import_faces grows the shaderset run by two rows
inline bool g_mutant_back_faces_same_winding = false;  // must-fail: add_back_faces keeps the front's winding
inline bool g_mutant_slot_format_refused = false;      // must-fail: a picture encoded for another slot refuses TEX.SLOT.FORMAT
inline bool g_mutant_converted_scope_refused = false;  // must-fail: a converted material's edit outside Everywhere refuses
// Faces of an imported model (§5.6, F8, F9): `part` is a submesh of the mesh's MeshBody, `triangles` index its
// triangles. One undo entry each; an empty or out-of-range set is E_ARGS and writes nothing.
Status assign_import_faces(EditorController&, ResourceId mesh, u32 part, std::span<const u32> triangles, ResourceId material);
Status assign_stock_faces(EditorController&, ActorId prop, SplitRequest faces, ResourceId material);   // split + assign
Status add_back_faces(EditorController&, ResourceId mesh, u32 part, std::span<const u32> triangles);
// Both sides (MT-05): back faces on every face of an imported model that draws the material. A material any model
// from the game also draws is unavailable, and `why` names that model.
struct BothSides {
    bool        available{};
    bool        on{};           // every front face has its back face
    u32         fronts{}, backs{};
    std::string why;            // set when unavailable
};
BothSides both_sides_of(const EditorController&, ResourceId material);
Status    set_both_sides(EditorController&, ResourceId material, bool on);   // one undo entry
inline bool g_mutant_both_sides_on_stock = false;     // must-fail mat-both-sides-stock: a game model's use is not read
inline bool g_mutant_both_sides_faces_left = false;   // must-fail mat-faces-left: off forgets the back faces but keeps them
// MT-09: a map texture as the map rows name it: the name the game's files give it, else "Texture from <level>".
std::string map_texture_name(const EditorController&, u64 texture);
// "2048 x 2048, BC7 sRGB, 5.3 MB" (the full chain) from the texture's resource; empty when the game files lack it.
std::string map_texture_facts(const EditorController&, u64 texture);
// ER-15: the one way to a material write. Inside the caller's open undo step, take_editable journals the mark a game
// asset's first edit owes; for a converted material still under the game's key it notes the own copy the first
// write owes (FWR-167 B2), and write_target takes that copy once the write is known to change something. Every
// material writer takes the EditableMaterial it hands back, so no route can write before it.
class EditableMaterial {
public:
    ResourceId    id() const noexcept { return id_; }   // the copy's once a write took it
    const Status& notice() const& noexcept { return notice_; }   // the game-asset notice a landed edit carries
    Status        notice() const&& { return notice_; }

private:
    friend Result<EditableMaterial> take_editable(EditorController&, ResourceId material, const std::string& label);
    friend Result<ResourceId> write_target(EditorController&, const EditableMaterial&);
    friend ResourceId current_target(const EditorController&, const EditableMaterial&);
    EditableMaterial(ResourceId id, Status notice, u64 copy_owed = 0, std::string label = {})
        : id_(id), notice_(std::move(notice)), copy_owed_(copy_owed), label_(std::move(label)) {}
    mutable ResourceId id_;
    Status             notice_;
    mutable u64        copy_owed_;   // the own copy's key while the first write is still to take it
    std::string        label_;
};
Result<EditableMaterial> take_editable(EditorController&, ResourceId material, const std::string& label);
// The write path: takes the own copy the material owes (once), and returns the id the caller's write lands on. Call
// it only after the write is known to change the material, so a no-op edit makes no copy.
Result<ResourceId> write_target(EditorController&, const EditableMaterial&);
// The id writes land on now: the own copy's once anything took it, else the material's.
ResourceId current_target(const EditorController&, const EditableMaterial&);
// ER-15: moves a converted material off the game's key to the map's own copy and re-points the game's props, inside
// the caller's open undo step. Returns the copy's id, or the material's own when it owes no copy.
Result<ResourceId> make_own_copy(EditorController&, ResourceId material, const std::string& label);
// The key the own copy of `material` gets from the plan make_own_copy uses; nullopt when it owes no copy.
std::optional<u64> own_copy_key(const EditorController&, ResourceId material);
// FWR-165/167/170: the game material a converted material stands for: still under the game's key, or a copy whose
// derived_from mark names that key and that is drawn only on game rows (the game's own models through their model
// copies, or the game row's family on static rows). A slot-approx body, drawn with the import's own row, and a
// material nothing draws, give nullopt.
std::optional<u64> game_material_of(const EditorController&, u64 material);
// FWR-170: a converted material marked as a game material's copy that no static row and no game model draws. It is
// refused where game_material_of refuses, with undrawn_copy_refusal's sentence.
bool undrawn_game_copy(const EditorController&, u64 material);
std::string undrawn_copy_refusal(const EditorController&, u64 material);
// The one MaterialBody write: it takes only a material take_editable handed back, so none lands under the game's key.
Status write_material_body(EditorController&, const EditableMaterial&, model::MaterialBody next, const std::string& label);
// A whole-body rewrite of one material as its own undo step: take_editable, then the write, both undone on refusal.
Status write_material_route(EditorController&, ResourceId material, model::MaterialBody next, const std::string& label);
// ER-15: must-fail mat-stock-key-published: an edit of a converted material keeps the game's key.
inline bool g_mutant_converted_stock_key = false;
inline bool g_mutant_map_row_hex = false;   // must-fail mat-hex-name: an unnamed map texture is shown by its key
// The same, for triangles as the viewport numbers them (ModelFaces::row_triangle): an imported model draws its one
// mesh row with one draw per submesh, in order, so a row triangle is the body's triangle and its part is the submesh
// whose index range holds it. One undo entry over every part the faces touch.
struct PartFaces { u32 part{}; std::vector<u32> triangles; };
Result<std::vector<PartFaces>> import_parts_of(const EditorController&, ResourceId mesh, std::span<const u32> row_triangles);
Status assign_import_row_faces(EditorController&, ResourceId mesh, std::span<const u32> row_triangles, ResourceId material);
Status add_back_row_faces(EditorController&, ResourceId mesh, std::span<const u32> row_triangles);
inline bool g_mutant_row_faces_absolute = false;   // must-fail: a row triangle is taken as its part's own index
// Effective values where the shader combines the slider with the surface map (U-3): metal = saturate(map.R + Metal),
// roughness = max(Roughness x map.G, 0.001). `known` is false when the map cannot be read.
struct EffectiveValue { f32 shown{}, effective{}, map_mean{}; bool known{}; };
EffectiveValue effective_roughness(const EditorController&, const MaterialGraph&);
EffectiveValue effective_metal(const EditorController&, const MaterialGraph&);

class MaterialAction {
public:
    MaterialAction(EditorController&, std::string label);
    void commit();
    ~MaterialAction();   // rolls back unless committed
private:
    std::optional<BatchScope> scope_;
};
}  // namespace echo::ui
