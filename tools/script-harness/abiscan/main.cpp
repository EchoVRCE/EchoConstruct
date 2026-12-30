// SCR-ABI: the two layouts an emitted node body needs, read from the SHIPPED WINDOWS PDBs and
// cross-checked against the SHIPPED WINDOWS MACHINE CODE.
//
// ★ WHY NOT THE ARM64 BUILD. It carries both structs with better names, and its numbers are wrong
//   here: different architecture, different build, different member sizes. Structure ports; offsets
//   do not. Every number this tool prints comes from a Windows PDB or a Windows instruction stream.
//
// TWO SOURCES PER LAYOUT, because one source cannot be checked:
//   * the PDB's TPI stream -- LF_STRUCTURE -> LF_FIELDLIST -> LF_MEMBER gives NAME + OFFSET, present
//     in all 567 shipped PDBs, so the layout is read 567 times and compared against itself;
//   * the CODE -- what the shipped bodies actually dereference.
//
// ★ THE CODE PROBE IS ANCHORED, NOT REGISTER-GUESSED. A first version scanned `Execute` for
//   `[rdx+disp]` on the assumption that the thread pointer stays in its argument register. It does
//   not -- `Execute` passes it on, so MSVC parks it in a callee-saved register -- and the probe
//   returned ZERO for every field including the two the body plainly reads. A zero from
//   a probe that cannot fire is not a measurement. Both probes below anchor on something already
//   known and are reported with the count of bodies they FIRED on, so a silent zero is visible.

#include <echo/scripting/script_module.hpp>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace fs = std::filesystem;
namespace es = echo::script;
using echo::i16;
using echo::i32;
using echo::i64;
using echo::u16;
using echo::u32;
using echo::u64;
using echo::u8;

namespace {

struct Member {
    u32         seq{};
    u32         offset{};
    std::string name;
};

u32 rd32(std::span<const u8> b, std::size_t o) {
    u32 v = 0;
    if (o + 4 <= b.size()) std::memcpy(&v, b.data() + o, 4);
    return v;
}
u16 rd16(std::span<const u8> b, std::size_t o) {
    u16 v = 0;
    if (o + 2 <= b.size()) std::memcpy(&v, b.data() + o, 2);
    return v;
}

std::vector<std::vector<u8>> msf_streams(std::span<const u8> pdb) {
    std::vector<std::vector<u8>> out;
    if (pdb.size() < 56) return out;
    const u32 bs = rd32(pdb, 32);
    const u32 nblocks = rd32(pdb, 40);
    const u32 dir_bytes = rd32(pdb, 44);
    const u32 map_addr = rd32(pdb, 52);
    if (bs == 0 || bs > (1u << 20) || map_addr == 0) return out;
    auto block = [&](u32 i, std::size_t off, std::size_t n) -> std::span<const u8> {
        const std::size_t s = static_cast<std::size_t>(i) * bs + off;
        if (i >= nblocks || s + n > pdb.size()) return {};
        return pdb.subspan(s, n);
    };
    const u32 dir_blocks = (dir_bytes + bs - 1) / bs;
    std::vector<u8> dir;
    for (u32 i = 0; i < dir_blocks; ++i) {
        const std::span<const u8> ptr = block(map_addr, static_cast<std::size_t>(i) * 4, 4);
        if (ptr.empty()) return out;
        const std::span<const u8> blk = block(rd32(ptr, 0), 0, bs);
        if (blk.empty()) return out;
        dir.insert(dir.end(), blk.begin(), blk.end());
    }
    if (dir.size() < 4) return out;
    const std::span<const u8> d{dir};
    const u32 ns = rd32(d, 0);
    if (ns > 65536) return out;
    std::size_t p = 4 + static_cast<std::size_t>(ns) * 4;
    out.resize(ns);
    for (u32 i = 0; i < ns; ++i) {
        const u32 size = rd32(d, 4 + static_cast<std::size_t>(i) * 4);
        const u32 nb = (size == 0xFFFFFFFFu) ? 0 : (size + bs - 1) / bs;
        std::vector<u8>& s = out[i];
        for (u32 j = 0; j < nb; ++j) {
            const std::span<const u8> blk = block(rd32(d, p + static_cast<std::size_t>(j) * 4), 0, bs);
            if (blk.empty()) { s.clear(); break; }
            s.insert(s.end(), blk.begin(), blk.end());
        }
        if (size != 0xFFFFFFFFu && s.size() > size) s.resize(size);
        p += static_cast<std::size_t>(nb) * 4;
        if (p > dir.size()) break;
    }
    return out;
}

bool numeric(std::span<const u8> b, std::size_t& o, u64& v) {
    const u16 t = rd16(b, o);
    if (t < 0x8000) { v = t; o += 2; return true; }
    o += 2;
    switch (t) {
        case 0x8000: v = static_cast<u64>(static_cast<signed char>(b[o])); o += 1; return true;
        case 0x8001: v = static_cast<u64>(static_cast<i16>(rd16(b, o))); o += 2; return true;
        case 0x8002: v = rd16(b, o); o += 2; return true;
        case 0x8003: v = static_cast<u64>(static_cast<i32>(rd32(b, o))); o += 4; return true;
        case 0x8004: v = rd32(b, o); o += 4; return true;
        default: return false;
    }
}

std::string cstr(std::span<const u8> b, std::size_t o) {
    std::string s;
    while (o < b.size() && b[o] != 0) s.push_back(static_cast<char>(b[o++]));
    return s;
}

// TPI -> {name -> members}. `census` collects every struct/class name seen, defined or forward
// declared, so a wanted struct that is MISSING can be told apart from one that is misspelled.
std::map<std::string, std::vector<Member>> read_structs(const std::vector<u8>& tpi,
                                                        const std::set<std::string>& want,
                                                        std::map<std::string, int>* census,
                                                        std::map<std::string, u64>* sizes) {
    std::map<std::string, std::vector<Member>> out;
    if (tpi.size() < 56) return out;
    const std::span<const u8> b{tpi};
    const u32 hdr = rd32(b, 4);
    const u32 ti_begin = rd32(b, 8);
    std::map<u32, std::size_t> rec_at;
    std::map<u32, std::string> want_fl;
    std::size_t o = hdr;
    u32 ti = ti_begin;
    while (o + 4 <= tpi.size()) {
        const u16 len = rd16(b, o);
        if (len < 2 || o + 2 + len > tpi.size()) break;
        rec_at[ti] = o;
        const u16 leaf = rd16(b, o + 2);
        if (leaf == 0x1505 || leaf == 0x1504) {   // LF_STRUCTURE / LF_CLASS
            const u16 prop = rd16(b, o + 6);
            const u32 field = rd32(b, o + 8);
            std::size_t p = o + 20;
            u64 sz = 0;
            if (numeric(b, p, sz)) {
                const std::string nm = cstr(b, p);
                if (census && nm.find("BINDING") != std::string::npos) {
                    (*census)[nm] |= (prop & 0x0080) ? 1 : 2;   // 1 = fwdref seen, 2 = definition
                }
                if (want.count(nm) && !(prop & 0x0080)) {
                    // The struct SIZE is stated by the record itself. Unlike the member walk it
                    // cannot be truncated by a subrecord kind this reader does not model, so it
                    // is the number to trust and the one the generator needs.
                    if (sizes) (*sizes)[nm] = sz;
                    if (field != 0) want_fl[field] = nm;
                }
            }
        }
        o += 2 + len;
        ++ti;
    }
    for (const auto& kv : want_fl) {
        const auto it = rec_at.find(kv.first);
        if (it == rec_at.end()) continue;
        const std::size_t fo = it->second;
        const u16 flen = rd16(b, fo);
        if (rd16(b, fo + 2) != 0x1203) continue;
        std::vector<Member> ms;
        std::size_t p = fo + 4;
        const std::size_t end = fo + 2 + flen;
        u32 seq = 0;
        // A field list is NOT just members. EXECUTION_BINDINGS opens with LF_NESTTYPE records -- the
        // nested typedefs for its function-pointer slots -- so a loop that stops at the first
        // non-member reads zero fields and reports the struct as absent. Each subrecord kind has to
        // be measured and stepped over; an unrecognised one STOPS the walk and is named, because
        // continuing past a record of unknown length would resynchronise on garbage.
        u16 stopped_at = 0;
        while (p + 4 <= end) {
            if (b[p] >= 0xF1 && b[p] <= 0xF3) { ++p; continue; }   // LF_PAD
            const u16 lf = rd16(b, p);
            std::size_t q = p + 2;
            if (lf == 0x150D) {                       // LF_MEMBER: attr, index, numeric offset, name
                q += 6;
                u64 off = 0;
                if (!numeric(b, q, off)) { stopped_at = lf; break; }
                Member m;
                m.seq = seq++;
                m.offset = static_cast<u32>(off);
                m.name = cstr(b, q);
                q += m.name.size() + 1;
                ms.push_back(std::move(m));
            } else if (lf == 0x1510 || lf == 0x150E || lf == 0x150F) {
                q += 6;                               // LF_NESTTYPE / LF_STMEMBER / LF_METHOD + name
                q += cstr(b, q).size() + 1;
            } else if (lf == 0x1409) {                // LF_VFUNCTAB
                q += 6;
            } else if (lf == 0x1400) {                // LF_BCLASS: attr, index, numeric offset
                q += 6;
                u64 off = 0;
                if (!numeric(b, q, off)) { stopped_at = lf; break; }
            } else {
                stopped_at = lf;
                break;
            }
            p = q;
        }
        if (!ms.empty()) out[kv.second] = std::move(ms);
        if (census && stopped_at != 0) {
            (*census)["!" + kv.second + "-stopped-at-leaf-" + std::to_string(stopped_at)] = 2;
        }
    }
    return out;
}

// `mov r64, [reg+disp]` where reg is not rsp/rbp-relative-to-frame and not RIP. Returns false when
// the bytes at `i` are not that instruction.
bool mov_r64_mem_disp(std::span<const u8> c, std::size_t i, u32& disp) {
    if (i + 3 > c.size()) return false;
    if ((c[i] & 0xF8) != 0x48 || c[i + 1] != 0x8B) return false;
    const u8 modrm = c[i + 2];
    const u8 mod = static_cast<u8>(modrm >> 6);
    const u8 rm = static_cast<u8>(modrm & 7);
    if (mod == 3 || rm == 4 || rm == 5) return false;   // reg form, SIB, or RIP/disp32-only
    if (mod == 1) {
        if (i + 4 > c.size()) return false;
        disp = static_cast<u32>(static_cast<signed char>(c[i + 3]));
        return true;
    }
    if (mod == 2) {
        if (i + 7 > c.size()) return false;
        disp = rd32(c, i + 3);
        return true;
    }
    return false;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) { std::printf("usage: abi_scan <container-dir> <out-dir>\n"); return 2; }
    const fs::path dir = argv[1];
    const fs::path out = argv[2];
    fs::create_directories(out);

    const std::set<std::string> want{"EXECUTION_BINDINGS", "EXECUTION_THREAD", "EXECUTION_GRAPH",
                                     "EXECUTION_THREAD_DATA",
                                     "actor_var_t", "string_t", "actor_t", "memslot_t",
                                     "real2_t", "real3_t", "real4_t", "rotation_t",
                                     "assetelement_t", "funcall"};
    std::map<std::string, std::vector<Member>> canon;
    std::map<std::string, u64> seen, disagree;
    std::map<std::string, int> binding_census;
    u64 containers = 0, opened = 0, with_tpi = 0;

    std::map<u32, u64> bind_wrote, bind_read;
    std::map<u32, std::vector<std::string>> odd_writers;

    // Per written slot, across the 567 modules: which function it is given, and whether that
    // function is the SAME everywhere. A body identical in all 567 is a fixed runtime template an
    // emitter can carry; one whose size tracks the graph is generated FROM the graph.
    struct SlotStat {
        std::set<std::string> names;
        std::map<u32, u64>    lengths;   // body length -> modules
        std::set<u64>         bodies;    // distinct exact bodies (FNV-1a)
        u64                   modules{};
        u32                   calls_min{0xFFFFFFFFu};
        u32                   calls_max{0};
        u64                   pure_modules{};   // modules where all three preconditions hold
    };
    std::map<u32, SlotStat> slots;

    // The internal runtime the 35 slots delegate to. Named, not discovered, because these are the
    // functions a minimal module reaches that are NOT one of the 35.
    static const char* const kRuntimeFns[] = {
        "execute_thread", "free_thread", "execute_node", "next_node", "start_thread",
        "execute_thread_initialize", "allocate_graph", "allocate_thread", "allocate_thread_data",
        "initialize_graph", "init_allocate"};
    std::map<std::string, SlotStat> runtime;
    std::map<u32, u64> nodebuffer_disp, nodestate_disp, graph_threads_disp;
    std::map<u32, u64> refcount_off, userdata_off;
    std::map<std::string, std::map<u64, u64>> size_hist;   // type -> size -> modules
    u64 graph_probe_fired = 0;
    u64 setup_bodies = 0, exec_bodies = 0;
    u64 lea_disp_rejects = 0;
    u64 pair_misses = 0;
    u64 smallest_total = 0;
    std::string smallest_name;
    std::map<u32, u32> smallest_lens;
    std::set<std::string> smallest_reach;
    u64 smallest_unresolved = 0, smallest_functions = 0;
    u64 nodebuffer_fired = 0, nodestate_fired = 0, off_layout = 0;

    std::vector<fs::path> files;
    for (const auto& e : fs::directory_iterator(dir)) if (e.is_regular_file()) files.push_back(e.path());
    std::sort(files.begin(), files.end());

    for (const fs::path& f : files) {
        ++containers;
        std::ifstream in(f, std::ios::binary);
        std::vector<u8> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        echo::Result<es::ScriptModule> mod = es::ScriptModule::open(std::move(bytes), f.stem().string());
        if (!mod.ok()) continue;
        ++opened;
        const es::ScriptModule& m = mod.value();

        const std::vector<std::vector<u8>> streams = msf_streams(m.pdb());
        if (streams.size() <= 2) continue;
        std::map<std::string, u64> mod_sizes;
        const std::map<std::string, std::vector<Member>> s =
            read_structs(streams[2], want, containers == 1 ? &binding_census : nullptr,
                         &mod_sizes);
        for (const auto& sz : mod_sizes) ++size_hist[sz.first][sz.second];
        if (s.empty()) continue;
        ++with_tpi;
        for (const auto& kv : s) {
            ++seen[kv.first];
            const auto c = canon.find(kv.first);
            if (c == canon.end()) { canon[kv.first] = kv.second; continue; }
            bool same = c->second.size() == kv.second.size();
            for (std::size_t i = 0; same && i < kv.second.size(); ++i) {
                same = c->second[i].offset == kv.second[i].offset &&
                       c->second[i].name == kv.second[i].name && c->second[i].seq == kv.second[i].seq;
            }
            if (!same) ++disagree[kv.first];
            // EXECUTION_THREAD_DATA is GENERATED -- its tail is the graph's own variables, so the
            // whole-list comparison disagrees almost everywhere. That says nothing about the FIXED
            // PREFIX, and `free_thread` depends on exactly one field of it. Measure that field's
            // offset per module instead of reading it once and assuming.
            if (kv.first == "EXECUTION_THREAD_DATA") {
                for (const Member& x : kv.second) {
                    if (x.name == "refcount__") ++refcount_off[x.offset];
                    if (x.name == "userdata__") ++userdata_off[x.offset];
                }
            }
        }

        std::set<u32> valid_b;
        if (canon.count("EXECUTION_BINDINGS"))
            for (const Member& x : canon["EXECUTION_BINDINGS"]) valid_b.insert(x.offset);

        // ★ Skip EMPTY names. The symbol table carries at least one zero-length entry, and with a
        //   first-wins insert it claimed the RVA of `script_set_variable` in all 567 modules -- so
        //   the `set` slot reported an empty implementation and no body, which reads as "could not
        //   resolve" rather than "resolved to nothing useful". A blank string is not a name.
        // ★ IS THE THREAD RUNTIME A FIXED TEMPLATE, OR IS IT GENERATED? Reading one module's
        //   `execute_thread` shows the next_node comparison tree and the node dispatch INLINED into
        //   it -- which would make it graph-generated rather than a fixed helper. One body is an
        //   anecdote; body length across 567 modules is the test, and it is the same invariant that
        //   worked for the 35 slots: length survives relocation, exact bytes do not.
        for (const char* fn : kRuntimeFns) {
            const echo::Result<std::span<const u8>> rb = m.function_body(fn);
            if (!rb.ok()) continue;
            SlotStat& s3 = runtime[fn];
            ++s3.modules;
            ++s3.lengths[static_cast<u32>(rb.value().size())];
            // ★ THE THREE PRECONDITIONS from the verification method, checked STATICALLY over the
            //   whole corpus before anything is executed: (a) no calls leaving the body -- E8 direct
            //   or FF/15 indirect-through-import; (b) no writes to module globals -- a RIP-relative
            //   store; (c) no indirect calls at all. A function that fails any of the three is
            //   REFUSED as an oracle rather than called, and the counts below are per module so a
            //   function that passes in some and fails in others cannot read as a clean pass.
            const std::span<const u8> fb2 = rb.value();
            u32 calls = 0, indirect = 0, global_writes = 0;
            for (std::size_t z = 0; z < fb2.size(); ++z) {
                // ★ E9 COUNTS TOO, when its target leaves the body. `init_allocate` is a 5-byte
                //   `jmp` thunk; counting only E8 reported it as having NO calls, so it passed all
                //   three preconditions and would have been executed as an oracle while actually
                //   transferring control to a function that does not. A tail jump is a call, and
                //   the precise test is whether the target lands outside [0, body).
                if ((fb2[z] == 0xE8 || fb2[z] == 0xE9) && z + 5 <= fb2.size()) {
                    const i64 tgt = static_cast<i64>(z) + 5 + static_cast<i32>(rd32(fb2, z + 1));
                    if (tgt < 0 || tgt >= static_cast<i64>(fb2.size())) ++calls;
                }
                if (fb2[z] == 0xFF && z + 1 < fb2.size() &&
                    ((fb2[z + 1] & 0x38) == 0x10 || (fb2[z + 1] & 0x38) == 0x18)) ++indirect;
                // `mov [rip+disp32], r64` -- REX.W 89 with mod=00 rm=101
                if ((fb2[z] & 0xF8) == 0x48 && z + 2 < fb2.size() && fb2[z + 1] == 0x89 &&
                    (fb2[z + 2] & 0xC7) == 0x05) ++global_writes;
            }
            s3.calls_min = std::min(s3.calls_min, calls);
            s3.calls_max = std::max(s3.calls_max, calls);
            if (calls == 0 && indirect == 0 && global_writes == 0) ++s3.pure_modules;
        }

        std::map<u32, std::string> rva_name;
        for (const auto& s2 : m.symbols()) {
            if (!s2.first.empty()) rva_name.emplace(s2.second, s2.first);
        }
        const auto sbit = m.symbols().find("setup_bindings");
        const u32 sb_rva = sbit == m.symbols().end() ? 0u : sbit->second;

        // ---- EXECUTION_BINDINGS: setup_bindings writes through its rcx argument -------------
        const echo::Result<std::span<const u8>> sb = m.function_body("setup_bindings");
        if (sb.ok() && !valid_b.empty()) {
            ++setup_bodies;
            const std::span<const u8> c = sb.value();
            std::set<u32> w, r;
            std::map<u32, std::size_t> where;   // disp -> body offset of the store
            // ★ THE POINTER DOES NOT STAY IN rcx. `setup_bindings` copies it to a callee-saved
            //   register early (`mov rdi, rcx`) and every later read goes through that. Scanning
            //   rcx alone captured all 35 STORES -- they happen while rcx is still live -- but only
            //   2 of the `lookupexp` reads, which is absurd beside 394 bound expression types. A
            //   read count from an rcx-only scan is a LOWER BOUND, and a lower bound cannot be used
            //   to call a slot untouched. So: accept rcx plus any register assigned from it.
            std::set<u8> base_regs{1};
            for (std::size_t i = 0; i + 3 <= c.size(); ++i) {
                if ((c[i] & 0xF8) != 0x48) continue;
                const u8 md = static_cast<u8>(c[i + 2] >> 6);
                if (md != 3) continue;
                const u8 rex = c[i];
                if (c[i + 1] == 0x8B && (c[i + 2] & 7) == 1) {          // mov rXX, rcx
                    base_regs.insert(static_cast<u8>(((c[i + 2] >> 3) & 7) | ((rex & 4) ? 8 : 0)));
                } else if (c[i + 1] == 0x89 && ((c[i + 2] >> 3) & 7) == 1) {   // mov rXX, rcx (alt)
                    base_regs.insert(static_cast<u8>((c[i + 2] & 7) | ((rex & 1) ? 8 : 0)));
                }
            }
            for (std::size_t i = 0; i + 3 <= c.size(); ++i) {
                if ((c[i] & 0xF8) != 0x48) continue;
                const u8 op = c[i + 1];
                if (op != 0x89 && op != 0x8B) continue;
                const u8 modrm = c[i + 2];
                const u8 rm = static_cast<u8>(modrm & 7);
                if (rm == 4) continue;                           // SIB, not a plain [base+disp]
                const u8 base = static_cast<u8>(rm | ((c[i] & 1) ? 8 : 0));
                if (!base_regs.count(base)) continue;
                const u8 md = static_cast<u8>(modrm >> 6);
                if (md == 0 && rm == 5) continue;                // RIP-relative, not a base

                u32 disp = 0;
                if (md == 0) disp = 0;
                else if (md == 1) { if (i + 4 > c.size()) continue;
                                    disp = static_cast<u32>(static_cast<signed char>(c[i + 3])); }
                else if (md == 2) { if (i + 7 > c.size()) continue; disp = rd32(c, i + 3); }
                else continue;
                if (!valid_b.count(disp)) { ++off_layout; continue; }
                // ★ A byte scan can match inside ANOTHER instruction's operand, and one did: the
                //   bytes `4B 89 01` at body+769 of 0x7B4A91F0D45A06D1 are the displacement of
                //   `lea rax,[rip+1894Bh]`, which read as a store to slot 0 and made `lookup` look
                //   like a slot the DLL writes. RIP-relative `lea` is the only such producer here
                //   -- its disp32 is four arbitrary bytes -- so a candidate landing inside one is
                //   provably part of that instruction and is dropped.
                bool inside_lea_disp = false;
                for (std::size_t t = (i >= 6 ? i - 6 : 0); t + 3 <= i && t + 3 <= c.size(); ++t) {
                    if ((c[t] & 0xF0) == 0x40 && c[t + 1] == 0x8D && (c[t + 2] & 0xC7) == 0x05) {
                        inside_lea_disp = true;
                        break;
                    }
                }
                if (inside_lea_disp) { ++lea_disp_rejects; continue; }
                if (op == 0x89) { if (w.insert(disp).second) where[disp] = i; } else r.insert(disp);
            }
            for (u32 x : w) {
                ++bind_wrote[x];
                // A slot written by a handful of DLLs and read by hundreds is the signature of a
                // byte scan landing mid-instruction, not of an outlier module. Name the containers
                // so the claim can be checked against the disassembly instead of averaged away.
                if (odd_writers[x].size() < 4)
                    odd_writers[x].push_back(f.stem().string() + " @body+" + std::to_string(where[x]));
            }
            for (u32 x : r) ++bind_read[x];

            // ---- WHAT each written slot is GIVEN, and whether the 567 modules agree -----------
            // `lea rXX, <fn>` then `mov [base+slot], rXX`. The pairing is the anchor: a `lea` alone
            // says nothing about which slot it feeds, and the slot store alone does not name the
            // function. Together they resolve slot -> implementation, per module, 567 times.
            // ★ WALK BACKWARD FROM THE STORE, not forward from the `lea`. Scanning forward and
            //   claiming the first store that takes the same register lets an unrelated data `lea`
            //   claim a slot before the real one reaches it -- with a first-wins insert, `set`
            //   resolved 567 times to an address that is not a function at all and reported an
            //   empty implementation name. The store is the fixed point; the nearest preceding
            //   `lea` into that register is the value it is storing.
            std::map<u32, u32> slot_fn;   // slot offset -> implementation RVA
            for (std::size_t j = 0; j + 4 <= c.size(); ++j) {
                if ((c[j] & 0xF8) != 0x48 || c[j + 1] != 0x89) continue;
                const u8 mr = c[j + 2];
                const u8 rm2 = static_cast<u8>(mr & 7);
                const u8 md2 = static_cast<u8>(mr >> 6);
                if (rm2 == 4 || md2 == 3 || (md2 == 0 && rm2 == 5)) continue;
                if (!base_regs.count(static_cast<u8>(rm2 | ((c[j] & 1) ? 8 : 0)))) continue;
                u32 d2 = 0;
                if (md2 == 1) d2 = static_cast<u32>(static_cast<signed char>(c[j + 3]));
                else if (md2 == 2) { if (j + 7 > c.size()) continue; d2 = rd32(c, j + 3); }
                if (!valid_b.count(d2)) continue;
                // ★ REQUIRE THE `lea` TO BE THE IMMEDIATE PREDECESSOR. A tolerant backward window
                //   plus a last-wins insert let a spurious byte-scan match overwrite the correct
                //   pairing: `set` resolved to an address 352 bytes short of `script_set_variable`
                //   in all 567 modules and reported an empty implementation. The shipped pattern is
                //   always `lea rXX,<fn>` immediately followed by `mov [base+slot],rXX`, so anything
                //   looser buys nothing and costs correctness. A module that does not match is
                //   COUNTED, so a tighter rule shows up as missing coverage rather than as silence.
                const u8 src = static_cast<u8>(((mr >> 3) & 7) | ((c[j] & 4) ? 8 : 0));
                if (j < 7) { ++pair_misses; continue; }
                const std::size_t i = j - 7;
                if ((c[i] & 0xF0) != 0x40 || c[i + 1] != 0x8D || (c[i + 2] & 0xC7) != 0x05) {
                    ++pair_misses;
                    continue;
                }
                if (static_cast<u8>(((c[i + 2] >> 3) & 7) | ((c[i] & 4) ? 8 : 0)) != src) {
                    ++pair_misses;
                    continue;
                }
                slot_fn[d2] = static_cast<u32>(sb_rva + i + 7 + rd32(c, i + 3));
            }
            // ★ THE SMALLEST SHIPPED MODULE IS THE EMITTER'S TARGET. If some real module implements
            //   most of the 35 as three-byte `xor eax,eax; ret` stubs, then a minimal emitted module
            //   does not need 35 real implementations -- it needs the few that module could not
            //   stub. That is an existence proof, not an estimate, so it is worth one counter.
            u64 module_total = 0;
            std::map<u32, u32> module_lens;
            for (const auto& sf : slot_fn) {
                SlotStat& st2 = slots[sf.first];
                ++st2.modules;
                const auto nm = rva_name.find(sf.second);
                if (nm == rva_name.end() && containers == 1) {
                    std::printf("  [unresolved] slot %u -> rva %u; nearest symbols:\n", sf.first,
                                sf.second);
                    auto it2 = rva_name.lower_bound(sf.second);
                    for (int k = 0; k < 2 && it2 != rva_name.end(); ++k, ++it2)
                        std::printf("      +%d %s\n", (int)it2->first - (int)sf.second,
                                    it2->second.c_str());
                    it2 = rva_name.lower_bound(sf.second);
                    for (int k = 0; k < 2 && it2 != rva_name.begin(); ++k) {
                        --it2;
                        std::printf("      %d %s\n", (int)it2->first - (int)sf.second,
                                    it2->second.c_str());
                    }
                }
                if (nm != rva_name.end()) {
                    st2.names.insert(nm->second);
                    const echo::Result<std::span<const u8>> fb = m.function_body(nm->second);
                    if (fb.ok()) {
                        const std::span<const u8> bb = fb.value();
                        ++st2.lengths[static_cast<u32>(bb.size())];
                        u64 h = 1469598103934665603ULL;
                        u32 calls = 0;
                        for (std::size_t z = 0; z < bb.size(); ++z) {
                            h = (h ^ bb[z]) * 1099511628211ULL;
                            if (bb[z] == 0xE8) ++calls;
                            else if (bb[z] == 0xFF && z + 1 < bb.size() && bb[z + 1] == 0x15) ++calls;
                        }
                        st2.bodies.insert(h);
                        st2.calls_min = std::min(st2.calls_min, calls);
                        st2.calls_max = std::max(st2.calls_max, calls);
                        module_total += bb.size();
                        module_lens[sf.first] = static_cast<u32>(bb.size());
                    }
                }
            }
            if (module_lens.size() >= 30 && (smallest_total == 0 || module_total < smallest_total)) {
                smallest_total = module_total;
                smallest_name = f.stem().string();
                smallest_lens = module_lens;

                // ★ WHAT A MINIMAL MODULE ACTUALLY CALLS. A module contains ~150 functions, but the
                //   ones an emitter must provide are those REACHABLE from the 35 entry points. The
                //   rest are emitted by the compiler from a shared header and never called. Walking
                //   `call rel32` from the slot implementations turns "about 90 functions" into a
                //   named set with a count.
                std::set<u32> reach;
                std::vector<u32> stack;
                for (const auto& sf2 : slot_fn) stack.push_back(sf2.second);
                const auto nn = m.symbols().find("next_node");
                if (nn != m.symbols().end()) stack.push_back(nn->second);
                u64 unresolved_targets = 0;
                while (!stack.empty()) {
                    const u32 cur = stack.back();
                    stack.pop_back();
                    if (!reach.insert(cur).second) continue;
                    const auto cn = rva_name.find(cur);
                    if (cn == rva_name.end()) { ++unresolved_targets; continue; }
                    const echo::Result<std::span<const u8>> cb = m.function_body(cn->second);
                    if (!cb.ok()) continue;
                    const std::span<const u8> bb2 = cb.value();
                    for (std::size_t z = 0; z + 5 <= bb2.size(); ++z) {
                        // E9 as well as E8: `init_allocate` is a 5-byte THUNK that TAIL-JUMPS to
                        // the real allocator, so following calls alone stops at the thunk and the
                        // whole allocation subtree reads as unreachable. For reachability a tail
                        // jump is a call.
                        if (bb2[z] != 0xE8 && bb2[z] != 0xE9) continue;
                        const u32 tgt = static_cast<u32>(cur + z + 5 + rd32(bb2, z + 1));
                        if (rva_name.count(tgt)) stack.push_back(tgt);
                    }
                }
                smallest_reach.clear();
                for (u32 rr : reach) {
                    const auto cn = rva_name.find(rr);
                    if (cn != rva_name.end()) smallest_reach.insert(cn->second);
                }
                smallest_unresolved = unresolved_targets;
                smallest_functions = m.symbols().size();
            }
        }

        // ---- EXECUTION_THREAD: ANCHOR on a known <CLASS>::<port>_offset global ---------------
        // Execute's shape is  <port>_func(thread->nodebuffer, <port>_offset, &this->field).
        // The offset global is a RIP-relative dword load whose target we already know from the PDB,
        // so it is a fixed point: the `mov r64,[reg+disp]` just before it is the nodebuffer read.
        // ---- EXECUTION_GRAPH: anchored on `execute_graph`, whose first act is `graph->threads` ---
        // The anchor is the function NAME, a fixed point in every module, so the probe cannot be
        // aimed at the wrong register: `graph` arrives in rcx and is dereferenced before anything
        // else happens. Its fired-on count is printed beside the result.
        std::set<u32> valid_g;
        if (canon.count("EXECUTION_GRAPH"))
            for (const Member& x : canon["EXECUTION_GRAPH"]) valid_g.insert(x.offset);
        const echo::Result<std::span<const u8>> eg = m.function_body("execute_graph");
        if (eg.ok() && !valid_g.empty()) {
            const std::span<const u8> c = eg.value();
            for (std::size_t i = 0; i + 4 <= c.size(); ++i) {
                u32 disp = 0;
                if (!mov_r64_mem_disp(c, i, disp)) continue;
                // Any base register, not just rcx. Restricting to rcx fired on 29 of 567 -- MSVC
                // parks the graph pointer elsewhere in most modules, exactly as it does with the
                // thread pointer in `Execute`. The discriminator is not the register, it is that
                // `execute_graph` is a 15-instruction function whose first dereference IS
                // `graph->threads`; if that relaxation admitted anything else the histogram below
                // would show a second value.
                if (!valid_g.count(disp)) continue;
                ++graph_threads_disp[disp];
                ++graph_probe_fired;
                break;
            }
        }

        // ANCHOR: every port push in Execute ends `call qword ptr [rip+<port>_func]`, and the
        // nodebuffer read is the nearest `mov r64,[reg+disp]` before it. An earlier version anchored
        // on the `<port>_offset` DATA SYMBOLS instead and fired ZERO times -- this reader collects
        // data symbols only from the symbol-record stream and these statics live in the per-module
        // streams, so the anchor set was EMPTY and the probe could never have fired.
        std::set<u32> valid_t;
        if (canon.count("EXECUTION_THREAD"))
            for (const Member& x : canon["EXECUTION_THREAD"]) valid_t.insert(x.offset);
        for (const auto& kv : m.symbols()) {
            if (kv.first.rfind("?Execute@", 0) != 0) continue;
            const echo::Result<std::span<const u8>> body = m.function_body(kv.first);
            if (!body.ok()) continue;
            ++exec_bodies;
            const std::span<const u8> c = body.value();
            const u32 base = kv.second;
            bool got_buf = false, got_state = false;
            (void)base;
            for (std::size_t i = 0; i + 6 <= c.size() && !got_buf; ++i) {
                if (c[i] != 0xFF || c[i + 1] != 0x15) continue;   // call qword ptr [rip+disp32]
                for (std::size_t d = 1; d <= 40 && d <= i; ++d) {
                    u32 disp = 0;
                    if (mov_r64_mem_disp(c, i - d, disp) && valid_t.count(disp)) {
                        ++nodebuffer_disp[disp];
                        got_buf = true;
                        break;
                    }
                }
            }
            // `cmp qword ptr [reg+disp8], 0` -- the `thread->nodestate <= 0` guard, first in body.
            for (std::size_t i = 0; i + 4 <= c.size(); ++i) {
                if ((c[i] & 0xF8) != 0x48 || c[i + 1] != 0x83) continue;
                const u8 modrm = c[i + 2];
                if (((modrm >> 3) & 7) != 7) continue;            // /7 = cmp
                if ((modrm >> 6) != 1 || (modrm & 7) == 4) continue;
                if (c[i + 4] != 0x00) continue;                   // compared against 0
                ++nodestate_disp[static_cast<u32>(static_cast<signed char>(c[i + 3]))];
                got_state = true;
                break;
            }
            if (got_buf) ++nodebuffer_fired;
            if (got_state) ++nodestate_fired;
        }
    }

    std::printf("containers                 %llu\n", (unsigned long long)containers);
    std::printf("opened                     %llu\n", (unsigned long long)opened);
    std::printf("PDBs with a wanted struct  %llu\n", (unsigned long long)with_tpi);
    for (const auto& kv : canon) {
        std::printf("%-20s %2zu members, seen %llu, DISAGREEMENTS %llu\n", kv.first.c_str(),
                    kv.second.size(), (unsigned long long)seen[kv.first],
                    (unsigned long long)disagree[kv.first]);
    }
    if (!binding_census.empty()) {
        std::printf("names containing BINDING in TPI:\n");
        for (const auto& kv : binding_census) {
            std::printf("    %-40s %s\n", kv.first.c_str(),
                        kv.second == 3   ? "fwdref + DEFINITION"
                        : kv.second == 2 ? "DEFINITION only"
                                         : "forward reference only");
        }
    }
    std::printf("setup_bindings bodies scanned %llu   off-layout displacements %llu\n",
                (unsigned long long)setup_bodies, (unsigned long long)off_layout);
    for (const auto& kv : odd_writers) {
        const u64 w = bind_wrote[kv.first];
        const u64 r = bind_read.count(kv.first) ? bind_read[kv.first] : 0;
        if (w < 8 && r > w * 8) {
            std::printf("  SUSPECT write: offset %u written by %llu, read by %llu -- e.g. %s\n",
                        kv.first, (unsigned long long)w, (unsigned long long)r, kv.second[0].c_str());
        }
    }
    std::printf("  rejected: inside a lea disp  %llu\n", (unsigned long long)lea_disp_rejects);
    std::printf("Execute bodies scanned        %llu\n", (unsigned long long)exec_bodies);
    std::printf("  nodebuffer probe FIRED on   %llu\n", (unsigned long long)nodebuffer_fired);
    for (const auto& kv : nodebuffer_disp)
        std::printf("      disp %-5u x%llu\n", kv.first, (unsigned long long)kv.second);
    std::printf("MEASURED sizeof, from the TPI record itself (not the member walk):\n");
    for (const auto& kv : size_hist) {
        std::string h;
        for (const auto& e : kv.second)
            h += "  " + std::to_string(e.first) + "B x" + std::to_string(e.second);
        std::printf("  %-24s %zu distinct size(s):%s\n", kv.first.c_str(), kv.second.size(),
                    h.c_str());
    }
    std::printf("EXECUTION_THREAD_DATA fixed prefix -- the only part that is not graph-generated:\n");
    for (const auto& kv : userdata_off)
        std::printf("  userdata__ offset %-4u in %llu modules\n", kv.first, (unsigned long long)kv.second);
    for (const auto& kv : refcount_off)
        std::printf("  refcount__ offset %-4u in %llu modules\n", kv.first, (unsigned long long)kv.second);
    std::printf("  graph->threads probe FIRED on %llu\n", (unsigned long long)graph_probe_fired);
    for (const auto& kv : graph_threads_disp)
        std::printf("      disp %-5u x%llu\n", kv.first, (unsigned long long)kv.second);
    std::printf("  nodestate probe FIRED on    %llu\n", (unsigned long long)nodestate_fired);
    for (const auto& kv : nodestate_disp)
        std::printf("      disp %-5u x%llu\n", kv.first, (unsigned long long)kv.second);

    for (const auto& kv : canon) {
        std::ofstream o(out / (kv.first + ".tsv"), std::ios::binary);
        o << "##  " << kv.first << ", read from the TPI stream of the shipped WINDOWS PDBs.\n"
          << "##  seq is the member's index in its own field list -- a (name -> offset) map alone\n"
          << "##  discards the slot ORDER, which is the property an emitted binder must reproduce.\n"
          << "##  written_by / read_by: shipped setup_bindings bodies that store to / load from it.\n"
          << "seq\toffset\tname\twritten_by\tread_by\n";
        for (const Member& x : kv.second) {
            const u64 w = bind_wrote.count(x.offset) ? bind_wrote[x.offset] : 0;
            const u64 r = bind_read.count(x.offset) ? bind_read[x.offset] : 0;
            o << x.seq << "\t" << x.offset << "\t" << x.name << "\t" << w << "\t" << r << "\n";
        }
    }
    {
        std::map<u32, std::string> slot_name;
        if (canon.count("EXECUTION_BINDINGS"))
            for (const Member& x : canon["EXECUTION_BINDINGS"]) slot_name[x.offset] = x.name;
        std::ofstream o(out / "SLOT_FUNCTIONS.tsv", std::ios::binary);
        o << "##  For each DLL-written EXECUTION_BINDINGS slot: the function the shipped modules\n"
          << "##  give it, and whether the 567 implementations AGREE.\n"
          << "##  distinct_bodies 1 => a fixed template, identical in every module.\n"
          << "##  len_min != len_max => the body tracks the graph, so it is GENERATED from it.\n"
          << "##  calls counts E8 / FF15 call sites by byte scan: a proxy for how much engine it uses.\n"
          << "##  distinct_bodies compares EXACT bytes and is near-useless on its own: every body\n"
          << "##  carries RIP-relative displacements and call rel32s that differ per module even\n"
          << "##  when the source is identical. LENGTH is the signal that survives relocation.\n"
          << "##  mode_len/mode_n: the commonest body length and how many modules share it.\n"
          << "slot\tname\timpl_name\tmodules\tdistinct_bodies\tdistinct_lens\tlen_min\tlen_max"
          << "\tcalls_min\tcalls_max\tmode_len\tmode_n\tat_len_min\n";
        u64 fixed = 0, varying = 0;
        for (const auto& kv : slots) {
            const SlotStat& s2 = kv.second;
            std::string nms;
            for (const std::string& n2 : s2.names) { if (!nms.empty()) nms += "|"; nms += n2; }
            u32 lo = 0, hi = 0, mode_len = 0;
            u64 mode_n = 0, at_lo = 0;
            if (!s2.lengths.empty()) {
                lo = s2.lengths.begin()->first;
                hi = s2.lengths.rbegin()->first;
                at_lo = s2.lengths.begin()->second;
                for (const auto& L : s2.lengths) {
                    if (L.second > mode_n) { mode_n = L.second; mode_len = L.first; }
                }
            }
            if (s2.lengths.size() == 1) ++fixed; else ++varying;
            o << kv.first << "\t" << (slot_name.count(kv.first) ? slot_name[kv.first] : "?") << "\t"
              << nms << "\t" << s2.modules << "\t" << s2.bodies.size() << "\t" << s2.lengths.size()
              << "\t" << lo << "\t" << hi << "\t"
              << (s2.calls_min == 0xFFFFFFFFu ? 0 : s2.calls_min) << "\t" << s2.calls_max << "\t"
              << mode_len << "\t" << mode_n << "\t" << at_lo << "\n";
        }
        std::printf("slots resolved to a function  %zu\n", slots.size());
        std::printf("  byte-identical in all modules %llu\n", (unsigned long long)fixed);
        std::printf("  varying across modules        %llu\n", (unsigned long long)varying);
    }
    if (!smallest_name.empty()) {
        std::printf("smallest module by total slot bytes: %s  (%llu bytes over %zu slots)\n",
                    smallest_name.c_str(), (unsigned long long)smallest_total, smallest_lens.size());
        std::map<u32, std::string> sn;
        if (canon.count("EXECUTION_BINDINGS"))
            for (const Member& x : canon["EXECUTION_BINDINGS"]) sn[x.offset] = x.name;
        for (const auto& kv : smallest_lens) {
            std::printf("    %-28s %u bytes\n",
                        sn.count(kv.first) ? sn[kv.first].c_str() : "?", kv.second);
        }
        std::printf("  functions in that module      %llu\n", (unsigned long long)smallest_functions);
        std::printf("  REACHABLE from the 35 + next_node  %zu   (unresolved call targets %llu)\n",
                    smallest_reach.size(), (unsigned long long)smallest_unresolved);
        std::ofstream rt(out / "RUNTIME_FUNCTIONS.tsv", std::ios::binary);
        rt << "##  The internal functions the 35 slots delegate to, across the 567 shipped modules.\n"
           << "##  ONE length in every module => a fixed template an emitter can carry.\n"
           << "##  Length tracking the graph => GENERATED, and it belongs with next_node.\n"
           << "##  passes_preconditions: modules where the body has NO calls (direct or indirect)\n"
           << "##  and NO writes to module globals -- the three conditions the verification method\n"
           << "##  requires before a function may be executed as a differential oracle.\n"
           << "function\tmodules\tdistinct_lens\tlen_min\tlen_max\tmode_len\tmode_n\tcalls_min"
           << "\tcalls_max\tpasses_preconditions\n";
        for (const auto& kv : runtime) {
            const SlotStat& s4 = kv.second;
            u32 lo2 = 0, hi2 = 0, ml = 0;
            u64 mn = 0;
            if (!s4.lengths.empty()) {
                lo2 = s4.lengths.begin()->first;
                hi2 = s4.lengths.rbegin()->first;
                for (const auto& L : s4.lengths) if (L.second > mn) { mn = L.second; ml = L.first; }
            }
            rt << kv.first << "\t" << s4.modules << "\t" << s4.lengths.size() << "\t" << lo2 << "\t"
               << hi2 << "\t" << ml << "\t" << mn << "\t"
               << (s4.calls_min == 0xFFFFFFFFu ? 0 : s4.calls_min) << "\t" << s4.calls_max << "\t"
               << s4.pure_modules << "\n";
            std::printf("  %-26s mods %-4llu lens %-4zu %6u-%-6u mode %u x%-5llu preconds %llu\n",
                        kv.first.c_str(), (unsigned long long)s4.modules, s4.lengths.size(), lo2, hi2,
                        ml, (unsigned long long)mn, (unsigned long long)s4.pure_modules);
        }
        std::ofstream r(out / "MINIMAL_LIBRARY.tsv", std::ios::binary);
        r << "##  Every function REACHABLE by `call` from the 35 binding-slot implementations and\n"
          << "##  next_node, in the smallest shipped module. This -- not the module's full function\n"
          << "##  list -- is what an emitted module must actually provide.\n"
          << "function\n";
        for (const std::string& n2 : smallest_reach) r << n2 << "\n";
    }
    std::printf("wrote %s\n", out.string().c_str());
    return canon.size() == want.size() ? 0 : 1;
}
