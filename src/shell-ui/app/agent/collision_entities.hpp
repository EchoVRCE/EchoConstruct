#pragma once
// The `collision` kind: the pieces the collision view lists and lets the user select (the invisible stock slabs, moved
// or not, and the boxes and panels placed), so `find`, `describe`, `set_fields` and `delete` reach the same ones.
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <echo/codecs/collision_slabs.hpp>
#include <echo/codecs/physics_resource.hpp>

#include "agent/op_registry.hpp"

namespace echo::agent {

struct Piece {
    u64                   key{};
    codecs::SmoothingKind kind{codecs::SmoothingKind::Slab};
    bool                  edited{};
    Obb                   box;
    codecs::BodyFilter    filter;
    f32                   area{};
    std::string           name;
};
// The collision listing one find answers from: the pieces sorted by key, or why the build failed.
struct CollisionPieces {
    std::vector<Piece> pieces;
    std::string        error;
    bool               session_open = false;
    Json               bake_stale;
};

class Bridge;

// find's and describe's prefetch (OWNERFIX6 2.2), on the dispatch worker: polls the collision view until a build no
// older than this read has landed, waiting off the main thread, and lists its pieces. Null when `entry` cannot reach
// the collision kind.
Result<std::shared_ptr<const CollisionPieces>> prefetch_collision(Bridge&, const Json& entry);
// A find the worker answers alone: only the collision kind, and only fields the prefetched listing carries.
bool collision_only_find(const Json& args);

// "col:<n>", the handle find gives a collision piece; nullopt for any other handle.
std::optional<u64> collision_piece_key(std::string_view handle);
// delete's branch for collision pieces: nullopt when `ids` names none. Every piece goes in one undo step.
std::optional<Result<OpResult>> delete_collision_pieces(OpContext&, const Json& ids, bool confirmed);

// Must-fail switch for owner_fix6_tests: the kind lists only the pieces the Document already edited (the old reach).
inline bool g_mutant_collision_records_only = false;
// Must-fail switch for owner_fix6_tests: the kind keeps listing from a build made while the pieces were deleted.
inline bool g_mutant_collision_stale_listing = false;
// Mutant: find never hears why the collision listing failed (the old empty answer).
inline bool g_mutant_collision_no_listing_error = false;
// Must-fail switch for owner_fix6_tests: a piece's `near` reads the nearest row's own name (an "actor_<hex>" when unnamed).
inline bool g_mutant_collision_near_row_name = false;

}  // namespace echo::agent
