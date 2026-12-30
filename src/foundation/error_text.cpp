#include <echo/foundation/error_text.hpp>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <echo/foundation/work_counters.hpp>

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <mutex>
#include <optional>
#include <string_view>
#include <vector>

namespace echo::foundation {
namespace {

struct NamedError {
    HRESULT          code;
    std::string_view text;
};

// Windows has text for these codes too, but it is advice for developers ("Enable the D3D debug layer..."), so the
// user reads these words instead.
constexpr NamedError kGraphicsErrors[] = {
    {DXGI_ERROR_DEVICE_REMOVED, "The graphics device was removed (a driver update, a driver crash or a GPU fault)"},
    {DXGI_ERROR_DEVICE_HUNG, "The graphics device stopped responding to the commands it was sent"},
    {DXGI_ERROR_DEVICE_RESET, "The graphics device was reset by a badly formed command"},
    {DXGI_ERROR_DRIVER_INTERNAL_ERROR, "The graphics driver hit an internal error"},
    {DXGI_ERROR_INVALID_CALL, "The graphics call was not valid"},
    {DXGI_ERROR_UNSUPPORTED, "The graphics device or driver does not support this"},
    {DXGI_ERROR_NOT_FOUND, "The graphics adapter or output was not found"},
    {DXGI_ERROR_MORE_DATA, "The buffer was too small for the graphics data"},
    {DXGI_ERROR_WAS_STILL_DRAWING, "The GPU was still busy with the resource"},
    {DXGI_ERROR_NOT_CURRENTLY_AVAILABLE, "The graphics resource is not available right now"},
    {DXGI_ERROR_ACCESS_LOST, "Access to the display output was lost (another program took it, or the display changed)"},
    {DXGI_ERROR_ACCESS_DENIED, "Access to the graphics resource was denied"},
    {DXGI_ERROR_NAME_ALREADY_EXISTS, "A graphics resource with that name already exists"},
    {DXGI_ERROR_SDK_COMPONENT_MISSING, "A DirectX component this needs is not installed"},
    {DXGI_ERROR_WAIT_TIMEOUT, "The graphics wait timed out"},
    {DXGI_ERROR_SESSION_DISCONNECTED, "The remote desktop session was disconnected"},
    {DXGI_ERROR_REMOTE_CLIENT_DISCONNECTED, "The remote desktop client disconnected"},
    {DXGI_ERROR_NONEXCLUSIVE, "Another program is using the display output in exclusive mode"},
    {DXGI_ERROR_FRAME_STATISTICS_DISJOINT, "The display's frame timing changed between two reads"},
    {DXGI_ERROR_GRAPHICS_VIDPN_SOURCE_IN_USE, "Another program owns the display output"},
    {DXGI_ERROR_CANNOT_PROTECT_CONTENT, "The display cannot protect this content"},
    {DXGI_ERROR_REMOTE_OUTOFMEMORY, "The remote graphics device ran out of memory"},
    {DXGI_ERROR_MODE_CHANGE_IN_PROGRESS, "The display mode was changing"},
    {DXGI_ERROR_CACHE_CORRUPT, "The graphics shader cache is corrupt"},
    {DXGI_ERROR_CACHE_FULL, "The graphics shader cache is full"},
    {DXGI_ERROR_CACHE_HASH_COLLISION, "Two entries in the graphics shader cache collided"},
    {DXGI_ERROR_ALREADY_EXISTS, "The graphics object already exists"},
    {D3D12_ERROR_ADAPTER_NOT_FOUND, "The graphics adapter this was made on is no longer present"},
    {D3D12_ERROR_DRIVER_VERSION_MISMATCH, "The graphics driver changed since this was made"},
    {WINCODEC_ERR_WRONGSTATE, "The image codec was used in the wrong order"},
    {WINCODEC_ERR_VALUEOUTOFRANGE, "An image value is out of range"},
    {WINCODEC_ERR_UNKNOWNIMAGEFORMAT, "The image format is not recognised"},
    {WINCODEC_ERR_UNSUPPORTEDVERSION, "This version of the image format is not supported"},
    {WINCODEC_ERR_NOTINITIALIZED, "The image codec was not set up"},
    {WINCODEC_ERR_ALREADYLOCKED, "The image is already locked"},
    {WINCODEC_ERR_PROPERTYNOTFOUND, "The image property was not found"},
    {WINCODEC_ERR_PROPERTYNOTSUPPORTED, "The image property is not supported"},
    {WINCODEC_ERR_PROPERTYSIZE, "The image property has the wrong size"},
    {WINCODEC_ERR_CODECPRESENT, "An image codec is already registered"},
    {WINCODEC_ERR_CODECNOTHUMBNAIL, "The image has no thumbnail"},
    {WINCODEC_ERR_PALETTEUNAVAILABLE, "The image has no palette"},
    {WINCODEC_ERR_CODECTOOMANYSCANLINES, "The image codec was given too many rows"},
    {WINCODEC_ERR_INTERNALERROR, "The image codec hit an internal error"},
    {WINCODEC_ERR_SOURCERECTDOESNOTMATCHDIMENSIONS, "The image region does not match the image size"},
    {WINCODEC_ERR_COMPONENTNOTFOUND, "No installed image codec handles this file"},
    {WINCODEC_ERR_IMAGESIZEOUTOFRANGE, "The image is too large"},
    {WINCODEC_ERR_TOOMUCHMETADATA, "The image holds too much metadata"},
    {WINCODEC_ERR_BADIMAGE, "The image data is damaged"},
    {WINCODEC_ERR_BADHEADER, "The image header is damaged"},
    {WINCODEC_ERR_FRAMEMISSING, "The image frame is missing"},
    {WINCODEC_ERR_BADMETADATAHEADER, "The image metadata header is damaged"},
    {WINCODEC_ERR_BADSTREAMDATA, "The image file data is damaged"},
    {WINCODEC_ERR_STREAMWRITE, "The image could not be written"},
    {WINCODEC_ERR_STREAMREAD, "The image could not be read"},
    {WINCODEC_ERR_STREAMNOTAVAILABLE, "The image file is not available"},
    {WINCODEC_ERR_UNSUPPORTEDPIXELFORMAT, "The image's pixel format is not supported"},
    {WINCODEC_ERR_UNSUPPORTEDOPERATION, "The image codec does not support this"},
    {WINCODEC_ERR_INVALIDREGISTRATION, "An image codec is registered wrongly"},
    {WINCODEC_ERR_COMPONENTINITIALIZEFAILURE, "An image codec failed to start"},
    {WINCODEC_ERR_INSUFFICIENTBUFFER, "The buffer was too small for the image"},
    {WINCODEC_ERR_DUPLICATEMETADATAPRESENT, "The image holds the same metadata twice"},
    {WINCODEC_ERR_PROPERTYUNEXPECTEDTYPE, "An image property has an unexpected type"},
    {WINCODEC_ERR_UNEXPECTEDSIZE, "The image data has an unexpected size"},
    {WINCODEC_ERR_INVALIDQUERYREQUEST, "The image metadata query is not valid"},
    {WINCODEC_ERR_UNEXPECTEDMETADATATYPE, "The image metadata has an unexpected type"},
    {WINCODEC_ERR_REQUESTONLYVALIDATMETADATAROOT, "That image metadata can only be read at the root"},
    {WINCODEC_ERR_INVALIDQUERYCHARACTER, "The image metadata query holds a character that is not allowed"},
    {WINCODEC_ERR_WIN32ERROR, "The image codec hit a Windows error"},
    {WINCODEC_ERR_INVALIDPROGRESSIVELEVEL, "The image's progressive level is not valid"},
};

std::string utf8(std::wstring_view text) {
    if (text.empty()) return {};
    const int wide_length = static_cast<int>(text.size());
    const int length = WideCharToMultiByte(CP_UTF8, 0, text.data(), wide_length, nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<std::size_t>(length > 0 ? length : 0), '\0');
    if (length > 0) WideCharToMultiByte(CP_UTF8, 0, text.data(), wide_length, out.data(), length, nullptr, nullptr);
    return out;
}

// FORMAT_MESSAGE_IGNORE_INSERTS leaves "%1" where the caller's argument would go ("%1 is not a valid Win32
// application"): the user reads "it" there, and each escape reads as the character it stands for.
std::string without_inserts(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] != '%') {
            out += text[i];
            continue;
        }
        if (i + 1 == text.size()) break;
        const char next = text[++i];
        if (next == '0') break;
        if (next >= '1' && next <= '9') {
            while (i + 1 < text.size() && text[i + 1] >= '0' && text[i + 1] <= '9') ++i;
            if (i + 1 < text.size() && text[i + 1] == '!') {
                const std::size_t close = text.find('!', i + 2);
                if (close != std::string_view::npos) i = close;
            }
            out += "it";
        } else if (next == 'n' || next == 'r' || next == 't') {
            if (!out.empty() && out.back() != ' ') out += ' ';
        } else {
            out += next;   // "%%", "%.", "%!" and "% " stand for the character itself
        }
    }
    return out;
}

std::string system_message(DWORD code) {
    wchar_t* buffer = nullptr;
    const DWORD length = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                                            FORMAT_MESSAGE_IGNORE_INSERTS | FORMAT_MESSAGE_MAX_WIDTH_MASK,
                                        nullptr, code, 0, reinterpret_cast<wchar_t*>(&buffer), 0, nullptr);
    std::string text = buffer != nullptr ? utf8(std::wstring_view(buffer, length)) : std::string();
    LocalFree(buffer);
    if (!perf::mutant("ux2c1-keep-inserts")) text = without_inserts(text);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\r' || text.back() == '\n' || text.back() == '.'))
        text.pop_back();
    return text;
}

const std::string& success_text() {
    static const std::string text = system_message(ERROR_SUCCESS);
    return text;
}

// No words for a success code, nor for a code whose system text is the success text: a failure must never read
// "The operation completed successfully" (FWR-86).
std::optional<std::string> words(HRESULT hr) {
    const bool guarded = !perf::mutant("ux2c1-success-words");
    if (guarded && SUCCEEDED(hr)) return std::nullopt;
    if (!perf::mutant("ux2c1-no-error-table")) {
        for (const NamedError& named : kGraphicsErrors)
            if (named.code == hr) return std::string(named.text);
    }
    std::string text = system_message(static_cast<DWORD>(hr));
    if (text.empty() && HRESULT_FACILITY(hr) == FACILITY_WIN32) text = system_message(HRESULT_CODE(hr));
    if (text.empty() || (guarded && text == success_text())) return std::nullopt;
    return text;
}

// The cause as it reads after "failed: ": a leading capitalised word is lowered ("The", "A"), an acronym is not.
std::optional<std::string> cause(HRESULT hr) {
    std::optional<std::string> text = perf::mutant("ux2c1-renderer-hr-number")
                                          ? std::optional<std::string>(std::to_string(static_cast<unsigned long>(hr)))
                                          : words(hr);
    if (text && text->size() >= 2 && !perf::mutant("ux2c1-capital-cause")) {
        const char first = (*text)[0];
        const char second = (*text)[1];
        if (first >= 'A' && first <= 'Z' && ((second >= 'a' && second <= 'z') || second == ' '))
            (*text)[0] = static_cast<char>(first - 'A' + 'a');
    }
    return text;
}

constexpr std::string_view kCodeLabel = ": error code 0x";

struct NotedCodes {
    std::mutex              mutex;
    std::deque<std::string> lines;
    std::uint64_t           total{};
};

NotedCodes& noted() {
    static NotedCodes codes;
    return codes;
}

}  // namespace

std::string error_text(HRESULT hr) { return words(hr).value_or("Unknown error"); }

std::string failure_text(std::string_view kind, HRESULT hr) { return with_cause(std::string(kind) + " failed", kind, hr); }

std::string with_cause(std::string_view sentence, std::string_view context, HRESULT hr) {
    note_error_code(context, hr);
    std::string text(sentence);
    if (const std::optional<std::string> why = cause(hr)) text += ": " + *why;
    return text;
}

std::string cause_text(std::string_view context, HRESULT hr) {
    note_error_code(context, hr);
    return cause(hr).value_or("an unknown error");
}

void note_error_code(std::string_view context, HRESULT hr) {
    if (perf::mutant("ux2c1-code-dropped")) return;
    char code[16];
    std::snprintf(code, sizeof code, "%08lX", static_cast<unsigned long>(hr));
    std::string line = std::string(context) + std::string(kCodeLabel) + code;
    NotedCodes& codes = noted();
    const std::lock_guard lock(codes.mutex);
    if (codes.lines.size() == kErrorCodesKept) codes.lines.pop_front();
    codes.lines.push_back(std::move(line));
    ++codes.total;
}

std::vector<std::string> error_codes_after(std::uint64_t& cursor) {
    NotedCodes& codes = noted();
    const std::lock_guard lock(codes.mutex);
    const std::uint64_t first = codes.total - codes.lines.size();
    std::vector<std::string> out;
    for (std::uint64_t n = std::max(cursor, first); n < codes.total; ++n)
        out.push_back(codes.lines[static_cast<std::size_t>(n - first)]);
    cursor = codes.total;
    return out;
}

std::string worded_error_codes(std::string_view line) {
    if (perf::mutant("ux2c1-panel-code")) return std::string(line);
    std::string out;
    std::size_t done = 0;
    for (std::size_t label = line.find(kCodeLabel); label != std::string_view::npos; label = line.find(kCodeLabel, done)) {
        const char* digits = line.data() + label + kCodeLabel.size();
        const char* digits_end = line.data() + std::min(line.size(), label + kCodeLabel.size() + 8);
        unsigned long code = 0;
        const std::from_chars_result parsed = std::from_chars(digits, digits_end, code, 16);
        if (parsed.ec != std::errc{}) {
            out.append(line.substr(done, label + kCodeLabel.size() - done));
            done = label + kCodeLabel.size();
            continue;
        }
        out.append(line.substr(done, label - done));
        out += ": ";
        out += cause(static_cast<HRESULT>(code)).value_or("an unknown error");
        done = static_cast<std::size_t>(parsed.ptr - line.data());
    }
    out.append(line.substr(done));
    return out;
}

}  // namespace echo::foundation
