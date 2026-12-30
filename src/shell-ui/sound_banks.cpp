#include <ui/app_jobs.hpp>
#include <ui/sound_banks.hpp>

#include <ui/audio_parts.hpp>
#include <ui/names.hpp>
#include <echo/document-model/nested_access.hpp>
#include <echo/foundation/app_data.hpp>
#include <echo/foundation/data_overlay.hpp>
#include <echo/importers/palette_index.hpp>
#include <echo/importers/resource_closure.hpp>
#include <echo/persistence/blob_ref.hpp>
#include <echo/quest/steps_carry.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/spec-registry/registry.hpp>
#include <echo/foundation/hex_key.hpp>
#include <echo/foundation/id_name.hpp>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstdio>
#include <exception>
#include <fstream>
#include <ostream>
#include <map>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_set>

namespace echo::ui {

namespace fs = std::filesystem;

namespace {

constexpr int  kIndexVersion = 1;   // bump when the same bank files would give other rows
constexpr char kBankType[] = "CWWiseSoundBankResourceWin10";
constexpr char kIndexHeader[] = "# Which sound bank holds which sound event, made on this PC from its game files. Delete to remake.\n";

std::atomic<SoundBankMutant> g_mutant{SoundBankMutant::None};

foundation::HexKey index_key(u64 value, u8 digits) { return foundation::HexKey(value, foundation::with_digits(foundation::k0xHexShort, digits)); }

std::optional<u64> parse_hex(std::string_view text) {
    if (!text.starts_with("0x") || text.size() < 3) return std::nullopt;
    u64 value{};
    const auto [end, ec] = std::from_chars(text.data() + 2, text.data() + text.size(), value, 16);
    return ec == std::errc() && end == text.data() + text.size() ? std::optional<u64>(value) : std::nullopt;
}

bool read_file(const fs::path& path, std::vector<u8>& out) {
    std::error_code ec;
    const auto size = fs::file_size(path, ec);
    std::ifstream in(path, std::ios::binary);
    if (ec || !in) return false;
    out.resize(static_cast<std::size_t>(size));
    return static_cast<bool>(in.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(out.size())));
}

std::string index_key(std::span<const fs::path> banks) {
    std::string listing = "sound_banks " + std::to_string(kIndexVersion) + '\n';
    for (const fs::path& path : banks) {
        std::error_code size_ec, time_ec;
        const auto size = fs::file_size(path, size_ec);
        const auto written = fs::last_write_time(path, time_ec).time_since_epoch().count();
        listing += path_utf8(path) + '\t' + std::to_string(size_ec ? 0 : size) + '\t' + std::to_string(time_ec ? 0 : written) + '\n';
    }
    const Result<model::Sha256> sha = persist::sha256(std::span<const u8>(reinterpret_cast<const u8*>(listing.data()), listing.size()));
    return sha.ok() ? persist::sha256_hex(sha.value()).substr(0, 32) : std::string();
}

SoundBankIndex read_banks(std::span<const fs::path> files) {
    std::vector<SoundBank> banks;
    std::vector<u8> bytes;
    for (const fs::path& file : files) {
        // An unreadable bank defines nothing here; the export then treats its events as it does any unknown one.
        if (!read_file(file, bytes)) continue;
        banks.push_back({data_name_key(path_utf8(file.stem())), bytes.size(), quest::wwise_bank_events(bytes)});
    }
    return SoundBankIndex::from_banks(std::move(banks));
}

struct RootIndex {
    std::string                           key;
    std::shared_ptr<const SoundBankIndex> index;
};

struct IndexCache {
    std::mutex                    mutex;   // held across a build: two callers for one root read the banks once
    std::map<fs::path, RootIndex> by_root;
};

IndexCache& index_cache() {
    static IndexCache& cache = *new IndexCache;   // never destroyed: a detached warm-up may still be running at exit
    return cache;
}

bool event_of(u64 bits, u32& event) {
    if (bits == 0 || bits == ~u64{0} || static_cast<u32>(bits) == ~u32{0}) return false;
    event = static_cast<u32>(bits);
    return true;
}

}  // namespace

SoundBankIndex SoundBankIndex::from_banks(std::vector<SoundBank> banks) {
    SoundBankIndex out;
    std::ranges::sort(banks, {}, &SoundBank::name);
    banks.erase(std::unique(banks.begin(), banks.end(), [](const SoundBank& a, const SoundBank& b) { return a.name == b.name; }), banks.end());
    out.banks_ = std::move(banks);
    for (u32 i = 0; i < out.banks_.size(); ++i) {
        std::vector<u32>& events = out.banks_[i].events;
        std::ranges::sort(events);
        events.erase(std::unique(events.begin(), events.end()), events.end());
        for (const u32 event : events) out.by_event_.emplace_back(event, i);
    }
    std::ranges::sort(out.by_event_);
    return out;
}

const SoundBank* SoundBankIndex::bank(u64 name) const noexcept {
    const auto it = std::ranges::lower_bound(banks_, name, {}, &SoundBank::name);
    return it != banks_.end() && it->name == name ? &*it : nullptr;
}

std::vector<const SoundBank*> SoundBankIndex::banks_of(u32 event) const {
    std::vector<const SoundBank*> out;
    for (auto it = std::ranges::lower_bound(by_event_, std::pair<u32, u32>{event, 0}); it != by_event_.end() && it->first == event; ++it) {
        out.push_back(&banks_[it->second]);
    }
    std::ranges::sort(out, [](const SoundBank* a, const SoundBank* b) { return std::pair(a->bytes, a->name) < std::pair(b->bytes, b->name); });
    return out;
}

// One row per bank: name, bytes, then its events.
void SoundBankIndex::write_tsv(std::ostream& out) const {
    out << kIndexHeader;
    for (const SoundBank& b : banks_) {
        out << index_key(b.name, 16) << '\t' << b.bytes;
        for (const u32 event : b.events) out << '\t' << index_key(event, 8);
        out << '\n';
    }
}

Result<SoundBankIndex> SoundBankIndex::parse(std::string_view tsv) {
    const auto refuse_row = [](std::string_view row) {
        return std::vector<Diagnostic>{{Severity::Blocking, "UI.AUDIO.BANK_INDEX", "A row of the cached sound bank list is malformed.", std::string(row.substr(0, 60)), {}}};
    };
    std::vector<SoundBank> banks;
    while (!tsv.empty()) {
        const std::size_t end = tsv.find('\n');
        std::string_view row = tsv.substr(0, end);
        tsv.remove_prefix(end == std::string_view::npos ? tsv.size() : end + 1);
        if (!row.empty() && row.back() == '\r') row.remove_suffix(1);
        if (row.empty() || row.front() == '#') continue;
        SoundBank bank;
        std::string_view rest = row;
        for (int column = 0; !rest.empty() || column < 2; ++column) {
            const std::size_t tab = rest.find('\t');
            const std::string_view cell = rest.substr(0, tab);
            rest.remove_prefix(tab == std::string_view::npos ? rest.size() : tab + 1);
            if (column == 1) {
                const auto [stop, ec] = std::from_chars(cell.data(), cell.data() + cell.size(), bank.bytes);
                if (ec != std::errc() || stop != cell.data() + cell.size()) return refuse_row(row);
                continue;
            }
            const std::optional<u64> value = parse_hex(cell);
            if (!value || (column >= 2 && *value > ~u32{0})) return refuse_row(row);
            if (column == 0) bank.name = *value;
            else bank.events.push_back(static_cast<u32>(*value));
        }
        banks.push_back(std::move(bank));
    }
    return from_banks(std::move(banks));
}

std::shared_ptr<const SoundBankIndex> sound_bank_index(const fs::path& corpus, const fs::path& cache_root) {
    const std::vector<fs::path> files = data_folder_files(corpus, kBankType);
    const std::string key = index_key(files);
    IndexCache& cache = index_cache();
    const std::lock_guard lock(cache.mutex);
    RootIndex& root = cache.by_root[corpus];
    if (root.index && root.key == key) return root.index;

    fs::path dir = cache_root;
    if (dir.empty()) {
        if (const fs::path data = app_data_root(); !data.empty()) dir = data / "generated";
    }
    const fs::path cached = key.empty() || dir.empty() ? fs::path() : dir / "sound_banks" / (key + ".tsv");
    std::error_code ec;
    std::optional<SoundBankIndex> index;
    if (std::vector<u8> text; !cached.empty() && fs::is_regular_file(cached, ec) && read_file(cached, text)) {
        Result<SoundBankIndex> loaded = SoundBankIndex::parse({reinterpret_cast<const char*>(text.data()), text.size()});
        if (loaded.has_value() && loaded.value().banks().size() == files.size()) index = std::move(loaded.value());
    }
    if (!index) {
        index = read_banks(files);
        // Best effort, and only a complete read is kept: without the file the next launch reads the banks again.
        if (!cached.empty() && index->banks().size() == files.size()) {
            fs::create_directories(cached.parent_path(), ec);
            const fs::path temp = cached.parent_path() / (key + ".tsv." + std::to_string(std::hash<std::thread::id>{}(std::this_thread::get_id())));
            {
                std::ofstream out(temp, std::ios::binary | std::ios::trunc);
                index->write_tsv(out);
            }
            fs::rename(temp, cached, ec);
            if (ec) fs::remove(temp, ec);
        }
    }
    root = {key, std::make_shared<const SoundBankIndex>(std::move(*index))};
    return root.index;
}

void request_sound_bank_index(const fs::path& corpus) {
    ui::app_detach([corpus] {
        const foundation::ScopedIdNamer names = foundation::ScopedIdNamer::none();   // it writes the index file and names nothing
        // A warm-up that fails leaves the first export to make the index itself.
        try {
            (void)sound_bank_index(corpus);
        } catch (const std::exception&) {
        }
    });
}

void for_each_sound_holder(const model::Document& doc, const script::GraphStore* graphs, const std::function<void(const SoundHolder&)>& visit) {
    Result<CsNameHash> script_system = script::script_component_system();
    std::optional<model::NestedFieldRef> script_sounds;
    if (script_system.has_value()) {
        Result<model::NestedFieldRef> column = model::NestedAccess::resolve(script_system.value(), "soundsymdata", "value");
        if (column.has_value()) script_sounds = column.value();
    }
    u32 event{};
    for (const model::Actor& actor : doc.actors) {
        for (const model::ComponentInstance& row : actor.components) {
            const std::optional<AmbientSoundFields> ambient = ambient_sound_fields(row);
            if (ambient && event_of(ambient->event, event))
                visit({.kind = SoundHolderKind::AmbientEvent, .actor = &actor, .component = &row, .bits = ambient->event});
            if (!script_sounds) continue;
            std::size_t nested = 0;
            for (const model::FieldValue* value : model::NestedAccess::read(row, *script_sounds)) {
                const u64* bits = std::get_if<u64>(&value->v);
                if (bits != nullptr && event_of(*bits, event))
                    visit({.kind = SoundHolderKind::ScriptSetting, .actor = &actor, .component = &row, .nested = nested, .bits = *bits});
                ++nested;
            }
        }
    }
    if (graphs == nullptr) return;
    for (const std::string& name : graphs->names()) {
        const std::shared_ptr<const script::AuthoredGraph> graph = graphs->get(name);
        if (!graph) continue;
        for (const script::GraphNode& node : graph->nodes) {
            for (const auto& [port, literal] : node.literals) {
                if (literal.type == script::PinType::SoundSymbol && event_of(literal.bits, event))
                    visit({.kind = SoundHolderKind::GraphLiteral, .graph = name, .node = node.id, .port = port, .bits = literal.bits});
            }
        }
        for (const script::GraphVariable& variable : graph->variables) {
            if (variable.kind == script::VarKind::SoundSymbol && variable.initial && event_of(*variable.initial, event))
                visit({.kind = SoundHolderKind::GraphVariable, .graph = name, .variable = variable.name, .bits = *variable.initial});
        }
    }
}

std::vector<SoundUse> sound_uses(const model::Document& doc, const script::GraphStore* graphs, std::string_view map, const NameTable& names) {
    std::vector<SoundUse> uses;
    std::map<std::string, std::vector<u32>, std::less<>> graph_events;
    for_each_sound_holder(doc, graphs, [&](const SoundHolder& h) {
        const u32 event = static_cast<u32>(h.bits);
        if (h.kind == SoundHolderKind::AmbientEvent) uses.push_back({event, "the ambient sound '" + actor_label(*h.actor, names) + "'"});
        else if (h.kind == SoundHolderKind::ScriptSetting) uses.push_back({event, "a script sound setting of '" + actor_label(*h.actor, names) + "'"});
        else graph_events[std::string(h.graph)].push_back(event);
    });
    if (graphs == nullptr) return uses;
    // Only the graphs the level attaches play, in the order the level attaches them.
    std::unordered_set<std::string> seen;
    for (const script::Attached& attached : script::attached_scripts(doc, *graphs, map)) {
        if (!attached.graph || !seen.insert(*attached.graph).second) continue;
        const auto held = graph_events.find(*attached.graph);
        if (held == graph_events.end()) continue;
        for (const u32 event : held->second) uses.push_back({event, "the script '" + *attached.graph + "'"});
    }
    return uses;
}

std::vector<u32> component_sound_events(const model::Document& doc) {
    std::vector<u32> events;
    for_each_sound_holder(doc, nullptr, [&](const SoundHolder& h) { events.push_back(static_cast<u32>(h.bits)); });
    std::ranges::sort(events);
    events.erase(std::unique(events.begin(), events.end()), events.end());
    return events;
}

SoundBankPlan plan_sound_banks(std::span<const SoundUse> uses, std::span<const u32> opened_events, const SoundBankIndex& index,
                               const std::function<bool(u64 bank)>& loads) {
    SoundBankPlan plan;
    const SoundBankMutant mutant = g_mutant.load();
    if (mutant == SoundBankMutant::SkipHeal) return plan;
    std::unordered_set<u32> judged;
    for (const SoundUse& use : uses) {
        if (std::ranges::binary_search(opened_events, use.event)) continue;
        if (!judged.insert(use.event).second && mutant != SoundBankMutant::Duplicates) continue;
        const std::vector<const SoundBank*> banks = index.banks_of(use.event);
        if (banks.empty()) {
            plan.silent.push_back(use);
            continue;
        }
        const auto covered = [&](const SoundBank* b) { return loads(b->name) || std::ranges::find(plan.add, b->name) != plan.add.end(); };
        if (mutant != SoundBankMutant::Duplicates && std::ranges::any_of(banks, covered)) continue;
        plan.add.push_back(banks.front()->name);
    }
    std::ranges::sort(plan.add);
    return plan;
}

std::vector<Diagnostic> list_picked_sound_banks(const model::Document& doc, const script::GraphStore* graphs, std::string_view map,
                                                std::string_view parent, const NameTable& names,
                                                std::span<const u32> opened_events, const fs::path& corpus,
                                                std::span<const model::CarriedBlob> blobs, std::vector<std::pair<u64, u64>>& shipped) {
    std::vector<SoundUse> uses = sound_uses(doc, graphs, map, names);
    std::erase_if(uses, [&](const SoundUse& use) { return std::ranges::binary_search(opened_events, use.event); });
    if (uses.empty()) return {};
    const auto archive_type = static_cast<ResourceTypeHash>(static_cast<u64>(rad_hash(registry::kArchiveType)));
    const auto blob = std::ranges::find_if(blobs, [&](const model::CarriedBlob& b) { return b.file->type == archive_type; });
    if (blob == blobs.end()) return {};
    const std::shared_ptr<const SoundBankIndex> index = sound_bank_index(corpus);
    if (index->empty()) return {};
    // A list or data root that does not read is refused by the load-list step that follows this one.
    Result<importers::LoadList> list = importers::decode_load_list(blob->bytes);
    Result<std::shared_ptr<const importers::CorpusResources>> resources = importers::CorpusResources::shared(corpus);
    if (!list.has_value() || !resources.has_value()) return {};
    Result<importers::LoadedSet> loaded = importers::LoadedSet::of(*resources.value(), list.value());
    if (!loaded.has_value()) return {};
    // The parent level is loaded with the map, banks included: stock levels play sounds only their parent's list names.
    std::optional<importers::LoadedSet> parent_loaded;
    const importers::StockList* parent_list = parent.empty() ? nullptr : resources.value()->stock_list(static_cast<u64>(rad_hash(parent)));
    if (parent_list != nullptr) {
        Result<importers::LoadedSet> set = importers::LoadedSet::of(*resources.value(), parent_list->list);
        if (set.has_value()) parent_loaded = std::move(set.value());
    }

    const u64 bank_type = static_cast<u64>(rad_hash(kBankType));
    const SoundBankPlan plan = plan_sound_banks(uses, {}, *index, [&](u64 bank) {
        return loaded.value().contains({bank_type, bank}) || (parent_loaded && parent_loaded->contains({bank_type, bank}));
    });
    for (const u64 bank : plan.add) shipped.emplace_back(bank_type, bank);
    std::vector<Diagnostic> notes;
    for (const SoundUse& use : plan.silent) {
        Diagnostic& note = notes.emplace_back();
        note.severity = Severity::Warning;
        note.code = "AUDIO.SOUND_NOT_IN_GAME";
        note.message = "The sound picked for " + use.where + " is not in your game's sound files, so it will be silent in game. Pick another sound for it.";
        note.subject_id = use.event;
        note.subject_kind = foundation::IdKind::Sound;
        note.subject = foundation::id_name(use.event, foundation::IdKind::Sound);
    }
    return notes;
}

SoundBankFacts sound_bank_facts(u32 event, const SoundBankIndex& index, const NameTable& names, const std::function<bool(u64 bank)>& loads) {
    SoundBankFacts facts;
    const std::vector<const SoundBank*> banks = index.banks_of(event);
    if (banks.empty()) return facts;
    const auto loaded = std::ranges::find_if(banks, [&](const SoundBank* b) { return loads(b->name); });
    facts.level_loads = loaded != banks.end();
    const SoundBank* shown = facts.level_loads ? *loaded : banks.front();
    if (const std::string_view name = names.lookup(shown->name); !name.empty()) {
        facts.bank = std::string(name);
    } else {
        facts.bank = "sound bank " + std::to_string(shown - index.banks().data() + 1) + " of " + std::to_string(index.banks().size());
    }
    return facts;
}

void set_sound_bank_mutant_for_test(SoundBankMutant mutant) noexcept { g_mutant.store(mutant); }

}  // namespace echo::ui
