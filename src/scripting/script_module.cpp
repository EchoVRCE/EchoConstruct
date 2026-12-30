#include <echo/scripting/script_module.hpp>

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace echo::script {
namespace {

// A refusal that names an address is read by a person deciding whether the refusal is real, so the
// base has to be the one the prefix claims. This existed as `"0x" + std::to_string(v)`, which prints
// DECIMAL after an `0x`: 0x7410 was published as `0x29712`, and that cost real time to chase.
std::string hex(u64 v) {
    char b[19];
    std::snprintf(b, sizeof(b), "0x%llx", static_cast<unsigned long long>(v));
    return b;
}

Diagnostic block(std::string code, std::string subject, std::string message) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = std::move(code);
    d.subject = std::move(subject);
    d.message = std::move(message);
    return d;
}

// Bounds-checked little-endian reads. `scripting` may not include codec_bytes/* -- the byte-level
// firewall (layers.txt) keeps that header inside `codecs` -- so the reads are here, and they are
// checked rather than cast: every one of these offsets comes from the file being parsed.
class Cursor {
public:
    Cursor(std::span<const u8> b) : b_(b) {}

    bool ok() const noexcept { return ok_; }

    u8  u8_at(std::size_t o) { return read<u8>(o); }
    u16 u16_at(std::size_t o) { return read<u16>(o); }
    u32 u32_at(std::size_t o) { return read<u32>(o); }
    u64 u64_at(std::size_t o) { return read<u64>(o); }
    i32 i32_at(std::size_t o) { return static_cast<i32>(read<u32>(o)); }
    i16 i16_at(std::size_t o) { return static_cast<i16>(read<u16>(o)); }

    // A NUL-terminated latin-1 string. An unterminated one is a parse failure, not a truncation.
    std::string cstr_at(std::size_t o) {
        std::size_t e = o;
        while (e < b_.size() && b_[e] != 0) ++e;
        if (e >= b_.size()) {
            ok_ = false;
            return {};
        }
        return std::string(reinterpret_cast<const char*>(b_.data() + o), e - o);
    }

    std::size_t size() const noexcept { return b_.size(); }

private:
    template <class T>
    T read(std::size_t o) {
        T v{};
        if (o + sizeof(T) > b_.size()) {
            ok_ = false;
            return v;
        }
        std::memcpy(&v, b_.data() + o, sizeof(T));
        return v;
    }

    std::span<const u8> b_;
    bool                ok_{true};
};

std::string hex16(u64 v) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string s(16, '0');
    for (int i = 15; i >= 0; --i) {
        s[static_cast<std::size_t>(i)] = kDigits[v & 0xF];
        v >>= 4;
    }
    return s;
}

constexpr u16 kSPub32   = 0x110E;
constexpr u16 kSGData32 = 0x110D;
constexpr u16 kSLData32 = 0x110C;
constexpr u16 kSGProc32 = 0x1110;
constexpr u16 kSLProc32 = 0x110F;
constexpr u16 kSRegRel32 = 0x1111;
constexpr u16 kLfModifier  = 0x1001;
constexpr u16 kLfPointer   = 0x1002;
constexpr u16 kLfClass     = 0x1504;
constexpr u16 kLfStructure = 0x1505;

// Bytes that follow a CodeView numeric leaf's 2-byte tag; absent for a tag this reader does not model.
std::optional<std::size_t> numeric_leaf_tail(u16 tag) {
    if (tag < 0x8000) return 0;
    switch (tag) {
        case 0x8000: return 1;
        case 0x8001: case 0x8002: return 2;
        case 0x8003: case 0x8004: return 4;
        case 0x8009: case 0x800A: return 8;
        default: return std::nullopt;
    }
}

std::optional<u64> parse_hex_id(std::string_view hex) {
    if (hex.empty() || hex.size() > 16) return std::nullopt;
    u64 v = 0;
    for (const char ch : hex) {
        u64 d;
        if (ch >= '0' && ch <= '9') d = static_cast<u64>(ch - '0');
        else if (ch >= 'a' && ch <= 'f') d = static_cast<u64>(ch - 'a') + 10;
        else return std::nullopt;
        v = (v << 4) | d;
    }
    return v;
}

}  // namespace

Result<ScriptModule> ScriptModule::open(std::vector<u8> container, std::string asset, ModuleReadOptions options) {
    Result<ScriptModule> out;
    ScriptModule m;
    m.options_ = options;
    m.bytes_ = std::move(container);
    m.asset_ = std::move(asset);

    Cursor c{m.bytes_};
    if (m.bytes_.size() < 24) {
        out.add(block("SCR.PKG.TOO_SHORT", m.asset_,
                      "the container is " + std::to_string(m.bytes_.size()) +
                          " bytes; the header alone is 24."));
        return out;
    }
    const u64 lo = c.u64_at(0);
    const u64 hi = c.u64_at(8);
    const u64 dll_size = c.u32_at(16);
    const std::size_t p = 20 + static_cast<std::size_t>(dll_size);
    if (!c.ok() || p + 4 > m.bytes_.size()) {
        out.add(block("SCR.PKG.DLL_SIZE_OVERRUNS", m.asset_,
                      "dll_size " + std::to_string(dll_size) + " overruns the " +
                          std::to_string(m.bytes_.size()) + "-byte container."));
        return out;
    }
    const u64 pdb_size = c.u32_at(p);
    const std::size_t end = p + 4 + static_cast<std::size_t>(pdb_size);
    if (!c.ok() || end != m.bytes_.size()) {
        out.add(block("SCR.PKG.NOT_CLOSED", m.asset_,
                      "the declared sizes consume " + std::to_string(end) + " of " +
                          std::to_string(m.bytes_.size()) +
                          " bytes. A container closes at EOF exactly; a remainder means the layout "
                          "is not the one this reader models."));
        return out;
    }
    m.dll_off_ = 20;
    m.dll_size_ = static_cast<std::size_t>(dll_size);
    m.pdb_off_ = p + 4;
    m.pdb_size_ = static_cast<std::size_t>(pdb_size);
    m.pdb_stem_ = hex16(lo) + hex16(hi);

    Status st = m.parse_pe();
    if (!st.ok()) {
        for (const Diagnostic& d : st.diagnostics()) out.add(d);
        return out;
    }
    st = m.parse_pdb();
    if (!st.ok()) {
        for (const Diagnostic& d : st.diagnostics()) out.add(d);
        return out;
    }
    return Result<ScriptModule>{std::move(m)};
}

std::optional<std::size_t> ScriptModule::rva_to_offset(u32 rva) const {
    for (const PeSection& s : sections_) {
        const u32 span = std::max(s.virtual_size, s.raw_size);
        if (rva < s.virtual_address || rva - s.virtual_address >= span) continue;
        const u32 delta = rva - s.virtual_address;
        if (delta >= s.raw_size) return std::nullopt;   // in the virtual tail, not on disk
        return dll_off_ + s.raw_pointer + delta;
    }
    return std::nullopt;
}

Status ScriptModule::parse_pe() {
    Status st;
    Cursor c{dll()};

    if (c.u16_at(0) != 0x5A4D) {
        st.add(block("SCR.PE.NOT_MZ", asset_, "the DLL does not begin with MZ."));
        return st;
    }
    const u32 lfanew = c.u32_at(0x3C);
    if (!c.ok() || c.u32_at(lfanew) != 0x4550) {
        st.add(block("SCR.PE.NOT_PE", asset_, "no PE\\0\\0 signature at e_lfanew."));
        return st;
    }
    const std::size_t coff = static_cast<std::size_t>(lfanew) + 4;
    const u16 machine = c.u16_at(coff);
    const u16 nsec = c.u16_at(coff + 2);
    const u16 opt_size = c.u16_at(coff + 16);
    const std::size_t opt = coff + 20;
    if (!c.ok() || c.u16_at(opt) != 0x20B) {
        st.add(block("SCR.PE.NOT_PE32PLUS", asset_,
                     "the optional header magic is not 0x20B. The conforming-DLL contract is PE32+ "
                     "(06 s6.2.8), pinned by three independent witnesses."));
        return st;
    }
    if (machine != 0x8664) {
        st.add(block("SCR.PE.WRONG_MACHINE", asset_,
                     "machine is " + hex(machine) + ", not 0x8664."));
        return st;
    }
    const u32 ndd = c.u32_at(opt + 108);
    if (!c.ok() || ndd > 32) {
        st.add(block("SCR.PE.BAD_DATA_DIRECTORIES", asset_,
                     "NumberOfRvaAndSizes is " + std::to_string(ndd) + "."));
        return st;
    }

    const std::size_t sh = opt + opt_size;
    sections_.reserve(nsec);
    for (u16 i = 0; i < nsec; ++i) {
        const std::size_t o = sh + static_cast<std::size_t>(i) * 40;
        PeSection s;
        char nm[9] = {};
        for (int k = 0; k < 8; ++k) nm[k] = static_cast<char>(c.u8_at(o + static_cast<std::size_t>(k)));
        s.name = nm;
        while (!s.name.empty() && s.name.back() == '\0') s.name.pop_back();
        s.virtual_size = c.u32_at(o + 8);
        s.virtual_address = c.u32_at(o + 12);
        s.raw_size = c.u32_at(o + 16);
        s.raw_pointer = c.u32_at(o + 20);
        sections_.push_back(std::move(s));
    }
    if (!c.ok()) {
        st.add(block("SCR.PE.TRUNCATED_SECTION_TABLE", asset_,
                     "the section table runs past the end of the DLL."));
        return st;
    }

    // EXCEPTION (data directory 3) is RUNTIME_FUNCTION[]: the authoritative function bounds.
    if (ndd > 3) {
        const u32 rva = c.u32_at(opt + 112 + 3 * 8);
        const u32 size = c.u32_at(opt + 112 + 3 * 8 + 4);
        const std::optional<std::size_t> off = rva_to_offset(rva);
        if (rva && off) {
            Cursor pc{bytes_};
            const u32 count = size / 12;
            pdata_.reserve(count);
            for (u32 i = 0; i < count; ++i) {
                const std::size_t o = *off + static_cast<std::size_t>(i) * 12;
                pdata_.emplace(pc.u32_at(o), pc.u32_at(o + 4));
            }
            if (!pc.ok()) {
                st.add(block("SCR.PE.TRUNCATED_PDATA", asset_,
                             "RUNTIME_FUNCTION[] runs past the end of its section."));
                return st;
            }
        }
    }

    // EXPORT (data directory 0). The contract is EXACTLY ONE export named `setup_bindings`.
    if (ndd > 0) {
        const u32 rva = c.u32_at(opt + 112);
        const std::optional<std::size_t> off = rva_to_offset(rva);
        if (rva && off) {
            Cursor ec{bytes_};
            const u32 n_names = ec.u32_at(*off + 24);
            const u32 names_rva = ec.u32_at(*off + 32);
            const std::optional<std::size_t> names_off = rva_to_offset(names_rva);
            if (names_off) {
                for (u32 i = 0; i < n_names && i < 1024; ++i) {
                    const u32 nr = ec.u32_at(*names_off + static_cast<std::size_t>(i) * 4);
                    const std::optional<std::size_t> no = rva_to_offset(nr);
                    if (!no) continue;
                    exports_.push_back(ec.cstr_at(*no));
                }
            }
            if (!ec.ok()) {
                st.add(block("SCR.PE.TRUNCATED_EXPORTS", asset_,
                             "the export directory runs past the end of its section."));
                return st;
            }
        }
    }
    return st;
}

Status ScriptModule::parse_pdb() {
    Status st;
    const std::span<const u8> p = pdb();
    Cursor c{p};

    static constexpr char kMagic[] = "Microsoft C/C++ MSF 7.00\r\n\x1a"
                                     "DS";
    if (p.size() < 56 || std::memcmp(p.data(), kMagic, 28) != 0) {
        st.add(block("SCR.PDB.NOT_MSF7", asset_, "the PDB is not an MSF 7.00 container."));
        return st;
    }
    const u32 bs = c.u32_at(32);
    const u32 nblk = c.u32_at(40);
    const u32 dir_bytes = c.u32_at(44);
    const u32 blockmap = c.u32_at(52);
    if (!c.ok() || bs == 0 || static_cast<u64>(nblk) * bs != p.size()) {
        st.add(block("SCR.PDB.BAD_SUPERBLOCK", asset_,
                     "NumBlocks * BlockSize does not equal the PDB's size."));
        return st;
    }

    const auto block_span = [&](u32 b) -> std::optional<std::size_t> {
        if (b >= nblk) return std::nullopt;
        return static_cast<std::size_t>(b) * bs;
    };

    const u32 nd = (dir_bytes + bs - 1) / bs;
    std::vector<u8> dir;
    dir.reserve(static_cast<std::size_t>(nd) * bs);
    for (u32 i = 0; i < nd; ++i) {
        const u32 b = c.u32_at(static_cast<std::size_t>(blockmap) * bs + static_cast<std::size_t>(i) * 4);
        const std::optional<std::size_t> o = block_span(b);
        if (!c.ok() || !o) {
            st.add(block("SCR.PDB.BAD_BLOCK_MAP", asset_,
                         "the stream directory names block " + std::to_string(b) + " of " +
                             std::to_string(nblk) + "."));
            return st;
        }
        dir.insert(dir.end(), p.begin() + static_cast<std::ptrdiff_t>(*o),
                   p.begin() + static_cast<std::ptrdiff_t>(*o + bs));
    }
    dir.resize(dir_bytes);

    Cursor dc{dir};
    const u32 ns = dc.u32_at(0);
    if (!dc.ok() || ns > 1u << 20) {
        st.add(block("SCR.PDB.BAD_STREAM_COUNT", asset_,
                     "the stream directory declares " + std::to_string(ns) + " streams."));
        return st;
    }
    std::vector<u32> sizes(ns);
    for (u32 i = 0; i < ns; ++i) sizes[i] = dc.u32_at(4 + static_cast<std::size_t>(i) * 4);

    std::vector<std::vector<u8>> streams(ns);
    std::size_t cur = 4 + static_cast<std::size_t>(ns) * 4;
    for (u32 i = 0; i < ns; ++i) {
        const u32 sz = sizes[i];
        const u32 k = sz == 0xFFFFFFFFu ? 0u : (sz + bs - 1) / bs;
        std::vector<u8>& s = streams[i];
        s.reserve(static_cast<std::size_t>(k) * bs);
        for (u32 j = 0; j < k; ++j) {
            const u32 b = dc.u32_at(cur + static_cast<std::size_t>(j) * 4);
            const std::optional<std::size_t> o = block_span(b);
            if (!dc.ok() || !o) {
                st.add(block("SCR.PDB.BAD_STREAM_BLOCK", asset_,
                             "stream " + std::to_string(i) + " names block " + std::to_string(b) +
                                 " of " + std::to_string(nblk) + "."));
                return st;
            }
            s.insert(s.end(), p.begin() + static_cast<std::ptrdiff_t>(*o),
                     p.begin() + static_cast<std::ptrdiff_t>(*o + bs));
        }
        cur += static_cast<std::size_t>(k) * 4;
        if (sz != 0xFFFFFFFFu && s.size() > sz) s.resize(sz);
    }
    if (cur != dir_bytes) {
        st.add(block("SCR.PDB.DIRECTORY_NOT_CONSUMED", asset_,
                     "the stream directory's block lists consume " + std::to_string(cur) + " of " +
                         std::to_string(dir_bytes) + " declared bytes."));
        return st;
    }
    if (ns <= 3) {
        st.add(block("SCR.PDB.NO_DBI", asset_, "the PDB has no stream 3 (DBI)."));
        return st;
    }

    // ---- DBI (stream 3): the symbol-record stream index and the module list ----
    Cursor bc{streams[3]};
    if (streams[3].size() < 64) {
        st.add(block("SCR.PDB.SHORT_DBI", asset_, "the DBI stream is shorter than its header."));
        return st;
    }
    const u16 symrec = bc.u16_at(20);
    const i32 modinfo_sz = bc.i32_at(24);
    if (!bc.ok() || modinfo_sz < 0) {
        st.add(block("SCR.PDB.BAD_DBI", asset_, "the DBI header did not read."));
        return st;
    }

    const auto add_symbol = [&](const std::string& nm, u16 seg, u32 off, std::optional<u32> len) {
        if (seg == 0 || seg > sections_.size()) return;
        const u32 rva = sections_[seg - 1u].virtual_address + off;
        symbols_[nm] = rva;
        if (len) proc_len_[nm] = *len;
    };

    // ---- the symbol-record stream: S_PUB32 (only `setup_bindings` is one) and the data symbols
    //      that carry the <CLASS>::<port>_offset table.
    if (symrec < ns) {
        Cursor sc{streams[symrec]};
        const std::size_t n = streams[symrec].size();
        std::size_t o = 0;
        while (o + 4 <= n) {
            const u16 len = sc.u16_at(o);
            const u16 kind = sc.u16_at(o + 2);
            if (!sc.ok() || len < 2) break;
            const std::size_t body = o + 4;
            if (kind == kSPub32 && body + 10 <= n) {
                add_symbol(sc.cstr_at(body + 10), sc.u16_at(body + 8), sc.u32_at(body + 4),
                           std::nullopt);
            } else if ((kind == kSGData32 || kind == kSLData32) && body + 10 <= n) {
                const u16 seg = sc.u16_at(body + 8);
                const u32 off = sc.u32_at(body + 4);
                const std::string nm = sc.cstr_at(body + 10);
                if (seg != 0 && seg <= sections_.size()) {
                    data_[nm] = sections_[seg - 1u].virtual_address + off;
                }
            }
            o += 2u + len;
        }
    }

    // ---- TPI (stream 2): the class a frame local is typed as; pointers and modifiers resolve to their referent.
    std::vector<std::pair<u16, std::size_t>> type_records;   // (leaf kind, leaf body offset), indexed from tpi_begin
    u32 tpi_begin = 0;
    if (options_.frame_locals && ns > 2) {
        Cursor tc{streams[2]};
        const u32 header = tc.u32_at(4);
        tpi_begin = tc.u32_at(8);
        std::size_t r = header;
        while (tc.ok() && r + 4 <= streams[2].size()) {
            const u16 len = tc.u16_at(r);
            if (len < 2) break;
            type_records.emplace_back(tc.u16_at(r + 2), r + 4);
            r += 2u + len;
        }
    }
    const auto class_name = [&](u32 ti) -> std::string {
        Cursor tc{streams[2]};
        for (int hop = 0; hop < 8 && ti >= tpi_begin && ti - tpi_begin < type_records.size(); ++hop) {
            const auto [kind, body] = type_records[ti - tpi_begin];
            if (kind == kLfPointer || kind == kLfModifier) {
                ti = tc.u32_at(body);
                continue;
            }
            if (kind != kLfClass && kind != kLfStructure) return {};
            const std::optional<std::size_t> tail = numeric_leaf_tail(tc.u16_at(body + 16));
            if (!tail) return {};
            std::string name = tc.cstr_at(body + 18 + *tail);
            return tc.ok() ? name : std::string{};
        }
        return {};
    };

    // ---- every module symbol stream: S_GPROC32 / S_LPROC32. These are the useful ones --
    //      execute_node_*, next_node, expression_* -- and PROCSYM32 carries the proc's LENGTH.
    std::size_t o = 64;
    const std::size_t mod_end = 64 + static_cast<std::size_t>(modinfo_sz);
    while (o + 64 <= mod_end && o + 64 <= streams[3].size()) {
        const i16 stream_index = bc.i16_at(o + 34);
        std::size_t q = o + 64;
        const std::string mod_name = bc.cstr_at(q);
        q += mod_name.size() + 1;
        const std::string obj_name = bc.cstr_at(q);
        q += obj_name.size() + 1;
        q = (q + 3) & ~static_cast<std::size_t>(3);
        if (!bc.ok()) break;

        if (stream_index >= 0 && static_cast<u32>(stream_index) < ns) {
            module_streams_.push_back(static_cast<u32>(stream_index));
            const std::vector<u8>& s = streams[static_cast<u32>(stream_index)];
            Cursor mc{s};
            std::size_t r = 4;   // the CV signature
            std::string proc;
            while (r + 4 <= s.size()) {
                const u16 len = mc.u16_at(r);
                const u16 kind = mc.u16_at(r + 2);
                if (!mc.ok() || len < 2) break;
                const std::size_t body = r + 4;
                if ((kind == kSGProc32 || kind == kSLProc32) && body + 35 <= s.size()) {
                    proc = mc.cstr_at(body + 35);
                    add_symbol(proc, mc.u16_at(body + 32), mc.u32_at(body + 28), mc.u32_at(body + 12));
                } else if (kind == kSRegRel32 && options_.frame_locals && body + 10 <= s.size()) {
                    const std::string local = mc.cstr_at(body + 10);
                    std::optional<u64> node;
                    if (local.starts_with("node_")) node = parse_hex_id(std::string_view(local).substr(5));
                    else if (const auto digits = node_body_digits(proc); local == "node" && digits)
                        node = parse_hex_id(*digits);
                    if (node) {
                        std::string cls = class_name(mc.u32_at(body + 4));
                        if (!cls.empty()) node_classes_.try_emplace(*node, std::move(cls));
                    }
                }
                r += 2u + len;
            }
        }
        o = q;
    }

    pdb_streams_ = std::move(streams);
    symbol_rvas_.reserve(symbols_.size());
    for (const auto& kv : symbols_) symbol_rvas_.push_back(kv.second);
    std::sort(symbol_rvas_.begin(), symbol_rvas_.end());
    symbol_rvas_.erase(std::unique(symbol_rvas_.begin(), symbol_rvas_.end()), symbol_rvas_.end());

    return st;
}

Result<std::span<const u8>> ScriptModule::function_body(std::string_view name) const {
    Result<std::span<const u8>> out;
    const auto it = symbols_.find(std::string(name));
    if (it == symbols_.end()) {
        out.add(block("SCR.PDB.NO_SUCH_SYMBOL", asset_,
                      "the PDB names no symbol `" + std::string(name) + "`."));
        return out;
    }
    const u32 begin = it->second;

    // .pdata is authoritative. PROCSYM32's length is the fallback. A symbol with neither is refused
    // rather than bounded by the next symbol, because "the next symbol" is a guess and this is the
    // input to a lifter.
    u32 end = 0;
    const auto pd = pdata_.find(begin);
    if (pd != pdata_.end()) {
        end = pd->second;
    } else {
        const auto pl = proc_len_.find(std::string(name));
        if (pl != proc_len_.end()) {
            end = begin + pl->second;
        } else {
            // ★ THIRD SOURCE, and it is VALIDATED rather than assumed. x64 requires a
            //   RUNTIME_FUNCTION[] row only for a function with unwind data, so a LEAF -- no calls,
            //   no frame, no callee-saved registers -- legitimately has none; and some of those
            //   carry only a public symbol, with no PROCSYM32 length. That is a whole SHAPE of
            //   function this reader was blind to, not a few stragglers: 3,349 `?Get@` bodies and
            //   750 of 8,049 `?Bind@` bodies, refused for ten stages as if it were corpus noise.
            //
            //   The next symbol alone WOULD be a guess. What makes this a reading is the check: the
            //   candidate region must end in a `ret` (C3), after trimming the `int3` (CC) alignment
            //   padding the linker inserts between functions. A region that does not end in a
            //   return is not one function and is REFUSED, exactly as before.
            const auto nx = std::upper_bound(symbol_rvas_.begin(), symbol_rvas_.end(), begin);
            bool bounded = false;
            u32 tail_rva = 0;
            u64 tail_byte = 0;
            // A refusal that says only "not a ret" cannot be acted on. The opening bytes are what
            // tell a reader whether the region is a function this reader mis-bounded or something
            // that was never a function body at all.
            std::string head_bytes;
            if (const std::optional<std::size_t> hb = rva_to_offset(begin)) {
                for (std::size_t k = 0; k < 6 && *hb + k < bytes_.size(); ++k)
                    head_bytes += hex(bytes_[*hb + k]) + " ";
            }
            if (nx != symbol_rvas_.end()) {
                const std::optional<std::size_t> b0 = rva_to_offset(begin);
                const std::optional<std::size_t> b1 = rva_to_offset(*nx - 1);
                if (b0 && b1 && *b1 >= *b0) {
                    std::size_t last = *b1;
                    // ★ TWO padding bytes, not one. MSVC pads BETWEEN functions with `int3` and
                    //   AFTER a body whose switch jump table follows it in .text with `nop`.
                    //   Trimming only 0xCC read that nop as the last instruction and refused a
                    //   function that plainly ends in `ret`. Found by pointing this reader at our
                    //   OWN emitted `Get`, whose bounds were already known -- which is the one
                    //   population where a refusal can be checked against the truth.
                    //   The acceptance is unchanged and still does the work: over-trimming cannot
                    //   pass, because what is uncovered must be a `ret`.
                    while (last > *b0 && (bytes_[last] == 0xCC || bytes_[last] == 0x90)) --last;
                    // ★ AND A SWITCH'S JUMP TABLE SITS IN .text, right after the body that uses it,
                    //   so the region's last bytes are DATA and no amount of padding-trimming
                    //   reaches the `ret`. Trimming it is still a reading rather than a guess: every
                    //   dword removed must be an RVA pointing back INSIDE this function, ahead of
                    //   the table, and what is uncovered must still be a `ret`. Data that is not a
                    //   jump table does not satisfy that, and a body with no table trims nothing.
                    //   ★ This is the shape an expression `Get` has BY CONSTRUCTION -- it switches
                    //     on the value type -- so it is the shape this reader was most blind to
                    //     exactly where it was most needed.
                    const u32 table_end_rva = begin + static_cast<u32>(last - *b0) + 1u;
                    if (bytes_[last] != 0xC3 && table_end_rva % 4 == 0) {
                        std::size_t t = last + 1;
                        std::size_t entries = 0;
                        while (t >= *b0 + 4 && entries < 4096) {
                            u32 target = 0;
                            std::memcpy(&target, &bytes_[t - 4], sizeof(target));
                            const u32 here = begin + static_cast<u32>((t - 4) - *b0);
                            if (target <= begin || target >= here) break;
                            t -= 4;
                            ++entries;
                        }
                        if (entries > 0 && t > *b0) {
                            std::size_t before = t - 1;
                            while (before > *b0 && (bytes_[before] == 0xCC || bytes_[before] == 0x90))
                                --before;
                            if (bytes_[before] == 0xC3) last = before;
                        }
                    }
                    // ★ `ret imm16` (C2 iw) IS a return, and refusing it was reading 901 `Get`
                    //   bodies as UNREADABLE when every one of them is three bytes -- `c2 00 00`
                    //   followed by int3 -- an expression that takes no inputs at all. That is the
                    //   difference between "we cannot see this type's contract" and "this type's
                    //   contract is empty", and the first was carried for stages in place of the
                    //   second. The immediate is part of the instruction, so the bound is the same.
                    const bool ret_imm16 = last >= *b0 + 2 && bytes_[last - 2] == 0xC2;
                    tail_rva = begin + static_cast<u32>(last - *b0);
                    tail_byte = bytes_[last];
                    if (bytes_[last] == 0xC3 || ret_imm16) {
                        end = begin + static_cast<u32>(last - *b0) + 1u;
                        bounded = true;
                    }
                }
            }
            if (!bounded) {
                out.add(block("SCR.PE.NO_FUNCTION_BOUNDS", asset_,
                              "`" + std::string(name) + "` at RVA " + hex(begin) +
                                  " has no RUNTIME_FUNCTION[] row and no PROCSYM32 length, and the "
                                  "region up to the next symbol (" +
                                  (nx == symbol_rvas_.end() ? std::string("none") : hex(*nx)) +
                                  ") does not end in a `ret` after trimming padding: the last "
                                  "non-padding byte is " + hex(tail_byte) + " at " + hex(tail_rva) +
                                  ", and the region opens " + head_bytes +
                                  ". It is refused rather than guessed."));
                return out;
            }
        }
    }
    if (end <= begin) {
        out.add(block("SCR.PE.EMPTY_FUNCTION", asset_,
                      "`" + std::string(name) + "` has end <= begin."));
        return out;
    }
    const std::optional<std::size_t> off = rva_to_offset(begin);
    const std::optional<std::size_t> off_end = rva_to_offset(end - 1);
    if (!off || !off_end) {
        out.add(block("SCR.PE.FUNCTION_NOT_ON_DISK", asset_,
                      "`" + std::string(name) + "` is not inside any section's raw data."));
        return out;
    }
    return Result<std::span<const u8>>{
        std::span<const u8>{bytes_.data() + *off, end - begin}};
}

std::optional<u32> ScriptModule::symbol_rva(std::string_view name) const {
    const auto it = symbols_.find(std::string(name));
    if (it == symbols_.end()) return std::nullopt;
    return it->second;
}

std::optional<u32> ScriptModule::read_u32_at_rva(u32 rva) const {
    const std::optional<std::size_t> off = rva_to_offset(rva);
    if (!off || *off + 4 > bytes_.size()) return std::nullopt;
    u32 v = 0;
    std::memcpy(&v, bytes_.data() + *off, sizeof(v));
    return v;
}

std::optional<std::span<const u8>> ScriptModule::bytes_at_rva(u32 rva) const {
    for (const PeSection& s : sections_) {
        if (rva < s.virtual_address) continue;
        const u32 d = rva - s.virtual_address;
        if (d >= s.raw_size) continue;
        return std::span<const u8>{bytes_.data() + dll_off_ + s.raw_pointer + d, s.raw_size - d};
    }
    return std::nullopt;
}

std::string ScriptModule::symbol_dump() const {
    std::vector<std::string> lines;
    lines.reserve(symbols_.size() + proc_len_.size() + data_.size() + pdata_.size());
    const auto add = [&](const char* kind, std::string_view key, const std::string& value) {
        lines.push_back(std::string(kind) + '\t' + std::string(key) + '\t' + value + '\n');
    };
    for (const auto& [name, rva] : symbols_) add("sym", name, hex(rva));
    for (const auto& [name, len] : proc_len_) add("len", name, std::to_string(len));
    for (const auto& [name, rva] : data_) add("data", name, hex(rva));
    for (const auto& [begin, end] : pdata_) add("func", hex(begin), hex(end));
    std::sort(lines.begin(), lines.end());
    std::string out;
    for (const std::string& line : lines) out += line;
    return out;
}

std::vector<u64> ScriptModule::node_ids() const {
    static constexpr std::string_view kPrefix = "execute_node_";
    std::vector<u64> out;
    for (const auto& kv : symbols_) {
        if (kv.first.size() <= kPrefix.size() ||
            kv.first.compare(0, kPrefix.size(), kPrefix) != 0) {
            continue;
        }
        if (const auto v = parse_hex_id(std::string_view(kv.first).substr(kPrefix.size()))) out.push_back(*v);
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

std::vector<std::pair<u64, std::string>> ScriptModule::wired_ports() const {
    static constexpr std::string_view kPrefix = "expression_";
    std::vector<std::pair<u64, std::string>> out;
    for (const auto& kv : symbols_) {
        if (kv.first.size() <= kPrefix.size() ||
            kv.first.compare(0, kPrefix.size(), kPrefix) != 0) {
            continue;
        }
        const std::string rest = kv.first.substr(kPrefix.size());
        const std::size_t us = rest.find('_');
        if (us == 0 || us == std::string::npos || us > 16) continue;
        u64 v = 0;
        bool good = true;
        for (std::size_t i = 0; i < us; ++i) {
            const char ch = rest[i];
            u64 d;
            if (ch >= '0' && ch <= '9') d = static_cast<u64>(ch - '0');
            else if (ch >= 'a' && ch <= 'f') d = static_cast<u64>(ch - 'a') + 10;
            else { good = false; break; }
            v = (v << 4) | d;
        }
        if (!good) continue;
        out.emplace_back(v, rest.substr(us + 1));
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::optional<std::string_view> node_body_digits(std::string_view proc) {
    static constexpr std::string_view kNode = "execute_node_", kClip = "execute_timeline_", kClipEnd = "_node";
    std::string_view digits;
    if (proc.starts_with(kNode)) digits = proc.substr(kNode.size());
    else if (proc.starts_with(kClip) && proc.ends_with(kClipEnd) && proc.size() > kClip.size() + kClipEnd.size())
        digits = proc.substr(kClip.size(), proc.size() - kClip.size() - kClipEnd.size());
    if (digits.empty() || digits.size() > 16 || digits.find_first_not_of("0123456789abcdef") != std::string_view::npos)
        return std::nullopt;
    return digits;
}

}  // namespace echo::script
