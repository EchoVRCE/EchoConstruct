#include <echo/persistence/module.hpp>

#include <echo/foundation/module.hpp>
#include <echo/document-model/module.hpp>
#include <echo/codecs/module.hpp>

namespace echo::modules {

const char* persistence() {
    (void)foundation();
    (void)document_model();
    (void)codecs();
    return "persistence";
}

}  // namespace echo::modules
