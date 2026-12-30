#include <ui/controller.hpp>

#include <echo/foundation/hex_key.hpp>

#include <array>
#include <charconv>
#include <ostream>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

namespace echo::ui {

namespace {

constexpr std::string_view kTag = "EchoConstruct objects";

// Function-local: echo_editor installs its transport from a static initializer in another file.
ClipboardTransport& transport() {
    static ClipboardTransport installed;
    return installed;
}
bool               g_cross_paste_refuse = false;

void put_float(std::ostream& out, f32 v) {
    char buf[32];
    std::snprintf(buf, sizeof buf, " %.9g", static_cast<double>(v));
    out << buf;
}

// Names and levels go on one line each.
std::string one_line(std::string_view text) {
    std::string out(text);
    for (char& c : out) {
        if (c == '\r' || c == '\n') c = ' ';
    }
    return out;
}

// Splits `line` at spaces into `count` fields; the last one takes the rest of the line.
std::vector<std::string_view> fields(std::string_view line, std::size_t count) {
    std::vector<std::string_view> out;
    while (!line.empty() && out.size() + 1 < count) {
        const std::size_t space = line.find(' ');
        out.push_back(line.substr(0, space));
        line = space == std::string_view::npos ? std::string_view{} : line.substr(space + 1);
    }
    if (out.size() + 1 == count) out.push_back(line);
    return out;
}

bool read_u64(std::string_view s, u64& out, int base) {
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), out, base);
    return ec == std::errc{} && end == s.data() + s.size();
}

bool read_f32(std::string_view s, f32& out) {
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), out);
    return ec == std::errc{} && end == s.data() + s.size();
}

bool read_sha(std::string_view s, std::array<u8, 32>& out) {
    if (s.size() != 64) return false;
    for (std::size_t i = 0; i < 32; ++i) {
        u64 byte = 0;
        if (!read_u64(s.substr(i * 2, 2), byte, 16)) return false;
        out[i] = static_cast<u8>(byte);
    }
    return true;
}

}  // namespace

std::string_view clipboard_build_name() noexcept { return "EchoConstruct " __DATE__; }

void set_clipboard_transport(ClipboardTransport installed) { transport() = std::move(installed); }
const ClipboardTransport& clipboard_transport() noexcept { return transport(); }
void set_cross_paste_refuse_mutant(bool on) noexcept { g_cross_paste_refuse = on; }
bool cross_paste_refuse_mutant() noexcept { return g_cross_paste_refuse; }

void encode_clipboard_payload(std::ostream& out, const ClipboardPayload& payload) {
    using foundation::HexKey;
    out << kTag << "\nformat " << payload.format << "\nbuild " << one_line(payload.build) << "\ncopy " << HexKey(payload.copy_id)
        << "\nlevel " << one_line(payload.level);
    for (const ClipboardPayload::Entry& e : payload.entries) {
        out << "\nobject " << (e.kind == ClipboardPayload::Kind::Model ? 'm' : e.kind == ClipboardPayload::Kind::Group ? 'g' : 'o') << ' '
            << HexKey(e.model) << ' ' << (e.parent ? std::to_string(*e.parent) : std::string("-"));
        for (const f32 v : {e.world.pos.x, e.world.pos.y, e.world.pos.z, e.world.rot.x, e.world.rot.y, e.world.rot.z,
                            e.world.rot.w, e.world.scale.x, e.world.scale.y, e.world.scale.z}) {
            put_float(out, v);
        }
        out << ' ' << one_line(e.name);
        for (const model::DerivedMark& m : e.marks) {
            out << "\nmark " << static_cast<unsigned>(m.kind) << ' ' << HexKey(static_cast<u64>(m.name)) << ' ' << HexKey(m.stock_type) << ' '
                << HexKey(m.stock_name) << ' ' << *HexKey::bytes(m.stock_sha256);
        }
    }
    out << "\nend\n";
}

PayloadRead decode_clipboard_payload(std::string_view text, ClipboardPayload& out) {
    std::vector<std::string_view> lines;
    for (std::size_t at = 0; at < text.size();) {
        std::size_t next = text.find('\n', at);
        if (next == std::string_view::npos) next = text.size();
        std::string_view line = text.substr(at, next - at);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        lines.push_back(line);
        at = next + 1;
    }
    if (lines.empty() || lines.front() != kTag) return PayloadRead::NotOurs;
    out = ClipboardPayload{};
    const auto value = [](std::string_view line, std::string_view key) -> std::optional<std::string_view> {
        if (line.size() < key.size() + 1 || line.substr(0, key.size()) != key || line[key.size()] != ' ') return std::nullopt;
        return line.substr(key.size() + 1);
    };
    u64 format = 0;
    const std::optional<std::string_view> format_text = lines.size() > 1 ? value(lines[1], "format") : std::nullopt;
    if (!format_text || !read_u64(*format_text, format, 10) || format == 0) return PayloadRead::Damaged;
    out.format = static_cast<u32>(format);
    if (lines.size() > 2) {
        if (const auto build = value(lines[2], "build")) out.build = std::string(*build);
    }
    if (format > kClipboardFormat) return PayloadRead::Newer;
    if (lines.size() < 5 || out.build.empty()) return PayloadRead::Damaged;
    const std::optional<std::string_view> copy = value(lines[3], "copy");
    const std::optional<std::string_view> level = value(lines[4], "level");
    if (!copy || !read_u64(*copy, out.copy_id, 16) || !level) return PayloadRead::Damaged;
    out.level = std::string(*level);
    for (std::size_t i = 5; i < lines.size(); ++i) {
        const std::string_view line = lines[i];
        if (line == "end") return out.entries.empty() ? PayloadRead::Damaged : PayloadRead::Ok;
        if (const auto object = value(line, "object")) {
            const std::vector<std::string_view> f = fields(*object, 14);
            if (f.size() != 14 || f[0].size() != 1) return PayloadRead::Damaged;
            ClipboardPayload::Entry e;
            switch (f[0][0]) {
                case 'm': e.kind = ClipboardPayload::Kind::Model; break;
                case 'g': e.kind = ClipboardPayload::Kind::Group; break;
                case 'o': e.kind = ClipboardPayload::Kind::Other; break;
                default: return PayloadRead::Damaged;
            }
            if (!read_u64(f[1], e.model, 16)) return PayloadRead::Damaged;
            if (f[2] != "-") {
                u64 parent = 0;
                if (!read_u64(f[2], parent, 10) || parent >= out.entries.size()) return PayloadRead::Damaged;
                e.parent = static_cast<std::size_t>(parent);
            }
            f32* const slots[] = {&e.world.pos.x, &e.world.pos.y, &e.world.pos.z, &e.world.rot.x, &e.world.rot.y,
                                  &e.world.rot.z, &e.world.rot.w, &e.world.scale.x, &e.world.scale.y, &e.world.scale.z};
            for (std::size_t k = 0; k < 10; ++k) {
                if (!read_f32(f[3 + k], *slots[k])) return PayloadRead::Damaged;
            }
            e.name = std::string(f[13]);
            out.entries.push_back(std::move(e));
        } else if (const auto mark = value(line, "mark")) {
            const std::vector<std::string_view> f = fields(*mark, 5);
            u64 kind = 0, name = 0;
            model::DerivedMark m;
            if (out.entries.empty() || f.size() != 5 || !read_u64(f[0], kind, 10) || kind > 255 || !read_u64(f[1], name, 16)
                || !read_u64(f[2], m.stock_type, 16) || !read_u64(f[3], m.stock_name, 16) || !read_sha(f[4], m.stock_sha256)) {
                return PayloadRead::Damaged;
            }
            m.kind = static_cast<model::ResourceKind>(kind);
            m.name = static_cast<ResourceNameHash>(name);
            out.entries.back().marks.push_back(m);
        } else {
            return PayloadRead::Damaged;
        }
    }
    return PayloadRead::Damaged;   // cut short: no "end"
}

}  // namespace echo::ui
