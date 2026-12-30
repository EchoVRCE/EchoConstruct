#include "ui_recorder.hpp"

#include <cstring>

#ifdef IMGUI_ENABLE_TEST_ENGINE
#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_test_hooks.h>
#endif

namespace echo::shell::ui_recorder {
namespace {

bool is_icon_glyph(const unsigned char* p) {
    // Lucide glyphs sit in the private use area U+E000..U+F8FF: EE 80 80 .. EF A3 BF in UTF-8.
    return (p[0] == 0xEE && p[1] >= 0x80 && p[2] >= 0x80) || (p[0] == 0xEF && p[1] >= 0x80 && p[1] <= 0xA3 && p[2] >= 0x80);
}

bool is_space(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; }

}  // namespace

bool normalise(const char* label, char* out, std::size_t out_size) {
    if (out_size == 0) return false;
    const char* begin = label != nullptr ? label : "";
    while (std::strlen(begin) >= 3 && is_icon_glyph(reinterpret_cast<const unsigned char*>(begin))) begin += 3;
    const char* end = begin + std::strlen(begin);
    if (!(begin[0] == '#' && begin[1] == '#'))
        if (const char* hashes = std::strstr(begin, "##")) end = hashes;
    while (begin < end && is_space(*begin)) ++begin;
    while (end > begin && is_space(end[-1])) --end;
    std::size_t n = 0;
    for (const char* p = begin; p < end; ++p) {
        const bool digit = *p >= '0' && *p <= '9';
        if (digit && p > begin && p[-1] >= '0' && p[-1] <= '9') continue;
        if (n + 1 >= out_size) {
            out[n] = '\0';
            return false;
        }
        out[n++] = digit ? '#' : *p;
    }
    out[n] = '\0';
    return true;
}

#ifdef IMGUI_ENABLE_TEST_ENGINE

namespace {

struct Capture {
    Item        items[kMaxItems];
    char        pool[kPoolBytes];
    std::size_t pool_used = 0;
    int         kept = 0;
    int         seen = 0;
    bool        pool_full = false;
    ImGuiID     last_window = 0;
    const char* last_window_name = nullptr;
};

Capture g_capture;

// Copies `text` normalised into the pool; nullptr once the pool is full.
const char* pooled(const char* text) {
    char* const       at = g_capture.pool + g_capture.pool_used;
    const std::size_t room = kPoolBytes - g_capture.pool_used;
    if (g_capture.pool_full || !normalise(text, at, room)) {
        g_capture.pool_full = true;
        return nullptr;
    }
    g_capture.pool_used += std::strlen(at) + 1;
    return at;
}

void record_item_info(ImGuiContext* ctx, ImGuiID id, const char* label, int) {
    ImGuiWindow* window = ctx->CurrentWindow;
    if (window == nullptr || id == window->ID) return;   // Begin() reports the window itself as an item
    ++g_capture.seen;
    if (g_capture.kept >= kMaxItems) return;
    ImGuiWindow* root = window->RootWindow != nullptr ? window->RootWindow : window;
    if (root->ID != g_capture.last_window || g_capture.last_window_name == nullptr) {
        g_capture.last_window_name = pooled(root->Name);
        g_capture.last_window = root->ID;
    }
    const char* text = pooled(label);
    if (g_capture.last_window_name == nullptr || text == nullptr) return;
    g_capture.items[g_capture.kept++] = Item{g_capture.last_window_name, text, id};
}

}  // namespace

bool built() { return true; }

void start(bool install_hooks) {
    g_capture.pool_used = 0;
    g_capture.kept = g_capture.seen = 0;
    g_capture.pool_full = false;
    g_capture.last_window = 0;
    g_capture.last_window_name = nullptr;
    static constexpr ImGuiTestHookTable kRecord{nullptr, record_item_info, nullptr, nullptr};
    ImGuiTestHooks_Install(install_hooks ? &kRecord : nullptr);
    ImGui::GetCurrentContext()->TestEngineHookItems = true;
}

void stop() {
    ImGui::GetCurrentContext()->TestEngineHookItems = false;
    ImGuiTestHooks_Install(nullptr);
}

int         count() { return g_capture.kept; }
int         attempted() { return g_capture.seen; }
bool        pool_full() { return g_capture.pool_full; }
const Item& item(int index) { return g_capture.items[index]; }

#else

bool built() { return false; }
void start(bool) {}
void stop() {}
int  count() { return 0; }
int  attempted() { return 0; }
bool pool_full() { return false; }
const Item& item(int) {
    static const Item kNone{"", "", 0};
    return kNone;
}

#endif

}  // namespace echo::shell::ui_recorder
