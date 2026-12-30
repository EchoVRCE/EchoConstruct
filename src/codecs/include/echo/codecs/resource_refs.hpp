#pragma once
// CDN E5 (CDN_DESIGN 10.3): who references a resource, and the plan for Duplicate asset. The planner sees only the
// document; the stock lookup and the map-owned name come in as callbacks, so codecs gains no distribution include
// (design/contracts/layers.txt, AUDIT3 finding 12).
#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <echo/document-model/duplicate_resource.hpp>

namespace echo::codecs {

inline constexpr std::string_view kDupNotFound  = "DUP.NOT_FOUND";
inline constexpr std::string_view kDupNotStock  = "DUP.NOT_STOCK";
inline constexpr std::string_view kDupKind      = "DUP.KIND";
inline constexpr std::string_view kDupReferrer  = "DUP.REFERRER";
inline constexpr std::string_view kDupChain     = "DUP.CHAIN";
inline constexpr std::string_view kDupNameTaken = "DUP.NAME_TAKEN";

inline constexpr std::size_t kDuplicateDepthMax = 4, kDuplicateRowsMax = 64;

enum class RefVia : u8 { Id, Name };
struct RefSite {
    ResourceId referrer{};
    RefVia     via{};   // Name: a key field in the body must be rewritten; Id: the author step moves the id
};
struct Refs {
    std::vector<RefSite>     sites;
    std::vector<std::string> unsupported;   // places that name the asset and cannot be re-pointed
};

// Every place in the document that names the resource `target`: by id in a resource body, by key (`target_name`)
// in a resource body, an opaque body's bytes or an object's field.
Refs find_refs(const model::Document&, ResourceId target, u64 target_name);
// The body kinds whose references plan_duplicate can rewrite.
bool supports_referrer(model::ResourceKind) noexcept;
// The kinds Duplicate asset copies: textures and materials, the census default order (CDN_DESIGN E5 step 0).
bool supports_duplicate(model::ResourceKind) noexcept;
// The engine type the resource's main record ships as, for the kinds Duplicate asset copies.
std::optional<u64> record_type_of(model::ResourceKind) noexcept;

struct DuplicateDeps {
    // The mark of a stock-keyed (kind, name), with kind and name left for the planner; nullopt for a map-owned one.
    std::function<Result<std::optional<model::DerivedMark>>(model::ResourceKind, u64 name)> stock_source;
    std::function<Result<u64>(u64 name)>                   map_owned_name;   // keys::override_alias(map, name)
    std::function<bool(model::ResourceKind, u64 name)>     name_taken;       // the game ships the name (kAliasCollision)
};

// Moves the document's stock-keyed (kind, name) row to its map-owned name, marked derived_from its stock source.
// Map-owned referrers are re-pointed; a stock-keyed referrer the document holds is duplicated the same way, up to
// kDuplicateDepthMax deep and kDuplicateRowsMax rows. Anything it cannot re-point refuses the whole plan.
Result<model::DuplicatePlan> plan_duplicate(const model::Document&, model::ResourceKind, u64 name, const DuplicateDeps&);

}  // namespace echo::codecs
