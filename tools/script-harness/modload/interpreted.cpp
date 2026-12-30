#include "interpreted.hpp"

#include "../../../loader/script-check/client_script.h"
#include "../../../loader/script-host/host.hpp"
#include "../../../loader/script-host/link.hpp"
#include "../../../loader/script-host/runtime.hpp"

#include <echo/scripting/client_program.hpp>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <sstream>
#include <vector>

namespace interpreted {
namespace {

namespace sh = script_host;
namespace es = echo::script;
using sh::Graph, sh::i64, sh::u64;   // the entry table names them

using OpenFn = const client_script_program* (*)(const void*, std::size_t, const void*, std::size_t, char*, std::size_t);
using CloseFn = void (*)(const client_script_program*);

std::wstring                 g_checker;
OpenFn                       g_open = nullptr;
CloseFn                      g_close = nullptr;
std::unique_ptr<sh::Program> g_program;
void (*g_on_send)(const void*) = nullptr;

void send(sh::Graph* g, void* event) {
    g_on_send(event);
    sh::send_event(*g_program, g, event);
}

struct Entries {
#define ENTRY(name, slot, result, ...) \
    template <class... A> static result name(A... args) { return sh::name(*g_program, args...); }
    SCRIPT_ENTRIES(ENTRY)
#undef ENTRY
};

std::string hex(sh::u64 v) {
    char text[24];
    std::snprintf(text, sizeof text, "0x%016llx", v);
    return text;
}

// The sizes data/client_steps.d gives for ports that haven't their type's usual one, by "type hash:port name".
const std::map<std::string, int>& port_sizes() {
    static const std::map<std::string, int> sizes = [] {
        std::map<std::string, int> all;
        for (const auto& file : std::filesystem::directory_iterator("data/client_steps.d")) {
            std::ifstream rows(file.path());
            for (std::string row; std::getline(rows, row);) {
                std::istringstream words(row);
                std::string type, word;
                for (words >> type; words >> word;) {
                    word = word.substr(0, word.find('@'));
                    if (word.ends_with(":must")) word.resize(word.size() - 5);
                    const std::size_t size_at = word.rfind(':');
                    if (size_at == std::string::npos || size_at < 3 || word[size_at - 2] != ':') continue;
                    all[type + ":" + word.substr(0, size_at - 2)] = std::atoi(word.c_str() + size_at + 1);
                }
            }
        }
        return all;
    }();
    return sizes;
}

// The rows of a step list that knows just this script's steps and expressions, with the ports its text binds.
std::string step_list(const std::string& cpp, const es::ClientProgram& program) {
    static constexpr int kSizes[] = {4, 4, 8, 8, 1, 8, 64, 24};
    std::map<std::string, std::vector<std::string>> ports;   // by type hash, in the order the script sets them
    std::istringstream lines(cpp);
    for (std::string line; std::getline(lines, line);) {
        char hash[32], name[256];
        int  type = 0;
        if (sscanf_s(line.c_str(), "    callback(%31[^,], \"%255[^\"]\", %d,", hash, 32u, name, 256u, &type) != 3) continue;
        if (type < 0 || type > 7) return {};
        const std::string of = hex(std::strtoull(hash, nullptr, 16));
        if (type == 5 && of == "0xa397168f087cd38d" && std::string_view(name) == "sku") type = 6;   // the step holds the text itself; one script hands over a pointer
        const auto        size = port_sizes().find(of + ":" + name);
        const std::string port = std::string(name) + ":" + std::to_string(type) + ":" + std::to_string(size != port_sizes().end() ? size->second : kSizes[type]);
        if (std::ranges::find(ports[of], port) == ports[of].end()) ports[of].push_back(port);
    }
    const auto ports_of = [&](sh::u64 type) {
        std::string all;
        for (const std::string& port : ports[hex(type)]) all += port + " ";
        return all;
    };
    std::map<std::string, std::string> rows;   // by use and hash
    const auto row = [&](sh::u64 hash, const std::string& use, const std::string& inputs, const std::string& outputs) {
        rows.emplace(use + hex(hash), hex(hash) + "\t" + hex(hash) + "\t" + use + "\tfree\tyes\tyes\t" + inputs + "\t" + outputs + "\t\t-\n");
    };
    for (const sh::u64 type : program.step_types) row(type, "step", ports_of(type), "-");
    for (const es::ClientProgram::ExpressionType& type : program.expression_types) {
        std::string inputs;
        for (const auto& in : type.inputs) inputs += hex(in.name) + ":" + std::to_string(in.type) + ":" + std::to_string(in.width) + " ";
        row(type.hash, "expression", inputs, ports_of(type.hash));
    }
    std::string list;
    for (const auto& [key, text] : rows) list += text;
    return list;
}

sh::i64 step_body(sh::Thread& t, void*) { return sh::run_step_inside(*g_program, t, g_program->find_step(t.currentnode)); }
sh::i64 clip_entry(sh::Thread& t, void*) { return sh::run_step(*g_program, t, g_program->find_step(t.currentnode)); }
sh::i64 next_node(sh::i64 from, sh::u64 pin) { return sh::next_step(*g_program, from, pin); }

sh::Function* called_by(const sh::Thread& t) {
    const sh::u32 step = g_program->find_step(t.currentnode);
    return step == sh::kNoStep || !g_program->steps[step].calls ? nullptr : &g_program->functions[g_program->steps[step].function];
}

}  // namespace

bool use(const std::wstring& checker) {
    const HMODULE library = LoadLibraryW(checker.c_str());
    if (library == nullptr) return false;
    g_checker = checker;
    g_open = reinterpret_cast<OpenFn>(GetProcAddress(library, "open_with_list"));
    g_close = reinterpret_cast<CloseFn>(GetProcAddress(library, "close"));
    // equal only where the compiled script faults too
    sh::on_fault = [](const char* why) {
        if (GetEnvironmentVariableA("MODLOAD_DUMP_FAULTS", nullptr, 0) > 0) std::fprintf(stderr, "HOST FAULT %s\n", why);
        RaiseException(EXCEPTION_ACCESS_VIOLATION, 0, 0, nullptr);
    };
    // the step's inputs and its call are in the record, so the made-up game sees the link and when it opens
    sh::before_link_step = [](void*) { return true; };
    sh::old_arguments_stay = true;
    sh::log_lines_per_second = ~0u;
    sh::budget = ~0ull;   // the harness has its own limit, which cuts both sides at the same call
    return g_open != nullptr && g_close != nullptr;
}

bool in_use() { return g_open != nullptr; }

std::string open(const std::string& cpp, void (*on_send)(const void* event)) {
    g_program.reset();
    g_on_send = on_send;
    char text_file[MAX_PATH];
    if (GetEnvironmentVariableA("MODLOAD_DUMP_CPP", text_file, MAX_PATH) > 0) std::ofstream(text_file, std::ios::binary) << cpp;
    const auto program = es::client_program(cpp);
    if (!program.has_value()) return "export: " + program.diagnostics().front().message;
    const auto bytes = es::write_client_program(program.value());
    if (!bytes.has_value()) return "export: " + bytes.diagnostics().front().message;
    const std::string list = step_list(cpp, program.value());
    char why[512] = {};
    const client_script_program* checked = g_open(bytes.value().data(), bytes.value().size(), list.data(), list.size(), why, sizeof why);
    if (checked == nullptr) return std::string("checker: ") + why;
    std::string refused;
    g_program = sh::build_program(*checked, refused);
    g_close(checked);
    if (g_program == nullptr) return "host: " + refused;
    g_program->send = &send;
    sh::exits_taken.assign(g_program->exits.size(), false);
    return {};
}

HMODULE module() { return LoadLibraryW(g_checker.c_str()); }

void setup(void* bindings) {
    sh::Bindings& table = *static_cast<sh::Bindings*>(bindings);
#define ENTRY(name, slot_, result, ...) table.slot[slot_] = reinterpret_cast<void*>(static_cast<result (*)(__VA_ARGS__)>(&Entries::name));
    SCRIPT_ENTRIES(ENTRY)
#undef ENTRY
    if (!sh::bind(*g_program, table)) std::fprintf(stderr, " a function of the game is missing");
}

void* symbol(const std::string& name) {
    const auto step_after = [&](std::string_view prefix) {
        return name.starts_with(prefix) ? g_program->find_step(static_cast<sh::i64>(std::strtoull(name.c_str() + prefix.size(), nullptr, 16))) : sh::kNoStep;
    };
    if (name == "next_node") return reinterpret_cast<void*>(&next_node);
    if (step_after("execute_node_") != sh::kNoStep) return reinterpret_cast<void*>(&step_body);
    const sh::u32 clip = step_after("execute_timeline_");
    return clip != sh::kNoStep && g_program->steps[clip].clip >= 0 ? reinterpret_cast<void*>(&clip_entry) : nullptr;
}

const void* asked_type(const void* inputs) {
    const sh::Ask& ask = **static_cast<const sh::Ask* const*>(inputs);   // the first thing its inputs hold
    return &g_program->expression_types[ask.function];
}

std::string exits_used() {
    std::size_t used = 0;
    for (const bool one : sh::exits_taken) used += one;
    return std::to_string(used) + "/" + std::to_string(g_program->exits.size());
}

void forget_cut_call() {
    sh::work.used = sh::work.depth = 0;
    sh::passing = {};
}

void take_arguments(void* thread, const unsigned char* step_buffer) {
    const sh::Thread& t = *static_cast<const sh::Thread*>(thread);
    if (const sh::Function* f = called_by(t)) std::memcpy(sh::arguments_of(*g_program, t), step_buffer + 16, f->block);
}

void show_arguments(void* thread, unsigned char* step_buffer) {
    const sh::Thread& t = *static_cast<const sh::Thread*>(thread);
    const sh::Function* f = called_by(t);
    if (f != nullptr) std::memcpy(step_buffer + 16, sh::arguments_of(*g_program, t), f->block);
}

}  // namespace interpreted
