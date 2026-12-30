#pragma once

// The lighting-fit key this EchoConstruct.exe was built with, as one marker in its own .echofk section, so
// tools/check_fit_marker.ps1 can read it from the exe (LIGHTING-FIT-SHIP 4.1):
// "ECHOFITKEY1 scheme=light-fit-law/1 fit_method=<n> baker=<n> fit_code=<64 hex>;"

#include <string_view>

namespace echo::shell {

std::string_view fit_key_marker();

}  // namespace echo::shell
