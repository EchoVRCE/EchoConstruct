#include "testmap.hpp"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <system_error>

#include "map_loader.hpp"

namespace echo::maploader::testmap {

namespace {
wchar_t ascii_lower(wchar_t c) { return c >= L'A' && c <= L'Z' ? static_cast<wchar_t>(c - L'A' + L'a') : c; }

bool parse_hex16(std::wstring_view digits, std::uint64_t& value) {
    value = 0;
    for (std::size_t i = 0; i < 16; ++i) {
        const wchar_t c = ascii_lower(digits[i]);
        const int digit = c >= L'0' && c <= L'9' ? c - L'0' : c >= L'a' && c <= L'f' ? c - L'a' + 10 : -1;
        if (digit < 0) return false;
        value = value << 4 | static_cast<std::uint64_t>(digit);
    }
    return true;
}
}  // namespace

std::vector<std::uint64_t> parse_text_watch(std::wstring_view spec) {
    std::vector<std::uint64_t> out;
    while (!spec.empty()) {
        const std::size_t comma = spec.find(L',');
        const std::wstring_view item = spec.substr(0, comma);
        spec = comma == std::wstring_view::npos ? std::wstring_view() : spec.substr(comma + 1);
        std::uint64_t element = 0;
        if (item.size() != 16 || out.size() == kMaxPresses || !parse_hex16(item, element) || element == 0) return {};
        for (const std::uint64_t seen : out) {
            if (seen == element) return {};
        }
        out.push_back(element);
    }
    return out;
}

std::optional<std::string> canvas_text(const std::uint8_t* canvas, std::uint64_t element) {
    std::uint32_t count = 0;
    std::memcpy(&count, canvas + kCanvasRowCountOff, sizeof count);
    if (count == ~0u || count > kCanvasMaxRows) return std::nullopt;
    const std::uint8_t* rows = nullptr;
    std::memcpy(&rows, canvas + kCanvasRowsOff, sizeof rows);
    for (std::uint32_t i = 0; rows != nullptr && i < count; ++i) {
        const std::uint8_t* const row = rows + std::size_t{i} * kCanvasRowBytes;
        std::uint64_t name = 0;
        std::uint32_t kind = 0, slot = 0, capacity = 0;
        std::memcpy(&name, row, sizeof name);
        std::memcpy(&kind, row + kCanvasRowKindOff, sizeof kind);
        if (name != element || kind != kCanvasTextKind) continue;
        std::memcpy(&slot, row + kCanvasRowSlotOff, sizeof slot);
        std::memcpy(&capacity, row + kCanvasRowCapacityOff, sizeof capacity);
        const std::uint8_t* offsets = nullptr;
        const char*         bytes = nullptr;
        std::memcpy(&offsets, canvas + kCanvasPoolOff, sizeof offsets);
        std::memcpy(&bytes, canvas + kCanvasPoolOff + kCanvasPoolBytesOff, sizeof bytes);
        if (offsets == nullptr || bytes == nullptr) return std::nullopt;
        std::uint32_t offset = 0;
        std::memcpy(&offset, offsets + std::size_t{slot} * sizeof offset, sizeof offset);
        const char* const text = bytes + offset;
        std::size_t       length = 0;
        while (length < capacity && text[length] != '\0') ++length;
        return std::string(text, length);
    }
    return std::nullopt;
}

std::vector<PressRequest> parse_presses(std::wstring_view spec) {
    std::vector<PressRequest> out;
    while (!spec.empty()) {
        const std::size_t comma = spec.find(L',');
        const std::wstring_view item = spec.substr(0, comma);
        spec = comma == std::wstring_view::npos ? std::wstring_view() : spec.substr(comma + 1);
        const std::size_t at = item.find(L'@');
        if (at != 16 || item.size() < 18 || item.size() > 22 || out.size() == kMaxPresses) return {};
        PressRequest r;
        if (!parse_hex16(item, r.element)) return {};
        std::uint32_t seconds = 0;
        for (const wchar_t c : item.substr(17)) {
            if (c < L'0' || c > L'9') return {};
            seconds = seconds * 10 + static_cast<std::uint32_t>(c - L'0');
        }
        r.delay_ms = seconds * 1000;
        if (r.element == 0) return {};
        for (const PressRequest& seen : out) {
            if (seen == r) return {};
        }
        out.push_back(r);
    }
    return out;
}

}  // namespace echo::maploader::testmap
