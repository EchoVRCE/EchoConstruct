#include <echo/importers/resource_closure.hpp>

#include <echo/foundation/primitives.hpp>
#include <echo/persistence/blob_ref.hpp>

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <map>
#include <variant>

namespace echo::importers {
namespace fs = std::filesystem;
namespace {

constexpr std::string_view kArchiveType = "carchiveresourceWin10";

template <class T>
Result<T> refuse(std::string code, std::string message, std::string subject = {}) {
    return Result<T>(std::vector<Diagnostic>{{Severity::Blocking, std::move(code), std::move(message), std::move(subject), {}}});
}

template <class T, class U>
Result<T> forward(const Result<U>& failed) {
    return Result<T>(std::vector<Diagnostic>(failed.diagnostics().begin(), failed.diagnostics().end()));
}

bool signed_less(u64 a, u64 b) { return static_cast<i64>(a) < static_cast<i64>(b); }

std::string hex(u64 v) {
    char buf[20];
    std::snprintf(buf, sizeof buf, "%016llX", static_cast<unsigned long long>(v));
    return buf;
}

// A corpus directory or file stem is an engine name or "0x<hash>".
u64 hash_of_stem(std::string_view stem) {
    if (stem.starts_with("0x") || stem.starts_with("0X")) {
        u64 value = 0;
        const std::string_view digits = stem.substr(2);
        const auto [end, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), value, 16);
        if (ec == std::errc{} && end == digits.data() + digits.size()) return value;
    }
    return static_cast<u64>(rad_hash(stem));
}

// A stock list that cannot be read would silently drop a donor, and with it the files only that
// level lists, so one refuses the whole read.
Result<LoadList> read_archive(const fs::path& path) {
    Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(path);
    if (!bytes.has_value()) return forward<LoadList>(bytes);
    Result<LoadList> list = decode_load_list(bytes.value());
    if (!list.has_value()) {
        const Diagnostic& why = list.diagnostics().front();
        return refuse<LoadList>(why.code, "The game's load list " + echo::path_utf8(path.filename()) + " could not be read: " + why.message,
                                echo::path_utf8(path));
    }
    return list;
}

// What shared() compares to decide an index is still current: every type directory's and every
// stock list's write time, hashed.
u64 corpus_stamp(const fs::path& corpus) {
    u64             stamp = 0xCBF29CE484222325ull;
    const auto      mix = [&](u64 v) { stamp = (stamp ^ v) * 0x100000001B3ull; };
    std::error_code ec;
    for (const fs::directory_entry& d : fs::directory_iterator(corpus, ec)) {
        if (!d.is_directory(ec)) continue;
        mix(static_cast<u64>(d.last_write_time(ec).time_since_epoch().count()));
        if (hash_of_stem(echo::path_utf8(d.path().filename())) != static_cast<u64>(rad_hash(kArchiveType))) continue;
        for (const fs::directory_entry& f : fs::directory_iterator(d.path(), ec)) {
            mix(static_cast<u64>(f.last_write_time(ec).time_since_epoch().count()));
            mix(f.file_size(ec));
        }
    }
    return stamp;
}

}  // namespace

bool entry_less(const Entry& a, const Entry& b) {
    if (a.first != b.first) return signed_less(a.first, b.first);
    return signed_less(a.second, b.second);
}

Result<std::shared_ptr<const CorpusResources>> CorpusResources::open(const fs::path& corpus) {
    using Out = std::shared_ptr<const CorpusResources>;
    auto out = std::shared_ptr<CorpusResources>(new CorpusResources());
    out->root_ = corpus;
    std::error_code list_ec;
    std::unordered_map<u64, fs::path> dirs;
    for (const fs::directory_entry& d : fs::directory_iterator(corpus, list_ec)) {
        std::error_code ec;
        if (!d.is_directory(ec)) continue;
        const u64 type = hash_of_stem(echo::path_utf8(d.path().filename()));
        dirs.emplace(type, d.path());
        auto& files = out->files_[type];
        for (const fs::directory_entry& f : fs::directory_iterator(d.path(), ec)) {
            std::error_code size_ec;
            const u64       bytes = f.file_size(size_ec);
            files.emplace(hash_of_stem(echo::path_utf8(f.path().stem())), File{f.path(), size_ec ? 0 : bytes});
        }
        out->file_count_ += files.size();
    }
    if (list_ec) return refuse<Out>("CB.LOADLIST.CORPUS", "The game's files could not be listed: " + list_ec.message(), echo::path_utf8(corpus));
    for (const auto& [type, dir] : dirs) {
        const u64 gpu = static_cast<u64>(rad_hash(echo::path_utf8(dir.filename()) + "gpu"));
        if (out->files_.contains(gpu)) out->gpu_type_.emplace(type, gpu);
    }

    if (const auto archives = dirs.find(static_cast<u64>(rad_hash(kArchiveType))); archives != dirs.end()) {
        // Directory order, not hash order: ties between equally long lists resolve the way they always did.
        std::vector<fs::path> paths;
        for (const fs::directory_entry& f : fs::directory_iterator(archives->second, list_ec)) paths.push_back(f.path());
        if (list_ec) return refuse<Out>("CB.LOADLIST.CORPUS", "The game's load lists could not be listed: " + list_ec.message(), echo::path_utf8(corpus));
        for (const fs::path& path : paths) {
            Result<LoadList> list = read_archive(path);
            if (!list.has_value()) return forward<Out>(list);
            out->lists_.push_back({hash_of_stem(echo::path_utf8(path.stem())), std::move(list.value())});
        }
    }
    for (u32 i = 0; i < out->lists_.size(); ++i) {
        const StockList& d = out->lists_[i];
        out->list_of_level_.emplace(d.level, i);
        const std::size_t length = d.list.entries.size();
        for (const Entry& e : d.list.entries) {
            const auto [typed, fresh] = out->typed_donor_.try_emplace(e, i);
            if (!fresh && length > out->lists_[typed->second].list.entries.size()) typed->second = i;
            if (e.second == d.level) continue;
            const auto [any, any_fresh] = out->any_donor_.try_emplace(e.second, i);
            if (!any_fresh && length > out->lists_[any->second].list.entries.size()) any->second = i;
        }
    }
    return Result<Out>(Out(std::move(out)));
}

Result<std::shared_ptr<const CorpusResources>> CorpusResources::shared(const fs::path& corpus) {
    struct Cached {
        u64                                    stamp{};
        std::shared_ptr<const CorpusResources> index;
    };
    static std::mutex                    mutex;
    static std::map<std::string, Cached> cache;
    const std::string key = echo::path_utf8(corpus.lexically_normal());
    const u64         stamp = corpus_stamp(corpus);
    {
        std::lock_guard lock(mutex);
        const auto it = cache.find(key);
        if (it != cache.end() && it->second.stamp == stamp) return Result<std::shared_ptr<const CorpusResources>>(it->second.index);
    }
    Result<std::shared_ptr<const CorpusResources>> opened = open(corpus);
    if (!opened.has_value()) return opened;
    std::lock_guard lock(mutex);
    cache[key] = {stamp, opened.value()};
    return opened;
}

const fs::path* CorpusResources::find(u64 type, u64 name) const {
    const auto t = files_.find(type);
    if (t == files_.end()) return nullptr;
    const auto f = t->second.find(name);
    return f == t->second.end() ? nullptr : &f->second.path;
}

u64 CorpusResources::file_bytes(u64 type, u64 name) const {
    const auto bytes_of = [&](u64 t) -> u64 {
        const auto files = files_.find(t);
        if (files == files_.end()) return 0;
        const auto f = files->second.find(name);
        return f == files->second.end() ? 0 : f->second.bytes;
    };
    const auto gpu = gpu_type_.find(type);
    return bytes_of(type) + (gpu == gpu_type_.end() ? 0 : bytes_of(gpu->second));
}

const StockList* CorpusResources::stock_list(u64 level) const {
    const auto it = list_of_level_.find(level);
    return it == list_of_level_.end() ? nullptr : &lists_[it->second];
}

const StockList* CorpusResources::donor(u64 type, u64 name) const {
    if (type == 0) {
        const auto it = any_donor_.find(name);
        return it == any_donor_.end() ? nullptr : &lists_[it->second];
    }
    const auto it = typed_donor_.find({type, name});
    return it == typed_donor_.end() ? nullptr : &lists_[it->second];
}

// The game fetches each dependency's header, and that archive's own dependencies with it.
Result<std::vector<Entry>> CorpusResources::dependency_entries(const LoadList& list) const {
    using Entries = std::vector<Entry>;
    Entries                 out;
    std::unordered_set<u64> seen;
    std::vector<u64>        pending(list.dependencies.begin(), list.dependencies.end());
    while (!pending.empty()) {
        const u64 archive = pending.back();
        pending.pop_back();
        if (!seen.insert(archive).second) continue;
        const StockList* dependency = stock_list(archive);
        if (dependency == nullptr) {
            return refuse<Entries>("CB.LOADLIST.DEPENDENCY", "The level's load list depends on an archive the game's files do not hold.", hex(archive));
        }
        out.insert(out.end(), dependency->list.entries.begin(), dependency->list.entries.end());
        pending.insert(pending.end(), dependency->list.dependencies.begin(), dependency->list.dependencies.end());
    }
    return Result<Entries>(std::move(out));
}

std::shared_ptr<const CorpusResources::NameTypes> CorpusResources::name_types(const StockList& donor) const {
    {
        std::lock_guard lock(memo_mutex_);
        if (const auto it = name_types_.find(donor.level); it != name_types_.end()) return it->second;
    }
    auto types = std::make_shared<NameTypes>();
    for (const auto& [type, name] : donor.list.entries) {
        if (name != donor.level) (*types)[name].push_back(type);
    }
    std::lock_guard lock(memo_mutex_);
    return name_types_.try_emplace(donor.level, std::move(types)).first->second;
}

// From the root outward through the donor's list: a donor entry whose name appears as a 64-bit value
// anywhere in a closure file's bytes is referenced by it. The donor level's own files are never part
// of a closure.
std::shared_ptr<const ClosureFiles> CorpusResources::walk(const StockList& donor, u64 root) const {
    const std::shared_ptr<const NameTypes> types_of = name_types(donor);
    auto                    out = std::make_shared<ClosureFiles>();
    out->donor = donor.level;
    std::unordered_set<u64> reached{root};
    std::vector<u64>        frontier{root};
    while (!frontier.empty()) {
        const u64 name = frontier.back();
        frontier.pop_back();
        const auto types = types_of->find(name);
        if (types == types_of->end()) continue;
        for (u64 type : types->second) {
            out->entries.emplace_back(type, name);
            const fs::path* path = find(type, name);
            if (path == nullptr) {
                ++out->files_missing;
                continue;
            }
            Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(*path);
            if (!bytes.has_value()) {
                ++out->files_missing;
                continue;
            }
            ++out->files_scanned;
            const std::vector<u8>& b = bytes.value();
            for (std::size_t i = 0; i + 8 <= b.size(); ++i) {
                u64 v;
                std::memcpy(&v, b.data() + i, 8);
                if (v == 0 || v == ~0ull || reached.contains(v) || !types_of->contains(v)) continue;
                reached.insert(v);
                frontier.push_back(v);
            }
        }
    }
    std::sort(out->entries.begin(), out->entries.end(), entry_less);
    return out;
}

Result<std::shared_ptr<const ClosureFiles>> CorpusResources::closure(u64 type, u64 name) const {
    using Out = std::shared_ptr<const ClosureFiles>;
    const StockList* from = donor(type, name);
    if (from == nullptr) return refuse<Out>("CB.LOADLIST.NO_DONOR", "No stock level lists a file the map needs, so the map could not load it.", hex(name));
    const Entry key{from->level, name};
    {
        std::lock_guard lock(memo_mutex_);
        if (const auto it = memo_.find(key); it != memo_.end()) return Result<Out>(it->second);
    }
    Out walked = walk(*from, name);
    std::lock_guard lock(memo_mutex_);
    return Result<Out>(memo_.try_emplace(key, std::move(walked)).first->second);
}

Result<LoadedSet> LoadedSet::of(const CorpusResources& corpus, const LoadList& level) {
    Result<std::vector<Entry>> inherited = corpus.dependency_entries(level);
    if (!inherited.has_value()) return forward<LoadedSet>(inherited);
    LoadedSet out;
    out.own_.insert(level.entries.begin(), level.entries.end());
    out.inherited_.insert(inherited.value().begin(), inherited.value().end());
    for (const Entry& e : level.entries) out.names_.insert(e.second);
    for (const Entry& e : inherited.value()) out.names_.insert(e.second);
    return Result<LoadedSet>(std::move(out));
}

const char* root_channel_name(RootChannel channel) {
    switch (channel) {
        case RootChannel::StaticModel: return "static model";
        case RootChannel::ModelEditBase: return "model edit base";
        case RootChannel::Shaderset: return "shaderset";
        case RootChannel::FieldValue: return "field value";
        case RootChannel::Seed: return "seed";
        case RootChannel::StockTexture: return "stock texture";
        case RootChannel::ModelEditMaterial: return "model edit material";
        case RootChannel::MaterialEditBase: return "material edit base";
        case RootChannel::BackdropMaterial: return "backdrop material";
        case RootChannel::ParticleEffectEditBase: return "particle effect edit base";
    }
    return "?";
}

Result<std::vector<PlannedRoot>> plan_document_roots(const CorpusResources& corpus, const LoadedSet& stock, u64 parent_level,
                                                     const model::Document& doc, std::span<const u64> opened_values) {
    Result<std::vector<ResourceRoot>> roots = document_resource_roots(doc, opened_values);
    if (!roots.has_value()) return forward<std::vector<PlannedRoot>>(roots);
    // What the parent level lists loads with it (a lobby's global assets), so it is never an addition.
    std::unordered_set<u64> parent_names;
    if (const StockList* parent = parent_level ? corpus.stock_list(parent_level) : nullptr) {
        for (const Entry& e : parent->list.entries) parent_names.insert(e.second);
    }
    std::vector<PlannedRoot> out;
    for (const ResourceRoot& root : roots.value()) {
        switch (root.channel) {
            case RootChannel::FieldValue:
            case RootChannel::Seed: {
                // Only an edit introduces one: a value the level held as opened already loads without this list.
                const StockList* donor = corpus.donor(0, root.name);
                if (stock.names(root.name) || parent_names.contains(root.name) || donor == nullptr) continue;
                out.push_back({root, donor});
                break;
            }
            case RootChannel::StockTexture:
                if (!stock.contains({root.type, root.name}) && corpus.find(root.type, root.name) != nullptr) out.push_back({root, nullptr});
                break;
            default:
                if (!stock.contains({root.type, root.name})) out.push_back({root, corpus.donor(root.type, root.name)});
                break;
        }
    }
    return Result<std::vector<PlannedRoot>>(std::move(out));
}

Result<ClosureCost> resource_closure(const CorpusResources& corpus, const LoadedSet& loaded, const ResourceRoot& root, const EntrySet* already) {
    ClosureCost out;
    const auto  add = [&](const Entry& e) {
        if (loaded.contains(e) || (already && already->contains(e))) return;
        out.additions.push_back(e);
        out.load_bytes += corpus.file_bytes(e.first, e.second);
    };
    if (root.channel == RootChannel::StockTexture) {
        add({root.type, root.name});
        return Result<ClosureCost>(std::move(out));
    }
    Result<std::shared_ptr<const ClosureFiles>> closure = corpus.closure(root.type, root.name);
    if (!closure.has_value()) return forward<ClosureCost>(closure);
    for (const Entry& e : closure.value()->entries) add(e);
    out.files_missing = closure.value()->files_missing;
    return Result<ClosureCost>(std::move(out));
}

Result<std::vector<Entry>> missing_closure_entries(const CorpusResources& corpus, const LoadList& exported, u64 stock_level, u64 parent_level,
                                                   const model::Document& doc, std::span<const u64> opened_values) {
    using Out = std::vector<Entry>;
    const StockList* stock_list = corpus.stock_list(stock_level);
    if (stock_list == nullptr) return refuse<Out>("CB.LOADLIST.CORPUS", "No stock load list has the map's source level name.", hex(stock_level));
    Result<LoadedSet> stock = LoadedSet::of(corpus, stock_list->list);
    if (!stock.has_value()) return forward<Out>(stock);
    Result<LoadedSet> loaded = LoadedSet::of(corpus, exported);
    if (!loaded.has_value()) return forward<Out>(loaded);
    Result<std::vector<PlannedRoot>> planned = plan_document_roots(corpus, stock.value(), parent_level, doc, opened_values);
    if (!planned.has_value()) return forward<Out>(planned);
    EntrySet missing;
    for (const PlannedRoot& p : planned.value()) {
        Result<ClosureCost> cost = resource_closure(corpus, loaded.value(), p.root);
        if (!cost.has_value()) return forward<Out>(cost);
        missing.insert(cost.value().additions.begin(), cost.value().additions.end());
    }
    return Result<Out>(Out(missing.begin(), missing.end()));
}

u64 skeleton_key(std::span<const u8> skeleton_bytes) {
    u64 key = 0xCBF29CE484222325ull;
    for (const u8 b : skeleton_bytes) key = (key ^ b) * 0x100000001B3ull;
    return key;
}

std::unordered_map<u64, u64> listed_model_skeletons(const model::CarriedSet& carried, const CorpusResources& corpus) {
    std::unordered_map<u64, u64> skeletons;
    const auto archive_type = static_cast<ResourceTypeHash>(static_cast<u64>(rad_hash(kArchiveType)));
    const auto archive = std::find_if(carried.files.begin(), carried.files.end(),
                                      [&](const model::CarriedFile& f) { return f.type == archive_type && f.name == 0; });
    if (archive == carried.files.end()) return skeletons;
    Result<LoadList> list = read_archive(corpus.root() / archive->locator);
    if (!list.has_value()) return skeletons;
    std::vector<Entry> entries = list.value().entries;
    if (Result<std::vector<Entry>> inherited = corpus.dependency_entries(list.value()); inherited.has_value()) {
        entries.insert(entries.end(), inherited.value().begin(), inherited.value().end());
    }
    const u64 skeleton_type = static_cast<u64>(rad_hash("CSkeletonResourceWin10"));
    for (const auto& [type, name] : entries) {
        if (type != skeleton_type || skeletons.contains(name)) continue;
        u64 key = name;
        if (const fs::path* path = corpus.find(type, name)) {
            if (Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(*path); bytes.has_value()) key = skeleton_key(bytes.value());
        }
        skeletons.emplace(name, key);
    }
    return skeletons;
}

}  // namespace echo::importers
