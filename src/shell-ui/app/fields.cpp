// The one set of number, slider, switch, choice and text fields (UX.md section 7). typed_edit.hpp ends an edit before
// the click that leaves the box acts, so a value always lands on the object it was typed for.
#include <ui/shell_layout.hpp>

#include <algorithm>
#include <bit>
#include <cfloat>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <utility>

#include <imgui_internal.h>

#include "panels.hpp"
#include "theme.hpp"
#include "typed_edit.hpp"
#include "ui_kit.hpp"

namespace echo::shell {

// ---- What a typed number means

namespace {

constexpr std::size_t kLongestExpression = 128;   // also bounds how deep brackets nest

char lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }

class NumberReader {
public:
    NumberReader(std::string_view text, const NumberSpec& spec) : rest_(text), spec_(spec) {}

    std::optional<double> read_all() {
        const double value = sum();
        skip_spaces();
        if (!ok_ || !rest_.empty() || !std::isfinite(value)) return std::nullopt;
        return value;
    }

private:
    void skip_spaces() {
        while (!rest_.empty() && rest_.front() == ' ') rest_.remove_prefix(1);
    }
    bool take(char c) {
        skip_spaces();
        if (rest_.empty() || rest_.front() != c) return false;
        rest_.remove_prefix(1);
        return true;
    }
    bool take_word(std::string_view word) {
        if (word.empty() || rest_.size() < word.size()) return false;
        if (!std::equal(word.begin(), word.end(), rest_.begin(), [](char a, char b) { return lower(a) == lower(b); })) return false;
        rest_.remove_prefix(word.size());
        return true;
    }

    double sum() {
        double value = product();
        while (ok_) {
            if (take('+')) value += product();
            else if (take('-')) value -= product();
            else break;
        }
        return value;
    }
    double product() {
        double value = factor();
        while (ok_) {
            if (take('*')) value *= factor();
            else if (take('/')) value /= factor();
            else break;
        }
        return value;
    }
    double factor() {
        if (take('-')) return -factor();
        if (take('+')) return factor();
        double value = 0;
        if (take('(')) {
            value = sum();
            ok_ = ok_ && take(')');
        } else {
            skip_spaces();
            const bool starts_number = !rest_.empty() && ((rest_.front() >= '0' && rest_.front() <= '9') || rest_.front() == '.');
            const auto [end, error] = std::from_chars(rest_.data(), rest_.data() + rest_.size(), value);   // the same in every locale
            if (!starts_number || error != std::errc{}) {
                ok_ = false;
                return 0;
            }
            rest_.remove_prefix(static_cast<std::size_t>(end - rest_.data()));
        }
        skip_spaces();
        if (!take_word(spec_.unit) && spec_.metres_per_unit > 0 && take_word("m")) value /= spec_.metres_per_unit;
        return value;
    }

    std::string_view  rest_;
    const NumberSpec& spec_;
    bool              ok_{true};
};

double limited(double value, double min, double max) { return min <= max ? std::clamp(value, min, max) : value; }

double raw_result(const NumberEdit& edit, double old) {
    switch (edit.op) {
        case NumberEdit::Op::Add: return old + edit.value;
        case NumberEdit::Op::Multiply: return old * edit.value;
        case NumberEdit::Op::Set: break;
    }
    return edit.value;
}

}  // namespace

double NumberEdit::on(double old) const { return limited(raw_result(*this, old), min, max); }

std::optional<NumberEdit> read_number(std::string_view typed, const NumberSpec& spec) {
    if (typed.size() > kLongestExpression) return std::nullopt;
    std::string text(typed);
    std::ranges::replace(text, ',', '.');
    std::string_view rest = text;
    while (!rest.empty() && rest.front() == ' ') rest.remove_prefix(1);

    NumberEdit edit{NumberEdit::Op::Set, 0, spec.min, spec.max};
    bool       negate = false;
    bool       divide = false;
    if (rest.starts_with("-=")) {   // a plain "-2" sets a negative number
        edit.op = NumberEdit::Op::Add;
        negate = true;
        rest.remove_prefix(2);
    } else if (rest.starts_with('+') || rest.starts_with('*') || rest.starts_with('/')) {
        edit.op = rest.front() == '+' ? NumberEdit::Op::Add : NumberEdit::Op::Multiply;
        divide = rest.front() == '/';
        rest.remove_prefix(rest.size() > 1 && rest[1] == '=' ? 2 : 1);
    }
    // A factor has no unit: "*2 m" is not a size.
    const NumberSpec            plain{};
    const std::optional<double> value = NumberReader(rest, edit.op == NumberEdit::Op::Multiply ? plain : spec).read_all();
    if (!value || (divide && *value == 0)) return std::nullopt;
    edit.value = negate ? -*value : divide ? 1 / *value : *value;
    return edit;
}

// ---- Drawing

namespace {

constexpr float kLabelWidth = 102;
constexpr float kWidestLabel = 180;
constexpr float kGap = 8;
constexpr float kSliderBoxWidth = 62;
constexpr float kLeastXyzWidth = 186;
constexpr int   kMostDecimals = 3;

FieldState g_state = FieldState::Idle;
ImGuiID    g_field = 0;   // the field drawn last

struct Refusal {
    ImGuiID            field{};
    std::string        text;
    std::optional<u64> seen;   // what the field showed when it was refused: another value makes the words wrong
    int                frame{};
};
Refusal g_refusal;

struct Row {
    ImGuiID id{};
    float   box_x{};
    float   box_w{};
};

float field_height() { return px(kit::size::field_h); }

// The width asked for, less where the panel's edge would cut it off; next to nothing left starts a new line.
float room_for_field(float wanted) {
    const ImGuiWindow* window = ImGui::GetCurrentWindow();
    if ((window->Flags & (ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_HorizontalScrollbar)) != 0) return wanted;
    if ((window->ChildFlags & ImGuiChildFlags_AutoResizeX) != 0) return wanted;
    if (window->DC.IsSameLine && ImGui::GetContentRegionAvail().x < std::min(wanted, px(48))) ImGui::NewLine();
    return std::min(wanted, std::max(ImGui::GetContentRegionAvail().x, px(24)));   // in a group the new line starts at the same x
}

// Opens the field's group and id scope, draws its label and leaves the cursor at the box.
Row begin_row(const ui::UserLabel& label, bool wide_label = false) {
    ImGuiContext&          g = *GImGui;
    const std::string_view shown = label.shown();
    const bool  has_width = (g.NextItemData.HasFlags & ImGuiNextItemDataFlags_HasWidth) != 0;
    const float room = has_width ? room_for_field(ImGui::CalcItemWidth()) : ImGui::GetContentRegionAvail().x;
    g.NextItemData.ClearFlags();
    g_state = FieldState::Idle;

    ImGui::BeginGroup();
    ImGui::PushID(label.imgui());
    Row row{ImGui::GetID("field"), ImGui::GetCursorPosX(), room};
    g_field = row.id;
    if (shown.empty()) return row;

    const float  label_w = wide_label ? std::max(room - px(kLabelWidth), px(24))
                                      : std::min(std::clamp(room * 0.36f, px(kLabelWidth), px(kWidestLabel)), room * 0.42f);
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const char*  end = shown.data() + shown.size();
    const float  text_h = ImGui::GetFontSize();
    const bool   fits = ImGui::CalcTextSize(shown.data(), end).x <= label_w;
    const float  wrap_w = std::max(wide_label ? label_w : room, 1.f);
    const float  label_h = fits ? text_h : ImGui::CalcTextSize(shown.data(), end, false, wrap_w).y;
    const bool   above = !fits && !wide_label;   // a label that doesn't fit gets the line over its box
    const float  top = above ? 0.f : (field_height() - text_h) * 0.5f;
    ImGui::GetWindowDrawList()->AddText(ImGui::GetFont(), text_h, ImVec2(at.x, at.y + top), ImGui::GetColorU32(tok::text_2), shown.data(), end, fits ? 0.f : wrap_w);
    if (above) {
        ImGui::Dummy(ImVec2(room, label_h));
        return row;
    }
    ImGui::Dummy(ImVec2(label_w, std::max(field_height(), label_h + top)));
    ImGui::SameLine(0.f, px(kGap));
    row.box_x = ImGui::GetCursorPosX();
    row.box_w = std::max(room - label_w - px(kGap), px(24));
    return row;
}

void end_row(const Row& row, u64 seen) {
    if (g_refusal.field == row.id && !g_refusal.text.empty()) {
        if (!g_refusal.seen) g_refusal.seen = seen;
        if (*g_refusal.seen == seen) {
            g_refusal.frame = ImGui::GetFrameCount();
            ImGui::SetCursorPosX(row.box_x);
            kit::PushFont(kit::Font::Status);
            ImGui::PushStyleColor(ImGuiCol_Text, tok::warn);
            ImGui::PushTextWrapPos(row.box_x + row.box_w);
            ImGui::TextUnformatted(g_refusal.text.c_str());
            ImGui::PopTextWrapPos();
            ImGui::PopStyleColor();
            kit::PopFont();
        } else {
            g_refusal = {};
        }
    }
    ImGui::PopID();
    ImGui::EndGroup();
}

void refuse(ImGuiID field, std::string text) { g_refusal = {field, std::move(text), std::nullopt, ImGui::GetFrameCount()}; }

// ---- Typing

struct Typing {
    ImGuiID     id{};
    std::string start;
    std::string text;
};
Typing g_typing;
Typing g_left;   // the box typed in before, when another box took the keyboard before it was drawn again

int grow_text(ImGuiInputTextCallbackData* data) {
    if (data->EventFlag == ImGuiInputTextFlags_CallbackResize) {
        auto* text = static_cast<std::string*>(data->UserData);
        text->resize(static_cast<std::size_t>(data->BufTextLen));
        data->Buf = text->data();
    }
    return 0;
}

struct BoxLook {
    const char* hint{};
    const char* mark{};   // the axis letter
    ImU32       mark_colour{};
    int         lines{1};
};

struct BoxResult {
    bool                       active{};
    bool                       hovered{};
    std::optional<std::string> typed;   // the text to keep, once, when the box is left with another text in it
};

// A framed text box `w` wide that holds what is typed until it is left.
BoxResult text_box(const char* str_id, float w, std::string_view shown, const BoxLook& look) {
    static std::string idle;
    const ImGuiID      id = ImGui::GetID(str_id);
    const bool         was_typing = g_typing.id == id;
    if (!was_typing) {
        idle.reserve(256);
        idle.assign(shown);
    }
    std::string& text = was_typing ? g_typing.text : idle;

    const float  h = look.lines > 1 ? ImGui::GetTextLineHeight() * static_cast<float>(look.lines) + px(12) : field_height();
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const ImRect frame(at, at + ImVec2(w, h));
    const float  mark_w = look.mark != nullptr ? px(16) : 0.f;
    ImDrawList*  draw = ImGui::GetWindowDrawList();
    draw->AddRectFilled(frame.Min, frame.Max, tok::bg_field, px(4));
    if (look.mark != nullptr) draw->AddText(ImVec2(at.x + px(7), at.y + (h - ImGui::GetFontSize()) * 0.5f), look.mark_colour, look.mark);

    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(px(look.mark != nullptr ? 4.f : 8.f), look.lines > 1 ? px(6) : (h - ImGui::GetFontSize()) * 0.5f));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.f);
    for (const ImGuiCol colour : {ImGuiCol_FrameBg, ImGuiCol_FrameBgHovered, ImGuiCol_FrameBgActive}) ImGui::PushStyleColor(colour, 0u);
    ImGui::SetCursorScreenPos(ImVec2(at.x + mark_w, at.y));
    kit::text_box([&] {
        const ImGuiInputTextFlags grow = ImGuiInputTextFlags_CallbackResize;
        if (look.lines > 1) return ImGui::InputTextMultiline(str_id, text.data(), text.capacity() + 1, ImVec2(w - mark_w, h), grow, grow_text, &text);
        ImGui::SetNextItemWidth(w - mark_w);
        return ImGui::InputTextWithHint(str_id, look.hint, text.data(), text.capacity() + 1, grow | ImGuiInputTextFlags_AutoSelectAll, grow_text, &text);
    });
    const bool kept = ImGui::IsItemDeactivatedAfterEdit();   // false after kit::drop_typing()
    ImGui::PopStyleColor(3);
    ImGui::PopStyleVar(2);

    BoxResult result{ImGui::GetActiveID() == id, ImGui::IsItemHovered(), std::nullopt};
    if (look.lines > 1 && look.hint != nullptr && text.empty() && !result.active) {
        draw->AddText(ImGui::GetFont(), ImGui::GetFontSize(), at + ImVec2(px(8), px(6)), tok::text_dim, look.hint, nullptr, w - px(16));
    }
    draw->AddRect(frame.Min, frame.Max, result.active ? tok::accent : result.hovered ? tok::text_faint : tok::border_field, px(4));

    if (result.active && !was_typing) {
        if (g_typing.id != 0) g_left = std::move(g_typing);
        g_typing = {id, std::string(shown), idle};
        g_refusal = {};
    }
    Typing* done = !result.active && was_typing ? &g_typing : g_left.id == id ? &g_left : nullptr;
    if (done != nullptr) {
        if ((kept || done == &g_left) && done->text != done->start) result.typed = std::move(done->text);
        *done = {};
    }
    return result;
}

// ---- Numbers

struct Shown {
    char text[64]{};
};

double rounded(double value, int decimals) {
    const double scale = std::pow(10.0, decimals);
    return std::round(value * scale) / scale;
}

Shown show_number(double value, const NumberSpec& spec, bool with_unit = true) {
    int decimals = std::clamp(spec.decimals, 0, kMostDecimals);
    while (decimals < kMostDecimals && std::abs(rounded(value, decimals) - value) > 0.0005) ++decimals;
    double shown = rounded(value, decimals);
    if (shown == 0) shown = 0;   // no "-0"
    const bool unit = with_unit && spec.unit != nullptr && spec.unit[0] != '\0';
    const bool word = unit && lower(spec.unit[0]) >= 'a' && lower(spec.unit[0]) <= 'z';   // "3 m", but "3%"
    Shown      out;
    std::snprintf(out.text, sizeof out.text, "%.*f%s%s", decimals, shown, word ? " " : "", unit ? spec.unit : "");
    return out;
}

bool has_limits(const NumberSpec& spec) { return spec.min <= spec.max; }

std::string refusal_text(const NumberSpec& spec, bool out_of_range, const std::optional<double>& shown) {
    constexpr double kNoLimit = 1e30;   // a range open at one end
    std::string      text = "Type a number.";
    if (out_of_range) {
        const std::string low = show_number(spec.min, spec).text;
        const std::string high = show_number(spec.max, spec).text;
        if (spec.max >= kNoLimit) text = "Use " + low + " or more.";
        else if (spec.min <= -kNoLimit) text = "Use " + high + " or less.";
        else text = "Use " + std::string(show_number(spec.min, spec, false).text) + " to " + high + ".";
    }
    return text + (shown ? " It stays " + std::string(show_number(*shown, spec).text) + "." : " Nothing changed.");
}

// A number pulled sideways with the mouse.
struct Pull {
    ImGuiID               box{};   // the box it began in
    ImGuiID               id{};    // what ImGui holds active meanwhile
    std::optional<double> start;
    double                moved{};
};
Pull g_pull;

double pull_speed(const NumberSpec& spec) {
    constexpr double kPerPixel[] = {0.5, 0.1, 0.02, 0.005};   // by decimals, for a value without limits
    const double     speed = kPerPixel[std::clamp(spec.decimals, 0, kMostDecimals)];
    const ImGuiIO&   io = ImGui::GetIO();
    const double     key = io.KeyShift ? 10 : io.KeyAlt ? 0.1 : 1;
    return key * (has_limits(spec) ? std::min(speed, (spec.max - spec.min) / 200) : speed) / std::max(ui_scale(), 0.1f);
}

NumberEdit pulled_edit(const NumberSpec& spec) {
    // Rounds the step, not the value: a value finer than the box shows keeps its last digits.
    const double step = rounded(g_pull.moved, spec.decimals);
    if (!g_pull.start) return {NumberEdit::Op::Add, step, spec.min, spec.max};
    return {NumberEdit::Op::Set, limited(*g_pull.start + step, spec.min, spec.max), spec.min, spec.max};
}

void pull_number(const NumberSpec& spec, NumberEdit& edit) {
    ImGui::KeepAliveID(g_pull.id);
    ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
    g_pull.moved += ImGui::GetIO().MouseDelta.x * pull_speed(spec);
    edit = pulled_edit(spec);
    const bool ours = ImGui::GetActiveID() == g_pull.id;
    const bool held = ImGui::IsMouseDown(ImGuiMouseButton_Left);
    const bool changed = edit.value != g_pull.start.value_or(0);
    if (ours && held && !ImGui::IsKeyPressed(ImGuiKey_Escape)) {
        g_state = FieldState::Preview;
        return;
    }
    g_state = ours && changed && !held ? FieldState::Final : FieldState::Cancelled;
    if (ours) ImGui::ClearActiveID();
    g_pull = {};
}

void number_box(const char* str_id, ImGuiID field, float w, const std::optional<double>& shown, const NumberSpec& spec, bool with_unit,
                BoxLook look, NumberEdit& edit) {
    const ImGuiID id = ImGui::GetID(str_id);
    const bool    pulling = g_pull.box == id;
    Shown         text;
    if (pulling) {
        const NumberEdit now = pulled_edit(spec);
        const Shown      value = show_number(now.value, spec, with_unit);
        std::snprintf(text.text, sizeof text.text, "%s%s", now.op == NumberEdit::Op::Add && now.value > 0 ? "+" : "", value.text);
    } else if (shown) {
        text = show_number(*shown, spec, with_unit);
    }
    look.hint = "Mixed";
    const BoxResult box = text_box(str_id, w, text.text, look);
    if (pulling) return pull_number(spec, edit);

    if (box.active) {
        if (box.hovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
            GImGui->InputTextState.SelectAll();   // ImGui picks one word: only the 10 of 10.5
            GImGui->InputTextState.SelectedAllMouseLock = true;
        }
        // The press that opened the box is still down and moves sideways: a pull, not a text selection.
        const bool same_press = GImGui->InputTextState.SelectedAllMouseLock && g_typing.text == g_typing.start;
        if (same_press && ImGui::IsMouseDragging(ImGuiMouseButton_Left, px(4))) {
            ImGui::ClearActiveID();
            g_typing = {};
            g_pull = {id, ImHashStr("pull", 0, id), shown, 0};
            ImGui::SetActiveID(g_pull.id, ImGui::GetCurrentWindow());
            pull_number(spec, edit);
        }
        return;
    }
    if (box.hovered) ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
    if (!box.typed) return;

    const std::optional<NumberEdit> read = read_number(*box.typed, spec);
    const bool   judged = read && (shown || read->op == NumberEdit::Op::Set);   // else each object stops at the limits
    const double result = judged ? raw_result(*read, shown.value_or(0)) : 0;
    const bool   out_of_range = judged && result != limited(result, spec.min, spec.max);
    if (!read || out_of_range) return refuse(field, refusal_text(spec, out_of_range, shown));
    if (shown && result == *shown) return;
    edit = *read;
    g_state = FieldState::Final;
}

u64 seen_number(const std::optional<double>& shown) { return shown ? std::bit_cast<u64>(*shown) : ~u64{0}; }

}  // namespace

FieldState field_state() { return g_state; }

bool number_field(const ui::UserLabel& label, std::optional<double> shown, const NumberSpec& spec, NumberEdit& edit) {
    const Row row = begin_row(label);
    number_box("##box", row.id, row.box_w, shown, spec, true, {}, edit);
    end_row(row, seen_number(shown));
    return g_state == FieldState::Final;
}

bool xyz_field(const ui::UserLabel& label, const std::array<std::optional<double>, 3>& shown, const NumberSpec& spec, int& axis, NumberEdit& edit) {
    return xyz_field(label, shown, std::array{spec, spec, spec}, axis, edit);
}

bool xyz_field(const ui::UserLabel& label, const std::array<std::optional<double>, 3>& shown, const std::array<NumberSpec, 3>& specs, int& axis,
               NumberEdit& edit) {
    constexpr const char* kIds[] = {"##x", "##y", "##z"};
    constexpr const char* kLetters[] = {"X", "Y", "Z"};
    const ImU32           colours[] = {tok::axis_x, tok::axis_y, tok::axis_z};
    const float           start_x = ImGui::GetCursorPosX();
    Row                   row = begin_row(label);
    if (row.box_x > start_x && row.box_w < px(kLeastXyzWidth)) {   // too narrow for "-12.50" three times: below the label
        ImGui::NewLine();
        row.box_w += row.box_x - start_x;
        row.box_x = start_x;
    }
    const float           gap = px(4);
    const float           w= std::floor((row.box_w - gap * 2) / 3);
    FieldState            state = FieldState::Idle;
    u64                   seen = 0;
    for (std::size_t i = 0; i < 3; ++i) {
        if (i > 0) {
            ImGui::SameLine(0.f, 0.f);
            ImGui::SetCursorPosX(row.box_x + (w + gap) * static_cast<float>(i));
        }
        g_state = FieldState::Idle;
        number_box(kIds[i], row.id, w, shown[i], specs[i], false, {nullptr, kLetters[i], colours[i], 1}, edit);
        if (g_state != FieldState::Idle) {
            state = g_state;
            axis = static_cast<int>(i);
        }
        seen = seen * 31 + seen_number(shown[i]);
    }
    g_state = state;
    end_row(row, seen);
    return g_state == FieldState::Final;
}

bool slider_field(const ui::UserLabel& label, std::optional<double> shown, const NumberSpec& spec, NumberEdit& edit) {
    IM_ASSERT(has_limits(spec));
    static struct {
        ImGuiID               id{};
        std::optional<double> start;
        double                value{};
    } slide;

    const Row    row = begin_row(label);
    const float  box_w = std::min(px(kSliderBoxWidth), row.box_w * 0.4f);
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const ImVec2 size(std::max(row.box_w - box_w - px(kGap), px(16)), field_height());
    ImGui::InvisibleButton("##track", size);
    const ImGuiID id = ImGui::GetItemID();
    const bool    hovered = ImGui::IsItemHovered();
    const float   knob = px(6);
    const double  range = std::max(spec.max - spec.min, 1e-12);
    if (ImGui::IsItemActivated()) {
        slide = {id, shown, shown.value_or(spec.min)};
        g_refusal = {};
    }
    FieldState                  track_state = FieldState::Idle;
    const bool                  sliding = slide.id == id;
    const std::optional<double> before = shown;
    if (sliding) {
        if (ImGui::IsItemActive()) {
            const double along = std::clamp((ImGui::GetIO().MousePos.x - at.x - knob) / std::max(size.x - knob * 2, 1.f), 0.f, 1.f);
            slide.value = limited(rounded(spec.min + along * range, spec.decimals), spec.min, spec.max);
        }
        edit = {NumberEdit::Op::Set, slide.value, spec.min, spec.max};
        shown = slide.value;
        if (ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            track_state = FieldState::Cancelled;
            if (ImGui::IsItemActive()) ImGui::ClearActiveID();
        } else if (ImGui::IsItemActive()) {
            track_state = FieldState::Preview;
        } else {
            track_state = ImGui::IsItemDeactivated() && slide.start != slide.value ? FieldState::Final : FieldState::Cancelled;
        }
        if (track_state != FieldState::Preview) slide = {};
    }

    ImDrawList* draw = ImGui::GetWindowDrawList();
    const float y = at.y + size.y * 0.5f;
    draw->AddRectFilled(ImVec2(at.x, y - px(2)), ImVec2(at.x + size.x, y + px(2)), tok::toggle_off, px(2));
    if (shown) {
        const float x = at.x + knob + static_cast<float>(std::clamp((*shown - spec.min) / range, 0.0, 1.0)) * (size.x - knob * 2);
        draw->AddRectFilled(ImVec2(at.x, y - px(2)), ImVec2(x, y + px(2)), tok::accent, px(2));
        draw->AddCircleFilled(ImVec2(x, y), knob, hovered || sliding ? tok::accent_hover : tok::accent);
    }

    ImGui::SameLine(0.f, px(kGap));
    if (sliding) {
        NumberEdit unused;
        number_box("##box", row.id, box_w, shown, spec, true, {}, unused);
        g_state = track_state;
    } else {
        number_box("##box", row.id, box_w, shown, spec, true, {}, edit);
    }
    end_row(row, seen_number(before));
    return g_state == FieldState::Final;
}

bool switch_field(const ui::UserLabel& label, std::optional<bool> shown, bool& now) {
    const Row   row = begin_row(label, true);
    const float track = px(30);
    const float right = row.box_x + row.box_w;
    if (!shown) {
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const float  x = at.x + row.box_w - track - px(kGap) - ImGui::CalcTextSize("Mixed").x;
        ImGui::GetWindowDrawList()->AddText(ImVec2(x, at.y + (field_height() - ImGui::GetFontSize()) * 0.5f), tok::text_dim, "Mixed");
    }
    ImGui::SetCursorPosX(right - track);
    bool on = shown.value_or(false);
    if (kit::Toggle("##switch", &on)) {
        now = on;
        g_state = FieldState::Final;
    }
    end_row(row, shown ? u64{*shown} : 2);
    return g_state == FieldState::Final;
}

bool choice_field(const ui::UserLabel& label, std::span<const ui::UserText> choices, std::optional<int> shown, int& now, std::size_t common) {
    const Row  row = begin_row(label);
    const bool known = shown && *shown >= 0 && static_cast<std::size_t>(*shown) < choices.size();
    ImGui::SetNextItemWidth(row.box_w);
    const bool open = ImGui::BeginCombo("##choice", known ? choices[static_cast<std::size_t>(*shown)].c_str() : shown ? "" : "Mixed", ImGuiComboFlags_NoArrowButton);
    if (!open) {
        const ImVec2 at = ImGui::GetItemRectMin();
        const ImVec2 to = ImGui::GetItemRectMax();
        ImDrawList*  draw = ImGui::GetWindowDrawList();
        draw->AddRect(at, to, ImGui::IsItemHovered() ? tok::text_faint : tok::border_field, px(4));
        draw->AddText(ImGui::GetFont(), px(12), ImVec2(to.x - px(20), (at.y + to.y - px(12)) * 0.5f), tok::text_dim, ICON_LC_CHEVRON_DOWN);
    } else {
        for (std::size_t i = 0; i < choices.size(); ++i) {
            const int  index = static_cast<int>(i);
            const bool current = shown == index;
            if (common != 0 && i == common) ImGui::Separator();
            ImGui::PushID(index);
            if (ImGui::Selectable(choices[i].c_str(), current) && !current) {
                now = index;
                g_state = FieldState::Final;
            }
            if (current && ImGui::IsWindowAppearing()) ImGui::SetScrollHereY();
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
    end_row(row, shown ? static_cast<u64>(*shown) : ~u64{0});
    return g_state == FieldState::Final;
}

bool text_field(const ui::UserLabel& label, std::string& value, kit::OptText hint, int lines) {
    const Row row = begin_row(label);
    BoxLook   look;
    look.hint = hint.c_str() != nullptr ? hint.c_str() : "";
    look.lines = std::max(lines, 1);
    BoxResult box = text_box("##box", row.box_w, value, look);
    if (box.typed) {
        value = std::move(*box.typed);
        g_state = FieldState::Final;
    }
    end_row(row, std::hash<std::string_view>{}(value));
    return g_state == FieldState::Final;
}

void refuse_field(std::string_view why) { refuse(g_field, std::string(ui::shown_text(why).view())); }

bool clear_field_refusal() {
    const bool showing = !g_refusal.text.empty() && g_refusal.frame >= ImGui::GetFrameCount() - 2;
    g_refusal = {};
    return showing;
}

}  // namespace echo::shell
