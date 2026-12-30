// EVR-Runtime's licence asks that its whole text goes with every copy.
#include "evr_internal.hpp"

#include <algorithm>

namespace echo::evr::detail {

namespace {
#include "evr_licence_text.inc"

template <std::size_t N>
std::string text_of(const unsigned char (&bytes)[N]) { return {reinterpret_cast<const char*>(bytes), N}; }
}  // namespace

std::vector<LicenceFile> licences_missing_from(const Release& release) {
    std::vector<LicenceFile> missing{{"LICENSE", text_of(kLICENSE)}, {"NOTICE", text_of(kNOTICE)}};
    std::erase_if(missing, [&](const LicenceFile& licence) {
        return std::ranges::any_of(release.files, [&](const ReleaseFile& file) { return file.path == licence.name; });
    });
    return missing;
}

}  // namespace echo::evr::detail
