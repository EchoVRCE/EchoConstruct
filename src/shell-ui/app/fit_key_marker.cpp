#include "fit_key_marker.hpp"

#include <cstddef>

#include <echo/bakes/bake_types.hpp>
#include <echo/bakes/light_fit.hpp>
#include <fit_code.hpp>

namespace echo::shell {
namespace {

constexpr std::string_view kTag = "ECHOFITKEY1 scheme=";
constexpr std::string_view kMethodField = " fit_method=";
constexpr std::string_view kBakerField = " baker=";
constexpr std::string_view kCodeField = " fit_code=";
constexpr std::string_view kFitCodeText{bakes::kFitCode, sizeof(bakes::kFitCode) - 1};

constexpr std::size_t decimal_digits(u32 v) {
    std::size_t n = 1;
    while (v >= 10) {
        v /= 10;
        ++n;
    }
    return n;
}

constexpr std::size_t kFitKeyMarkerLength = kTag.size() + bakes::kFitKeyScheme.size() + kMethodField.size() +
                                            decimal_digits(bakes::kLightFitMethodVersion) + kBakerField.size() +
                                            decimal_digits(bakes::kBakerVersion) + kCodeField.size() + kFitCodeText.size() + 1;

}  // namespace

struct FitKeyMarker {
    char text[kFitKeyMarkerLength + 1];
};

namespace {

constexpr FitKeyMarker make_fit_key_marker() {
    FitKeyMarker marker{};
    std::size_t at = 0;
    const auto put = [&](std::string_view s) {
        for (const char c : s) marker.text[at++] = c;
    };
    const auto put_decimal = [&](u32 v) {
        const std::size_t digits = decimal_digits(v);
        for (std::size_t i = digits; i-- > 0; v /= 10) marker.text[at + i] = static_cast<char>('0' + v % 10);
        at += digits;
    };
    put(kTag);
    put(bakes::kFitKeyScheme);
    put(kMethodField);
    put_decimal(bakes::kLightFitMethodVersion);
    put(kBakerField);
    put_decimal(bakes::kBakerVersion);
    put(kCodeField);
    put(kFitCodeText);
    put(";");
    return marker;
}

constexpr FitKeyMarker kFitKeyMarker = make_fit_key_marker();
static_assert(kFitKeyMarker.text[kFitKeyMarkerLength - 1] == ';' && kFitKeyMarker.text[kFitKeyMarkerLength] == '\0');
static_assert(kFitCodeText.size() == 64, "kFitCode is a SHA-256 in hex");

}  // namespace

}  // namespace echo::shell

// Constant-initialised, so the whole text is one array in .echofk; /INCLUDE keeps it under /OPT:REF.
#pragma section(".echofk", read)
extern "C" __declspec(allocate(".echofk")) const echo::shell::FitKeyMarker echo_fit_key_marker = echo::shell::kFitKeyMarker;
#pragma comment(linker, "/INCLUDE:echo_fit_key_marker")

namespace echo::shell {

std::string_view fit_key_marker() { return {echo_fit_key_marker.text, kFitKeyMarkerLength}; }

}  // namespace echo::shell
