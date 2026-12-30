#include <echo/renderer/module.hpp>

#include <echo/foundation/module.hpp>
#include <echo/document-model/module.hpp>
#include <echo/codecs/module.hpp>
#include <echo/bakes/module.hpp>
#include <echo/capture/module.hpp>

namespace echo::modules {

const char* renderer() {
    (void)foundation();
    (void)document_model();
    (void)codecs();
    (void)bakes();
    (void)capture();
    return "renderer";
}

}  // namespace echo::modules
