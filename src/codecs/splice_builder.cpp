#include <echo/codecs/splice_builder.hpp>

#include <algorithm>
#include <cstring>

namespace echo::codecs {

void SpliceBuilder::insert(u64 at, std::span<const u8> bytes) {
    if (!bytes.empty()) edits_.push_back({at, 0, {bytes.begin(), bytes.end()}});
}

void SpliceBuilder::erase(u64 at, u64 size) {
    if (size != 0) edits_.push_back({at, size, {}});
}

void SpliceBuilder::replace(u64 at, std::span<const u8> bytes) {
    if (bytes.empty()) return;
    if (at + bytes.size() <= original_.size() && std::memcmp(original_.data() + at, bytes.data(), bytes.size()) == 0) return;
    edits_.push_back({at, bytes.size(), {bytes.begin(), bytes.end()}});
}

std::optional<std::vector<model::FieldSplice>> SpliceBuilder::finish() && {
    std::stable_sort(edits_.begin(), edits_.end(), [](const Edit& a, const Edit& b) { return a.at < b.at; });
    std::vector<model::FieldSplice> out;
    u64 end = 0;   // one past the current splice's erased range
    for (Edit& e : edits_) {
        if (e.at + e.erase > original_.size()) return std::nullopt;
        if (!out.empty() && e.at <= end) {
            if (e.erase != 0 && e.at < end) return std::nullopt;
            model::FieldSplice& s = out.back();
            if (e.at + e.erase > end) {
                s.erased.insert(s.erased.end(), original_.begin() + static_cast<std::ptrdiff_t>(end),
                                original_.begin() + static_cast<std::ptrdiff_t>(e.at + e.erase));
                end = e.at + e.erase;
            }
            s.inserted.insert(s.inserted.end(), e.bytes.begin(), e.bytes.end());
            continue;
        }
        model::FieldSplice s;
        s.field_id = field_id_;
        s.at = e.at;
        s.erased.assign(original_.begin() + static_cast<std::ptrdiff_t>(e.at),
                        original_.begin() + static_cast<std::ptrdiff_t>(e.at + e.erase));
        s.inserted = std::move(e.bytes);
        end = e.at + e.erase;
        out.push_back(std::move(s));
    }
    std::reverse(out.begin(), out.end());
    return out;
}

}  // namespace echo::codecs
