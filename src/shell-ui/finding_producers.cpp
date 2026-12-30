#include <ui/finding_producers.hpp>

#include <algorithm>
#include <mutex>

namespace echo::ui {
namespace {

struct ProducerRow {
    std::string              id;
    FindingProducer          produce{};
    ProducerInputsGeneration inputs{};
};

// Filled by static initialisers before main; read-only afterwards, so lookups need no lock.
struct ProducerTable {
    std::vector<ProducerRow> rows;
    std::vector<std::string> errors;
};

ProducerTable& table() {
    static ProducerTable t;
    return t;
}

std::mutex                 g_source_mutex;
ProducerContextSource      g_source = nullptr;

}  // namespace

FindingProducerRegistration::FindingProducerRegistration(std::string_view id, FindingProducer produce, ProducerInputsGeneration inputs) {
    ProducerTable& t = table();
    if (produce == nullptr) {
        t.errors.push_back("finding producer '" + std::string(id) + "' has no function");
        return;
    }
    const bool taken = std::any_of(t.rows.begin(), t.rows.end(), [&](const ProducerRow& r) { return r.id == id; });
    if (taken) {
        t.errors.push_back("finding producer '" + std::string(id) + "' is registered twice; the first stays");
        return;
    }
    t.rows.push_back({std::string(id), produce, inputs});
}

std::vector<std::string> finding_producer_errors() { return table().errors; }

u64 producers_generation(const ProducerContext& context) {
    if (detail::g_mutant_generation_ignored) return 0;
    u64 combined = 0xcbf29ce484222325ull;
    for (const ProducerRow& r : table().rows) {
        const u64 value = r.inputs ? r.inputs(context) : 0;
        combined = (combined ^ value) * 0x100000001b3ull;
        combined = (combined ^ (value >> 32)) * 0x100000001b3ull;
    }
    return combined;
}

void set_producer_context_source(ProducerContextSource source) {
    std::lock_guard lock(g_source_mutex);
    g_source = source;
}

ProducerContext producer_context(const EditorController& c) {
    ProducerContextSource source = nullptr;
    {
        std::lock_guard lock(g_source_mutex);
        source = g_source;
    }
    return source ? source(c) : ProducerContext{};
}

ActorFindingIndex::ActorFindingIndex(std::span<const PreflightFinding> existing) {
    for (u32 i = 0; i < existing.size(); ++i) {
        for (const ActorId a : existing[i].actors) rows_.emplace_back(a, i);
    }
    std::sort(rows_.begin(), rows_.end());
    rows_.erase(std::unique(rows_.begin(), rows_.end()), rows_.end());
    indices_.reserve(rows_.size());
    for (const auto& row : rows_) indices_.push_back(row.second);
}

std::span<const u32> ActorFindingIndex::of(ActorId actor) const {
    const auto first = std::lower_bound(rows_.begin(), rows_.end(), actor,
                                        [](const std::pair<ActorId, u32>& row, ActorId a) { return row.first < a; });
    auto last = first;
    while (last != rows_.end() && last->first == actor) ++last;
    const auto at = static_cast<std::size_t>(first - rows_.begin());
    return std::span<const u32>(indices_).subspan(at, static_cast<std::size_t>(last - first));
}

namespace detail {

bool any_finding_producer() noexcept { return !table().rows.empty(); }

std::vector<std::string> finding_producer_ids() {
    std::vector<std::string> ids;
    for (const ProducerRow& r : table().rows) ids.push_back(r.id);
    return ids;
}

void run_finding_producers(const model::Document& doc, PreflightIntent intent, const PreflightSources& sources,
                           const ProducerContext& context, std::span<const PreflightFinding> existing,
                           std::vector<PreflightFinding>& out) {
    const ActorFindingIndex by_actor(existing);
    const ProducerInput input{doc, intent, sources, context, existing, by_actor};
    std::vector<PreflightFinding> add;
    for (const ProducerRow& r : table().rows) {
        add.clear();
        r.produce(input, add);
        out.insert(out.end(), std::make_move_iterator(add.begin()), std::make_move_iterator(add.end()));
    }
}

bool step_finding_producers(ProducerInput input, ProducerPlace& place, std::vector<PreflightFinding>& out) {
    constexpr std::chrono::milliseconds kPiece{3};
    const std::vector<ProducerRow>&     rows = table().rows;
    input.pieces = &place.pieces;
    place.pieces.until = std::chrono::steady_clock::now() + kPiece;
    while (place.row < rows.size() && std::chrono::steady_clock::now() < place.pieces.until) {
        place.pieces.more = false;
        std::vector<PreflightFinding> add;
        rows[place.row].produce(input, add);
        out.insert(out.end(), std::make_move_iterator(add.begin()), std::make_move_iterator(add.end()));
        if (place.pieces.more) return false;
        place.pieces.kept.reset();
        ++place.row;
    }
    return place.row == rows.size();
}

}  // namespace detail

}  // namespace echo::ui
