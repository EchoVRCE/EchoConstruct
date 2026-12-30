#include <echo/spec-registry/module.hpp>

#include <echo/foundation/module.hpp>

namespace echo::modules {

const char* spec_registry() {
    (void)foundation();
    return "spec-registry";
}

}  // namespace echo::modules
