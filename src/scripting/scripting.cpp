#include <echo/scripting/module.hpp>

#include <echo/foundation/module.hpp>
#include <echo/spec-registry/module.hpp>
#include <echo/document-model/module.hpp>
#include <echo/codecs/module.hpp>

namespace echo::modules {

const char* scripting() {
    (void)foundation();
    (void)spec_registry();
    (void)document_model();
    (void)codecs();
    return "scripting";
}

}  // namespace echo::modules
