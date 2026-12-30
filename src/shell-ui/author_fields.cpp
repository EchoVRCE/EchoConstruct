#include <ui/author_fields.hpp>

#include <algorithm>
#include <array>
#include <cstring>
#include <optional>
#include <span>

#include <echo/mcp/json.hpp>
#include <miniz.h>

namespace echo::ui {
namespace {

using Bytes = std::span<u8>;

std::string lowered(std::string_view text) {
    std::string out(text);
    for (char& c : out) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
    return out;
}

bool starts_with(Bytes bytes, std::string_view text) { return bytes.size() >= text.size() && std::memcmp(bytes.data(), text.data(), text.size()) == 0; }
u32  little(Bytes b, std::size_t at) { return b[at] | b[at + 1] << 8 | b[at + 2] << 16 | static_cast<u32>(b[at + 3]) << 24; }
u32  big(Bytes b, std::size_t at) { return static_cast<u32>(b[at]) << 24 | b[at + 1] << 16 | b[at + 2] << 8 | b[at + 3]; }
void put_big(Bytes b, std::size_t at, u32 v) {
    for (int i = 0; i < 4; ++i) b[at + i] = static_cast<u8>(v >> (24 - 8 * i));
}
void zero(Bytes b) { std::ranges::fill(b, u8{0}); }

// ── glTF ──

bool names_an_author(std::string_view key) {
    std::string name = lowered(key.substr(key.rfind(':') + 1));   // "dc:creator"
    std::erase_if(name, [](char c) { return c == '_' || c == '-' || c == ' '; });
    constexpr std::array<std::string_view, 23> kKeys{"author", "authors", "artist", "creator", "creators", "createdby", "modifiedby", "contributor", "contributors", "copyright", "comment",
                                                     "comments", "generator", "software", "tool", "tools", "creatortool", "sourcetool", "username", "user", "email", "khrxmpjsonld", "khrxmp"};
    return std::ranges::find(kKeys, name) != kKeys.end();
}

// Walks JSON text and turns the strings of author fields into empty ones of the same length ("Ann" -> ""   ).
class GltfText {
public:
    explicit GltfText(Bytes text) : text_(text) {}
    void clear() { value(false, false, 0); }

private:
    void space() {
        while (at_ < text_.size() && std::isspace(text_[at_])) ++at_;
    }
    bool take(char c) {
        space();
        if (at_ >= text_.size() || text_[at_] != static_cast<u8>(c)) return false;
        ++at_;
        return true;
    }
    std::string_view string(bool blank) {
        const std::size_t first = ++at_;
        while (at_ < text_.size() && text_[at_] != '"') at_ += text_[at_] == '\\' ? 2 : 1;
        const std::size_t last = std::min(at_, text_.size());
        at_ = last + 1;
        if (blank && last > first && last < text_.size()) {
            text_[first] = '"';
            std::fill(text_.begin() + static_cast<std::ptrdiff_t>(first) + 1, text_.begin() + static_cast<std::ptrdiff_t>(last) + 1, u8{' '});
        }
        return {reinterpret_cast<const char*>(text_.data()) + first, last - first};
    }
    void value(bool blank, bool asset, int depth) {
        space();
        if (at_ >= text_.size() || depth > 200) return;
        if (text_[at_] == '"') {
            string(blank);
        } else if (take('{')) {
            while (at_ < text_.size() && !take('}')) {
                space();
                if (at_ >= text_.size() || text_[at_] != '"') return;
                const std::string_view key = string(false);
                const bool             version = asset && (key == "version" || key == "minVersion");
                const bool             in_asset = depth == 0 && key == "asset";
                if (!take(':')) return;
                value(!version && (blank || asset || names_an_author(key)), in_asset, depth + 1);
                take(',');
            }
        } else if (take('[')) {
            while (at_ < text_.size() && !take(']')) {
                const std::size_t before = at_;
                value(blank, false, depth + 1);
                take(',');
                if (at_ == before) return;
            }
        } else {
            while (at_ < text_.size() && text_[at_] != ',' && text_[at_] != '}' && text_[at_] != ']') ++at_;
        }
    }

    Bytes       text_;
    std::size_t at_ = 0;
};

std::optional<mcp::Json> parsed(Bytes json) {
    std::string error;
    return mcp::Json::parse(std::string_view(reinterpret_cast<const char*>(json.data()), json.size()), &error);
}

// ── Pictures ──
// The parts that draw the picture stay, by name, and all others are cleared: a list of notes would miss the next kind.

bool clear_png(Bytes b) {
    constexpr std::array<std::string_view, 15> kDrawn{"IHDR", "PLTE", "IDAT", "IEND", "tRNS", "gAMA", "cHRM", "sRGB", "iCCP", "sBIT", "bKGD", "pHYs", "cICP", "mDCV", "cLLI"};
    for (std::size_t at = 8; at + 12 <= b.size();) {
        const std::size_t size = big(b, at);
        if (size > b.size() - at - 12) return false;
        const std::string_view type(reinterpret_cast<const char*>(b.data()) + at + 4, 4);
        const std::size_t      next = at + size + 12;
        if (type == "IEND") {
            zero(b.subspan(next));
            return true;
        }
        if (std::ranges::find(kDrawn, type) == kDrawn.end()) {
            std::memcpy(b.data() + at + 4, "vpAd", 4);   // a name no reader knows
            zero(b.subspan(at + 8, size));
            put_big(b, at + 8 + size, static_cast<u32>(mz_crc32(MZ_CRC32_INIT, b.data() + at + 4, size + 4)));
        }
        at = next;
    }
    return false;
}

bool clear_jpeg(Bytes b) {
    constexpr u8 kEnd = 0xD9, kStartOfScan = 0xDA, kApp0 = 0xE0, kApp2 = 0xE2, kApp14 = 0xEE, kApp15 = 0xEF, kComment = 0xFE;
    for (std::size_t at = 2; at + 2 <= b.size();) {
        if (b[at] != 0xFF) return false;
        const u8 marker = b[at + 1];
        if (marker == 0xFF) {
            ++at;
            continue;
        }
        if (marker == kEnd) {
            zero(b.subspan(at + 2));   // a phone puts a second picture there, with notes of its own
            return true;
        }
        if (at + 4 > b.size()) return false;
        const std::size_t size = b[at + 2] << 8 | b[at + 3];
        if (size < 2 || size > b.size() - at - 2) return false;
        const Bytes held = b.subspan(at + 4, size - 2);
        const bool  drawn = (marker == kApp0 && starts_with(held, "JFIF")) || (marker == kApp2 && starts_with(held, "ICC_PROFILE")) || (marker == kApp14 && starts_with(held, "Adobe"));
        if (marker == kComment || (marker >= kApp0 && marker <= kApp15 && !drawn)) zero(held);
        at += size + 2;
        if (marker != kStartOfScan) continue;
        // The pixels: 0xFF is followed by 0 or a restart mark there.
        const auto inside = [](u8 after) { return after == 0 || (after >= 0xD0 && after <= 0xD7); };
        while (at + 2 <= b.size() && (b[at] != 0xFF || inside(b[at + 1]))) ++at;
    }
    return false;
}

bool clear_tga(Bytes b) {
    constexpr std::size_t kHeader = 18, kFooter = 26, kExtension = 495;
    if (b.size() < kHeader || b[0] > b.size() - kHeader) return false;
    zero(b.subspan(kHeader, b[0]));   // a free text
    if (b.size() < kHeader + kFooter || !starts_with(b.last(18), "TRUEVISION-XFILE.")) return true;
    if (little(b, b.size() - kFooter + 4) != 0) return false;   // a program's own data
    const std::size_t extension = little(b, b.size() - kFooter);
    if (extension == 0) return true;
    if (extension > b.size() || kExtension > b.size() - extension) return false;
    zero(b.subspan(extension + 2, 468));   // author, comments, date, job, software
    return true;
}

bool clear_dds(Bytes b) {
    if (b.size() < 128 || !starts_with(b, "DDS ")) return false;
    zero(b.subspan(32, 44));   // unused by the format; paint programs sign there
    return true;
}

bool clear_png_or_jpeg(Bytes b) {
    if (starts_with(b, "\x89PNG\r\n\x1a\n")) return clear_png(b);
    return starts_with(b, "\xFF\xD8\xFF") && clear_jpeg(b);
}

// ── Containers ──

// The pictures inside a model. `binary` is empty for a .gltf, whose pictures inside are text and can't be cleared.
bool clear_images(const mcp::Json& root, Bytes binary) {
    const mcp::Json& images = root["images"];
    for (std::size_t i = 0; i < images.size(); ++i) {
        if (lowered(images[i]["uri"].as_string()).starts_with("data:")) return false;
        const double view = images[i]["bufferView"].as_number(-1);
        if (view < 0) continue;   // a file beside the model
        if (view >= static_cast<double>(root["bufferViews"].size())) return false;
        const mcp::Json& where = root["bufferViews"][static_cast<std::size_t>(view)];
        const double     offset = where["byteOffset"].as_number(0), length = where["byteLength"].as_number(0);
        if (where["buffer"].as_number(0) != 0 || offset < 0 || length < 0 || offset + length > static_cast<double>(binary.size())) return false;
        if (!clear_png_or_jpeg(binary.subspan(static_cast<std::size_t>(offset), static_cast<std::size_t>(length)))) return false;
    }
    return true;
}

bool clear_gltf(Bytes b) {
    GltfText(b).clear();
    const std::optional<mcp::Json> root = parsed(b);
    return root && clear_images(*root, {});
}

struct Glb {
    Bytes json, binary;
    bool  whole{};   // nothing else is in it
};
Glb read_glb(Bytes b) {
    constexpr u32 kJson = 0x4E4F534A, kBinary = 0x004E4942;
    Glb           glb;
    std::size_t   at = 12;
    while (at + 8 <= b.size()) {
        const std::size_t size = little(b, at);
        const u32         type = little(b, at + 4);
        if (size > b.size() - at - 8) return glb;
        Bytes& chunk = type == kJson ? glb.json : glb.binary;
        if ((type != kJson && type != kBinary) || !chunk.empty()) return glb;
        chunk = b.subspan(at + 8, size);
        at += 8 + size;
    }
    glb.whole = at == b.size();
    return glb;
}

bool clear_glb(Bytes b) {
    const Glb glb = read_glb(b);
    if (!glb.whole) return false;
    GltfText(glb.json).clear();
    const std::optional<mcp::Json> root = parsed(glb.json);
    return root && clear_images(*root, glb.binary);
}

bool clear_wav(Bytes b) {
    if (b.size() < 12 || !starts_with(b, "RIFF") || std::memcmp(b.data() + 8, "WAVE", 4) != 0) return false;
    constexpr std::array<std::string_view, 5> kSound{"fmt ", "data", "fact", "cue ", "smpl"};
    for (std::size_t at = 12; at + 8 <= b.size();) {
        const std::size_t      size = std::min<std::size_t>(little(b, at + 4), b.size() - at - 8);
        const std::string_view type(reinterpret_cast<const char*>(b.data()) + at, 4);
        if (std::ranges::find(kSound, type) == kSound.end()) {
            std::memcpy(b.data() + at, "JUNK", 4);
            zero(b.subspan(at + 8, size));
        }
        at += 8 + size + size % 2;
    }
    return true;
}

}  // namespace

bool clear_author_fields(std::string_view extension, std::vector<u8>& bytes) {
    const std::string type = lowered(extension);
    if (type == ".glb") return starts_with(bytes, "glTF") && clear_glb(bytes);
    if (type == ".gltf") return clear_gltf(bytes);
    if (type == ".wav") return clear_wav(bytes);
    if (type == ".png" || type == ".jpg" || type == ".jpeg") return clear_png_or_jpeg(bytes);
    if (type == ".tga") return clear_tga(bytes);
    if (type == ".dds") return clear_dds(bytes);
    return type == ".bmp" && starts_with(bytes, "BM");   // has no place for notes
}

std::string gltf_words(std::string_view extension, std::vector<u8>& bytes) {
    const std::string type = lowered(extension);
    if (type != ".gltf" && type != ".glb") return {};
    const std::optional<mcp::Json> root = parsed(type == ".glb" ? read_glb(bytes).json : Bytes(bytes));
    const std::string              text = root ? root->dump() : std::string();
    constexpr std::string_view     kData = "\"data:";
    std::string                    words;
    std::size_t                    at = 0;
    for (std::size_t data = text.find(kData); data != std::string::npos; data = text.find(kData, at)) {
        words.append(text, at, data - at);
        at = std::min(text.find('"', data + 1), text.size());
    }
    return words.append(text, at);
}

std::string clean_obj_text(std::string_view text, const std::function<std::string(std::string_view)>& other_file) {
    constexpr std::string_view kBlank = " \t\r";
    std::string                out;
    out.reserve(text.size());
    while (!text.empty()) {
        const std::size_t end = std::min(text.find('\n'), text.size());
        std::string_view  line = text.substr(0, end);
        text.remove_prefix(std::min(end + 1, text.size()));
        const std::size_t first = std::min(line.find_first_not_of(kBlank), line.size());
        const std::size_t last = line.find_last_not_of(kBlank) + 1;
        if (first < line.size() && line[first] == '#') continue;
        const std::string_view words = line.substr(first, std::max(first, last) - first);
        const std::string_view key = words.substr(0, words.find_first_of(kBlank));
        std::string_view       name;
        if (key == "mtllib") {
            name = words.substr(std::min(words.find_first_not_of(kBlank, key.size()), words.size()));
            name = name.substr(0, name.find_first_of(kBlank));
        } else if (key.starts_with("map_") || key == "bump" || key == "norm" || key == "disp" || key == "decal" || key == "refl") {
            name = words.substr(words.find_last_of(kBlank) + 1);
            if (name == key) name = {};
        }
        if (name.empty()) {
            out += line;
        } else {
            out += line.substr(0, static_cast<std::size_t>(name.data() - line.data()));
            out += other_file(name);
        }
        out += '\n';
    }
    return out;
}

}  // namespace echo::ui
