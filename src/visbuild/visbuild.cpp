#include <echo/visbuild/module.hpp>

#include <echo/codecs/module.hpp>
#include <echo/document-model/module.hpp>
#include <echo/foundation/module.hpp>
#include <echo/spec-registry/module.hpp>

namespace echo::modules {

const char* visbuild() {
    (void)foundation();
    (void)spec_registry();
    (void)document_model();
    (void)codecs();
    return "visbuild";
}

}  // namespace echo::modules
