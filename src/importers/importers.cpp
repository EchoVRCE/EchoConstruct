#include <echo/importers/module.hpp>

#include <echo/foundation/module.hpp>
#include <echo/document-model/module.hpp>
#include <echo/codecs/module.hpp>
#include <echo/scripting/module.hpp>
#include <echo/persistence/module.hpp>

namespace echo::modules {

const char* importers() {
    (void)foundation();
    (void)document_model();
    (void)codecs();
    (void)scripting();
    (void)persistence();
    return "importers";
}

}  // namespace echo::modules
