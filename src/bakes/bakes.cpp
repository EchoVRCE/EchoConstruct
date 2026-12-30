#include <echo/bakes/module.hpp>

#include <echo/foundation/module.hpp>
#include <echo/document-model/module.hpp>

namespace echo::modules {

const char* bakes() {
    (void)foundation();
    (void)document_model();
    return "bakes";
}

}  // namespace echo::modules
