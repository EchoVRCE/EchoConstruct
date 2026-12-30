#include <scr/ingest.hpp>

#include <scr/json.hpp>

#include <algorithm>
#include <array>
#include <map>
#include <optional>
#include <set>
#include <fstream>
#include <sstream>

namespace scr {
namespace {

// The nodes whose outputs an operator DAG reads (`;port node_<hex> <port>`).
void add_port_reads(std::string_view dag, std::set<std::string>& read) {
    for (std::size_t at = dag.find(";port "); at != std::string_view::npos; at = dag.find(";port ", at + 1)) {
        const std::size_t from = at + 6, end = dag.find(' ', from);
        if (end != std::string_view::npos) read.emplace(dag.substr(from, end - from));
    }
}


using echo::Diagnostic;
using echo::Severity;
using echo::Status;
using echo::u32;
using echo::u64;
namespace es = echo::script;

void refuse(Status& st, std::string code, const std::string& subject, std::string message) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = std::move(code);
    d.subject = subject;
    d.message = std::move(message);
    st.add(std::move(d));
}

bool read_file(const std::filesystem::path& p, std::string& out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    std::ostringstream ss;
    ss << f.rdbuf();
    out = ss.str();
    return true;
}

// Every key set in the two fact formats, enumerated from all 567 shipped scripts. An object whose
// keys are not exactly one of these is a record shape this adapter has never seen, and it is
// refused: a reader that ignores an unknown key cannot tell "a field I do not need" from "a field
// that changes what this record means".
bool keys_are(const Json& j, u32 obj, std::initializer_list<const char*> expected) {
    if (j.type(obj) != JType::Object) return false;
    if (j.size(obj) != expected.size()) return false;
    for (const char* k : expected) {
        if (j.find(obj, k) == Json::kNone) return false;
    }
    return true;
}

std::string key_list(const Json& j, u32 obj) {
    std::string s;
    for (u32 i = 0; i < j.size(obj); ++i) {
        if (i) s += ",";
        s.append(j.key(obj, i));
    }
    return s;
}

std::optional<u64> parse_hex_string(std::string_view s) {
    if (s.size() < 3 || s[0] != '0' || s[1] != 'x') return std::nullopt;
    s.remove_prefix(2);
    if (s.size() > 16) return std::nullopt;
    u64 v = 0;
    for (const char c : s) {
        u64 d;
        if (c >= '0' && c <= '9') d = static_cast<u64>(c - '0');
        else if (c >= 'a' && c <= 'f') d = static_cast<u64>(c - 'a') + 10;
        else return std::nullopt;
        v = (v << 4) | d;
    }
    return v;
}

std::string str_of(const Json& j, u32 obj, const char* key) {
    const u32 v = j.find(obj, key);
    if (v == Json::kNone || j.type(v) != JType::String) return {};
    return std::string(j.as_string(v));
}

struct PlaceReader {
    const Json&  j;
    Status&      st;
    const std::string& subject;

    bool read(u32 arr, es::Place& out, int depth) {
        if (depth > 4) {
            refuse(st, "SCR.INGEST.PLACE_TOO_DEEP", subject, "a place nests deeper than any stock "
                                                             "record does.");
            return false;
        }
        if (j.type(arr) != JType::Array || j.size(arr) == 0) {
            refuse(st, "SCR.INGEST.PLACE_SHAPE", subject, "a place is not a non-empty array.");
            return false;
        }
        const u32 tag_node = j.at(arr, 0);
        if (j.type(tag_node) != JType::String) {
            refuse(st, "SCR.INGEST.PLACE_SHAPE", subject, "a place's tag is not a string.");
            return false;
        }
        const std::string tag(j.as_string(tag_node));
        const std::optional<es::PlaceKind> kind = es::place_kind_from_tag(tag);
        if (!kind) {
            refuse(st, "SCR.INGEST.UNKNOWN_PLACE_TAG", subject,
                   "place tag `" + tag + "` is outside the eight the shipped corpus uses. Refusing "
                   "rather than dropping the operand.");
            return false;
        }
        out = es::Place{};
        out.kind = *kind;
        const u32 n = j.size(arr);

        const auto want_u64 = [&](u32 idx, u64& dst) {
            bool ok = false;
            dst = j.as_u64(j.at(arr, idx), ok);
            if (!ok) refuse(st, "SCR.INGEST.PLACE_SHAPE", subject,
                            "place `" + tag + "` element " + std::to_string(idx) +
                                " is not an unsigned integer.");
            return ok;
        };

        switch (*kind) {
            case es::PlaceKind::Const: {
                if (n != 3 && n != 4) break;
                u64 bits = 0, width = 0, at = 0;
                if (!want_u64(1, bits) || !want_u64(2, width) || (n == 4 && !want_u64(3, at))) return false;
                out.bits = bits;
                out.width = static_cast<u32>(width);
                out.at = static_cast<u32>(at);
                return true;
            }
            case es::PlaceKind::RData: {
                if (n < 2 || n > 4) break;
                u64 addr = 0, width = 0, at = 0;
                if (!want_u64(1, addr) || (n >= 3 && !want_u64(2, width)) || (n == 4 && !want_u64(3, at))) return false;
                out.bits = addr;
                out.width = static_cast<u32>(width);
                out.at = static_cast<u32>(at);
                return true;
            }
            case es::PlaceKind::Referent: {
                if (n != 2 && n != 3) break;
                const u32 nm = j.at(arr, 1);
                if (j.type(nm) != JType::String) break;
                out.referent.name.assign(j.as_string(nm));
                return true;
            }
            case es::PlaceKind::Expression: {
                if (n != 2) break;
                const u32 nm = j.at(arr, 1);
                if (j.type(nm) != JType::String) break;
                out.name.assign(j.as_string(nm));
                return true;
            }
            case es::PlaceKind::Port: {
                if (n != 4) break;
                const u32 nd = j.at(arr, 1), cls = j.at(arr, 2), prt = j.at(arr, 3);
                if (j.type(nd) != JType::String || j.type(cls) != JType::String ||
                    j.type(prt) != JType::String) {
                    break;
                }
                const auto parsed = es::parse_local_name(j.as_string(nd));
                if (!parsed || parsed->is_lambda_capture) {
                    refuse(st, "SCR.INGEST.PLACE_SHAPE", subject,
                           "place `port` names `" + std::string(j.as_string(nd)) +
                               "`, which is not a node instance spelling.");
                    return false;
                }
                out.port = es::PortRef{parsed->node, std::string(j.as_string(prt))};
                out.name.assign(j.as_string(cls));
                return true;
            }
            case es::PlaceKind::Derived: {
                if (n != 2) break;
                const u32 sub = j.at(arr, 1);
                if (j.type(sub) != JType::Array) break;
                out.contributors.resize(j.size(sub));
                for (u32 i = 0; i < j.size(sub); ++i) {
                    if (!read(j.at(sub, i), out.contributors[i], depth + 1)) return false;
                }
                return true;
            }
            case es::PlaceKind::Unknown:
            case es::PlaceKind::Conflict: {
                if (n != 1) break;
                return true;
            }
        }
        refuse(st, "SCR.INGEST.PLACE_SHAPE", subject,
               "place `" + tag + "` has arity " + std::to_string(n) +
                   ", which no stock record uses for that tag.");
        return false;
    }
};

}  // namespace

IngestResult ingest_script(const std::filesystem::path& exec_json,
                           const std::filesystem::path& data_json) {
    IngestResult out;
    const std::string subject = exec_json.stem().string();
    out.facts.asset = subject;
    Status& st = out.status;

    std::string text;
    Json exec;
    std::string err;
    if (!read_file(exec_json, text)) {
        refuse(st, "SCR.INGEST.FILE_MISSING", subject, "cannot read " + exec_json.string());
        return out;
    }
    if (!exec.parse(std::move(text), err)) {
        refuse(st, "SCR.INGEST.BAD_JSON", subject, exec_json.string() + ": " + err);
        return out;
    }

    const u32 er = exec.root();
    if (!keys_are(exec, er, {"asset", "name", "n_edges", "edges", "defaults"})) {
        refuse(st, "SCR.INGEST.UNKNOWN_RECORD_SHAPE", subject,
               "the execution-edge file's top level has keys {" + key_list(exec, er) +
                   "}, which is not the shape this adapter models.");
        return out;
    }

    const u32 edges = exec.find(er, "edges");
    out.facts.exit_table.reserve(exec.size(edges));
    for (u32 i = 0; i < exec.size(edges); ++i) {
        const u32 e = exec.at(edges, i);
        if (exec.type(e) != JType::Array || exec.size(e) != 3) {
            refuse(st, "SCR.INGEST.UNKNOWN_RECORD_SHAPE", subject,
                   "an execution edge is not a 3-element array.");
            return out;
        }
        const auto from = parse_hex_string(exec.as_string(exec.at(e, 0)));
        const auto pin = parse_hex_string(exec.as_string(exec.at(e, 1)));
        const auto to = parse_hex_string(exec.as_string(exec.at(e, 2)));
        if (!from || !pin || !to) {
            refuse(st, "SCR.INGEST.BAD_HEX", subject,
                   "an execution edge carries a value that is not a 0x-prefixed 64-bit hex string.");
            return out;
        }
        out.facts.exit_table.push_back({*from, *pin, *to});
    }
    {
        bool ok = false;
        const u64 stated = exec.as_u64(exec.find(er, "n_edges"), ok);
        if (!ok || stated != out.facts.exit_table.size()) ++out.residue.summary_mismatches;
    }

    const u32 defaults = exec.find(er, "defaults");
    for (u32 i = 0; i < exec.size(defaults); ++i) {
        const std::string k(exec.key(defaults, i));
        bool ok = false;
        const u64 to = exec.as_u64(exec.value_at(defaults, i), ok);
        u64 from = 0;
        try {
            from = std::stoull(k);
        } catch (...) {
            ok = false;
        }
        if (!ok) {
            refuse(st, "SCR.INGEST.UNKNOWN_RECORD_SHAPE", subject,
                   "a default exit is not <decimal node> -> <integer target>.");
            return out;
        }
        out.facts.default_exits.push_back({from, to});
    }

    // ── the data-side facts ──────────────────────────────────────────────────
    Json data;
    if (!read_file(data_json, text)) {
        refuse(st, "SCR.INGEST.FILE_MISSING", subject, "cannot read " + data_json.string());
        return out;
    }
    if (!data.parse(std::move(text), err)) {
        refuse(st, "SCR.INGEST.BAD_JSON", subject, data_json.string() + ": " + err);
        return out;
    }

    const u32 dr = data.root();
    if (!keys_are(data, dr, {"summary", "data_edges", "variable_edges", "constants", "root_edges",
                             "wired_port_edges", "variable_writes", "bodies"})) {
        refuse(st, "SCR.INGEST.UNKNOWN_RECORD_SHAPE", subject,
               "the data-edge file's top level has keys {" + key_list(data, dr) +
                   "}, which is not the shape this adapter models.");
        return out;
    }

    PlaceReader places{data, st, subject};

    const u32 bodies = data.find(dr, "bodies");
    out.facts.bodies.reserve(data.size(bodies));
    for (u32 i = 0; i < data.size(bodies); ++i) {
        const u32 b = data.at(bodies, i);
        if (!keys_are(data, b, {"proc", "ins", "blocks", "joins", "locals", "mem", "pins"})) {
            refuse(st, "SCR.INGEST.UNKNOWN_RECORD_SHAPE", subject,
                   "a body record has keys {" + key_list(data, b) + "}.");
            return out;
        }
        es::LiftedBody lb;
        lb.proc = str_of(data, b, "proc");
        const u32 locals = data.find(b, "locals");
        lb.locals.reserve(data.size(locals));
        for (u32 k = 0; k < data.size(locals); ++k) {
            const u32 l = data.at(locals, k);
            if (!keys_are(data, l, {"name", "off", "cls", "size"})) {
                refuse(st, "SCR.INGEST.UNKNOWN_RECORD_SHAPE", subject,
                       "a frame local has keys {" + key_list(data, l) + "}.");
                return out;
            }
            es::LiftedLocal ll;
            ll.name = str_of(data, l, "name");
            ll.type_class = str_of(data, l, "cls");
            ll.frame_offset = static_cast<echo::i32>(data.as_double(data.find(l, "off")));
            bool ok = false;
            ll.size = static_cast<u32>(data.as_u64(data.find(l, "size"), ok));
            lb.locals.push_back(std::move(ll));
        }
        const u32 pins = data.find(b, "pins");
        if (data.size(pins) > 0) {
            ++out.residue.bodies_with_anonymous_slots;
            out.residue.anonymous_typed_slots += data.size(pins);
        }
        out.facts.bodies.push_back(std::move(lb));
    }

    const u32 de = data.find(dr, "data_edges");
    std::map<std::pair<std::string, std::string>, std::set<std::string>> derived_procs;   // port -> bodies deriving it
    for (u32 i = 0; i < data.size(de); ++i) {
        const u32 e = data.at(de, i);
        if (keys_are(data, e, {"proc", "src_node", "src_cls", "src_port", "dst_node", "dst_cls",
                               "dst_port", "addr"})) {
            es::LiftedDataEdge d;
            d.src_node = str_of(data, e, "src_node");
            d.src_class = str_of(data, e, "src_cls");
            d.src_port = str_of(data, e, "src_port");
            d.dst_node = str_of(data, e, "dst_node");
            d.dst_class = str_of(data, e, "dst_cls");
            d.dst_port = str_of(data, e, "dst_port");
            out.facts.data_edges.push_back(std::move(d));
            continue;
        }
        // The SECOND shape in this list is a `derived` binding, and it goes to its own list. Routing
        // it into the wire list is the mistake 06 s6.2.2 consequence 2 forbids, and the harness's
        // `derived-as-wire` ablation drives exactly that.
        if (keys_are(data, e, {"proc", "kind", "src", "dst_node", "dst_cls", "dst_port", "addr"})) {
            es::LiftedDerivedBinding d;
            d.dst_node = str_of(data, e, "dst_node");
            d.dst_port = str_of(data, e, "dst_port");
            const u32 src = data.find(e, "src");
            if (data.type(src) != JType::Array) {
                refuse(st, "SCR.INGEST.UNKNOWN_RECORD_SHAPE", subject,
                       "a derived binding's `src` is not an array.");
                return out;
            }
            d.contributors.resize(data.size(src));
            for (u32 k = 0; k < data.size(src); ++k) {
                if (!places.read(data.at(src, k), d.contributors[k], 0)) return out;
            }
            derived_procs[{d.dst_node, d.dst_port}].insert(str_of(data, e, "proc"));
            out.facts.derived_bindings.push_back(std::move(d));
            continue;
        }
        refuse(st, "SCR.INGEST.UNKNOWN_RECORD_SHAPE", subject,
               "a data-edge record has keys {" + key_list(data, e) + "}.");
        return out;
    }

    const u32 ve = data.find(dr, "variable_edges");
    std::map<std::pair<std::string, std::string>, std::set<std::string>> variable_procs;   // port -> bodies reading a variable into it
    out.facts.variable_edges.reserve(data.size(ve));
    for (u32 i = 0; i < data.size(ve); ++i) {
        const u32 e = data.at(ve, i);
        if (!keys_are(data, e, {"proc", "var", "dst_node", "dst_cls", "dst_port", "addr"})) {
            refuse(st, "SCR.INGEST.UNKNOWN_RECORD_SHAPE", subject,
                   "a variable edge has keys {" + key_list(data, e) + "}.");
            return out;
        }
        out.facts.variable_edges.push_back({str_of(data, e, "var"), str_of(data, e, "dst_node"),
                                           str_of(data, e, "dst_port")});
        variable_procs[{str_of(data, e, "dst_node"), str_of(data, e, "dst_port")}].insert(str_of(data, e, "proc"));
    }

    const u32 vw = data.find(dr, "variable_writes");
    out.facts.variable_writes.reserve(data.size(vw));
    for (u32 i = 0; i < data.size(vw); ++i) {
        const u32 e = data.at(vw, i);
        if (!keys_are(data, e, {"proc", "var", "src", "addr"})) {
            refuse(st, "SCR.INGEST.UNKNOWN_RECORD_SHAPE", subject,
                   "a variable write has keys {" + key_list(data, e) + "}.");
            return out;
        }
        es::LiftedVariableWrite w;
        w.var = str_of(data, e, "var");
        w.body = str_of(data, e, "proc");
        if (!places.read(data.find(e, "src"), w.source, 0)) return out;
        out.facts.variable_writes.push_back(std::move(w));
    }

    const u32 cs = data.find(dr, "constants");
    out.facts.constants.reserve(data.size(cs));
    for (u32 i = 0; i < data.size(cs); ++i) {
        const u32 e = data.at(cs, i);
        if (!keys_are(data, e, {"proc", "kind", "value", "rdata", "dst_node", "dst_cls", "dst_port",
                                "addr"})) {
            refuse(st, "SCR.INGEST.UNKNOWN_RECORD_SHAPE", subject,
                   "a constant has keys {" + key_list(data, e) + "}.");
            return out;
        }
        es::LiftedConstant c;
        c.dst_node = str_of(data, e, "dst_node");
        c.dst_port = str_of(data, e, "dst_port");
        bool addr_ok = false;
        c.store_rva = static_cast<echo::u32>(data.as_u64(data.find(e, "addr"), addr_ok));
        // The lift emits TWO constant forms and states which: `const` carries the immediate in
        // `value` with `rdata` null, `rdata` carries the .rdata address in `rdata` with `value`
        // null. Reading `value` unconditionally would have turned every one of the 16,314 rdata
        // constants into a parse failure -- which is exactly what it did on the first run, on 431
        // of 567 scripts, and is why this reads the stated kind rather than guessing the shape.
        const std::string kind = str_of(data, e, "kind");
        bool ok = false;
        if (kind == "const") {
            c.is_rdata = false;
            c.bits = data.as_u64(data.find(e, "value"), ok);
        } else if (kind == "rdata") {
            c.is_rdata = true;
            c.bits = data.as_u64(data.find(e, "rdata"), ok);
        } else {
            refuse(st, "SCR.INGEST.UNKNOWN_CONSTANT_KIND", subject,
                   "a constant declares kind `" + kind + "`, which is neither `const` nor `rdata`.");
            return out;
        }
        if (!ok) {
            refuse(st, "SCR.INGEST.BAD_CONSTANT", subject,
                   "a `" + kind + "` constant's payload is not an unsigned 64-bit integer. A stock "
                   "immediate reaches 0xFFFFFFFFFFFFFFFF, so a signed or floating read corrupts it "
                   "silently.");
            return out;
        }
        out.facts.constants.push_back(std::move(c));
    }

    // A root whose body returns ONE expression node's output unchanged is that output's data edge
    // into the port (expression_4495b860_value returns node_4ddc94fe.teamid). The stores the lift
    // could not name ("unknown") are the body's own return traffic. Any other named place -- a
    // constant, a variable, a derived value -- means the body computes something, and the root
    // stays a root for codegen to refuse.
    const u32 wp = data.find(dr, "wired_port_edges");
    std::map<std::string, std::vector<u32>> body_results;   // proc|dst_node|dst_port -> sources
    for (u32 i = 0; i < data.size(wp); ++i) {
        const u32 e = data.at(wp, i);
        body_results[str_of(data, e, "proc") + "|" + str_of(data, e, "dst_node") + "|" + str_of(data, e, "dst_port")]
            .push_back(data.find(e, "src"));
    }
    const auto single_output = [&](const std::string& key) -> std::optional<std::array<std::string, 3>> {
        const auto it = body_results.find(key);
        if (it == body_results.end()) return std::nullopt;
        std::optional<std::array<std::string, 3>> port;
        for (const u32 src : it->second) {
            if (src == Json::kNone || data.type(src) != JType::Array || data.size(src) == 0) return std::nullopt;
            const u32 tag = data.at(src, 0);
            if (data.type(tag) != JType::String) return std::nullopt;
            const std::string_view kind = data.as_string(tag);
            if (kind == "unknown") continue;
            if (kind != "node" || data.size(src) != 4) return std::nullopt;
            std::array<std::string, 3> p;
            for (u32 k = 0; k < 3; ++k) {
                const u32 v = data.at(src, k + 1);
                if (data.type(v) != JType::String) return std::nullopt;
                p[k] = std::string(data.as_string(v));
            }
            if (port && *port != p) return std::nullopt;
            port = std::move(p);
        }
        return port;
    };
    std::size_t roots_as_edges = 0;

    // The operator a root's body computes (clamp, lerp, compares...) is lifted per body by
    // recon/script_data_edges/oplift.py into ops/<asset>.json beside graphs/. A root it lifted
    // carries the lifted DAG as its body (`op:...`); any other root keeps its procedure name, and
    // codegen refuses it by name as before.
    Json ops;
    u32 op_table = Json::kNone;
    {
        const std::filesystem::path ops_json = data_json.parent_path().parent_path() / "ops" / data_json.filename();
        std::string ops_text;
        if (std::filesystem::exists(ops_json) && read_file(ops_json, ops_text)) {
            if (!ops.parse(std::move(ops_text), err)) {
                refuse(st, "SCR.INGEST.BAD_JSON", subject, ops_json.string() + ": " + err);
                return out;
            }
            op_table = ops.find(ops.root(), "ops");
        }
    }
    const auto root_body = [&](const std::string& proc) -> std::string {
        if (op_table == Json::kNone) return proc;
        const u32 v = ops.find(op_table, proc);
        if (v == Json::kNone || ops.type(v) != JType::String) return proc;
        return "op:" + std::string(ops.as_string(v));
    };
    // A vector-returning body is lifted per float member ({"x": ..., "y": ...}); each member roots at
    // the component port `<port>.<member>`, the name the type's Bind gives it (TRANSFORMEXPRESSION
    // `position.x`).
    std::size_t component_roots = 0;
    std::set<std::pair<std::string, std::string>> vector_ports;
    const auto push_vector_root = [&](const std::string& proc, const std::string& dst_node,
                                      const std::string& dst_port) -> bool {
        if (op_table == Json::kNone) return false;
        const u32 v = ops.find(op_table, proc);
        if (v == Json::kNone || ops.type(v) != JType::Object || ops.size(v) == 0) return false;
        for (u32 k = 0; k < ops.size(v); ++k) {
            if (ops.type(ops.value_at(v, k)) != JType::String) return false;
        }
        for (u32 k = 0; k < ops.size(v); ++k) {
            out.facts.expression_roots.push_back({dst_node, dst_port + "." + std::string(ops.key(v, k)),
                                                  "op:" + std::string(ops.as_string(ops.value_at(v, k)))});
        }
        component_roots += ops.size(v) - 1;
        vector_ports.insert({dst_node, dst_port});
        return true;
    };

    const u32 re = data.find(dr, "root_edges");
    out.facts.expression_roots.reserve(data.size(re));
    for (u32 i = 0; i < data.size(re); ++i) {
        const u32 e = data.at(re, i);
        if (!keys_are(data, e, {"proc", "expr", "dst_node", "dst_cls", "dst_port", "addr"})) {
            refuse(st, "SCR.INGEST.UNKNOWN_RECORD_SHAPE", subject,
                   "an expression root has keys {" + key_list(data, e) + "}.");
            return out;
        }
        const std::string dst_node = str_of(data, e, "dst_node"), dst_port = str_of(data, e, "dst_port");
        const std::string body = str_of(data, e, "expr");
        if (push_vector_root(body, dst_node, dst_port)) continue;
        // A lifted operator is exact; the single-source reading skips the sources it could not name.
        const std::string lifted = root_body(body);
        if (const auto src = lifted.starts_with("op:") ? std::nullopt : single_output(body + "|" + dst_node + "|" + dst_port)) {
            out.facts.data_edges.push_back({(*src)[0], (*src)[1], (*src)[2], dst_node, str_of(data, e, "dst_cls"), dst_port});
            ++roots_as_edges;
            continue;
        }
        out.facts.expression_roots.push_back({dst_node, dst_port, lifted});
    }

    // An operator an accessor computes into an engine node's input (arena's BALANCEQUERY `key` =
    // matchisprivate ? one symbol : another) is lifted by oplift.py under `inputs`. It roots at that
    // input, and the planner computes it where it fills the node. Two bodies disagreeing on one input
    // leave it unset, which codegen refuses by name.
    std::map<std::pair<std::string, std::string>, std::optional<std::string>> input_ops;
    if (op_table != Json::kNone) {
        const u32 table = ops.find(ops.root(), "inputs");
        for (u32 p = 0; table != Json::kNone && p < ops.size(table); ++p) {
            const u32 per_body = ops.value_at(table, p);
            if (ops.type(per_body) != JType::Object) {
                refuse(st, "SCR.INGEST.UNKNOWN_RECORD_SHAPE", subject, "an `inputs` entry is not an object.");
                return out;
            }
            for (u32 k = 0; k < ops.size(per_body); ++k) {
                const std::string_view key = ops.key(per_body, k);
                const u32 v = ops.value_at(per_body, k);
                const std::size_t bar = key.find('|');
                if (bar == std::string_view::npos || ops.type(v) != JType::String) {
                    refuse(st, "SCR.INGEST.UNKNOWN_RECORD_SHAPE", subject,
                           "an operator input `" + std::string(key) + "` is not `node|port` to a string.");
                    return out;
                }
                const std::pair<std::string, std::string> port{std::string(key.substr(0, bar)), std::string(key.substr(bar + 1))};
                const std::string body = "op:" + std::string(ops.as_string(v));
                const auto [at, fresh] = input_ops.emplace(port, body);
                if (!fresh && at->second != body) at->second.reset();
            }
        }
    }
    if (op_table != Json::kNone) {
        const u32 table = ops.find(ops.root(), "order");
        for (u32 k = 0; table != Json::kNone && k < ops.size(table); ++k) {
            const u32 list = ops.value_at(table, k);
            es::LiftedAccessorOrder order{std::string(ops.key(table, k)), {}};
            for (u32 i = 0; ops.type(list) == JType::Array && i < ops.size(list); ++i) {
                const u32 port = ops.at(list, i);
                if (ops.type(port) != JType::String) break;
                order.ports.emplace_back(ops.as_string(port));
            }
            if (ops.type(list) != JType::Array || order.ports.size() != ops.size(list)) {
                refuse(st, "SCR.INGEST.UNKNOWN_RECORD_SHAPE", subject,
                       "the accessor order of `" + order.node + "` is not a list of port names.");
                return out;
            }
            out.facts.accessor_orders.push_back(std::move(order));
        }
    }
    // An input whose operator is one port read unchanged (`i;port node_fbd22f80 senderuserid`, arena's
    // node_136350c7.userid) is the data edge the dataflow already lifted into that input; rooting it
    // too would feed the port twice.
    std::set<std::string> wired_inputs;
    for (const es::LiftedDataEdge& e : out.facts.data_edges)
        wired_inputs.insert(e.dst_node + "|" + e.dst_port + "|port " + e.src_node + " " + e.src_port);
    const auto is_lifted_wire = [&](const std::pair<std::string, std::string>& port, const std::string& body) {
        const std::size_t type_end = body.find(';');
        if (type_end == std::string::npos || body.find(';', type_end + 1) != std::string::npos) return false;
        return wired_inputs.contains(port.first + "|" + port.second + "|" + body.substr(type_end + 1));
    };
    std::size_t input_roots = 0;
    for (const auto& [port, body] : input_ops) {
        if (!body || is_lifted_wire(port, *body)) continue;
        out.facts.expression_roots.push_back({port.first, port.second, *body});
        ++input_roots;
    }
    // A derived binding is the value of an operator the dataflow could not name. Where oplift named it,
    // as an accessor's lifted root or an engine input, the operator is the port's source.
    std::set<std::pair<std::string, std::string>> op_ports;
    for (const auto& [port, body] : input_ops) op_ports.insert(port);
    for (const auto& [key, sources] : body_results) {
        const std::size_t a = key.find('|'), b = key.find('|', a + 1);
        if (key.starts_with("expression_") && root_body(key.substr(0, a)).starts_with("op:")) {
            op_ports.insert({key.substr(a + 1, b - a - 1), key.substr(b + 1)});
        }
    }
    // A port no accessor fills belongs to a node the compiler inlined whole into the bodies that read
    // it (arena's STRINGCONDITION in expression_1bc7be9b_value): where each of those bodies is lifted,
    // the operator holds the value and the port is never read on its own.
    std::set<std::pair<std::string, std::string>> rooted_ports;
    for (const auto& [key, sources] : body_results) {
        const std::size_t a = key.find('|'), b = key.find('|', a + 1);
        rooted_ports.insert({key.substr(a + 1, b - a - 1), key.substr(b + 1)});
    }
    for (u32 i = 0; i < data.size(re); ++i) {
        rooted_ports.insert({str_of(data, data.at(re, i), "dst_node"), str_of(data, data.at(re, i), "dst_port")});
    }
    // A variable read into such a port of a node no operator reads (a STRINGCONDITION's `condition`) is the
    // lifted operator's `var` leaf: the node was compiled whole into the operator.
    using PortProcs = std::map<std::pair<std::string, std::string>, std::set<std::string>>;
    const auto inlined_into_lifted = [&](const std::pair<std::string, std::string>& port, const PortProcs& by_port) {
        if (rooted_ports.count(port) != 0) return false;
        const auto procs = by_port.find(port);
        return procs != by_port.end() && std::all_of(procs->second.begin(), procs->second.end(), [&](const std::string& proc) {
                   return root_body(proc).starts_with("op:");
               });
    };
    std::size_t superseded_derived = 0;
    std::erase_if(out.facts.derived_bindings, [&](const es::LiftedDerivedBinding& d) {
        const bool superseded = op_ports.count({d.dst_node, d.dst_port}) != 0 || inlined_into_lifted({d.dst_node, d.dst_port}, derived_procs);
        superseded_derived += superseded;
        return superseded;
    });
    std::set<std::string> read_nodes;
    for (const es::LiftedDataEdge& e : out.facts.data_edges) read_nodes.insert(e.src_node);
    for (const char* table_name : {"ops", "inputs"}) {
        const u32 table = op_table == Json::kNone ? Json::kNone : ops.find(ops.root(), table_name);
        for (u32 k = 0; table != Json::kNone && k < ops.size(table); ++k) {
            const u32 v = ops.value_at(table, k);
            if (ops.type(v) == JType::String) add_port_reads(ops.as_string(v), read_nodes);
            for (u32 m = 0; ops.type(v) == JType::Object && m < ops.size(v); ++m) {
                const u32 dag = ops.value_at(v, m);
                if (ops.type(dag) == JType::String) add_port_reads(ops.as_string(dag), read_nodes);
            }
        }
    }
    const std::size_t superseded_var_edges = std::erase_if(out.facts.variable_edges, [&](const es::LiftedVariableEdge& e) {
        return read_nodes.count(e.dst_node) == 0 && inlined_into_lifted({e.dst_node, e.dst_port}, variable_procs);
    });

    // A wired port with no root record and no other fact on its port (5,9xx across the corpus, e.g.
    // 83f4c6b824ae5f4e's expression_1d8e546a_show) was read by nobody, so the port silently lost its
    // accessor. It is lifted like a root: one node output unchanged is a data edge, one variable
    // unchanged is a variable edge, and anything else is a root codegen refuses by name.
    std::set<std::pair<std::string, std::string>> covered = vector_ports;
    for (const es::LiftedDataEdge& e : out.facts.data_edges) covered.insert({e.dst_node, e.dst_port});
    for (const es::LiftedDerivedBinding& e : out.facts.derived_bindings) covered.insert({e.dst_node, e.dst_port});
    for (const es::LiftedVariableEdge& e : out.facts.variable_edges) covered.insert({e.dst_node, e.dst_port});
    // A constant execute_node stores on a port its accessor then overwrites is the node struct's
    // init (arena's 2ff241f2.value: a 1 stored with `instanced`, then the accessor's 0). Stock
    // runs the accessor, so the accessor is the port's source and the constant is not.
    std::set<std::pair<std::string, std::string>> accessor_ports;
    for (const auto& [key, sources] : body_results) {
        const std::size_t a = key.find('|'), b = key.find('|', a + 1);
        if (key.starts_with("expression_")) accessor_ports.insert({key.substr(a + 1, b - a - 1), key.substr(b + 1)});
    }
    for (const es::LiftedExpressionRoot& e : out.facts.expression_roots) accessor_ports.insert({e.dst_node, e.dst_port});
    for (const auto& [port, body] : input_ops) accessor_ports.insert(port);
    for (const es::LiftedConstant& e : out.facts.constants) {
        if (!accessor_ports.count({e.dst_node, e.dst_port})) covered.insert({e.dst_node, e.dst_port});
    }
    for (const es::LiftedExpressionRoot& e : out.facts.expression_roots) covered.insert({e.dst_node, e.dst_port});
    const auto single_variable = [&](const std::vector<u32>& sources) -> std::optional<std::string> {
        std::optional<std::string> var;
        for (const u32 src : sources) {
            if (src == Json::kNone || data.type(src) != JType::Array || data.size(src) == 0) return std::nullopt;
            const u32 tag = data.at(src, 0);
            if (data.type(tag) != JType::String) return std::nullopt;
            const std::string_view kind = data.as_string(tag);
            if (kind == "unknown") continue;
            if (kind != "var" || data.size(src) != 2 || data.type(data.at(src, 1)) != JType::String) return std::nullopt;
            const std::string name(data.as_string(data.at(src, 1)));
            if (var && *var != name) return std::nullopt;
            var = name;
        }
        return var;
    };
    std::size_t ports_as_edges = 0, ports_as_var_edges = 0, ports_as_roots = 0;
    for (const auto& [key, sources] : body_results) {
        const std::size_t a = key.find('|'), b = key.find('|', a + 1);
        const std::string proc = key.substr(0, a), dst_node = key.substr(a + 1, b - a - 1), dst_port = key.substr(b + 1);
        if (!proc.starts_with("expression_") || !covered.insert({dst_node, dst_port}).second) continue;
        const std::string lifted = root_body(proc);
        if (push_vector_root(proc, dst_node, dst_port)) {
            ++ports_as_roots;
        } else if (lifted.starts_with("op:")) {
            out.facts.expression_roots.push_back({dst_node, dst_port, lifted});
            ++ports_as_roots;
        } else if (const auto src = single_output(key)) {
            out.facts.data_edges.push_back({(*src)[0], (*src)[1], (*src)[2], dst_node, {}, dst_port});
            ++ports_as_edges;
        } else if (const auto var = single_variable(sources)) {
            out.facts.variable_edges.push_back({*var, dst_node, dst_port});
            ++ports_as_var_edges;
        } else {
            out.facts.expression_roots.push_back({dst_node, dst_port, lifted});
            ++ports_as_roots;
        }
    }

    // MSVC inlined some set-variable nodes' own `value` accessor into execute_node_<id> (arena's
    // `var - deltatime/1e6`), so the write records the accessor's operands or nothing it could name.
    // The node still carries that accessor on its `value` port; the write stores it, as an authored
    // set-variable does. The literal differential runs stock's inlined body against the emitted call.
    for (es::LiftedVariableWrite& w : out.facts.variable_writes) {
        if (w.source.kind != es::PlaceKind::Derived && w.source.kind != es::PlaceKind::Unknown) continue;
        if (!w.body.starts_with("execute_node_")) continue;
        const std::string id = w.body.substr(std::string_view("execute_node_").size());
        const std::string accessor = "expression_" + id + "_value";
        if (!body_results.count(accessor + "|node_" + id + "|value")) continue;
        w.source = {};
        w.source.kind = es::PlaceKind::Expression;
        w.source.name = accessor;
    }

    std::size_t superseded_constants = 0;
    std::erase_if(out.facts.constants, [&](const es::LiftedConstant& c) {
        const bool superseded = accessor_ports.count({c.dst_node, c.dst_port}) != 0;
        superseded_constants += superseded;
        return superseded;
    });
    out.residue.wired_port_records = data.size(wp);

    // The file states its own counts. Comparing them against the lists actually read is a cheap
    // second reader of the same bytes, and it is the check that catches a parser that quietly lost
    // the tail of an array.
    const u32 sm = data.find(dr, "summary");
    const auto stated = [&](const char* k) -> u64 {
        const u32 v = data.find(sm, k);
        if (v == Json::kNone) return ~u64{0};
        bool ok = false;
        const u64 r = data.as_u64(v, ok);
        return ok ? r : ~u64{0};
    };
    const std::pair<u64, std::size_t> checks[] = {
        {stated("edges"), out.facts.data_edges.size() + out.facts.derived_bindings.size() + superseded_derived - roots_as_edges - ports_as_edges},
        {stated("var_edges"), out.facts.variable_edges.size() + superseded_var_edges - ports_as_var_edges},
        {stated("var_writes"), out.facts.variable_writes.size()},
        {stated("consts"), out.facts.constants.size() + superseded_constants},
        {stated("roots"), out.facts.expression_roots.size() + roots_as_edges - ports_as_roots - component_roots - input_roots},
        {stated("port_edges"), out.residue.wired_port_records},
        {stated("bodies"), out.facts.bodies.size()},
    };
    for (const auto& c : checks) {
        if (c.first != c.second) ++out.residue.summary_mismatches;
    }

    return out;
}

std::vector<WiredPortRecord> read_wired_ports(const std::filesystem::path& data_json,
                                              echo::Status& status) {
    std::vector<WiredPortRecord> out;
    std::string text, err;
    if (!read_file(data_json, text)) {
        refuse(status, "SCR.INGEST.FILE_MISSING", data_json.string(), "cannot read the file");
        return out;
    }
    Json j;
    if (!j.parse(std::move(text), err)) {
        refuse(status, "SCR.INGEST.BAD_JSON", data_json.string(), err);
        return out;
    }
    const u32 wp = j.find(j.root(), "wired_port_edges");
    if (wp == Json::kNone) return out;
    out.reserve(j.size(wp));
    for (u32 i = 0; i < j.size(wp); ++i) {
        const u32 e = j.at(wp, i);
        WiredPortRecord r;
        r.dst_node = str_of(j, e, "dst_node");
        r.dst_port = str_of(j, e, "dst_port");
        const u32 src = j.find(e, "src");
        if (src != Json::kNone && j.type(src) == JType::Array && j.size(src) > 0) {
            const u32 tag = j.at(src, 0);
            if (j.type(tag) == JType::String) r.src_tag.assign(j.as_string(tag));
        }
        out.push_back(std::move(r));
    }
    return out;
}

}  // namespace scr
