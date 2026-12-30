#include <ui/app_jobs.hpp>
#include <ui/audio_parts.hpp>
#include <ui/custom_sounds.hpp>
#include <ui/sound_banks.hpp>
#include <echo/foundation/data_overlay.hpp>

#include <echo/codecs/cr_table.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/foundation/app_data.hpp>
#include <echo/importers/stock_level.hpp>
#include <echo/persistence/blob_ref.hpp>
#include <echo/spec-registry/registry.hpp>
#include <echo/foundation/hex_key.hpp>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <ostream>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <variant>

namespace echo::ui {

namespace fs = std::filesystem;

namespace {

bool              g_without_event = false;

constexpr u32 kNoEvent = 0xFFFFFFFFu;

Diagnostic refusal(std::string code, std::string message) {
    return Diagnostic{Severity::Blocking, std::move(code), std::move(message), {}, {}};
}

std::optional<FieldId> field_of(AudioKind kind, std::string_view leaf) {
    return codecs::record_field_id(audio_system(kind), leaf);
}

model::FieldValue* held(model::ComponentInstance& c, std::optional<FieldId> id) {
    if (!id) return nullptr;
    const auto it = std::ranges::find_if(c.fields, [&](const auto& f) { return f.first == *id; });
    return it == c.fields.end() ? nullptr : &it->second;
}

const model::FieldValue* held(const model::ComponentInstance& c, std::optional<FieldId> id) {
    return held(const_cast<model::ComponentInstance&>(c), id);
}

std::optional<u32> as_u32(const model::FieldValue& v) {
    if (const u32* u = std::get_if<u32>(&v.v)) return *u;
    if (const u64* w = std::get_if<u64>(&v.v)) return static_cast<u32>(*w);
    return std::nullopt;
}

std::optional<f32> as_f32(const model::FieldValue& v) {
    if (const f32* f = std::get_if<f32>(&v.v)) return *f;
    return std::nullopt;
}

void set_u32(model::FieldValue& v, u32 value) {
    if (std::holds_alternative<u64>(v.v)) v.v = u64{value};
    else v.v = value;
}

Result<model::ComponentInstance> default_row(AudioKind kind) {
    const codecs::CrEmitter* emitter = codecs::cr_emitter_for_system(audio_system(kind));
    if (emitter == nullptr) {
        return std::vector<Diagnostic>{refusal("UI.AUDIO.NO_LAYOUT", "This editor build cannot write " + std::string(audio_object_name(kind)) + " rows.")};
    }
    model::ComponentInstance row;
    row.system = audio_system(kind);
    row.fields = codecs::default_record_fields(*emitter);
    return row;
}

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    return out;
}

foundation::HexKey event_key(u32 id) { return foundation::HexKey(id, foundation::k0xHex8); }

}  // namespace

namespace {

constexpr int  kCatalogVersion = 3;   // bump when the census would write other rows for the same files
constexpr u32  kHircEvent = 4;
constexpr u32  kHircAuxBus = 18;
constexpr char kBankType[] = "CWWiseSoundBankResourceWin10";
constexpr char kAmbientType[] = "CAmbientSoundCRWin10";

u32 read_u32(std::span<const u8> data, std::size_t at) {
    u32 v;
    std::memcpy(&v, data.data() + at, sizeof v);
    return v;
}

bool read_file(const fs::path& path, std::vector<u8>& out) {
    std::error_code ec;
    const auto size = fs::file_size(path, ec);
    std::ifstream in(path, std::ios::binary);
    if (ec || !in) return false;
    out.resize(static_cast<std::size_t>(size));
    return static_cast<bool>(in.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(out.size())));
}

u32 wwise_id(std::string_view name) {
    u32 h = 2166136261u;
    for (const char c : name) h = (h * 16777619u) ^ static_cast<u8>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    return h;
}

struct BankEvents {
    u32              bank_id{};
    std::vector<u32> events;
    std::vector<u32> aux_buses;
};

// A Wwise bank: chunks (4-letter tag, u32 size, body) from BKHD on; HIRC lists the hierarchy objects
// (u8 type, u32 size, u32 id, then size - 4 bytes).
BankEvents bank_events(std::span<const u8> data) {
    BankEvents out;
    const std::string_view text(reinterpret_cast<const char*>(data.data()), data.size());
    std::size_t at = text.find("BKHD");
    if (at == std::string_view::npos) return out;
    while (at + 8 <= data.size()) {
        const std::string_view tag = text.substr(at, 4);
        const u32 size = read_u32(data, at + 4);
        if (!std::ranges::all_of(tag, [](char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); }) || size > data.size() - at - 8) break;
        const std::span<const u8> body = data.subspan(at + 8, size);
        if (tag == "BKHD" && body.size() >= 8) {
            out.bank_id = read_u32(body, 4);
        } else if (tag == "HIRC" && body.size() >= 4) {
            const u32 count = read_u32(body, 0);
            std::size_t object = 4;
            for (u32 i = 0; i < count && object + 9 <= body.size(); ++i) {
                if (body[object] == kHircEvent) out.events.push_back(read_u32(body, object + 5));
                if (body[object] == kHircAuxBus) out.aux_buses.push_back(read_u32(body, object + 5));
                object += 5 + static_cast<std::size_t>(read_u32(body, object + 1));
            }
        }
        at += 8 + static_cast<std::size_t>(size);
    }
    return out;
}

struct SymbolNames {
    std::unordered_map<u32, std::string>         by_wwise_id;
    std::unordered_map<std::string, std::string> by_resource;   // "0x..." lower case -> name
};

std::optional<SymbolNames> symbol_names(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return std::nullopt;
    SymbolNames out;
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line.front() == '#') continue;
        const std::size_t tab = line.find('\t');
        if (tab == std::string::npos) continue;
        const std::size_t end = line.find('\t', tab + 1);
        const std::string name = line.substr(tab + 1, end == std::string::npos ? std::string::npos : end - tab - 1);
        if (name.empty()) continue;
        out.by_wwise_id.try_emplace(wwise_id(name), name);
        out.by_resource.try_emplace(lower(std::string_view(line).substr(0, tab)), name);
    }
    return out;
}

// The roster's level names: its second column.
std::optional<std::vector<std::string>> roster_levels(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return std::nullopt;
    std::vector<std::string> levels;
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line.front() == '#') continue;
        const std::size_t first = line.find('\t');
        if (first == std::string::npos) continue;
        const std::size_t second = line.find('\t', first + 1);
        levels.push_back(line.substr(first + 1, second == std::string::npos ? std::string::npos : second - first - 1));
    }
    return levels;
}

std::vector<fs::path> bank_files(const fs::path& corpus) { return data_folder_files(corpus, kBankType); }

struct AmbientTable {
    std::string level;   // the first roster level whose table this is
    fs::path    path;
};

// The roster levels' CAmbientSoundCR tables in roster order, each file once.
std::vector<AmbientTable> ambient_tables(const fs::path& corpus, std::span<const std::string> levels) {
    std::vector<AmbientTable>       tables;
    std::unordered_set<std::string> seen;
    std::error_code                 ec;
    for (const std::string& level : levels) {
        fs::path table = importers::corpus_file(corpus, kAmbientType, level);
        if (fs::is_regular_file(table, ec) && seen.insert(path_utf8(table)).second) tables.push_back({level, std::move(table)});
    }
    return tables;
}

f32 median(std::vector<f32> values) {
    std::ranges::sort(values);
    const std::size_t mid = values.size() / 2;
    return values.size() % 2 ? values[mid] : (values[mid - 1] + values[mid]) * 0.5f;
}

Diagnostic census_refusal(std::string message) { return refusal("UI.AUDIO.CENSUS", std::move(message)); }

// What a census reads, by path, size and write time: a replaced game file or a new editor's names give a new key.
std::string catalog_key(const SoundCatalogInputs& in, std::span<const fs::path> banks, std::span<const AmbientTable> tables) {
    std::string listing = "sound_events " + std::to_string(kCatalogVersion) + '\n';
    const auto stamp = [&](const fs::path& path) {
        std::error_code size_ec, time_ec;
        const auto size = fs::file_size(path, size_ec);
        const auto written = fs::last_write_time(path, time_ec).time_since_epoch().count();
        listing += path_utf8(path) + '\t' + std::to_string(size_ec ? 0 : size) + '\t' + std::to_string(time_ec ? 0 : written) + '\n';
    };
    for (const fs::path& p : banks) stamp(p);
    for (const AmbientTable& t : tables) stamp(t.path);
    stamp(in.roster);
    stamp(in.symbols);
    const Result<model::Sha256> sha = persist::sha256(std::span<const u8>(reinterpret_cast<const u8*>(listing.data()), listing.size()));
    return sha.ok() ? persist::sha256_hex(sha.value()).substr(0, 32) : std::string();
}

fs::path cache_dir_of(const SoundCatalogInputs& in) {
    if (!in.cache_root.empty()) return in.cache_root / "sound_events";
    const fs::path root = app_data_root();
    return root.empty() ? fs::path() : root / "generated" / "sound_events";
}

struct CatalogJob {
    std::mutex                               mutex;
    std::shared_ptr<const SoundEventCatalog> catalog = std::make_shared<const SoundEventCatalog>();   // stock + custom
    std::shared_ptr<const SoundEventCatalog> stock = catalog;
    std::vector<SoundEvent>                  custom;
    std::optional<SoundCatalogInputs>        wanted, done_for;
    bool                                     running{};
    std::string                              unavailable = "The game's sound list has not been read yet.";
};

CatalogJob& catalog_job() {
    static CatalogJob& job = *new CatalogJob;   // never destroyed: a detached pass may still be running at exit
    return job;
}

std::string first_message(std::span<const Diagnostic> diagnostics) {
    return diagnostics.empty() ? std::string("unknown error") : std::string(diagnostics.front().message);
}

}  // namespace

Result<SoundEventCatalog> SoundEventCatalog::from_events(std::vector<SoundEvent> events, std::vector<u32> aux_buses) {
    SoundEventCatalog catalog;
    catalog.events_ = std::move(events);
    catalog.aux_buses_ = std::move(aux_buses);
    std::ranges::sort(catalog.aux_buses_);
    catalog.aux_buses_.erase(std::unique(catalog.aux_buses_.begin(), catalog.aux_buses_.end()), catalog.aux_buses_.end());
    std::ranges::sort(catalog.events_, {}, &SoundEvent::id);
    const auto dup = std::ranges::adjacent_find(catalog.events_, {}, &SoundEvent::id);
    if (dup != catalog.events_.end()) {
        return std::vector<Diagnostic>{refusal("UI.AUDIO.EVENTS_DUPLICATE", "The sound list names one sound twice. Delete the list and the editor makes it again.")};
    }
    std::vector<f32> stock;
    std::unordered_map<std::string, u32> sounds_in_bank;
    for (SoundEvent& e : catalog.events_) {
        e.bank_number = ++sounds_in_bank[e.bank];
        e.label = sound_event_label(e);
        if (e.stock_audible_distance > 0.f) stock.push_back(e.stock_audible_distance);
    }
    if (!stock.empty()) {
        std::ranges::nth_element(stock, stock.begin() + stock.size() / 2);
        catalog.median_stock_distance_ = stock[stock.size() / 2];
    }
    return catalog;
}

Result<SoundEventCatalog> SoundEventCatalog::parse(std::string_view tsv) {
    std::vector<SoundEvent> events;
    std::vector<u32>        aux_buses;
    std::vector<Diagnostic> problems;
    std::istringstream in{std::string(tsv)};
    u32 line_no = 0;
    for (std::string line; std::getline(in, line);) {
        ++line_no;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line.starts_with('#')) continue;
        std::vector<std::string_view> cols;
        std::string_view rest(line);
        for (std::size_t tab; (tab = rest.find('\t')) != std::string_view::npos; rest.remove_prefix(tab + 1)) cols.push_back(rest.substr(0, tab));
        cols.push_back(rest);
        if (cols.size() == 2 && cols[0] == "aux") {
            std::string_view text = cols[1];
            if (text.starts_with("0x")) text.remove_prefix(2);
            u32 bus{};
            const auto r = std::from_chars(text.data(), text.data() + text.size(), bus, 16);
            if (text.empty() || r.ec != std::errc{} || r.ptr != text.data() + text.size()) {
                problems.push_back(refusal("UI.AUDIO.EVENTS_ROW", "Sound list line " + std::to_string(line_no) + " is not an auxiliary bus row."));
            } else {
                aux_buses.push_back(bus);
            }
            continue;
        }
        SoundEvent e;
        const auto number = [](std::string_view text, auto& value, int base = 10) {
            if (base == 16 && text.starts_with("0x")) text.remove_prefix(2);
            const auto r = std::from_chars(text.data(), text.data() + text.size(), value, base);
            return r.ec == std::errc{} && r.ptr == text.data() + text.size();
        };
        const auto distance = [](std::string_view text, f32& value) {
            const auto r = std::from_chars(text.data(), text.data() + text.size(), value);
            return r.ec == std::errc{} && r.ptr == text.data() + text.size() && std::isfinite(value) && value >= 0.f;
        };
        if ((cols.size() != 5 && cols.size() != 6) || !number(cols[0], e.id, 16) || !number(cols[3], e.stock_ambient_tables) || !distance(cols[4], e.stock_audible_distance)) {
            problems.push_back(refusal("UI.AUDIO.EVENTS_ROW", "Sound list line " + std::to_string(line_no) + " is not an event row."));
            continue;
        }
        e.name = cols[1];
        e.bank = cols[2];
        if (cols.size() == 6) e.stock_level = cols[5];
        events.push_back(std::move(e));
    }
    if (!problems.empty()) return problems;
    return from_events(std::move(events), std::move(aux_buses));
}

Result<SoundEventCatalog> SoundEventCatalog::load(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return std::vector<Diagnostic>{refusal("UI.AUDIO.EVENTS_MISSING", "The sound list " + path_utf8(path) + " cannot be read.")};
    std::ostringstream text;
    text << in.rdbuf();
    return parse(text.str());
}

bool SoundEventCatalog::has_aux_bus(u32 id) const noexcept { return std::ranges::binary_search(aux_buses_, id); }

const SoundEvent* SoundEventCatalog::find(u32 id) const noexcept {
    const auto it = std::ranges::lower_bound(events_, id, {}, &SoundEvent::id);
    return it != events_.end() && it->id == id ? &*it : nullptr;
}

void SoundEventCatalog::search(std::string_view query, std::vector<const SoundEvent*>& out) const {
    out.clear();
    const std::string needle = lower(query);
    for (const SoundEvent& e : events_) {
        if (needle.empty() || lower(e.label).find(needle) != std::string::npos || lower(e.bank).find(needle) != std::string::npos
            || event_key(e.id).spelled_contains(needle)) {
            out.push_back(&e);
        }
    }
    std::ranges::stable_sort(out, [](const SoundEvent* a, const SoundEvent* b) {
        if ((a->stock_ambient_tables > 0) != (b->stock_ambient_tables > 0)) return a->stock_ambient_tables > 0;
        return !a->name.empty() && b->name.empty();
    });
}

f32 SoundEventCatalog::audible_distance_for(u32 id) const noexcept {
    const SoundEvent* e = find(id);
    return e != nullptr && e->stock_audible_distance > 0.f ? e->stock_audible_distance : median_stock_distance_;
}

void write_sound_events_tsv(std::ostream& out, const SoundEventCatalog& catalog) {
    out << "# Wwise events of the game's sound banks, made on this PC from its game files. Delete to remake.\n"
           "# event\tname\tbank\tstock_ambient_tables\tstock_audible_distance\tstock_level\n";
    for (const SoundEvent& e : catalog.events()) {
        char distance[32];
        const auto written = std::to_chars(distance, distance + sizeof distance, e.stock_audible_distance);
        out << event_key(e.id) << '\t' << e.name << '\t' << e.bank << '\t' << e.stock_ambient_tables << '\t'
            << std::string_view(distance, static_cast<std::size_t>(written.ptr - distance)) << '\t' << e.stock_level << '\n';
    }
    for (const u32 bus : catalog.aux_buses()) out << "aux\t" << event_key(bus) << '\n';
}

Result<SoundCatalogCensus> census_sound_events(const SoundCatalogInputs& in) {
    const std::vector<fs::path> banks = bank_files(in.corpus);
    if (banks.empty()) return std::vector<Diagnostic>{census_refusal("No " + std::string(kBankType) + " sound banks under " + path_utf8(in.corpus) + ".")};
    const std::optional<SymbolNames> names = symbol_names(in.symbols);
    if (!names) return std::vector<Diagnostic>{census_refusal("The names table " + path_utf8(in.symbols) + " cannot be read.")};
    const std::optional<std::vector<std::string>> levels = roster_levels(in.roster);
    if (!levels) return std::vector<Diagnostic>{census_refusal("The level roster " + path_utf8(in.roster) + " cannot be read.")};
    const registry::CrLayout* layout = registry::cr_layout_for_type(registry::type_key_of_name(kAmbientType));
    if (layout == nullptr) return std::vector<Diagnostic>{census_refusal("This editor build has no CAmbientSoundCR layout.")};

    SoundCatalogCensus census;
    std::unordered_map<u32, SoundEvent> events;
    std::vector<u32> aux_buses;
    std::vector<u8> bytes;
    u32 unnamed_banks = 0;
    for (const fs::path& path : banks) {
        if (!read_file(path, bytes)) return std::vector<Diagnostic>{census_refusal("The sound bank " + path_utf8(path) + " cannot be read.")};
        ++census.banks;
        const std::string resource = path_utf8(path.stem());
        const auto bank_name = names->by_resource.find(lower(resource));
        const BankEvents bank = bank_events(bytes);
        // The file's stem is a resource hash: an unnamed bank is numbered in file order instead.
        const std::string shown_bank = bank_name != names->by_resource.end() ? bank_name->second : "Sound bank " + std::to_string(++unnamed_banks);
        aux_buses.insert(aux_buses.end(), bank.aux_buses.begin(), bank.aux_buses.end());
        for (const u32 id : bank.events) {
            if (events.contains(id)) continue;   // the first bank (by file name) that defines it
            SoundEvent& e = events[id];
            e.id = id;
            if (const auto name = names->by_wwise_id.find(id); name != names->by_wwise_id.end()) e.name = name->second;
            e.bank = shown_bank;
        }
    }

    std::unordered_map<u32, std::vector<f32>> distances;
    // By level in roster order, so each sound's context names the first stock level that plays it.
    for (const AmbientTable& stock : ambient_tables(in.corpus, *levels)) {
        const fs::path& path = stock.path;
        if (!read_file(path, bytes)) return std::vector<Diagnostic>{census_refusal("The ambient sound table " + path_utf8(path) + " cannot be read.")};
        Result<codecs::CrTable> table = codecs::decode_cr_table(*layout, bytes);
        if (!table.has_value()) {
            return std::vector<Diagnostic>{census_refusal("The ambient sound table " + path_utf8(path) + " does not decode: " + first_message(table.diagnostics()))};
        }
        ++census.stock_tables;
        std::unordered_set<u32> played;
        for (const codecs::ComponentRecord& record : table.value().records) {
            model::ComponentInstance row;
            row.system = audio_system(AudioKind::AmbientSound);
            row.fields = record.fields;
            const std::optional<AmbientSoundFields> f = ambient_sound_fields(row);
            if (!f || f->event == 0 || f->event == kNoEvent) continue;
            ++census.stock_rows;
            if (!events.contains(f->event)) {
                census.stock_outside_banks.push_back(f->event);
                continue;
            }
            played.insert(f->event);
            if (std::isfinite(f->audible_distance) && f->audible_distance > 0.f) distances[f->event].push_back(f->audible_distance);
        }
        for (const u32 id : played) {
            SoundEvent& e = events[id];
            ++e.stock_ambient_tables;
            if (e.stock_level.empty()) e.stock_level = stock.level;
        }
    }
    std::ranges::sort(census.stock_outside_banks);
    census.stock_outside_banks.erase(std::unique(census.stock_outside_banks.begin(), census.stock_outside_banks.end()), census.stock_outside_banks.end());

    std::vector<SoundEvent> list;
    list.reserve(events.size());
    for (auto& [id, e] : events) {
        if (const auto d = distances.find(id); d != distances.end()) e.stock_audible_distance = median(std::move(d->second));
        list.push_back(std::move(e));
    }
    Result<SoundEventCatalog> catalog = SoundEventCatalog::from_events(std::move(list), std::move(aux_buses));
    if (!catalog.has_value()) return std::vector<Diagnostic>(catalog.diagnostics().begin(), catalog.diagnostics().end());
    census.catalog = std::move(catalog.value());
    return census;
}

Result<SoundEventCatalog> load_or_make_sound_events(const SoundCatalogInputs& in) {
    std::vector<std::string> levels;
    if (const auto roster = roster_levels(in.roster)) levels = *roster;
    const std::string key = catalog_key(in, bank_files(in.corpus), ambient_tables(in.corpus, levels));
    const fs::path dir = cache_dir_of(in);
    const fs::path cached = key.empty() || dir.empty() ? fs::path() : dir / (key + ".tsv");
    std::error_code ec;
    if (!cached.empty() && fs::is_regular_file(cached, ec)) {
        Result<SoundEventCatalog> loaded = SoundEventCatalog::load(cached);
        if (loaded.has_value() && !loaded.value().empty()) return loaded;
    }
    Result<SoundCatalogCensus> census = census_sound_events(in);
    if (!census.has_value()) return std::vector<Diagnostic>(census.diagnostics().begin(), census.diagnostics().end());
    if (!cached.empty()) {
        // Best effort: without the cache the next launch reads the banks again.
        fs::create_directories(dir, ec);
        const fs::path temp = dir / (key + ".tsv." + std::to_string(std::hash<std::thread::id>{}(std::this_thread::get_id())));
        {
            std::ofstream out(temp, std::ios::binary | std::ios::trunc);
            write_sound_events_tsv(out, census.value().catalog);
        }
        fs::rename(temp, cached, ec);
        if (ec) fs::remove(temp, ec);
    }
    return std::move(census.value().catalog);
}

namespace {

// The caller holds job.mutex.
void merge_catalog(CatalogJob& job) {
    if (job.custom.empty()) {
        job.catalog = job.stock;
        return;
    }
    std::vector<SoundEvent> events(job.stock->events().begin(), job.stock->events().end());
    for (const SoundEvent& e : job.custom) {
        if (const SoundEvent* clash = job.stock->find(e.id)) {
            std::fprintf(stderr, "custom sound '%s' is left out of the sound list: its event id is the game sound '%s'\n", e.name.c_str(),
                         clash->label.c_str());
            continue;
        }
        events.push_back(e);
    }
    std::vector<u32> aux_buses(job.stock->aux_buses().begin(), job.stock->aux_buses().end());
    Result<SoundEventCatalog> merged = SoundEventCatalog::from_events(std::move(events), std::move(aux_buses));
    job.catalog = merged.has_value() ? std::make_shared<const SoundEventCatalog>(std::move(merged.value())) : job.stock;
}

}  // namespace

std::vector<SoundEvent> custom_sound_events(const CustomSoundSet& set) {
    std::vector<SoundEvent> events;
    events.reserve(set.sounds.size());
    for (const CustomSound& s : set.sounds) {
        SoundEvent e;
        e.id = s.ids.event;
        e.name = s.name;
        e.bank = "Project sounds";
        e.stock_audible_distance = s.positional_3d ? s.max_distance_m : 0.f;
        events.push_back(std::move(e));
    }
    return events;
}

void install_custom_sound_events(std::vector<SoundEvent> custom) {
    CatalogJob& job = catalog_job();
    const std::lock_guard lock(job.mutex);
    job.custom = std::move(custom);
    merge_catalog(job);
}

std::shared_ptr<const SoundEventCatalog> sound_events() {
    CatalogJob& job = catalog_job();
    const std::lock_guard lock(job.mutex);
    return job.catalog;
}

std::string sound_events_unavailable() {
    CatalogJob& job = catalog_job();
    const std::lock_guard lock(job.mutex);
    return job.catalog->empty() ? job.unavailable : std::string();
}

void install_sound_events(SoundEventCatalog catalog) {
    CatalogJob& job = catalog_job();
    auto installed = std::make_shared<const SoundEventCatalog>(std::move(catalog));
    const std::lock_guard lock(job.mutex);
    job.stock = std::move(installed);
    merge_catalog(job);
    job.unavailable = job.stock->empty() ? "The game's sound banks define no events." : std::string();
}

void request_sound_events(const SoundCatalogInputs& in) {
    CatalogJob& job = catalog_job();
    {
        const std::lock_guard lock(job.mutex);
        if (job.wanted == in) return;
        request_sound_bank_index(in.corpus);
        request_stock_wwise_ids(in.corpus);
        job.wanted = in;
        if (job.running) return;   // the running pass picks the new inputs up when it ends
        job.running = true;
    }
    ui::app_detach([&job] {
        for (;;) {
            SoundCatalogInputs in;
            {
                const std::lock_guard lock(job.mutex);
                if (job.done_for == job.wanted) {
                    job.running = false;
                    return;
                }
                in = *job.wanted;
                if (job.stock->empty()) job.unavailable = "The game's sound list is being read from your game files.";
            }
            Result<SoundEventCatalog> made = load_or_make_sound_events(in);
            if (made.has_value()) {
                install_sound_events(std::move(made.value()));
            } else {
                const std::lock_guard lock(job.mutex);
                job.stock = std::make_shared<const SoundEventCatalog>();
                merge_catalog(job);
                job.unavailable = "The game's sound list could not be read: " + first_message(made.diagnostics());
            }
            const std::lock_guard lock(job.mutex);
            job.done_for = in;
        }
    });
}

CsNameHash audio_system(AudioKind kind) {
    static const CsNameHash ambient = codecs::system_of_type("CAmbientSoundCRWin10");
    static const CsNameHash point = codecs::system_of_type("CSoundCRWin10");
    return kind == AudioKind::AmbientSound ? ambient : point;
}

std::optional<AudioKind> audio_kind_of(CsNameHash system) {
    if (system == audio_system(AudioKind::AmbientSound)) return AudioKind::AmbientSound;
    if (system == audio_system(AudioKind::SoundPoint)) return AudioKind::SoundPoint;
    return std::nullopt;
}

std::string_view audio_object_name(AudioKind kind) noexcept {
    return kind == AudioKind::AmbientSound ? "ambient_sound" : "sound_point";
}

std::string_view audio_label(AudioKind kind) noexcept {
    return kind == AudioKind::AmbientSound ? "Add Ambient Sound" : "Add Sound Point";
}

std::optional<model::ComponentInstance> with_ambient_sound_fields(model::ComponentInstance row, AmbientSoundFields f) {
    if (row.system != audio_system(AudioKind::AmbientSound)) return std::nullopt;
    model::FieldValue* event = held(row, field_of(AudioKind::AmbientSound, "soundevent"));
    model::FieldValue* distance = held(row, field_of(AudioKind::AmbientSound, "loddistance"));
    if (event == nullptr || distance == nullptr) return std::nullopt;
    if (!g_without_event) set_u32(*event, f.event);
    distance->v = f.audible_distance;
    return row;
}

Result<model::ComponentInstance> ambient_sound_component(const SoundEventCatalog& catalog, AmbientSoundFields f) {
    if (catalog.find(f.event) == nullptr) {
        return std::vector<Diagnostic>{refusal("UI.AUDIO.UNKNOWN_SOUND", "That sound is neither a game sound nor a sound of this project. Pick one from the sound list.")};
    }
    if (!(f.audible_distance > 0.f) || !std::isfinite(f.audible_distance)) {
        return std::vector<Diagnostic>{refusal("UI.AUDIO.DISTANCE", "An ambient sound needs an audible distance above 0 m.")};
    }
    Result<model::ComponentInstance> row = default_row(AudioKind::AmbientSound);
    if (!row.has_value()) return row;
    std::optional<model::ComponentInstance> filled = with_ambient_sound_fields(std::move(row.value()), f);
    if (!filled) return std::vector<Diagnostic>{refusal("UI.AUDIO.NO_LAYOUT", "This editor build's CAmbientSoundCR layout has no sound event or distance.")};
    return std::move(*filled);
}

std::optional<AmbientSoundFields> ambient_sound_fields(const model::ComponentInstance& row) {
    if (row.system != audio_system(AudioKind::AmbientSound)) return std::nullopt;
    const model::FieldValue* event = held(row, field_of(AudioKind::AmbientSound, "soundevent"));
    const model::FieldValue* distance = held(row, field_of(AudioKind::AmbientSound, "loddistance"));
    const std::optional<u32> e = event ? as_u32(*event) : std::nullopt;
    const std::optional<f32> d = distance ? as_f32(*distance) : std::nullopt;
    if (!e || !d) return std::nullopt;
    return AmbientSoundFields{*e, *d};
}

Result<model::ComponentInstance> sound_point_component(f32 size) {
    if (!(size > 0.f) || !std::isfinite(size)) return std::vector<Diagnostic>{refusal("UI.AUDIO.SIZE", "A sound point needs a size above 0.")};
    Result<model::ComponentInstance> row = default_row(AudioKind::SoundPoint);
    if (!row.has_value()) return row;
    model::FieldValue* scale = held(row.value(), field_of(AudioKind::SoundPoint, "scale"));
    if (scale == nullptr) return std::vector<Diagnostic>{refusal("UI.AUDIO.NO_LAYOUT", "This editor build's CSoundCR layout has no emitter size.")};
    scale->v = size;
    return row;
}

std::optional<f32> sound_point_size(const model::ComponentInstance& row) {
    if (row.system != audio_system(AudioKind::SoundPoint)) return std::nullopt;
    const model::FieldValue* scale = held(row, field_of(AudioKind::SoundPoint, "scale"));
    return scale ? as_f32(*scale) : std::nullopt;
}

std::string_view audio_problem_code(AudioProblem p) noexcept {
    switch (p) {
        case AudioProblem::NoSound: return "AUDIO.NO_SOUND";
        case AudioProblem::UnknownSound: return "AUDIO.UNKNOWN_SOUND";
        case AudioProblem::NeverAudible: return "AUDIO.NEVER_AUDIBLE";
    }
    return {};
}

std::vector<AudioIssue> audio_issues(const model::Document& doc, const SoundEventCatalog& catalog) {
    std::vector<AudioIssue> out;
    for (const model::Actor& actor : doc.actors) {
        for (const model::ComponentInstance& c : actor.components) {
            const std::optional<AmbientSoundFields> f = ambient_sound_fields(c);
            if (!f) continue;
            if (f->event == 0 || f->event == kNoEvent) {
                out.push_back({actor.id, AudioProblem::NoSound, f->event, 0.f});
            } else if (!catalog.empty() && catalog.find(f->event) == nullptr) {
                out.push_back({actor.id, AudioProblem::UnknownSound, f->event, 0.f});
            }
            if (!(f->audible_distance > 0.f) || !std::isfinite(f->audible_distance)) {
                out.push_back({actor.id, AudioProblem::NeverAudible, f->event, catalog.audible_distance_for(f->event)});
            }
        }
    }
    return out;
}

void audio_ranges(const model::Document& doc, std::vector<AudioRange>& out) {
    out.clear();
    for (const model::Actor& actor : doc.actors) {
        for (const model::ComponentInstance& c : actor.components) {
            if (const std::optional<AmbientSoundFields> f = ambient_sound_fields(c); f && f->audible_distance > 0.f) {
                out.push_back({actor.id, AudioKind::AmbientSound, f->audible_distance});
            } else if (const std::optional<f32> size = sound_point_size(c); size && *size > 0.f) {
                out.push_back({actor.id, AudioKind::SoundPoint, *size});
            }
        }
    }
}

u32 audio_range_colour(AudioKind kind) noexcept {
    return kind == AudioKind::AmbientSound ? 0x4FC3F7C0u : 0xFFB74DC0u;
}

void set_ambient_sound_without_event_for_test(bool on) noexcept { g_without_event = on; }

namespace {
bool g_handle_writes_per_move = false;
}
void set_audible_handle_writes_per_move_for_test(bool on) noexcept { g_handle_writes_per_move = on; }
bool audible_handle_writes_per_move_for_test() noexcept { return g_handle_writes_per_move; }

}  // namespace echo::ui
