#include <ui/script_defaults.hpp>

#include <echo/codecs/cr_table.hpp>
#include <echo/distribution/install_detect.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/scripting/flow_facts.hpp>
#include <echo/scripting/script_module.hpp>

#include <ui/app_jobs.hpp>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <deque>
#include <functional>
#include <mutex>
#include <set>
#include <utility>

namespace echo::ui {
namespace {

namespace fs = std::filesystem;

constexpr std::string_view kScriptTable = "CScriptCRWin10";

void read_schema(const fs::path& corpus, u64 asset) {
    std::vector<u8> container;
    if (!dist::read_corpus_file(corpus, static_cast<u64>(rad_hash("StreamingScriptWin10")), asset, container)) return;
    const auto module = script::ScriptModule::open(std::move(container), script::hex64(asset));
    if (module.has_value()) script::publish_schema(script::schema_from_module(asset, script::lift_variables(module.value())));
}

// A level's file is called by its name where it is known, else "0x" and its hash.
u64 level_of(const fs::path& file) {
    const std::string stem = path_utf8(file.stem());
    return stem.starts_with("0x") ? std::strtoull(stem.c_str(), nullptr, 16) : static_cast<u64>(rad_hash(stem));
}

// Runs the reads in the order they were asked for.
class Reader {
public:
    void add(std::function<void()> work) {
        {
            const std::scoped_lock held(lock_);
            queue_.push_back(std::move(work));
            if (std::exchange(running_, true)) return;
        }
        app_detach([this] { run(); });
    }
    std::atomic<u64> generation{};

private:
    void run() {
        while (true) {
            std::function<void()> work;
            {
                const std::scoped_lock held(lock_);
                if (queue_.empty() || app_closing) {
                    running_ = false;
                    return;
                }
                work = std::move(queue_.front());
                queue_.pop_front();
            }
            work();
            ++generation;
        }
    }

    std::mutex                        lock_;
    std::deque<std::function<void()>> queue_;
    bool                              running_ = false;   // a job works through the queue
};
Reader& reader() {
    static Reader r;
    return r;
}

}  // namespace

void request_script_schema(const fs::path& corpus, u64 asset) {
    static fs::path      asked_in;
    static std::set<u64> asked;
    if (corpus.empty() || asset == 0) return;
    if (asked_in != corpus) {
        asked_in = corpus;
        asked.clear();
    }
    if (asked.insert(asset).second) reader().add([corpus, asset] { read_schema(corpus, asset); });
}

u64 script_defaults_generation() { return reader().generation; }

const script::ScriptParamValue* StockScriptValues::Object::find(const script::ParamKey& key) const {
    const auto at = std::ranges::find(values, key, &script::StoredValue::key);
    return at != values.end() ? &at->value : nullptr;
}

bool StockScriptValues::Object::twice(const script::ParamKey& key) const {
    return std::ranges::count(values, key, &script::StoredValue::key) > 1;
}

StockScriptValues StockScriptValues::load(const fs::path& corpus) {
    StockScriptValues         out;
    const registry::CrLayout* layout = registry::cr_layout_for_type(registry::type_key_of_name(kScriptTable));
    if (layout == nullptr) return out;
    std::error_code none;
    for (const fs::directory_entry& file : fs::directory_iterator(corpus / kScriptTable, none)) {
        Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(file.path());
        if (!bytes.has_value()) continue;
        Result<codecs::CrTable> table = codecs::decode_cr_table(*layout, bytes.value());
        if (!table.has_value()) continue;
        const u64 level = level_of(file.path());
        for (codecs::ComponentRecord& record : table.value().records) {
            model::ComponentInstance row;
            row.system = registry::system_key_of(*layout);
            row.instance_name = record.instance_name;
            row.fields = std::move(record.fields);
            const u64 nodeid = static_cast<u64>(record.owner);
            out.by_object_.emplace(nodeid, Placed{level, nodeid, static_cast<u64>(row.instance_name), script::script_asset_of(row), {script::stored_values(row)}});
        }
    }
    return out;
}

const StockScriptValues::Object* StockScriptValues::find(std::string_view level, u64 nodeid, Symbol64 instance, u64 asset) const {
    const u64     here = static_cast<u64>(rad_hash(level));
    const Object* elsewhere = nullptr;
    bool          agree = true;
    const auto [first, last] = by_object_.equal_range(nodeid);
    for (auto at = first; at != last; ++at) {
        const Placed& p = at->second;
        if (p.instance != static_cast<u64>(instance) || p.asset != asset) continue;
        if (p.level == here) return &p.object;
        if (elsewhere == nullptr) elsewhere = &p.object;
        else agree = agree && elsewhere->values == p.object.values;
    }
    return agree ? elsewhere : nullptr;
}

bool StockScriptValues::levels_disagree(std::string_view level, u64 nodeid, Symbol64 instance, u64 asset) const {
    if (find(level, nodeid, instance, asset) != nullptr) return false;
    const auto [first, last] = by_object_.equal_range(nodeid);
    return std::any_of(first, last, [&](const auto& at) {
        return at.second.instance == static_cast<u64>(instance) && at.second.asset == asset;
    });
}

std::shared_ptr<const StockScriptValues> stock_script_values(const fs::path& corpus) {
    struct Kept {
        std::mutex                               lock;
        fs::path                                 corpus;
        std::shared_ptr<const StockScriptValues> values;
    };
    static const std::shared_ptr<Kept> kept = std::make_shared<Kept>();
    const std::scoped_lock             held(kept->lock);
    if (corpus.empty()) return nullptr;
    if (kept->corpus != corpus) {
        kept->corpus = corpus;
        kept->values = nullptr;
        reader().add([corpus, into = kept] {
            auto                   values = std::make_shared<const StockScriptValues>(StockScriptValues::load(corpus));
            const std::scoped_lock ready(into->lock);
            if (into->corpus == corpus) into->values = std::move(values);
        });
    }
    return kept->values;
}

}  // namespace echo::ui
