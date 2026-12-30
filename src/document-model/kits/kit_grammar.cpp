// The data/kits/<key>.tsv grammar (FROMSCRATCH_PLAN §10.3).
// One record per line, tab-separated, `kit <key>` first. Singular records appear at most once; list
// records keep their order. Text columns escape backslash, tab, CR and LF; an optional text column holds
// "-" for "absent" and "\-" for a literal dash. Floats use the shortest spelling that reads back exactly,
// so parse(write(k)) == k.
#include <echo/document-model/kit.hpp>
#include <echo/foundation/primitives.hpp>

#include <algorithm>
#include <charconv>
#include <fstream>
#include <iterator>
#include <ostream>
#include <string>
#include <unordered_set>
#include <vector>

namespace echo::kits {
namespace {

constexpr std::string_view kKitRecord = "kit";

Diagnostic parse_error(std::size_t line, const std::string& what) {
    return Diagnostic{Severity::Blocking, "KIT.GRAMMAR.PARSE",
                      "Kit file line " + std::to_string(line) + ": " + what + ". " + std::string(damaged_kit_advice()), {}, {}};
}

std::string escape(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (const char c : s) {
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '\t': out += "\\t"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            default: out += c;
        }
    }
    return out;
}

bool unescape(std::string_view s, std::string& out) {
    out.clear();
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '\\') { out += s[i]; continue; }
        if (++i == s.size()) return false;
        switch (s[i]) {
            case '\\': out += '\\'; break;
            case 't': out += '\t'; break;
            case 'n': out += '\n'; break;
            case 'r': out += '\r'; break;
            case '-': out += '-'; break;
            default: return false;
        }
    }
    return true;
}

std::string escape_optional(const std::optional<std::string>& s) {
    if (!s) return "-";
    if (*s == "-") return "\\-";
    return escape(*s);
}

bool unescape_optional(std::string_view s, std::optional<std::string>& out) {
    if (s == "-") { out.reset(); return true; }
    std::string text;
    if (!unescape(s, text)) return false;
    out = std::move(text);
    return true;
}

std::string hex16(u64 v) {
    char buf[17];
    std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(v));
    return buf;
}

bool parse_hex16(std::string_view s, u64& out) {
    if (s.size() != 16) return false;
    if (!std::all_of(s.begin(), s.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); })) return false;
    return std::from_chars(s.data(), s.data() + s.size(), out, 16).ec == std::errc{};
}

std::string float_text(f32 v) {
    char buf[32];
    const auto r = std::to_chars(buf, buf + sizeof buf, v);
    return std::string(buf, r.ptr);
}

bool parse_float(std::string_view s, f32& out) {
    if (s.empty()) return false;
    const auto r = std::from_chars(s.data(), s.data() + s.size(), out);
    return r.ec == std::errc{} && r.ptr == s.data() + s.size();
}

std::string_view mode_token(KitMode m) {
    switch (m) {
        case KitMode::Arena: return "arena";
        case KitMode::Combat: return "combat";
        case KitMode::Social: return "social";
        case KitMode::Any: return "any";
    }
    return "any";
}

bool parse_mode(std::string_view s, KitMode& out) {
    for (const KitMode m : {KitMode::Arena, KitMode::Combat, KitMode::Social, KitMode::Any}) {
        if (s == mode_token(m)) { out = m; return true; }
    }
    return false;
}

bool parse_naming(std::string_view s, Naming& out) {
    if (s == "keep") { out = Naming::Keep; return true; }
    if (s == "mint") { out = Naming::Mint; return true; }
    return false;
}

std::string_view naming_token(Naming n) { return n == Naming::Keep ? "keep" : "mint"; }

std::vector<std::string_view> split_on(std::string_view text, char sep) {
    std::vector<std::string_view> cols;
    std::size_t start = 0;
    for (;;) {
        const std::size_t at = text.find(sep, start);
        cols.push_back(text.substr(start, at == std::string_view::npos ? std::string_view::npos : at - start));
        if (at == std::string_view::npos) return cols;
        start = at + 1;
    }
}

void line(std::ostream& out, std::initializer_list<std::string_view> cols) {
    bool first = true;
    for (const std::string_view c : cols) {
        if (!first) out << '\t';
        out << c;
        first = false;
    }
    out << '\n';
}

}  // namespace

std::string_view damaged_kit_advice() noexcept {
    if (detail::g_developer_advice) return "Regenerate it with tools/make_kits.";
    return "The editor makes its kits from your game files: restart it to make them again, and reinstall the editor if "
           "that does not help.";
}

std::string_view stale_template_advice() noexcept {
    return "The editor makes its map templates from your game files: restart it to make them again, and reinstall the "
           "editor if that does not help.";
}

void write_kit(std::ostream& out, const Kit& k) {
    line(out, {kKitRecord, escape(k.key)});
    line(out, {"title", escape(k.title)});
    line(out, {"description", escape(k.description)});
    line(out, {"source", escape(k.source)});
    line(out, {"objective", escape(k.objective)});
    line(out, {"mode", mode_token(k.mode)});
    for (const std::string& r : k.requires_kits) line(out, {"requires", escape(r)});
    if (k.parent) line(out, {"parent", escape(*k.parent)});
    if (k.gametype) line(out, {"gametype", escape(*k.gametype)});
    if (k.rules_source) line(out, {"rules_source", escape(*k.rules_source)});
    if (k.required_level_name) line(out, {"required_level_name", escape(*k.required_level_name)});
    const Trs& a = k.anchor;
    line(out, {"anchor", float_text(a.rot.x), float_text(a.rot.y), float_text(a.rot.z), float_text(a.rot.w),
               float_text(a.pos.x), float_text(a.pos.y), float_text(a.pos.z),
               float_text(a.scale.x), float_text(a.scale.y), float_text(a.scale.z)});
    for (const BalanceOwner& b : k.balance_owners) {
        std::string files;
        for (const u64 f : b.files) files += (files.empty() ? "" : ",") + hex16(f);
        line(out, {"balance", hex16(b.nodeid), naming_token(b.naming), files.empty() ? "-" : files});
    }
    for (const u64 s : k.scene_rows) line(out, {"scene_row", hex16(s)});
    for (const u64 s : k.root_shapes) line(out, {"root_shape", hex16(s)});
    for (const Member& m : k.members) {
        out << "member\t" << hex16(m.nodeid) << '\t' << naming_token(m.naming) << '\t' << (m.pose == Pose::Placed ? "placed" : "fixed") << '\t';
        write_why(out, m.why);   // the why grammar has no character escape() changes
        out << '\t' << escape_optional(m.identity) << '\n';
    }
    for (const auto& [first, second] : k.aliases) line(out, {"alias", hex16(first), hex16(second)});
    for (const Script& s : k.scripts) line(out, {"script", hex16(s.asset), hex16(s.host), s.rekey_source ? "rekey" : "keep"});
    for (const auto& [nodeid, evidence] : k.drops) line(out, {"drop", hex16(nodeid), escape(evidence)});
}

Result<Kit> parse_kit(std::string_view text) {
    Kit k;
    std::unordered_set<std::string_view> singular_seen;
    std::unordered_set<u64> member_ids;
    bool have_kit = false;
    std::vector<Diagnostic> errors;
    std::size_t number = 0;
    const auto fail = [&](const std::string& what) { errors.push_back(parse_error(number, what)); };

    std::size_t pos = 0;
    while (pos < text.size() && errors.empty()) {
        std::size_t end = text.find('\n', pos);
        if (end == std::string_view::npos) end = text.size();
        std::string_view raw = text.substr(pos, end - pos);
        pos = end + 1;
        ++number;
        if (!raw.empty() && raw.back() == '\r') raw.remove_suffix(1);   // a CRLF checkout
        if (raw.empty()) { fail("empty line"); break; }
        const std::vector<std::string_view> c = split_on(raw, '\t');
        const std::string_view rec = c[0];
        const auto want = [&](std::size_t n) {
            if (c.size() == n) return true;
            fail("`" + std::string(rec) + "` takes " + std::to_string(n - 1) + " columns, found " + std::to_string(c.size() - 1));
            return false;
        };
        const auto text_col = [&](std::string_view s, std::string& out) {
            if (unescape(s, out)) return true;
            fail("bad escape in `" + std::string(s) + "`");
            return false;
        };
        const auto hex_col = [&](std::string_view s, u64& out) {
            if (parse_hex16(s, out)) return true;
            fail("`" + std::string(s) + "` is not 16 lowercase hex digits");
            return false;
        };

        if (!have_kit) {
            if (rec != kKitRecord) { fail("the first record must be `kit <key>`"); break; }
            if (!want(2) || !text_col(c[1], k.key)) break;
            if (k.key.empty()) { fail("the kit key is empty"); break; }
            have_kit = true;
            continue;
        }
        static const std::unordered_set<std::string_view> kSingular{
            "kit", "title", "description", "source", "objective", "mode", "parent", "gametype", "rules_source",
            "required_level_name", "anchor"};
        if (kSingular.contains(rec) && !singular_seen.insert(rec).second) { fail("`" + std::string(rec) + "` appears twice"); break; }
        if (rec == kKitRecord) { fail("`kit` appears twice"); break; }

        if (rec == "title" || rec == "description" || rec == "source" || rec == "objective") {
            if (!want(2)) break;
            std::string& field = rec == "title" ? k.title : rec == "description" ? k.description : rec == "source" ? k.source : k.objective;
            text_col(c[1], field);
        } else if (rec == "mode") {
            if (want(2) && !parse_mode(c[1], k.mode)) fail("unknown mode `" + std::string(c[1]) + "`");
        } else if (rec == "requires") {
            std::string r;
            if (want(2) && text_col(c[1], r)) k.requires_kits.push_back(std::move(r));
        } else if (rec == "parent" || rec == "gametype" || rec == "rules_source" || rec == "required_level_name") {
            std::string v;
            if (!want(2) || !text_col(c[1], v)) break;
            (rec == "parent" ? k.parent : rec == "gametype" ? k.gametype : rec == "rules_source" ? k.rules_source : k.required_level_name) = std::move(v);
        } else if (rec == "anchor") {
            if (!want(11)) break;
            f32* fields[] = {&k.anchor.rot.x, &k.anchor.rot.y, &k.anchor.rot.z, &k.anchor.rot.w, &k.anchor.pos.x, &k.anchor.pos.y,
                             &k.anchor.pos.z, &k.anchor.scale.x, &k.anchor.scale.y, &k.anchor.scale.z};
            for (std::size_t i = 0; i < 10; ++i) {
                if (!parse_float(c[i + 1], *fields[i])) { fail("anchor value `" + std::string(c[i + 1]) + "` is not a number"); break; }
            }
        } else if (rec == "balance") {
            if (!want(4)) break;
            BalanceOwner b;
            if (!hex_col(c[1], b.nodeid)) break;
            if (!parse_naming(c[2], b.naming)) { fail("unknown naming `" + std::string(c[2]) + "`"); break; }
            if (c[3] != "-") {
                for (const std::string_view f : split_on(c[3], ',')) {
                    u64 file{};
                    if (!hex_col(f, file)) break;
                    b.files.push_back(file);
                }
            }
            k.balance_owners.push_back(std::move(b));
        } else if (rec == "scene_row") {
            u64 owner{};
            if (want(2) && hex_col(c[1], owner)) k.scene_rows.push_back(owner);
        } else if (rec == "root_shape") {
            u64 shape{};
            if (want(2) && hex_col(c[1], shape)) k.root_shapes.push_back(shape);
        } else if (rec == "member") {
            if (!want(6)) break;
            Member m;
            if (!hex_col(c[1], m.nodeid)) break;
            if (!parse_naming(c[2], m.naming)) { fail("unknown naming `" + std::string(c[2]) + "`"); break; }
            if (c[3] == "placed") m.pose = Pose::Placed;
            else if (c[3] == "fixed") m.pose = Pose::Fixed;
            else { fail("unknown pose `" + std::string(c[3]) + "`"); break; }
            std::string why_text;
            if (!text_col(c[4], why_text)) break;
            Result<Why> why = parse_why(why_text);
            if (!why.has_value()) { fail("member why `" + why_text + "` is outside the why grammar"); break; }
            m.why = why.value();
            if (!unescape_optional(c[5], m.identity)) { fail("bad escape in identity `" + std::string(c[5]) + "`"); break; }
            if (!member_ids.insert(m.nodeid).second) { fail("member " + std::string(c[1]) + " appears twice"); break; }
            k.members.push_back(std::move(m));
        } else if (rec == "alias") {
            u64 a{}, b{};
            if (want(3) && hex_col(c[1], a) && hex_col(c[2], b)) k.aliases.emplace_back(a, b);
        } else if (rec == "script") {
            if (!want(4)) break;
            Script s;
            if (!hex_col(c[1], s.asset) || !hex_col(c[2], s.host)) break;
            if (c[3] == "rekey") s.rekey_source = true;
            else if (c[3] != "keep") { fail("unknown script source `" + std::string(c[3]) + "`"); break; }
            k.scripts.push_back(s);
        } else if (rec == "drop") {
            if (!want(3)) break;
            std::pair<u64, std::string> d;
            if (hex_col(c[1], d.first) && text_col(c[2], d.second)) k.drops.push_back(std::move(d));
        } else {
            fail("unknown record `" + std::string(rec) + "`");
        }
    }
    if (errors.empty() && !have_kit) errors.push_back(parse_error(1, "the file holds no `kit <key>` record"));
    if (errors.empty() && !singular_seen.contains("mode")) errors.push_back(parse_error(number, "the kit has no `mode`"));
    if (!errors.empty()) return Result<Kit>(std::move(errors));
    return k;
}

// Every *.tsv in `dir` except frames.tsv and singletons.tsv, which share the folder and are read by their own
// parsers. Any other file must be a kit, so an emptied or damaged one is refused rather than left out unseen.
std::vector<Result<Kit>> read_kits(const std::filesystem::path& dir) {
    std::vector<Result<Kit>> out;
    std::error_code ec;
    std::vector<std::filesystem::path> files;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        const std::string name = echo::path_utf8(entry.path().filename());
        if (entry.is_regular_file(ec) && entry.path().extension() == ".tsv" && name != "frames.tsv" && name != "singletons.tsv") {
            files.push_back(entry.path());
        }
    }
    if (ec) {
        out.push_back(Result<Kit>(std::vector<Diagnostic>{Diagnostic{Severity::Blocking, "KIT.GRAMMAR.NO_FOLDER",
            "The kits folder " + echo::path_utf8(dir) + " cannot be read: " + ec.message() + ".", echo::path_utf8(dir), {}}}));
        return out;
    }
    std::sort(files.begin(), files.end());
    for (const std::filesystem::path& path : files) {
        std::ifstream in(path, std::ios::binary);
        if (!in) {
            out.push_back(Result<Kit>(std::vector<Diagnostic>{Diagnostic{Severity::Blocking, "KIT.GRAMMAR.UNREADABLE",
                echo::path_utf8(path.filename()) + " cannot be opened. Close any program that holds it. " + std::string(damaged_kit_advice()),
                echo::path_utf8(path), {}}}));
            continue;
        }
        const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (!text.starts_with(std::string(kKitRecord) + "\t")) {
            out.push_back(Result<Kit>(std::vector<Diagnostic>{Diagnostic{Severity::Blocking, "KIT.GRAMMAR.NOT_A_KIT",
                echo::path_utf8(path.filename()) + (text.empty() ? " is empty." : " does not start with a `kit` record.")
                    + " " + std::string(damaged_kit_advice()),
                echo::path_utf8(path), {}}}));
            continue;
        }
        Result<Kit> kit = parse_kit(text);
        if (kit.has_value() && kit.value().key != echo::path_utf8(path.stem())) {
            kit = Result<Kit>(std::vector<Diagnostic>{Diagnostic{Severity::Blocking, "KIT.GRAMMAR.KEY_MISMATCH",
                echo::path_utf8(path.filename()) + " holds kit `" + kit.value().key + "`; a kit file is named after its key. " + std::string(damaged_kit_advice()),
                echo::path_utf8(path), {}}});
        } else if (!kit.has_value()) {
            std::vector<Diagnostic> d(kit.diagnostics().begin(), kit.diagnostics().end());
            for (Diagnostic& x : d) x.subject = echo::path_utf8(path);
            kit = Result<Kit>(std::move(d));
        }
        out.push_back(std::move(kit));
    }
    return out;
}

}  // namespace echo::kits
