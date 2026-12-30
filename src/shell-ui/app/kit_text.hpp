#pragma once
// The gated text values the kit's ImGui forms take (FWR-91; the forms are kit_imgui.hpp, generated from imgui.h).
// Build them with kit::text, kit::format, kit::label or kit::opt_text; a string literal is accepted as written.

#include <cfloat>
#include <cstdarg>
#include <cstddef>
#include <string_view>
#include <type_traits>
#include <utility>

#include <imgui.h>

#include <ui/names.hpp>

// imgui_internal.h declares it too; this file stays free of the internal header and its math-operator ordering rule.
IMGUI_API void ImFormatStringToTempBufferV(const char** out_buf, const char** out_buf_end, const char* fmt, va_list args);

// The gates: raw text in, a gated value out, refused at construction if it shows an id (FWR-87 c). They draw
// nothing, so they are not kit sinks; the kit re-exports them below for its callers.
namespace echo::shell::gate {

namespace detail {
inline const ui::NameTable& no_names() {
    static const ui::NameTable names;
    return names;
}
inline ui::UserText gate(std::string_view raw) {
    const ui::DisplayRefs refs = ui::display_refs();
    return ui::user_text(raw, refs.names != nullptr ? *refs.names : no_names(), refs.document);
}
}  // namespace detail

inline ui::UserText text(const char* raw) {
    const ui::DisplayRefs refs = ui::display_refs();
    return ui::user_text(raw, refs.names != nullptr ? *refs.names : detail::no_names(), refs.document);
}
// [begin, end) as ImGui reads it: a null end means up to the terminator.
inline ui::UserText text(const char* begin, const char* end) {
    if (end == nullptr) return text(begin);
    return detail::gate(std::string_view(begin, static_cast<std::size_t>(end - begin)));
}
namespace detail {
// Formats exactly as ImGui's Text(fmt, ...) does (its temp buffer, its "%s" fast path), then gates.
inline ui::UserText format_v(const char* fmt, va_list args) {
    const char* begin = nullptr;
    const char* end   = nullptr;
    ImFormatStringToTempBufferV(&begin, &end, fmt, args);
    return gate(std::string_view(begin, static_cast<std::size_t>(end - begin)));
}
}  // namespace detail
inline ui::UserText format(const char* fmt, ...) IM_FMTARGS(1);
inline ui::UserText format(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    ui::UserText shown = detail::format_v(fmt, args);
    va_end(args);
    return shown;
}
inline ui::UserLabel label(const char* raw) {
    const ui::DisplayRefs refs = ui::display_refs();
    return ui::user_label(raw, refs.names != nullptr ? *refs.names : detail::no_names(), refs.document);
}

// A visible text slot ImGui lets be null (a shortcut, a combo preview, an overlay, a value format), where null and
// empty differ: ProgressBar draws its percentage only for a null overlay.
class OptText {
public:
    OptText(std::nullptr_t) noexcept {}             // NOLINT(google-explicit-constructor)
    template <std::size_t N>
    consteval OptText(const char (&literal)[N]) : text_(literal), present_(true) {}   // NOLINT(google-explicit-constructor)
    OptText(ui::UserText gated) noexcept : text_(std::move(gated)), present_(true) {}    // NOLINT(google-explicit-constructor)

    const char* c_str() const noexcept { return present_ ? text_.c_str() : nullptr; }

private:
    ui::UserText text_ = "";
    bool         present_ = false;
};
inline OptText opt_text(const char* raw) { return raw == nullptr ? OptText(nullptr) : OptText(text(raw)); }

// The same gates under other names, which the codemod writes when an argument names its wrapper: cl 14.38 crashes
// (C1001) on kit::label(label.c_str()) inside a lambda where `label` is a local.
inline ui::UserLabel gated_label(const char* raw) { return label(raw); }
inline ui::UserText  gated_text(const char* raw) { return text(raw); }
inline ui::UserText  gated_text(const char* begin, const char* end) { return text(begin, end); }
inline ui::UserText  gated_format(const char* fmt, ...) IM_FMTARGS(1);
inline ui::UserText  gated_format(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    ui::UserText shown = detail::format_v(fmt, args);
    va_end(args);
    return shown;
}
inline OptText gated_opt_text(const char* raw) { return opt_text(raw); }

}  // namespace echo::shell::gate

namespace echo::shell::kit {

using gate::OptText;
using gate::format;
using gate::gated_format;
using gate::gated_label;
using gate::gated_opt_text;
using gate::gated_text;
using gate::label;
using gate::opt_text;
using gate::text;

namespace detail {
// An ImGui string id: ImGui hashes it for the widget's identity and never draws it (FWR-100). It is made only by
// writing kit::Id(...) or kit::Id{...}, and converts to no text type, so the compiler refuses an Id where text is drawn
// and a string where an Id is taken (FWR-107).
class StrId {
public:
    explicit StrId(const char* str_id) noexcept : str_id_(str_id) {}
    const char* c_str() const noexcept { return str_id_; }

private:
    const char* str_id_;
};
}  // namespace detail
using Id = detail::StrId;
template <class T>
concept PointerId = !std::is_same_v<std::remove_cv_t<T>, char>;

inline void AddText(ImDrawList* list, const ImVec2& pos, ImU32 col, ui::UserText shown) { list->AddText(pos, col, shown.c_str()); }
inline void AddText(ImDrawList* list, ImFont* font, float font_size, const ImVec2& pos, ImU32 col, ui::UserText shown,
                    float wrap_width = 0.0f, const ImVec4* cpu_fine_clip_rect = nullptr) {
    list->AddText(font, font_size, pos, col, shown.c_str(), nullptr, wrap_width, cpu_fine_clip_rect);
}

}  // namespace echo::shell::kit

namespace echo::shell::kit {

// A control that can be greyed. While `on` is false it is drawn greyed, and its hover tip says why: `why_off`, the
// reason the caller computed from the same condition, else the ui_text entry `why_off_key`.
struct EnabledIf {
    bool         on = true;
    ui::UserText why_off_key = nullptr;
    ui::UserText why_off = nullptr;
};

// On exactly when `reason` is empty; a reason greys the control and is its tip.
inline EnabledIf enabled_unless(ui::UserText reason) {
    const bool on = reason.empty();
    return {on, nullptr, std::move(reason)};
}

// ImGui flags whose Disabled bit is refused when they are built, at compile time: a greyed control takes EnabledIf,
// which says why. Constant flags combine with |.
template <int DisabledBit>
class FlagsWithoutDisabled {
public:
    constexpr FlagsWithoutDisabled() = default;
    consteval FlagsWithoutDisabled(int flags) : bits_(flags) {   // NOLINT(google-explicit-constructor)
        if ((flags & DisabledBit) != 0) throw "a greyed control takes kit::EnabledIf, which says why";
    }
    constexpr int bits() const { return bits_; }
    friend constexpr FlagsWithoutDisabled operator|(FlagsWithoutDisabled a, FlagsWithoutDisabled b) {
        FlagsWithoutDisabled both;
        both.bits_ = a.bits_ | b.bits_;
        return both;
    }

private:
    int bits_ = 0;
};
using SelectableFlags = FlagsWithoutDisabled<ImGuiSelectableFlags_Disabled>;

namespace detail {
void begin_greyed(const EnabledIf& enabled);   // ui_kit.cpp; closed by EndDisabled while enabled's texts live
}
void EndDisabled();

// An ImGui control drawn under `enabled`: as it is while on, else greyed in one scope whose hover shows the why.
template <class Draw>
bool enabled_item(const EnabledIf& enabled, Draw&& draw) {
    if (enabled.on) return draw();
    detail::begin_greyed(enabled);
    const bool result = draw();
    EndDisabled();
    return result;
}

}  // namespace echo::shell::kit
