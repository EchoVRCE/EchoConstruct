#include <echo/codecs/reward_items.hpp>

#include <codec_bytes/byte_reader.hpp>
#include <codec_bytes/byte_writer.hpp>
#include <codec_bytes/rad_table.hpp>

#include <algorithm>
#include <cstring>
#include <limits>
#include <string>

namespace echo::codecs {

namespace {

using codec_bytes::ByteReader;
using codec_bytes::ByteWriter;
using codec_bytes::RadTableDesc;

constexpr u64 kTextureSize = sizeof(u64);
constexpr u64 kTextureAlign = alignof(u64);
constexpr u64 kColorTargetSize = 12;
constexpr u64 kColorTargetAlign = 4;

bool g_drop_list_entry = false;
bool g_align_empty = false;

template <class T>
Result<T> refuse(std::string code, std::string message) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = std::move(code);
    d.message = std::move(message);
    d.subject = "CR15NetRewardItemCR";
    return Result<T>(std::vector<Diagnostic>{std::move(d)});
}

std::string desc_law(const RadTableDesc& d, u64 entry_size) {
    if (d.p_data != 0 || d.p_allocator != 0) return "a table pointer is not 0";
    if (d.capacity > std::numeric_limits<u32>::max()) return "a table's capacity is past 2^32";
    if (d.size != entry_size * d.capacity) return "a table's size is not its entry size times its capacity";
    if (d.count > d.capacity) return "a table holds more rows than its capacity";
    if (d.alignment > 8) return "a table asks for an alignment past 8";
    return {};
}

CrTableState state_of(const RadTableDesc& d) { return {d.alignment, d.flags, d.grow_chunk, d.capacity}; }

RadTableDesc desc_of(const CrTableState& s, u64 entry_size, u64 count) {
    RadTableDesc d;
    d.size = entry_size * s.capacity;
    d.alignment = s.alignment;
    d.flags = s.flags;
    d.grow_chunk = s.grow_chunk;
    d.capacity = s.capacity;
    d.count = count;
    return d;
}

std::size_t payload_align(const CrTableState& s, u64 count, u64 elem_align) {
    RadTableDesc d;
    d.alignment = s.alignment;
    d.count = count;
    return codec_bytes::payload_align(d, static_cast<std::uint32_t>(elem_align));
}

std::size_t encoder_payload_align(const CrTableState& s, u64 count, u64 elem_align) {
    if (g_align_empty) return std::max<std::size_t>(s.alignment, elem_align);
    return payload_align(s, count, elem_align);
}

// Moves the reader to the payload's start; the bytes skipped must be zero, since the encoder writes zeros.
bool seek_payload(ByteReader& r, std::size_t alignment) {
    const std::size_t start = codec_bytes::align_up(r.position(), alignment);
    const std::size_t gap = start - r.position();
    if (gap > r.remaining()) return false;
    const auto pad = r.view(r.position(), gap);
    if (std::any_of(pad.begin(), pad.end(), [](u8 b) { return b != 0; })) return false;
    return r.skip(gap);
}

std::string walk_message(const ByteReader& r, std::size_t total) {
    if (r.failed()) return "the walk failed at byte " + std::to_string(r.position()) + ": " + r.error();
    return "the walk ended at byte " + std::to_string(r.position()) + " of " + std::to_string(total);
}

}  // namespace

std::string_view reward_list_label(std::size_t list) noexcept {
    static constexpr std::string_view kLabels[kRewardListCount] = {"previews", "rewardsfirstperson", "rewardsfirstpersonsecondary",
                                                                   "rewards", "rewardssecondary"};
    return list < kRewardListCount ? kLabels[list] : std::string_view{};
}

std::string_view reward_text(const std::array<char, kRewardTextLength>& text) noexcept {
    const auto nul = std::find(text.begin(), text.end(), '\0');
    return {text.data(), static_cast<std::size_t>(nul - text.begin())};
}

Result<RewardItemFile> decode_reward_items(std::span<const u8> bytes) {
    ByteReader         r(bytes.data(), bytes.size());
    const RadTableDesc top = codec_bytes::read_desc(r);
    if (r.failed()) return refuse<RewardItemFile>("FMT.REWARD.WALK", walk_message(r, bytes.size()));
    if (const std::string law = desc_law(top, kRewardItemRowSize); !law.empty()) {
        return refuse<RewardItemFile>("FMT.REWARD.TABLE", "rows: " + law);
    }
    if (top.count > r.remaining() / kRewardItemRowSize) {
        return refuse<RewardItemFile>("FMT.REWARD.TABLE", "the row count runs past the end of the file");
    }
    RewardItemFile file;
    file.rows_table = state_of(top);
    file.items.resize(static_cast<std::size_t>(top.count));
    std::vector<std::pair<u64, u64>> child_counts;
    child_counts.reserve(file.items.size());
    for (RewardItem& item : file.items) {
        item.head = r.read<RewardItemHead>();
        const RadTableDesc textures = codec_bytes::read_desc(r);
        const RadTableDesc colortargets = codec_bytes::read_desc(r);
        for (RewardList& list : item.lists) list = r.read<RewardList>();
        if (r.failed()) return refuse<RewardItemFile>("FMT.REWARD.WALK", walk_message(r, bytes.size()));
        if (const std::string law = desc_law(textures, kTextureSize); !law.empty()) {
            return refuse<RewardItemFile>("FMT.REWARD.TABLE", "textures: " + law);
        }
        if (const std::string law = desc_law(colortargets, kColorTargetSize); !law.empty()) {
            return refuse<RewardItemFile>("FMT.REWARD.TABLE", "colortargets: " + law);
        }
        item.textures_table = state_of(textures);
        item.colortargets_table = state_of(colortargets);
        child_counts.emplace_back(textures.count, colortargets.count);
    }
    for (std::size_t i = 0; i < file.items.size(); ++i) {
        RewardItem& item = file.items[i];
        const auto [texture_count, colortarget_count] = child_counts[i];
        const std::string row = "row " + std::to_string(i);
        if (!seek_payload(r, payload_align(item.textures_table, texture_count, kTextureAlign)) ||
            texture_count > r.remaining() / kTextureSize) {
            return refuse<RewardItemFile>("FMT.REWARD.PAYLOAD", row + "'s textures run past the file or sit after non-zero padding");
        }
        item.textures.resize(static_cast<std::size_t>(texture_count));
        for (u64& texture : item.textures) texture = r.read<u64>();
        if (!seek_payload(r, payload_align(item.colortargets_table, colortarget_count, kColorTargetAlign)) ||
            colortarget_count > r.remaining() / kColorTargetSize) {
            return refuse<RewardItemFile>("FMT.REWARD.PAYLOAD", row + "'s colortargets run past the file or sit after non-zero padding");
        }
        item.colortargets.resize(static_cast<std::size_t>(colortarget_count));
        for (RewardColorTarget& target : item.colortargets) {
            target.target = r.read<u64>();
            target.value = r.read<f32>();
        }
    }
    if (r.failed() || r.remaining() != 0) return refuse<RewardItemFile>("FMT.REWARD.CLOSURE", walk_message(r, bytes.size()));
    return Result<RewardItemFile>(std::move(file));
}

Result<std::vector<u8>> encode_reward_items(const RewardItemFile& file) {
    if (file.items.size() > file.rows_table.capacity) {
        return refuse<std::vector<u8>>("FMT.REWARD.TABLE", "more rows than the table's capacity");
    }
    for (std::size_t i = 0; i < file.items.size(); ++i) {
        const RewardItem& item = file.items[i];
        if (item.textures.size() > item.textures_table.capacity || item.colortargets.size() > item.colortargets_table.capacity) {
            return refuse<std::vector<u8>>("FMT.REWARD.TABLE", "row " + std::to_string(i) + " holds more child rows than its table's capacity");
        }
    }
    ByteWriter w;
    codec_bytes::write_desc(w, desc_of(file.rows_table, kRewardItemRowSize, file.items.size()));
    for (const RewardItem& item : file.items) {
        w.put(item.head);
        codec_bytes::write_desc(w, desc_of(item.textures_table, kTextureSize, item.textures.size()));
        codec_bytes::write_desc(w, desc_of(item.colortargets_table, kColorTargetSize, item.colortargets.size()));
        for (RewardList list : item.lists) {
            if (g_drop_list_entry) {
                std::rotate(list.begin(), list.begin() + 1, list.end());
                list.back() = kNoSymbol;
            }
            w.put(list);
        }
    }
    for (const RewardItem& item : file.items) {
        w.align_to(encoder_payload_align(item.textures_table, item.textures.size(), kTextureAlign));
        for (u64 texture : item.textures) w.u64(texture);
        w.align_to(encoder_payload_align(item.colortargets_table, item.colortargets.size(), kColorTargetAlign));
        for (const RewardColorTarget& target : item.colortargets) {
            w.u64(target.target);
            w.f32(target.value);
        }
    }
    return Result<std::vector<u8>>(w.take());
}

void set_reward_items_drop_list_entry_for_test(bool on) noexcept { g_drop_list_entry = on; }
void set_reward_items_align_empty_for_test(bool on) noexcept { g_align_empty = on; }

}  // namespace echo::codecs
