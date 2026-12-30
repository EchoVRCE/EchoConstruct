#include <echo/document-model/socket_id.hpp>

#include <cstddef>
#include <iterator>
#include <ostream>
#include <streambuf>

#include <echo/foundation/hex_key.hpp>

namespace echo::model {
namespace {

constexpr std::string_view kSocketPrefixes[] = {"param:", "tex:", "map:"};
std::string_view socket_prefix(SocketKeyKind kind) { return kSocketPrefixes[static_cast<std::size_t>(kind)]; }

// The saved text of `key` is its prefix and 16 digits. A name that carries a whole prefix did not parse as a key,
// so it only needs a fixed place: after the key.
std::strong_ordering name_vs_key(std::string_view name, const SocketId& key) {
    const std::string_view prefix = socket_prefix(key.kind);
    if (const auto head = name.substr(0, prefix.size()) <=> prefix; head != 0) return head;
    return name.size() == prefix.size() ? std::strong_ordering::less : std::strong_ordering::greater;
}

// Each byte an operator<< writes goes to `put`; with no `put` they are only counted.
class SavedTextSink final : public std::streambuf {
public:
    explicit SavedTextSink(const std::function<void(char)>* put) noexcept : put_(put) {}
    std::size_t size() const noexcept { return size_; }

protected:
    int_type overflow(int_type c) override {
        if (!traits_type::eq_int_type(c, traits_type::eof())) put_char(traits_type::to_char_type(c));
        return traits_type::not_eof(c);
    }
    std::streamsize xsputn(const char* s, std::streamsize n) override {
        for (std::streamsize i = 0; i < n; ++i) put_char(s[i]);
        return n;
    }

private:
    void put_char(char c) {
        ++size_;
        if (put_ != nullptr) (*put_)(c);
    }
    const std::function<void(char)>* put_;
    std::size_t                      size_{0};
};

template <class Key>
std::string text_of(const Key& key) {
    std::string text;
    const std::function<void(char)> put = [&text](char c) { text.push_back(c); };
    SavedTextSink sink(&put);
    std::ostream out(&sink);
    out << key;
    return text;
}

}  // namespace

std::ostream& operator<<(std::ostream& out, const SocketId& id) { return out << socket_prefix(id.kind) << foundation::HexKey(id.value); }

std::optional<SocketId> parse_socket_id(std::string_view text) {
    for (std::size_t k = 0; k < std::size(kSocketPrefixes); ++k) {
        const std::string_view prefix = kSocketPrefixes[k];
        if (!text.starts_with(prefix)) continue;
        const std::string_view digits = text.substr(prefix.size());
        const std::optional<u64> value = digits.size() == 16 ? foundation::parse_hex(digits) : std::nullopt;
        if (!value) return std::nullopt;
        return SocketId{static_cast<SocketKeyKind>(k), *value};
    }
    return std::nullopt;
}

bool spells(const SocketId& id, std::string_view text) {
    const std::string_view prefix = socket_prefix(id.kind);
    return text.starts_with(prefix) && foundation::HexKey(id.value).spells(text.substr(prefix.size()));
}

std::optional<u64> key_value(const EditedSocket& s, SocketKeyKind kind) {
    if (!s.key() || s.key()->kind != kind) return std::nullopt;
    return s.key()->value;
}

// Only text the key writes back exactly becomes the key, so a loaded list saves the same bytes.
EditedSocket edited_socket(std::string_view text) {
    if (const std::optional<SocketId> id = parse_socket_id(text); id && spells(*id, text)) return EditedSocket(*id);
    EditedSocket named;
    named.name_ = text;
    return named;
}

std::strong_ordering operator<=>(const EditedSocket& a, const EditedSocket& b) noexcept {
    const std::optional<SocketId>& ka = a.key();
    const std::optional<SocketId>& kb = b.key();
    if (ka && kb) {
        if (ka->kind != kb->kind) return socket_prefix(ka->kind) <=> socket_prefix(kb->kind);
        return ka->value <=> kb->value;   // 16 lower-case digits sort as their value
    }
    if (!ka && !kb) return a.name() <=> b.name();
    if (kb) return name_vs_key(a.name(), *kb);
    return 0 <=> name_vs_key(b.name(), *ka);
}

std::ostream& operator<<(std::ostream& out, const EditedSocket& s) {
    return s.key() ? out << *s.key() : out << s.name();
}

std::size_t saved_text_size(const EditedSocket& s) {
    SavedTextSink count(nullptr);
    std::ostream out(&count);
    out << s;
    return count.size();
}

void write_saved_text(const EditedSocket& s, const std::function<void(char)>& put) {
    SavedTextSink sink(&put);
    std::ostream out(&sink);
    out << s;
}

std::string saved_text(const SocketId& id) { return text_of(id); }
std::string saved_text(const EditedSocket& s) { return text_of(s); }

}  // namespace echo::model
