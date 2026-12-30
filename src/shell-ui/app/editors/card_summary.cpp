#include <ui/inspect.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <variant>

// The collapsed-card chip (UI_DESIGN §6.3): written into the caller's buffer, so a summary never allocates.
namespace echo::ui::inspect {
namespace {

bool is_on(const FieldSpec& spec, u32 word) { return spec.flag_bit != 0 ? (word & spec.flag_bit) != 0 : word != 0; }

// The value as the card shows it; false for kinds a chip cannot say in a word (pickers, vectors, text).
bool value_text(const FieldSpec& spec, const model::FieldValue& value, char* out, std::size_t cap) {
    const int unit_len = static_cast<int>(spec.unit.size());
    if (const f32* f = std::get_if<f32>(&value.v)) {
        f32 shown = *f;
        if (spec.squared) shown = std::sqrt(std::fabs(shown));
        if (spec.radians) shown = shown * 57.2957795f;
        std::snprintf(out, cap, "%.3g%s%.*s", shown, unit_len > 0 ? " " : "", unit_len, spec.unit.data());
        return true;
    }
    if (const i32* i = std::get_if<i32>(&value.v)) {
        std::snprintf(out, cap, "%d%s%.*s", *i, unit_len > 0 ? " " : "", unit_len, spec.unit.data());
        return true;
    }
    const u32* word = std::get_if<u32>(&value.v);
    if (word == nullptr) return false;
    if (spec.widget == Widget::Bool) {
        std::snprintf(out, cap, "%s", is_on(spec, *word) ? "on" : "off");
        return true;
    }
    if (spec.widget == Widget::Enum) {
        for (const EnumItem& item : spec.items) {
            if (item.value != *word) continue;
            std::snprintf(out, cap, "%.*s", static_cast<int>(item.label.size()), item.label.data());
            return true;
        }
        return false;
    }
    if (spec.widget != Widget::Auto && spec.widget != Widget::Int && spec.widget != Widget::Slider) return false;
    std::snprintf(out, cap, "%u%s%.*s", *word, unit_len > 0 ? " " : "", unit_len, spec.unit.data());
    return true;
}

}  // namespace

void summarize_fields(const EditContext& context, std::span<const FieldSpec> fields, int count, char* buf, std::size_t cap) {
    if (cap == 0) return;
    buf[0] = '\0';
    std::size_t used = 0;
    for (const FieldSpec& spec : fields) {
        if (count <= 0 || used + 1 >= cap) break;
        if (spec.advanced || spec.widget == Widget::Hidden || spec.label.empty()) continue;
        const model::FieldValue* value = context.value(spec.field);
        char text[48];
        if (value == nullptr || !value_text(spec, *value, text, sizeof text)) continue;
        const int wrote = std::snprintf(buf + used, cap - used, "%s%.*s %s", used == 0 ? "" : " \xC2\xB7 ",
                                        static_cast<int>(spec.label.size()), spec.label.data(), text);
        if (wrote < 0) break;
        used = std::min(used + static_cast<std::size_t>(wrote), cap - 1);
        --count;
    }
}

}  // namespace echo::ui::inspect
