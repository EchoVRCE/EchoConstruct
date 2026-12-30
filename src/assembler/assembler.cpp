#include <echo/assembler/module.hpp>

#include <echo/foundation/module.hpp>
#include <echo/document-model/module.hpp>
#include <echo/codecs/module.hpp>
#include <echo/bakes/module.hpp>
#include <echo/scripting/module.hpp>
#include <echo/platform/module.hpp>

namespace echo::modules {

const char* assembler() {
    (void)foundation();
    (void)document_model();
    (void)codecs();
    (void)bakes();
    (void)scripting();
    (void)platform();
    return "assembler";
}

}  // namespace echo::modules
