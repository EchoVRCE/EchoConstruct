#include <echo/distribution/module.hpp>

#include <echo/foundation/module.hpp>
#include <echo/assembler/module.hpp>
#include <echo/platform/module.hpp>

namespace echo::modules {

const char* distribution() {
    (void)foundation();
    (void)assembler();
    (void)platform();
    return "distribution";
}

}  // namespace echo::modules
