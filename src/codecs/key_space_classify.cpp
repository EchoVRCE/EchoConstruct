#include <echo/codecs/key_space_classify.hpp>

#include <algorithm>
#include <cstring>

namespace echo::codecs {

void KeySpaces::add(std::string_view type, u64 key) {
    if (!is_key_like(key)) return;
    auto [it, inserted] = index_.try_emplace(std::string(type), static_cast<u32>(types_.size()));
    if (inserted) types_.emplace_back(type);
    std::vector<u32>& types = by_key_[key];
    if (std::find(types.begin(), types.end(), it->second) == types.end()) types.push_back(it->second);
}

std::span<const u32> KeySpaces::types_of(u64 key) const {
    if (!is_key_like(key)) return {};
    const auto it = by_key_.find(key);
    if (it == by_key_.end()) return {};
    return it->second;
}

std::string_view field_role_label(FieldRole role) noexcept {
    switch (role) {
    case FieldRole::Fixed: return "fixed";
    case FieldRole::Picker: return "picker";
    case FieldRole::Raw: return "raw";
    }
    return "raw";
}

std::vector<FieldClass> classify_key_fields(std::span<const std::span<const u8>> rows, std::size_t first_offset,
                                            const KeySpaces& spaces, std::span<const std::string_view> fixed_types) {
    std::size_t row_size = rows.empty() ? 0 : rows.front().size();
    for (const std::span<const u8> row : rows) row_size = std::min(row_size, row.size());
    const auto is_fixed = [&](u32 type) {
        return std::find(fixed_types.begin(), fixed_types.end(), spaces.type_name(type)) != fixed_types.end();
    };

    std::vector<FieldClass> out;
    for (std::size_t offset = first_offset; offset + 8 <= row_size; offset += 8) {
        FieldClass field;
        field.offset = offset;
        field.rows = rows.size();
        std::vector<u32> common;
        bool             all_matched = true;
        std::size_t      fixed_hits = 0;
        std::string      fixed_type;
        std::size_t      any_hits = 0;
        for (const std::span<const u8> row : rows) {
            u64 value = 0;
            std::memcpy(&value, row.data() + offset, sizeof value);
            if (value == 0) continue;
            const std::span<const u32> types = spaces.types_of(value);
            const bool first = field.nonzero++ == 0;
            if (types.empty()) {
                all_matched = false;
                common.clear();
                continue;
            }
            ++any_hits;
            if (const auto f = std::find_if(types.begin(), types.end(), is_fixed); f != types.end()) {
                ++fixed_hits;
                if (fixed_type.empty()) fixed_type = spaces.type_name(*f);
            }
            if (first) {
                common.assign(types.begin(), types.end());
            } else {
                std::erase_if(common, [&](u32 t) { return std::find(types.begin(), types.end(), t) == types.end(); });
            }
        }
        if (fixed_hits > 0) {
            field.role = FieldRole::Fixed;
            field.type = std::move(fixed_type);
            field.matched = fixed_hits;
        } else if (field.nonzero > 0 && all_matched && !common.empty()) {
            field.role = FieldRole::Picker;
            field.type = spaces.type_name(common.front());
            field.matched = field.nonzero;
        } else {
            field.matched = any_hits;
        }
        out.push_back(std::move(field));
    }
    return out;
}

}  // namespace echo::codecs
