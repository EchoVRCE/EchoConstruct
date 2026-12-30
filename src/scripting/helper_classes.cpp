#include <echo/scripting/helper_classes.hpp>
#include <echo/scripting/codegen_expr.hpp>
#include <echo/scripting/lift_switches.hpp>
#include <echo/foundation/primitives.hpp>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <tuple>

namespace echo::script {
namespace {

constexpr u64 kFnvBasis = 0xcbf29ce484222325ull;
constexpr u64 kFnvPrime = 0x100000001b3ull;
constexpr std::string_view kFrameHeader = "thread__";

Diagnostic blocking(std::string code, std::string message) {
    return {Severity::Blocking, std::move(code), std::move(message), {}, {}};
}

// The file's lines with any trailing CR removed; false when it does not open.
bool read_lines(const std::filesystem::path& path, std::vector<std::string>& lines) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (lines.empty() && line.starts_with("\xEF\xBB\xBF")) line.erase(0, 3);   // an editor's UTF-8 byte order mark
        lines.push_back(std::move(line));
    }
    return true;
}

std::vector<std::string> split(std::string_view s, char sep) {
    std::vector<std::string> out;
    for (;;) {
        const std::size_t cut = s.find(sep);
        out.emplace_back(s.substr(0, cut));
        if (cut == std::string_view::npos) return out;
        s.remove_prefix(cut + 1);
    }
}

std::vector<std::string> words(std::string_view s) {
    std::vector<std::string> out;
    for (std::string& w : split(s, ' ')) {
        if (!w.empty()) out.push_back(std::move(w));
    }
    return out;
}

std::optional<u64> parse_u64(std::string_view s, int base) {
    u64 v{};
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), v, base);
    if (ec != std::errc{} || end != s.data() + s.size() || s.empty()) return std::nullopt;
    return v;
}

void fnv(u64& h, std::string_view s) {
    for (const char c : s) h = (h ^ static_cast<u8>(c)) * kFnvPrime;
}

std::string seal_hex(u64 v) {
    char buf[17];
    std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(v));
    return buf;
}

constexpr std::string_view kKindNames[] = {"row", "routine", "data", "inline-only"};

std::optional<HelperKind> parse_kind(std::string_view s) {
    for (std::size_t k = 0; k < std::size(kKindNames); ++k) {
        if (s == kKindNames[k]) return static_cast<HelperKind>(k);
    }
    return std::nullopt;
}

std::optional<HelperVerdictKind> parse_verdict(std::string_view s) {
    if (s == "P") return HelperVerdictKind::Pass;
    if (s == "F") return HelperVerdictKind::Fail;
    if (s == "N") return HelperVerdictKind::NotRun;
    if (s == "C") return HelperVerdictKind::CannotConfirm;
    return std::nullopt;
}

// MODULE_CLASS_PORTS' engine type code as a row type letter
char letter_of_code(int code) {
    switch (code) {
        case 0: return 'i';
        case 1: return 'f';
        case 2: case 3: return 'q';
        case 4: return 'b';
        case 5: case 6: return 's';
        default: return 'a';
    }
}

int code_of_letter(char t) {
    switch (t) {
        case 'i': return 0;
        case 'f': return 1;
        case 'q': return 2;
        case 'b': return 4;
        case 's': return 6;
        default: return 7;
    }
}

bool is_type_letter(char t) { return std::string_view("fibqsa").find(t) != std::string_view::npos; }

// The literal leaves a row's steps may hold, with their type; codegen's grammar spells them so.
std::optional<char> leaf_type(std::string_view op) {
    if (op == "f" || op == "i" || op == "q" || op == "s") return op[0];
    return std::nullopt;
}

struct OpSignature { char result{}; std::string operands; };

// kOperators' result and operand letters, read through operator_key_text's first line.
std::optional<OpSignature> op_signature(std::string_view op) {
    const std::string text = operator_key_text(op);
    if (text.empty()) return std::nullopt;
    const std::vector<std::string> head = split(std::string_view(text).substr(0, text.find('\n')), '\t');
    if (head.size() < 3 || head[1].size() != 1) return std::nullopt;
    return OpSignature{head[1][0], head[2]};
}

struct MemberFacts { char type{}; bool output{}; };
using ClassMembers = std::map<std::string, std::map<std::string, MemberFacts>, std::less<>>;

ClassMembers read_module_classes(const std::filesystem::path& dir) {
    ClassMembers out;
    std::vector<std::string> lines;
    read_lines(dir / "MODULE_CLASS_PORTS.tsv", lines);
    for (const std::string& line : lines) {
        if (line.empty() || line.starts_with('#')) continue;
        const std::vector<std::string> r = split(line, '\t');
        if (r.size() < 8 || r[0] == "class" || r[2].empty()) continue;
        out[r[0]][r[2]] = {letter_of_code(std::atoi(r[6].c_str())), r[7] == "1"};
    }
    return out;
}

// One row's text checks (4.1). Empty: the row is legal.
std::string check_row(const HelperClass& row, const ClassMembers& classes) {
    const auto cls = classes.find(row.cls);
    if (cls == classes.end()) return "'" + row.cls + "' is not a helper class of MODULE_CLASS_PORTS.tsv";
    // a member may be both an input and an output (in-out: the body reads it and stores it back), once on each side
    std::set<std::string> seen, seen_in, seen_out;
    const auto port = [&](const std::string& member, char type, std::set<std::string>& side) -> std::string {
        const auto m = cls->second.find(member);
        if (m == cls->second.end()) return "'" + member + "' is not a member of " + row.cls;
        if (!side.insert(member).second) return "'" + member + "' is listed twice";
        seen.insert(member);
        if (!is_type_letter(type)) return "'" + member + "' has the type '" + std::string(1, type) + "', which is none of f i b q s a";
        if (type != m->second.type) return "'" + member + "' is typed '" + std::string(1, type) + "' but its member is '" + std::string(1, m->second.type) + "'";
        return {};
    };
    for (const HelperPort& p : row.inputs) {
        if (std::string why = port(p.member, p.type, seen_in); !why.empty()) return why;
    }
    for (const HelperOutput& o : row.outputs) {
        if (std::string why = port(o.member, o.type, seen_out); !why.empty()) return why;
    }
    for (const auto& [member, facts] : cls->second) {
        if (member != kFrameHeader && !seen.contains(member)) return "member '" + member + "' of " + row.cls + " is missing from the row";
    }

    const bool data_like = row.kind == HelperKind::Data || row.kind == HelperKind::InlineOnly;
    if (data_like && !row.steps.empty()) return "a " + std::string(kKindNames[static_cast<int>(row.kind)]) + " row has no steps";
    if (!row.domain.empty() && row.kind != HelperKind::Routine) return "only a routine row has a domain";
    if (!row.missing.empty()) {
        if (!row.steps.empty()) return "a row that waits on '" + row.missing + "' has no steps";
        for (const HelperOutput& o : row.outputs) {
            if (o.ref != "?") return "a row that waits on '" + row.missing + "' refers every output as '?', not '" + o.ref + "'";
        }
    }

    // each step's type, checked against kOperators' operand letters
    std::vector<char> step_type;
    for (std::size_t k = 0; k < row.steps.size(); ++k) {
        const std::vector<std::string> tok = words(row.steps[k]);
        const std::string at = "step " + std::to_string(k) + " ('" + row.steps[k] + "')";
        if (tok.empty()) return at + " is empty";
        if (const auto leaf = leaf_type(tok[0])) {
            if (tok.size() != 2) return at + " is a literal with no single value";
            // the importer's rule for a constant leaf (graph_import.cpp leaf_feed): exactly 8 hex digits, 16 for q
            const std::size_t digits = *leaf == 'q' ? 16 : 8;
            const bool hex = std::all_of(tok[1].begin(), tok[1].end(), [](char ch) { return std::isxdigit(static_cast<unsigned char>(ch)) != 0; });
            if (*leaf != 's' && (tok[1].size() != digits || !hex))
                return at + " has the value '" + tok[1] + "', which is not " + std::to_string(digits) + " hex digits";
            if (*leaf == 's' && (tok[1].size() % 2 != 0 || !hex))
                return at + " has the text '" + tok[1] + "', which is not written as pairs of hex digits";
            step_type.push_back(*leaf);
            continue;
        }
        const auto sig = op_signature(tok[0]);
        if (!sig) return at + " uses '" + tok[0] + "', which is not an operation codegen emits";
        if (tok.size() - 1 != sig->operands.size()) return at + " gives " + std::to_string(tok.size() - 1) + " operands to '" + tok[0] + "', which takes " + std::to_string(sig->operands.size());
        std::vector<char> operand_types;
        std::optional<char> any_type;   // '*' operands (a select's two values) take one type, whatever it is
        for (std::size_t a = 1; a < tok.size(); ++a) {
            const std::string& ref = tok[a];
            const bool earlier = ref.starts_with('#');
            const auto index = parse_u64(earlier ? std::string_view(ref).substr(1) : std::string_view(ref), 10);
            if (!index || (earlier ? *index >= k : *index >= row.inputs.size())) return at + " refers to '" + ref + "', which is out of range";
            const char t = earlier ? step_type[*index] : row.inputs[*index].type;
            const char want = sig->operands[a - 1] == '*' ? any_type.value_or(t) : sig->operands[a - 1];
            if (sig->operands[a - 1] == '*') any_type = want;
            if (t != want) return at + " gives '" + tok[0] + "' a '" + std::string(1, t) + "' where it takes '" + std::string(1, want) + "'";
            operand_types.push_back(t);
        }
        step_type.push_back(sig->result == '*' ? operand_types.at(1) : sig->result);
    }

    bool any_step_ref = false;
    for (const HelperOutput& o : row.outputs) {
        if (o.ref == "?") {
            if (row.missing.empty()) return "output '" + o.member + "' is '?' but the row waits on nothing";
            continue;
        }
        const bool step = o.ref.starts_with('#');
        const auto index = parse_u64(step ? std::string_view(o.ref).substr(1) : std::string_view(o.ref), 10);
        if (!index || (step ? *index >= row.steps.size() : *index >= row.inputs.size())) return "output '" + o.member + "' refers to '" + o.ref + "', which is out of range";
        const char t = step ? step_type[*index] : row.inputs[*index].type;
        if (t != o.type) return "output '" + o.member + "' is '" + std::string(1, o.type) + "' but '" + o.ref + "' is '" + std::string(1, t) + "'";
        any_step_ref |= step;
    }
    if (is_checked(row)) {
        if (row.outputs.empty() && !row.steps.empty()) return "a checked row with no outputs has steps (only a pass-through row has no outputs, and it has no steps)";
        if (!row.outputs.empty() && !row.steps.empty() && !any_step_ref) return "a row whose outputs are all identities has no steps";
    }
    if (row.templ) {
        if (row.steps.empty()) return "a template row needs steps";
        if (row.outputs.size() != 1 || !row.outputs[0].ref.starts_with('#') || !row.alias.empty()) {
            return "template=yes needs one computed output and no alias";
        }
    }
    return {};
}

std::optional<HelperClass> parse_row(const std::vector<std::string>& f, std::string& why) {
    HelperClass row;
    row.cls = f[0];
    const auto kind = parse_kind(f[1]);
    if (!kind) {
        why = "kind '" + f[1] + "' is none of row, routine, data, inline-only";
        return std::nullopt;
    }
    row.kind = *kind;
    row.friendly = f[2];
    row.category = f[3];
    for (const std::string& w : words(f[4])) {
        const std::size_t colon = w.rfind(':');
        if (colon == std::string::npos || colon + 2 != w.size()) {
            why = "input '" + w + "' is not member:type";
            return std::nullopt;
        }
        row.inputs.push_back({w.substr(0, colon), w.back()});
    }
    for (const std::string& w : words(f[5])) {
        const std::size_t eq = w.find('='), colon = w.rfind(':', eq);
        if (eq == std::string::npos || colon == std::string::npos || colon + 2 != eq || eq + 1 == w.size()) {
            why = "output '" + w + "' is not member:type=ref";
            return std::nullopt;
        }
        row.outputs.push_back({w.substr(0, colon), w[colon + 1], w.substr(eq + 1)});
    }
    if (!f[6].empty()) row.steps = split(f[6], '|');
    row.alias = f[7];
    if (f[8] != "yes" && f[8] != "no") {
        why = "template '" + f[8] + "' is neither yes nor no";
        return std::nullopt;
    }
    row.templ = f[8] == "yes";
    row.domain = f[9];
    row.missing = f[10];
    row.note = f[11];
    return row;
}

std::string friendly_of(const HelperClass& row) { return row.friendly.empty() ? row.cls : row.friendly; }

}  // namespace

std::string helper_port_output_text(std::string_view friendly, std::string_view member) {
    return "'" + std::string(friendly) + "' works out '" + std::string(member) + "' itself, so nothing can be wired into it. Remove this wire.";
}

std::string helper_ledger_seal_text(std::string_view file) {
    return "The helper check results in " + std::string(file) +
           " were edited by hand or are damaged, so no helper class will compile until they are regenerated.";
}

bool is_checked(const HelperClass& row) {
    return (row.kind == HelperKind::Row || row.kind == HelperKind::Routine) && row.missing.empty();
}

const HelperClass* HelperTable::find(std::string_view cls, HelperKind kind) const {
    for (const HelperClass& row : rows) {
        if (row.cls == cls && row.kind == kind) return &row;
    }
    return nullptr;
}

const HelperVerdict* HelperLedger::find(std::string_view cls, HelperKind kind, u64 key) const {
    if (!sealed) return nullptr;
    for (const HelperVerdict& v : rows) {
        if (v.cls == cls && v.kind == kind && v.key == key) return &v;
    }
    return nullptr;
}

std::string ledger_seal(std::span<const std::string> data_lines) {
    u64 h = kFnvBasis;
    for (std::size_t i = 0; i < data_lines.size(); ++i) {
        if (i > 0) h = (h ^ static_cast<u8>('\n')) * kFnvPrime;
        fnv(h, data_lines[i]);
    }
    return seal_hex(h);
}

u64 helper_row_key(const HelperClass& row) {
    std::string inputs, outputs;
    for (const HelperPort& p : row.inputs) inputs += (inputs.empty() ? "" : " ") + p.member + ":" + p.type;
    for (const HelperOutput& o : row.outputs) outputs += (outputs.empty() ? "" : " ") + o.member + ":" + o.type + "=" + o.ref;
    std::string steps;
    std::vector<std::string> ops;
    for (const std::string& s : row.steps) {
        steps += (steps.empty() ? "" : "|") + s;
        const std::vector<std::string> tok = words(s);
        if (!tok.empty() && !leaf_type(tok[0]) && std::find(ops.begin(), ops.end(), tok[0]) == ops.end()) ops.push_back(tok[0]);
    }
    u64 h = kFnvBasis;
    fnv(h, kKindNames[static_cast<int>(row.kind)]);
    for (const std::string* column : std::initializer_list<const std::string*>{&inputs, &outputs, &steps, &row.domain, &row.missing}) {
        fnv(h, "\t");
        fnv(h, *column);
    }
    for (const std::string& op : ops) fnv(h, operator_key_text(op));
    return h;
}

Result<HelperTable> load_helper_table(const std::filesystem::path& catalog_dir) {
    const std::filesystem::path file = catalog_dir / kHelperClassesFile;
    std::vector<std::string> lines;
    if (!read_lines(file, lines)) return HelperTable{};
    const std::string name = echo::path_utf8(file);
    const auto refuse = [&](std::size_t line, const std::string& why) {
        return std::vector{blocking("SCR.GRAPH.CATALOG_MISSING", name + " line " + std::to_string(line + 1) + ": " + why + ".")};
    };
    const ClassMembers classes = read_module_classes(catalog_dir);
    HelperTable table;
    bool header = false;
    std::map<std::string, std::size_t> template_steps;   // joined steps -> line
    for (std::size_t n = 0; n < lines.size(); ++n) {
        const std::string& line = lines[n];
        if (line.empty() || line.starts_with('#')) continue;
        if (!header) {
            if (line != kHelperClassesHeader) return refuse(n, "this is not the helper table's header");
            header = true;
            continue;
        }
        const std::vector<std::string> fields = split(line, '\t');
        if (fields.size() != 12) return refuse(n, "a row has 12 tab-separated columns, this one " + std::to_string(fields.size()));
        std::string why;
        std::optional<HelperClass> row = parse_row(fields, why);
        if (!row) return refuse(n, why);
        if (table.find(row->cls, row->kind)) return refuse(n, row->cls + " has a second " + fields[1] + " row");
        if (why = check_row(*row, classes); !why.empty()) return refuse(n, why);
        if (row->templ) {
            std::string joined;
            for (const std::string& s : row->steps) joined += s + "|";
            if (const auto [at, fresh] = template_steps.try_emplace(joined, n); !fresh) {
                return refuse(n, "its steps equal the template row on line " + std::to_string(at->second + 1));
            }
        }
        row->key = helper_row_key(*row);
        table.rows.push_back(std::move(*row));
    }
    return table;
}

Result<HelperLedger> load_helper_ledger(const std::filesystem::path& catalog_dir) {
    const std::filesystem::path file = catalog_dir / kHelperLedgerFile;
    std::vector<std::string> lines;
    HelperLedger ledger;
    if (!read_lines(file, lines)) {
        ledger.sealed = true;   // no file: no verdicts, nothing to distrust
        return ledger;
    }
    std::string seal;
    std::vector<std::string> data;
    bool header = false;
    for (const std::string& line : lines) {
        if (line.starts_with("# seal ")) {
            seal = line.substr(7);
        } else if (line.empty() || line.starts_with('#')) {
            continue;
        } else if (!header && line == kHelperLedgerHeader) {
            header = true;
        } else {
            data.push_back(line);
        }
    }
    const auto unsealed = [&] {
        Result<HelperLedger> out(HelperLedger{});
        out.add(Diagnostic{Severity::Warning, std::string(kHelperLedgerSealCode), helper_ledger_seal_text(echo::path_utf8(file)), {}, {}});
        return out;
    };
    if (!header || (seal != ledger_seal(data) && !detail::g_mutant_helper_ledger_ignores_seal)) return unsealed();
    std::set<std::tuple<std::string, HelperKind, u64>> seen;
    for (const std::string& line : data) {
        const std::vector<std::string> f = split(line, '\t');
        HelperVerdict v;
        const auto kind = f.size() == 10 ? parse_kind(f[1]) : std::nullopt;
        const auto key = f.size() == 10 ? parse_u64(f[2], 16) : std::nullopt;
        const auto with_body = f.size() == 10 ? parse_u64(f[3], 10) : std::nullopt;
        const auto run = f.size() == 10 ? parse_u64(f[4], 10) : std::nullopt;
        const auto vectors = f.size() == 10 ? parse_u64(f[5], 10) : std::nullopt;
        const auto exec = f.size() == 10 ? parse_verdict(f[6]) : std::nullopt;
        const auto structure = f.size() == 10 ? parse_verdict(f[7]) : std::nullopt;
        if (!kind || !key || !with_body || !run || !vectors || !exec || !structure) return unsealed();   // sealed but unreadable: trust none
        if (!seen.emplace(f[0], *kind, *key).second) return unsealed();   // two verdicts for one row: neither can be trusted
        v.cls = f[0];
        v.kind = *kind;
        v.key = *key;
        v.modules_with_body = static_cast<u32>(*with_body);
        v.modules_run = static_cast<u32>(*run);
        v.vectors = static_cast<u32>(*vectors);
        v.exec = *exec;
        v.structure = *structure;
        if (f[8] != "-") v.writes = split(f[8], ',');
        v.why = f[9];
        ledger.rows.push_back(std::move(v));
    }
    ledger.sealed = true;
    return ledger;
}

// The exec half of a ledger why, shown to the user only when it names nothing by hash (no "0x", no run of 8 hex digits).
static std::string shown_exec_cause(const std::string& why) {
    const std::size_t end = why.find("; structure: ");
    const std::string cause = why.starts_with("exec: ") ? why.substr(6, end == std::string::npos ? end : end - 6) : std::string();
    std::size_t hex_run = 0;
    bool hashed = cause.find("0x") != std::string::npos || cause.empty();
    for (const char c : cause) {
        const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        hex_run = hex ? hex_run + 1 : 0;
        hashed |= hex_run >= 8;
    }
    return hashed ? "the game's helper could not be trusted when it ran" : cause;
}

std::string helper_refusal(const HelperClass& row, const HelperLedger& ledger) {
    const std::string f = friendly_of(row);
    if (row.kind == HelperKind::InlineOnly) return "'" + f + "' is always folded into its reader in the game's scripts, so there is no copy to check it against.";
    if (row.kind == HelperKind::Data) return "'" + f + "' needs texts from the installed game.";
    if (!row.missing.empty()) return "'" + f + "' needs an operation this editor does not have yet (" + row.missing + ").";
    const std::string unchecked = "'" + f + "' has not yet been checked against the game's own helper, so this editor will not compile it.";
    if (lift_kind_off("helper_ledger_gate")) return unchecked;
    if (!ledger.sealed) return "The helper check results were edited by hand or are damaged, so '" + f + "' will not compile until they are regenerated.";
    const HelperVerdict* v = ledger.find(row.cls, row.kind, helper_row_key(row));
    if (v == nullptr && detail::g_mutant_helper_refusal_ignores_key) {
        for (const HelperVerdict& r : ledger.rows) {
            if (r.cls == row.cls && r.kind == row.kind) v = &r;
        }
    }
    if (v == nullptr) {
        const bool stale = std::any_of(ledger.rows.begin(), ledger.rows.end(), [&](const HelperVerdict& r) { return r.cls == row.cls && r.kind == row.kind; });
        return stale ? "'" + f + "' changed since it was last checked against the game's own helper." : unchecked;
    }
    // The ledger's why names game modules by hash: it stays in the ledger and the check's log, never in this text.
    if (v->exec == HelperVerdictKind::Fail) return "'" + f + "' gave a different result from the game's own helper when checked, so this editor will not compile it.";
    const auto unconfirmed = [&](const std::string& why) {
        return "'" + f + "''s description could not be confirmed against the game's own helper (" + why + "), so this editor will not compile it.";
    };
    if (v->exec == HelperVerdictKind::CannotConfirm) return unconfirmed(shown_exec_cause(v->why));
    if (v->exec != HelperVerdictKind::Pass) return unconfirmed("the game's helper could not be run");
    if (v->structure == HelperVerdictKind::Fail) return unconfirmed("its description differs from the game's helper");
    if (v->structure != HelperVerdictKind::Pass) return unconfirmed("the editor cannot read the game's helper");
    if (v->modules_with_body == 0 || v->modules_run != v->modules_with_body) {
        return unconfirmed("it ran on " + std::to_string(v->modules_run) + " of the " + std::to_string(v->modules_with_body) + " game modules that carry it");
    }
    return {};
}

NodeTypeInfo make_helper_entry(const HelperClass& row, std::string unsupported) {
    NodeTypeInfo e;
    e.role = NodeRole::Operator;
    e.name = row.cls;
    e.module_class = row.cls;
    e.friendly = friendly_of(row);
    e.category = row.category;
    for (const HelperPort& p : row.inputs) {
        const int code = code_of_letter(p.type);
        e.ports.push_back({p.member, code, pin_type_of_code(code), false});
    }
    for (const HelperOutput& o : row.outputs) {
        const int code = code_of_letter(o.type);
        e.ports.push_back({o.member, code, pin_type_of_code(code), true});
        e.results.emplace_back(o.member, o.ref);
    }
    if (!row.outputs.empty()) e.result = row.outputs.front().type;
    e.steps = row.steps;
    e.helper_key = row.key;
    e.unsupported = std::move(unsupported);
    return e;
}

}  // namespace echo::script
