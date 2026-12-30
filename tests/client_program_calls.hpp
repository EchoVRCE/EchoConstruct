#pragma once
// What the game's own scripts offer each other and call: data/client_calls.tsv (docs/formats/client_script.md, rule 31),
// and how deep their threads run inside each other.
#include <echo/scripting/client_program.hpp>

#include <algorithm>
#include <cstdio>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace game_calls {

namespace es = echo::script;
using echo::u64;
using echo::u8;

struct Script {
    std::string       name, cpp;
    es::ClientProgram program;
};

inline std::string hex(u64 v) {
    char b[24];
    std::snprintf(b, sizeof b, "0x%016llx", static_cast<unsigned long long>(v));
    return b;
}

inline std::size_t place(const std::string& s, std::string_view text) { return s.find(text); }

// The number after `text` in the line.
inline u64 number_after(const std::string& line, std::string_view text) {
    const std::size_t at = place(line, text);
    return at == std::string::npos ? 0 : std::strtoull(line.c_str() + at + text.size(), nullptr, 0);
}

inline std::optional<std::size_t> kind_of_name(std::string_view name) {
    const auto kinds = es::client_kinds();
    const auto at = std::ranges::find(kinds, name, &es::ClientKind::name);
    return at == kinds.end() ? std::nullopt : std::optional(static_cast<std::size_t>(at - kinds.begin()));
}

struct Row {
    u64         function{}, parameter{};
    std::size_t kind{};
    std::string use;
    auto operator<=>(const Row&) const = default;
};

struct Calls {
    std::string table, offers;   // client_calls.tsv, and every offered function with its parameters
    int         strange{};       // a caller whose kind isn't the offered one
};

inline Calls calls(const std::vector<Script>& scripts) {
    std::map<std::pair<u64, u64>, std::set<std::size_t>> offered;
    std::map<Row, std::pair<std::set<std::string>, std::set<std::string>>> rows;   // -> scripts, targets
    std::map<std::string, std::set<std::string>>         offers;
    for (const Script& s : scripts)
        for (const auto& f : s.program.functions)
            for (const u64 name : f.names) {
                std::string row = hex(name) + "\t" + f.display + "\t";
                unsigned at = 0;
                for (const auto& p : f.params) {
                    const es::ClientKind& kind = es::client_kinds()[p.kind];
                    at = (at + kind.align - 1) / kind.align * kind.align;
                    row += hex(p.name) + ":" + std::string(kind.name) + "@" + std::to_string(at) + " ";
                    at += kind.size;
                    offered[{name, p.name}].insert(p.kind);
                    rows[{name, p.name, p.kind, "offer"}].first.insert(s.name);
                }
                offers[row + "\t" + std::to_string(at)].insert(s.name);
            }

    static const std::map<std::string, std::string, std::less<>> by_type = {
        {"float", "real"}, {"int", "int"}, {"i64", "symbol"}, {"bool", "flag"}, {"string_t", "string"}, {"actor_var_t", "actor"}, {"real2_t", "real2"},
        {"real3_t", "real3"}, {"real4_t", "real4"}, {"rotation_t", "rotation"}, {"assetelement_t", "assetelement"},
        {"unsigned", "int"}, {"unsigned int", "int"}, {"u64", "symbol"}, {"unsigned char", "flag"}};
    Calls out;
    for (const Script& s : scripts) {
        u64 function = 0;
        std::string target = "?";
        for (std::size_t from = 0, end = 0; from < s.cpp.size(); from = end + 1) {
            end = std::min(s.cpp.find('\n', from), s.cpp.size());
            if (s.cpp.compare(from, 4, "    ") != 0) continue;
            const std::string line = s.cpp.substr(from, end - from);
            if (place(line, "const i64 target = ") != std::string::npos) {
                const u64 name = number_after(line, "static_cast<i64>(");
                target = name == 0 ? "?" : hex(name);
            } else if (place(line, "if (!ext_exists(&t, a, target, ") != std::string::npos) {
                function = number_after(line, "target, ");
            }
            const bool result = place(line, "ext_getparam(&t, a, target, ") != std::string::npos;
            if (!result && place(line, "ext_setparam(&t, a, target, ") == std::string::npos) continue;
            const u64 parameter = number_after(line, "param(&t, a, target, ");
            std::optional<std::size_t> kind;
            bool sure = true;
            std::string held;   // the variable the value comes from or goes to
            if (const std::size_t v = place(line, "t.graph->data->"); v != std::string::npos) {
                held = line.substr(v + 15);
                kind = kind_of_name(held.substr(0, held.find('_')));
            } else if (place(line, "{ const string_t r") != std::string::npos || place(line, "{ char v[") != std::string::npos) {
                kind = kind_of_name("string");
            } else {
                const std::size_t open = place(line, "{ ") + 2;
                const std::string type = line.substr(open, place(line, " v = ") - open);
                if (const auto known = by_type.find(type); known != by_type.end()) kind = kind_of_name(known->second);
                // a constant is written by its size only: what it is, the function that takes it says
                sure = !type.starts_with("unsigned") && type != "u64" && type != "auto";
            }
            const auto wanted = offered.find({function, parameter});
            if (!sure && wanted != offered.end() && wanted->second.size() == 1) kind = *wanted->second.begin();
            // expression_<step>_<input>_real3value(t)
            if (const std::size_t kind_end = line.find("value(t);"); !kind && kind_end != std::string::npos) {
                const std::size_t kind_start = line.rfind('_', kind_end) + 1;
                kind = kind_of_name(line.substr(kind_start, kind_end - kind_start));
            }
            if (!kind) {
                std::printf("FAIL  %s: a value for another script of an unknown kind:%s\n", s.name.c_str(), line.c_str()), ++out.strange;
                continue;
            }
            if (wanted != offered.end() && !wanted->second.contains(*kind))
                std::printf("note  %s passes %s for %s of %s, which is %s\n", s.name.c_str(), std::string(es::client_kinds()[*kind].name).c_str(), hex(parameter).c_str(),
                            hex(function).c_str(), std::string(es::client_kinds()[*wanted->second.begin()].name).c_str());
            auto& [callers, targets] = rows[{function, parameter, *kind, result ? "result" : "arg"}];
            callers.insert(s.name);
            targets.insert(target);
        }
    }
    out.table = "# function\tparameter\tkind\tuse\tscripts\ttarget: made by client_program_tests from the game's own scripts\n";
    for (const auto& [row, where] : rows)
        out.table += hex(row.function) + "\t" + hex(row.parameter) + "\t" + std::to_string(row.kind) + "\t" + row.use + "\t" + std::to_string(where.first.size()) + "\t" +
                     (where.second.size() == 1 ? *where.second.begin() : "?") + "\n";
    out.offers = "function\tname\tparameters\tbytes\tscripts\n";
    for (const auto& [row, where] : offers) out.offers += row + "\t" + std::to_string(where.size()) + "\n";
    return out;
}

// How many threads of one script can stand inside each other: `call`, `while` and `for` run their thread within the step.
class Nesting {
public:
    explicit Nesting(const es::ClientProgram& p) : p_(p), next_(p.steps.size()), inside_(p.steps.size()) {
        const auto ops = es::client_ops();
        for (const auto& e : p.exits) next_[e.from].push_back(e.to);
        for (std::size_t k = 0; k < p.steps.size(); ++k)
            for (const auto& i : p.steps[k].code) {
                const std::string_view name = ops[i.op].name;
                if (name == "call") inside_[k].push_back(p.functions[i.args[0]].start);
                if (name == "while" || name == "while.if" || name == "for")
                    for (const auto& e : p.exits)
                        if (e.from == k && e.pin == 0) inside_[k].push_back(e.to);
                if (name == "spawn") next_[k].push_back(i.args[0]);
            }
    }

    // The deepest, or 0 when a thread can come to start itself again.
    int deepest() {
        int most = 1;
        for (std::size_t k = 0; k < p_.steps.size() && !again_; ++k) most = std::max(most, from(k));
        return again_ ? 0 : most;
    }

private:
    int from(u64 start) {
        if (start == es::kNoStep) return 0;
        if (const auto known = depth_.find(start); known != depth_.end()) {
            if (known->second == 0) again_ = true;
            return known->second;
        }
        depth_[start] = 0;
        std::set<u64> seen{start};
        std::vector<u64> open{start};
        int most = 1;
        while (!open.empty() && !again_) {
            const u64 at = open.back();
            open.pop_back();
            for (const u64 child : inside_[at]) most = std::max(most, 1 + from(child));
            for (const u64 to : next_[at])
                if (seen.insert(to).second) open.push_back(to);
        }
        return depth_[start] = most;
    }

    const es::ClientProgram&      p_;
    std::vector<std::vector<u64>> next_, inside_;
    std::map<u64, int>            depth_;   // 0 while it is being worked out
    bool                          again_{};
};

}  // namespace game_calls
