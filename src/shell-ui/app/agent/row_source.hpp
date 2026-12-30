#pragma once
// The editor's RowSource: rows from the document plus the viewport's LiveScene bounds (MCP_DESIGN 9.1). Main thread
// only, and the LiveScene must already hold the deltas being published (apply them to the renderer first).
#include <atomic>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "agent/scene_index.hpp"

namespace echo::model {
struct Actor;
struct Document;
struct SceneLight;
}
namespace echo::render {
class LiveScene;
}
namespace echo::ui {
class EditorController;
class NameTable;
}

namespace echo::agent {

// a:<n> and l:<n> handles, derived from the identity an object keeps across save/reopen, undo/redo of a delete and
// editor sessions (FWR-98): n is an object's nodeid, or a light's persisted LightId, mixed with the open level's hash,
// so a handle kept from another session names the same object, and one from another level (stock-derived levels share
// nodeids) names none. Both kinds come from this one table (FWR-96).
enum class HandleKind : u8 { Actor, Light };

class HandleTable {
public:
    void               set_level(const std::string& level);   // the open level's identity; "" when none is open
    std::string        handle(u64 key, HandleKind kind = HandleKind::Actor);
    std::optional<u64> key_of(std::string_view handle, HandleKind kind = HandleKind::Actor) const;   // nullopt: not that kind's handle

private:
    struct SessionNumbers {
        std::unordered_map<u64, u32> numbers;
        std::vector<u64>             keys;
    };
    u64 salt() const noexcept;
    std::atomic<u64> level_hash_{};
    // The must-fail arm of the reload tests (ux2c3-session-handles): numbered by first exposure in this session.
    mutable std::mutex mutex_;
    SessionNumbers     session_[2];
};

HandleTable& editor_handles();   // the editor-wide table

// The handle grammar (each kind's prefix, the separator, the number) is known only to row_source.cpp (FWR-109):
// every other file builds or reads a handle through these, and tools/check_ui_hex.py --handles fails one that doesn't.
// The kind a handle's prefix names; nullopt for any other id.
std::optional<HandleKind> handle_kind(std::string_view handle);
// True when handle is a kind's prefix and then a number: the shape of every handle, issued or not.
bool                      is_handle(std::string_view handle) noexcept;
// The handle text of a raw number, with no level salt: for a test that needs a handle no object or light has.
std::string               spelled_handle(HandleKind, u64 number);

// l:<n>: the editor table's Light handle for the light's persisted id.
std::string            light_handle(LightId);
std::optional<LightId> light_of_handle(std::string_view handle);   // nullopt: not an l: handle of the open level
// The name the outliner and inspector show for the light. One with no name reads "unnamed <kind> light #<n>",
// n being its persisted id (FWR-101); its handle's number is that id mixed with the level, not n.
std::string light_shown_name(const model::SceneLight&);

// The must-fail arm of the handle-stability test: key handles by ActorId, which changes on every reopen.
inline bool g_mutant_handles_by_actorid = false;
// The must-fail arm of the level-scope test: resolve a handle issued in another level.
inline bool g_mutant_handles_any_level = false;
u64                    handle_key(const model::Actor&);
std::string            handle_of(const model::Actor&);
// The same table's handle for the object `id` names; nullopt when no object has it. O(actors).
std::optional<std::string> handle_of_id(const model::Document&, ActorId id);
std::optional<ActorId> actor_of_handle(const model::Document&, std::string_view handle);   // O(actors)
// Handles naming no object in the document are skipped. O(actors + handles).
std::vector<ActorId>   actors_of_handles(const model::Document&, std::span<const std::string> handles);

// Material slots come from `controller` (EditorController::prop_material_slots, the material API's read model);
// without one, rows carry none.
class DocumentRowSource final : public RowSource {
public:
    DocumentRowSource(const model::Document& doc, const render::LiveScene* live, HandleTable& handles, DocVer ver,
                      const ui::EditorController* controller = nullptr, const ui::NameTable* names = nullptr);
    std::optional<ActorRow>              row_of(ActorId) const override;
    std::vector<std::optional<ActorRow>> rows_of(std::span<const ActorId>) const override;
    std::optional<ActorRow>              moved_row_of(ActorId) const override;
    std::vector<ActorRow>                all_rows() const override;
    std::optional<std::vector<ActorId>>  actors_drawing(ResourceId) const override;
    bool                                 names_material(ResourceId) const override;
    std::vector<MaterialNote>            materials() const override;
    DocVer                               ver() const override { return ver_; }
    std::size_t                          rows_read() const noexcept { return rows_read_; }   // rows built so far
private:
    std::vector<std::optional<ActorRow>> read_rows(std::span<const model::Actor* const>, bool with_slots) const;
    const model::Document&      doc_;
    const render::LiveScene*    live_;
    HandleTable&                handles_;
    DocVer                      ver_;
    const ui::EditorController* controller_;
    const ui::NameTable*        names_;   // labels stock actors, which store no name: the controller's session's by default
    mutable std::optional<std::unordered_map<u64, std::vector<ActorId>>> drawers_;   // model key -> actors drawing it
    mutable std::size_t                                                  rows_read_{};
};

}  // namespace echo::agent
