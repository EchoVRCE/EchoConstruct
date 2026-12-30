#include <echo/scripting/script_const_export.hpp>
#include <echo/foundation/keys.hpp>
#include <algorithm>
#include <cstdio>
#include <string>

namespace echo::script {
namespace {

constexpr u8          kSiteFormat = 1;
constexpr std::size_t kSiteBytes = 26;

Diagnostic refuse(std::string code, std::string subject, std::string message) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = std::move(code);
    d.subject = std::move(subject);
    d.message = std::move(message);
    return d;
}

template <class R>
void add_all(Status& status, const R& refused) {
    for (const Diagnostic& d : refused.diagnostics()) status.add(d);
}

void put32(std::vector<u8>& out, u32 v) {
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<u8>(v >> (8 * i)));
}

u32 get32(std::span<const u8> b, std::size_t at) {
    return u32{b[at]} | u32{b[at + 1]} << 8 | u32{b[at + 2]} << 16 | u32{b[at + 3]} << 24;
}

std::string hex16(u64 v) {
    char buf[17];
    std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(v));
    return buf;
}

}  // namespace

std::vector<u8> encode_const_site(const ConstSite& s) {
    std::vector<u8> out;
    out.reserve(kSiteBytes);
    out.push_back(kSiteFormat);
    out.push_back(static_cast<u8>(s.kind));
    put32(out, s.insn_rva);
    put32(out, s.insn_end_rva);
    put32(out, s.file_offset);
    out.push_back(s.width);
    put32(out, s.target_rva);
    out.push_back(s.load_width);
    out.push_back(s.lane);
    put32(out, s.rdata_refs);
    out.push_back(s.imm_sign_extended ? 1 : 0);
    return out;
}

std::optional<ConstSite> decode_const_site(std::span<const u8> b) {
    if (b.size() != kSiteBytes || b[0] != kSiteFormat || b[25] > 1) return std::nullopt;
    const auto kind = static_cast<ConstSiteKind>(b[1]);
    if (kind != ConstSiteKind::Imm && kind != ConstSiteKind::Rdata) return std::nullopt;
    ConstSite s;
    s.kind = kind;
    s.insn_rva = get32(b, 2);
    s.insn_end_rva = get32(b, 6);
    s.file_offset = get32(b, 10);
    s.width = b[14];
    s.target_rva = get32(b, 15);
    s.load_width = b[19];
    s.lane = b[20];
    s.rdata_refs = get32(b, 21);
    s.imm_sign_extended = b[25] != 0;
    return s;
}

Result<model::ScriptConstEdit> script_const_edit(const LiftFacts& facts, u64 asset, std::string_view node,
                                                 std::string_view port, u64 new_bits) {
    Result<ConstEdit> edit = author_const_edit(facts, asset, node, port, new_bits);
    if (!edit.ok()) return std::vector<Diagnostic>(edit.diagnostics().begin(), edit.diagnostics().end());
    const auto c = std::find_if(facts.constants.begin(), facts.constants.end(), [&](const LiftedConstant& k) {
        return k.dst_node == node && k.dst_port == port && k.site;
    });
    if (c == facts.constants.end()) {
        return std::vector<Diagnostic>{refuse("SCR.PATCH.NO_CONSTANT", std::string(node) + "." + std::string(port),
                                              "the lift holds no located constant for this port.")};
    }
    return model::ScriptConstEdit{asset, std::string(node), std::string(port), edit.value().new_bits,
                                  encode_const_site(*c->site)};
}

Status apply_script_const_edits(const model::Document& doc, const std::filesystem::path& corpus,
                                std::string_view map_name, std::vector<ShippedScript>& shipped, ConstExportMutant mutant) {
    if (doc.script_const_edits.empty()) return {};
    const std::vector<u64> running = script_assets(doc);
    return apply_script_const_edits(doc.script_const_edits, running, corpus, map_name, shipped, mutant);
}

Status apply_script_const_edits(std::span<const model::ScriptConstEdit> edits, std::span<const u64> running,
                                const std::filesystem::path& corpus, std::string_view map_name,
                                std::vector<ShippedScript>& shipped, ConstExportMutant mutant) {
    Status status;
    for (std::size_t first = 0; first < edits.size();) {
        const u64   asset = edits[first].asset;
        std::size_t last = first;
        while (last < edits.size() && edits[last].asset == asset) ++last;
        const std::span<const model::ScriptConstEdit> group = edits.subspan(first, last - first);
        first = last;

        const std::string subject = hex16(asset);
        if (!std::binary_search(running.begin(), running.end(), asset)) {
            status.add(refuse("SCR.CONST.NOT_RUN", subject,
                              "no script row of this level runs the script these constant edits change, so they "
                              "would never reach the game."));
            continue;
        }
        // Export needs only each edited constant's site, so the facts hold just those constants.
        LiftFacts              facts;
        std::vector<ConstEdit> wanted;
        facts.asset = subject;
        bool sites_ok = true;
        for (const model::ScriptConstEdit& e : group) {
            std::optional<ConstSite> site = decode_const_site(e.site);
            if (!site) {
                status.add(refuse("SCR.CONST.SITE", e.node + "." + e.port,
                                  "the stored edit's constant site does not decode; author the edit again."));
                sites_ok = false;
                continue;
            }
            LiftedConstant c;
            c.dst_node = e.node;
            c.dst_port = e.port;
            c.is_rdata = site->kind == ConstSiteKind::Rdata;
            c.site = std::move(site);
            facts.constants.push_back(std::move(c));
            wanted.push_back({asset, e.node, e.port, e.new_bits});
        }
        if (!sites_ok || mutant == ConstExportMutant::SkipApply) continue;

        // A re-keyed copy keeps every site: the rekey rewrites only imm64s in place.
        const auto ships = std::find_if(shipped.begin(), shipped.end(), [&](const ShippedScript& s) { return s.source_asset == asset; });
        if (ships != shipped.end()) {
            Result<std::vector<u8>> patched = apply_const_edits(ships->dll, facts, wanted);
            if (!patched.ok()) add_all(status, patched);
            else ships->dll = std::move(patched.value());
            continue;
        }
        Result<std::optional<LevelScriptDll>> level_dll = level_script_dll(corpus, asset);
        if (!level_dll.ok()) {
            add_all(status, level_dll);
            continue;
        }
        if (!level_dll.value()) {
            status.add(refuse("SCR.CONST.NO_DLL", subject, "the corpus holds no DLL for the script these constant edits change."));
            continue;
        }
        Result<keys::MapScopedKey> key = keys::map_scoped(map_name, "patched/" + subject);
        if (!key.ok()) {
            add_all(status, key);
            continue;
        }
        Result<std::vector<u8>> patched = apply_const_edits(std::move(level_dll.value()->dll), facts, wanted);
        if (!patched.ok()) {
            add_all(status, patched);
            continue;
        }
        shipped.push_back({asset, static_cast<u64>(key.value().hash), std::move(patched.value()), 0});
    }
    return status;
}

}  // namespace echo::script
