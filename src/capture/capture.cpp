#include <echo/capture/module.hpp>

#include <echo/foundation/module.hpp>

namespace echo::modules {

const char* capture() {
    (void)foundation();
    return "capture";
}

}  // namespace echo::modules
