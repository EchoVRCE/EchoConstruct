#include <echo/document-model/module.hpp>

#include <echo/foundation/module.hpp>
#include <echo/spec-registry/module.hpp>

#include <echo_contracts.hpp>

#include <cstdint>
#include <type_traits>

namespace echo::modules {

// The frozen contract is consumed by the product build here, not only by design/contracts/check.ps1.
// The no-fork guarantee starts in the type system: the Document carries an opaque token, never a
// name, and no comparand can be built from a literal hash inside the export path.
static_assert(std::is_same_v<decltype(model::Document::identity), model::LevelIdentity>);
static_assert(!std::is_constructible_v<model::LevelToken, std::uint64_t>);
static_assert(!std::is_constructible_v<model::LevelToken, std::string_view>);

const char* document_model() {
    (void)foundation();
    (void)spec_registry();
    return "document-model";
}

}  // namespace echo::modules
