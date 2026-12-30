#pragma once
// MCP_DESIGN 8.7: what each op costs on the main thread, learnt per (op, create source, catalog key) and kept
// between sessions, so a batch is sliced by measured costs rather than guesses.

#include <filesystem>
#include <map>
#include <string>
#include <vector>

#include <echo/mcp/json.hpp>

namespace echo::agent {

struct HeavyOp {
    std::string key;
    double      ms{};   // the slowest single run measured
};

class CostModel {
public:
    static constexpr double kUnsplitMs = 8.0;    // a call estimated at most this runs in one frame
    static constexpr double kSliceMs   = 4.0;    // a sliced call's per-frame budget
    static constexpr double kHeavyMs   = 16.0;   // one run over this cannot be sliced: it runs alone in its frame

    // max(seed, 1.25 x EWMA, the recent max). Main thread.
    double estimate(const std::string& key, double seed_ms) const;
    void   record(const std::string& key, double ms);
    std::vector<HeavyOp> heavy() const;

    // Loads `file` when it exists; save() writes it back. An empty path keeps everything in memory.
    void set_file(std::filesystem::path file);
    void save() const;

private:
    struct Entry {
        double ewma{};
        double max{};
        double heavy{};   // 0 unless a run went over kHeavyMs
    };
    std::map<std::string, Entry, std::less<>> entries_;
    std::filesystem::path                     file_;
};

// "create|kit|arena_gate": the op, its create source and its catalog key (palette id, kit key or model id).
std::string cost_key(const mcp::Json& op);

}  // namespace echo::agent
