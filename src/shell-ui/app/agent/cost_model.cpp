#include "cost_model.hpp"

#include <algorithm>
#include <fstream>
#include <sstream>

namespace echo::agent {

namespace {

constexpr double kEwmaWeight = 0.2;
// The recorded max decays, so one cold first run (a mesh load, a cache fill) does not mark the op slow forever.
constexpr double kMaxDecay   = 0.9;

}  // namespace

double CostModel::estimate(const std::string& key, double seed_ms) const {
    const auto found = entries_.find(key);
    if (found == entries_.end()) return seed_ms;
    // Not the max: one stalled run would charge every later run of the op a whole frame (A3g finding 3).
    return std::max(seed_ms, 1.25 * found->second.ewma);
}

void CostModel::record(const std::string& key, double ms) {
    const auto [it, fresh] = entries_.try_emplace(key);
    Entry& e = it->second;
    e.ewma   = fresh ? ms : e.ewma + kEwmaWeight * (ms - e.ewma);
    e.max    = std::max(ms, e.max * kMaxDecay);
    if (ms > kHeavyMs) e.heavy = std::max(e.heavy, ms);
}

std::vector<HeavyOp> CostModel::heavy() const {
    std::vector<HeavyOp> out;
    for (const auto& [key, e] : entries_) {
        if (e.heavy > 0) out.push_back({key, e.heavy});
    }
    std::sort(out.begin(), out.end(), [](const HeavyOp& a, const HeavyOp& b) { return a.ms > b.ms; });
    return out;
}

void CostModel::set_file(std::filesystem::path file) {
    file_ = std::move(file);
    std::ifstream in(file_);
    std::string   line;
    while (std::getline(in, line)) {
        std::istringstream row(line);
        std::string        key;
        Entry              e;
        if (std::getline(row, key, '\t') && row >> e.ewma >> e.max >> e.heavy && !key.empty()) entries_[key] = e;
    }
}

void CostModel::save() const {
    if (file_.empty()) return;
    std::filesystem::path partial = file_;
    partial += ".partial";
    {
        std::ofstream out(partial, std::ios::trunc);
        for (const auto& [key, e] : entries_) out << key << '\t' << e.ewma << '\t' << e.max << '\t' << e.heavy << '\n';
        if (!out) return;
    }
    std::error_code ec;
    std::filesystem::rename(partial, file_, ec);
}

std::string cost_key(const mcp::Json& op) {
    std::string key = op["op"].is_string() ? op["op"].as_string() : std::string("?");
    const mcp::Json& from = op["from"];
    if (from.is_object() && from.size() > 0) {
        const std::string& source = from.keys()[0];
        key += '|' + source;
        // copy_of names an object, not a catalog entry: one record covers every copy.
        if (source != "copy_of" && from.items()[0].is_string()) key += '|' + from.items()[0].as_string();
    }
    return key;
}

}  // namespace echo::agent
