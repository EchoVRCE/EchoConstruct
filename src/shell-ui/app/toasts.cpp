// Toasts (UI_DESIGN §6.5): a fixed ring of 8 slots drawn as one overlay at the bottom right. Success, Warning and
// Error log lines are mirrored; a repeat within 3 s counts on the existing toast. At most 4 show, errors stay until
// dismissed and the rest fade after 6 s. The ring never grows: a burst drops the oldest, and the log keeps everything.
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <iterator>
#include <string>

#include <imgui.h>
#include <imgui_internal.h>

#include "alloc_counter.hpp"
#include "feedback_probe.hpp"
#include "frame_hooks.hpp"
#include "panels.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"
#include "edit_gate.hpp"
#include "guide_panel.hpp"
#include "material_surface.hpp"
#include "shell.hpp"
#include "theme.hpp"
#include "tool_dock.hpp"
#include <ui/finding_text.hpp>
#include <ui/object_names.hpp>
#include <ui/shell_layout.hpp>
#include <ui/status_tone.hpp>

namespace echo::shell {
namespace {

constexpr int    kSlots = 8;
constexpr int    kMaxVisible = 4;
constexpr double kRepeatWindow = 3.0;
constexpr double kLifetime = 6.0;
constexpr double kFade = 0.5;

struct Toast {
    std::string text;   // assigned in place, so a slot's buffer is reused once it is large enough
    LogLevel    level{};
    bool        neutral{};   // a done, cancelled or nothing-to-do result: grey, never the error look
    double      shown_at{};
    int         count{};
    u64         seq{};
    bool        live{};
    ToastAction action;
    ImRect      action_rect, log_rect, dismiss_rect;
};

struct Ring {
    std::array<Toast, kSlots> slots;
    u64                       next_seq{1};
    double                    clock_offset{};
    bool                      no_dedupe{};
    int                       drawn{};
    float                     overlay_height{};
    bool                      counting{};
    std::uint64_t             allocations{};
};

Ring g_ring;

double now() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count() + g_ring.clock_offset;
}

kit::Tone tone_of(LogLevel level) {
    switch (level) {
        case LogLevel::Success: return kit::Tone::Ok;
        case LogLevel::Warning: return kit::Tone::Warn;
        case LogLevel::Error:   return kit::Tone::Error;
        case LogLevel::Info:    break;
    }
    return kit::Tone::Info;
}

bool expired(const Toast& t, double at) { return t.level != LogLevel::Error && at - t.shown_at >= kLifetime; }

Toast& free_or_oldest_slot() {
    Toast* oldest = &g_ring.slots[0];
    for (Toast& t : g_ring.slots) {
        if (!t.live) return t;
        if (t.seq < oldest->seq) oldest = &t;
    }
    return *oldest;
}

void push_toast(LogLevel level, std::string_view text, ToastAction action, bool neutral);

// message() and error_message() take a plain function, so the shown note's action waits here.
template <void (*Say)(Shell&, std::string_view, std::string_view, void (*)(Shell&))>
void say(Shell& s, std::string_view text, ToastAction action) {
    static std::function<void(Shell&)> on_button;
    if (action.label.empty() || !action.run) return Say(s, text, {}, nullptr);
    on_button = std::move(action.run);
    Say(s, text, action.label, [](Shell& shell) {
        const auto run = on_button;   // a copy: it may show the next message
        run(shell);
    });
}

// The new layout shows errors, which stay, and one message at a time at the top of the map.
void show(Shell& s, LogLevel level, std::string_view text, ToastAction action, bool neutral) {
    if (!new_layout()) return push_toast(level, text, std::move(action), neutral);
    if (level == LogLevel::Error && !neutral) say<error_message>(s, text, std::move(action));
    else say<message>(s, text, std::move(action));
}

}  // namespace

void toast(Shell& s, LogLevel level, std::string_view text, ToastAction action) { show(s, level, text, std::move(action), false); }

namespace {

void push_toast(LogLevel level, std::string_view text, ToastAction action, bool neutral) {
    const double at = now();
    if (!g_ring.no_dedupe) {
        for (Toast& t : g_ring.slots) {
            if (!t.live || t.level != level || t.text != text || at - t.shown_at > kRepeatWindow || expired(t, at)) continue;
            ++t.count;
            t.shown_at = at;
            if (!action.label.empty()) t.action = std::move(action);
            return;
        }
    }
    Toast& t = free_or_oldest_slot();
    t.text.assign(text);
    t.level = level;
    t.neutral = neutral;
    t.shown_at = at;
    t.count = 1;
    t.seq = g_ring.next_seq++;
    t.live = true;
    t.action = std::move(action);
    t.action_rect = t.log_rect = t.dismiss_rect = ImRect();
}

// What the maker or the game called the map, its objects, materials and scripts, and the game's levels; the longest first.
std::vector<std::string> given_names(Shell& s) {
    std::vector<std::string> names;
    for (const ui::StockLevelEntry& level : s.levels) names.insert(names.end(), {level.stem, level.name});
    if (s.session().is_open()) {
        names.insert(names.end(), {path_utf8(s.session().project_path().stem()), s.session().map_name(), s.session().settings().level_name});
        for (const model::Actor& actor : s.controller.document().actors)
            names.insert(names.end(), {ui::shown_object_name(actor), ui::engine_name(actor, s.session().names())});
        for (const ui::MaterialSummary& m : library_rows(s.controller)) names.insert(names.end(), {m.label, display_label(s.controller, m)});
        if (const auto scripts = s.session().graphs()) std::ranges::move(scripts->names(), std::back_inserter(names));
    }
    std::ranges::sort(names, std::greater{}, &std::string::size);
    return names;
}

}  // namespace

bool only_for_the_log(Shell& s, std::string_view text) {
    return ui::has_banned_problem_word(text) && ui::has_banned_problem_word(text, given_names(s));
}

void toast_from_log(Shell& s, LogLevel level, std::string_view text) {
    if (level == LogLevel::Info) return;
    ToastAction action;
    if (text.ends_with(ui_text("console.no_corpus"))) {
        action = {"Set it up", [](Shell& sh) { new_layout() ? open_window(sh, "maps", "new") : open_first_run(); }};
    }
    // A line written for the log, in words of the game's insides: the note says what failed and leads there.
    std::string plain;
    if (new_layout() && level != LogLevel::Success && only_for_the_log(s, text)) {
        const std::string_view what = text.substr(0, text.find(": "));   // "Export failed: ..."
        if (what.ends_with(" failed") && !only_for_the_log(s, what)) plain = std::string(what) + ". The exact reason is in the log.";
        else if (level == LogLevel::Error) plain = "The editor could not finish a step. The last line in the log says which one: copy it if you want to report it.";
        else plain = "The editor left something out or did it differently. The last line in the log says what.";
        text = plain;
        action = {"Open the log", [](Shell& sh) { open_tool(sh, "log"); }};
    }
    toast(s, level, text, std::move(action));
}

namespace {

struct Ending {
    std::string work;
    EndingNote  note;
};
std::vector<Ending> g_endings;

void draw_endings(Shell& s) {
    const ImRect map = tool_dock::map_rect();
    if (g_endings.empty() || dialog_is_open() || map.GetWidth() <= 0.f) return;   // a window in front hides them; they are there after it
    ImGui::SetNextWindowPos(ImVec2(map.Max.x - px(12), map.Max.y - px(12)), ImGuiCond_Always, ImVec2(1.f, 1.f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(12), px(10)));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, px(6));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, tok::bg_base);
    ImGui::PushStyleColor(ImGuiCol_Border, tok::border_open);
    const bool shown = kit::Begin(kit::label("##endings"), nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                                                                        ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoDocking |
                                                                        ImGuiWindowFlags_AlwaysAutoResize);
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(3);
    std::size_t                 clicked = g_endings.size();
    std::function<void(Shell&)> run;
    for (std::size_t i = 0; shown && i < g_endings.size(); ++i) {
        const EndingNote& note = g_endings[i].note;
        ImGui::PushID(g_endings[i].work.c_str());
        if (i != 0) ImGui::Separator();
        kit::StatusDot(note.failed ? kit::Tone::Error : kit::Tone::Ok);
        ImGui::SameLine();
        ImGui::PushTextWrapPos(std::clamp(map.GetWidth() - px(48), px(120), px(440)));
        kit::TextUnformatted(ui::shown_text(note.text));
        ImGui::PopTextWrapPos();
        for (const ToastAction* action : {&note.first, &note.second}) {
            if (action->label.empty()) continue;
            if (kit::Button(ui::shown_text(action->label), kit::Kind::Secondary, kit::Size::Sm)) {
                clicked = i;
                run = action->run;
            }
            ImGui::SameLine();
        }
        if (kit::Button("Close", kit::Kind::Secondary, kit::Size::Sm)) clicked = i;
        ImGui::PopID();
    }
    if (!ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup)) ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
    ImGui::End();
    if (clicked == g_endings.size()) return;
    g_endings.erase(g_endings.begin() + static_cast<std::ptrdiff_t>(clicked));
    if (run) run(s);
}

}  // namespace

void ending_note(Shell& s, std::string_view work, EndingNote note) {
    if (!new_layout()) return toast(s, note.failed ? LogLevel::Error : LogLevel::Success, note.text, std::move(note.first));
    std::erase_if(g_endings, [work](const Ending& e) { return e.work == work; });
    g_endings.push_back({std::string(work), std::move(note)});
}

void draw_toasts(Shell& s) {
    draw_endings(s);
    if (g_ring.counting) alloc_count_begin();
    const double at = now();
    std::array<Toast*, kSlots> shown{};
    int                        count = 0;
    for (Toast& t : g_ring.slots) {
        if (t.live && expired(t, at)) t.live = false;
        if (t.live) shown[count++] = &t;
    }
    std::sort(shown.begin(), shown.begin() + count, [](const Toast* a, const Toast* b) { return a->seq < b->seq; });
    Toast** first = shown.data() + std::max(0, count - kMaxVisible);
    Toast** last = shown.data() + count;
    g_ring.drawn = static_cast<int>(last - first);

    Toast* run = nullptr;
    if (first != last) {
        const ImGuiViewport* vp = ImGui::GetMainViewport();
        const float          width = std::min(px(460), vp->WorkSize.x - px(32));
        ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x - px(16), vp->WorkPos.y + vp->WorkSize.y - px(16)),
                                ImGuiCond_Always, ImVec2(1.f, 1.f));
        // Sized from last frame's measured card contents, not auto-fit: an auto-fit parent sizes itself from the
        // banner children's previous sizes, so a new toast stayed clipped and moved for two frames.
        ImGui::SetNextWindowSize(ImVec2(width, std::max(1.f, std::min(g_ring.overlay_height, vp->WorkSize.y - px(32)))));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.f, 0.f));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.f);
        ImGui::PushStyleColor(ImGuiCol_WindowBg, 0u);
        constexpr ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoDocking |
                                           ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoNav |
                                           ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoScrollWithMouse |
                                           ImGuiWindowFlags_NoMove;
        if (kit::Begin(kit::label("##toasts"), nullptr, flags)) {
            ImGuiWindow* overlay = ImGui::GetCurrentWindow();
            ImGui::BringWindowToDisplayFront(overlay);
            float cards_growth = 0.f;
            for (Toast** it = first; it != last; ++it) {
                Toast&      t = **it;
                const float alpha = t.level == LogLevel::Error
                                        ? 1.f
                                        : std::clamp(static_cast<float>((kLifetime - (at - t.shown_at)) / kFade), 0.f, 1.f);
                const kit::Tone tone = t.neutral ? kit::Tone::Neutral : tone_of(t.level);
                ImGui::PushID(static_cast<int>(&t - g_ring.slots.data()));
                ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * alpha);
                kit::BeginBanner(tone, ui::shown_text(t.text.c_str()));
                if (t.count > 1) {
                    kit::ChipF(tone, "\xC3\x97%d", t.count);
                    ImGui::SameLine();
                }
                if (!t.action.label.empty()) {
                    if (kit::Button(ui::shown_text(t.action.label.c_str()), kit::Kind::Secondary, kit::Size::Sm)) run = &t;
                    t.action_rect = ImRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
                    ImGui::SameLine();
                }
                if (kit::Button("Show in Log", kit::Kind::Tertiary, kit::Size::Sm, "toast.show_in_log")) show_panel("Console");
                t.log_rect = ImRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
                ImGui::SameLine();
                if (kit::IconButton("Dismiss##toast", ICON_LC_X, "toast.dismiss")) t.live = false;
                t.dismiss_rect = ImRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
                const ImGuiWindow* card = ImGui::GetCurrentWindow();
                // The banner's open group starts CursorMaxPos over, so its text is only in the group's backup.
                const float max_y = std::max(card->DC.CursorMaxPos.y, GImGui->GroupStack.back().BackupCursorMaxPos.y);
                const float card_height = max_y - card->DC.CursorStartPos.y + card->WindowPadding.y * 2.f;
                cards_growth += card_height - card->Size.y;
                kit::EndBanner();
                ImGui::PopStyleVar();
                ImGui::PopID();
                if (it + 1 != last) ImGui::Dummy(ImVec2(0.f, px(6)));
            }
            g_ring.overlay_height = std::ceil(overlay->DC.CursorMaxPos.y - overlay->DC.CursorStartPos.y + cards_growth);
        }
        ImGui::End();
        ImGui::PopStyleColor();
        ImGui::PopStyleVar(2);
    } else {
        g_ring.overlay_height = 0.f;
    }
    if (g_ring.counting) g_ring.allocations += alloc_count_end();

    // After the window: the action may log, and a new toast may take this slot.
    if (run != nullptr) {
        auto action = std::move(run->action.run);
        run->live = false;
        run->action.label.clear();
        if (action) action(s);
    }
}

namespace feedback_probe {

bool          counting_allocations() { return g_ring.counting; }
void          add_allocations(std::uint64_t n) { g_ring.allocations += n; }
std::uint64_t allocations() { return g_ring.allocations; }

}  // namespace feedback_probe
}  // namespace echo::shell
