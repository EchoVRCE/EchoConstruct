// The freestanding byte form of one +872 entry
// (shape_list_entry.hpp.2, audit C3). Built by K3b, its first user.
#include <echo/codecs/shape_list_entry.hpp>

#include <cstring>
#include <string>
#include <vector>

namespace echo::codecs {
namespace {

constexpr u32 kEntryVersion = 1;

class Writer {
public:
    template <class T>
    void put(T v) {
        const std::size_t at = out_.size();
        out_.resize(at + sizeof(T));
        std::memcpy(out_.data() + at, &v, sizeof(T));
    }
    void bytes(const std::vector<u8>& b) { out_.insert(out_.end(), b.begin(), b.end()); }
    std::vector<u8> take() { return std::move(out_); }

private:
    std::vector<u8> out_;
};

class Reader {
public:
    explicit Reader(std::span<const u8> b) : b_(b) {}
    template <class T>
    T get() {
        T v{};
        if (sizeof(T) > b_.size() - p_) {
            ok_ = false;
            return v;
        }
        std::memcpy(&v, b_.data() + p_, sizeof(T));
        p_ += sizeof(T);
        return v;
    }
    std::vector<u8> bytes(std::size_t n) {
        if (n > b_.size() - p_) {
            ok_ = false;
            return {};
        }
        std::vector<u8> v(b_.begin() + p_, b_.begin() + p_ + n);
        p_ += n;
        return v;
    }
    bool ok() const { return ok_; }
    bool at_end() const { return p_ == b_.size(); }

private:
    std::span<const u8> b_;
    std::size_t         p_{0};
    bool                ok_{true};
};

Diagnostic format_error(std::string why) {
    return Diagnostic{Severity::Blocking, "SHP.ENTRY.FORMAT", "a shape-list entry's bytes are malformed: " + std::move(why), {}, {}};
}

}  // namespace

Result<std::vector<u8>> encode_shape_list_entry(const ShapeListEntry& e) {
    Writer w;
    w.put<u32>(kEntryVersion);
    w.put<u64>(e.key);
    w.put<u64>(e.names);
    w.put<u32>(e.kind);
    w.put<u64>(e.object_type);
    w.put<u32>(e.key_tie);
    w.put<u32>(e.names_tie);
    w.put<u32>(static_cast<u32>(e.object.size()));
    w.bytes(e.object);
    w.put<u32>(static_cast<u32>(e.spline_arrays.size()));
    for (const ShapeListArray& a : e.spline_arrays) {
        if (a.rows.size() != std::size_t{a.stride} * a.count) {
            return Result<std::vector<u8>>(std::vector<Diagnostic>{format_error("a spline array holds " + std::to_string(a.rows.size())
                                                                                + " bytes for stride " + std::to_string(a.stride) + " x count "
                                                                                + std::to_string(a.count))});
        }
        w.put<u64>(a.header_type);
        w.put<u64>(a.element_type);
        w.put<u16>(a.stride);
        w.put<u16>(a.count);
        w.bytes(a.rows);
    }
    return Result<std::vector<u8>>(w.take());
}

Result<ShapeListEntry> decode_shape_list_entry(std::span<const u8> bytes) {
    const auto refuse = [](std::string why) { return Result<ShapeListEntry>(std::vector<Diagnostic>{format_error(std::move(why))}); };
    if (bytes.empty()) return refuse("the input is empty");
    Reader r(bytes);
    if (r.get<u32>() != kEntryVersion) return refuse("the version is not 1");
    ShapeListEntry e;
    e.key = r.get<u64>();
    e.names = r.get<u64>();
    e.kind = r.get<u32>();
    e.object_type = r.get<u64>();
    e.key_tie = r.get<u32>();
    e.names_tie = r.get<u32>();
    e.object = r.bytes(r.get<u32>());
    const u32 arrays = r.get<u32>();
    for (u32 i = 0; i < arrays && r.ok(); ++i) {
        ShapeListArray a;
        a.header_type = r.get<u64>();
        a.element_type = r.get<u64>();
        a.stride = r.get<u16>();
        a.count = r.get<u16>();
        a.rows = r.bytes(std::size_t{a.stride} * a.count);
        e.spline_arrays.push_back(std::move(a));
    }
    if (!r.ok()) return refuse("it ends early");
    if (!r.at_end()) return refuse("it has trailing bytes");
    return Result<ShapeListEntry>(std::move(e));
}

}  // namespace echo::codecs
