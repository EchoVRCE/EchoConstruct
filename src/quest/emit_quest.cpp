// The Quest emitter (QUEST_EXPORT_DESIGN §4 C1): one sealed PC package plus the export context become one Android
// package, a ledger row for every input key and a report entry for everything that changed or left.
#include <echo/foundation/primitives.hpp>
#include <echo/quest/emit_quest.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <charconv>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <unordered_map>
#include <unordered_set>

#include <echo/assembler/package.hpp>
#include <echo/assembler/script_reach.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/material_coverage.hpp>
#include <echo/codecs/material_resource.hpp>
#include <echo/codecs/texture_resource.hpp>
#include <echo/codecs/texture_streaming.hpp>
#include <echo/codecs/meshlist_resource.hpp>
#include <echo/codecs/vertex_colour_use.hpp>
#include <echo/distribution/play.hpp>
#include <echo/foundation/work_counters.hpp>
#include <echo/quest/budget.hpp>
#include <echo/quest/export_context.hpp>
#include <echo/quest/quest_shaderset.hpp>
#include <echo/quest/row_source.hpp>
#include <echo/quest/sound_refs.hpp>
#include <echo/quest/steps_material.hpp>
#include <echo/quest/steps_script.hpp>
#include <echo/quest/steps_smalldiff.hpp>
#include <echo/quest/steps_texture.hpp>

#include "emit_detail.hpp"
#include "steps_common.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace echo::quest {

namespace {

Diagnostic work_file_refusal(const std::string& why) {
    return {Severity::Blocking, "QUEST.EMIT.SPILL",
            "the Quest export could not use its working file in the temp folder (" + why + "); free disk space there and export again",
            "Quest working file", std::nullopt};
}

// A work file left by a power loss, the one case delete-on-close misses. A live export's file is open unshared, so
// removing it fails and it stays.
void sweep_stale_work_files(const std::filesystem::path& dir, const char* stem) {
    const std::string prefix = std::string(stem) + "-";
    std::error_code   ec;
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = echo::path_utf8(it->path().filename());
        if (name.starts_with(prefix) && name.ends_with(".tmp")) {
            std::error_code ignored;
            std::filesystem::remove(it->path(), ignored);
        }
    }
}

// Deletes itself when its handle closes, a crashed export's included.
HANDLE create_work_file(const std::filesystem::path& dir, const char* stem) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    sweep_stale_work_files(dir, stem);
    static std::atomic<u32> next{0};
    constexpr int           kTries = 16;
    HANDLE                  file = INVALID_HANDLE_VALUE;
    // The clock keeps a file a power loss left behind from sharing a name; one that cannot be used is skipped, whatever the reason.
    for (int i = 0; i < kTries && file == INVALID_HANDLE_VALUE; ++i) {
        const std::filesystem::path path = dir / (std::string(stem) + "-" + std::to_string(GetCurrentProcessId()) + "-" +
                                                  std::to_string(GetTickCount64()) + "-" + std::to_string(next.fetch_add(1)) + ".tmp");
        file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                           FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    }
    return file;
}

OVERLAPPED at_offset(u64 at) {
    OVERLAPPED where{};
    where.Offset = static_cast<DWORD>(at);
    where.OffsetHigh = static_cast<DWORD>(at >> 32);
    return where;
}

bool write_at(HANDLE file, u64 at, std::span<const u8> bytes) {
    for (std::size_t done = 0; done < bytes.size();) {
        const auto chunk = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - done, std::size_t{1} << 30));
        OVERLAPPED where = at_offset(at + done);
        DWORD      wrote = 0;
        if (!WriteFile(file, bytes.data() + done, chunk, &wrote, &where) || wrote != chunk) return false;
        done += chunk;
    }
    return true;
}

bool read_at(HANDLE file, u64 at, std::span<u8> into) {
    for (std::size_t done = 0; done < into.size();) {
        const auto chunk = static_cast<DWORD>(std::min<std::size_t>(into.size() - done, std::size_t{1} << 30));
        OVERLAPPED where = at_offset(at + done);
        DWORD      read = 0;
        if (!ReadFile(file, into.data() + done, chunk, &read, &where) || read != chunk) return false;
        done += chunk;
    }
    return true;
}

// A level's encoded textures can be gigabytes. Each texture's rows wait here from the moment it is converted until the
// level is sealed, keyed by the Android key they are sealed under; only a budget cap reads them in between.
class ParkedRows {
public:
    explicit ParkedRows(std::filesystem::path dir) : dir_(std::move(dir)) {}
    ParkedRows(const ParkedRows&) = delete;
    ParkedRows& operator=(const ParkedRows&) = delete;
    ~ParkedRows() {
        if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_);
    }

    // Called from the texture workers. A row with no Android type, or a key already parked, stays in memory: the seal
    // refuses either one as before.
    Status park(EmitRow& row) {
        const std::optional<u64> android = emit::quest_type(row.type);
        if (!android || row.bytes.empty()) return Status{};
        const std::lock_guard lock(mutex_);
        const AssetKey key{*android, row.name};
        if (slots_.contains(key)) return Status{};
        if (file_ == INVALID_HANDLE_VALUE) file_ = create_work_file(dir_, "parked");
        if (file_ == INVALID_HANDLE_VALUE) return Status(std::vector{work_file_refusal("it could not be created")});
        if (!write_at(file_, size_, row.bytes)) return Status(std::vector{work_file_refusal("a write failed")});
        slots_.emplace(key, Slot{size_, row.bytes.size()});
        size_ += row.bytes.size();
        std::vector<u8>().swap(row.bytes);
        return Status{};
    }

    // Parks `row` in place of the bytes parked under its key before.
    Status replace(EmitRow& row) {
        if (const std::optional<u64> android = emit::quest_type(row.type)) {
            const std::lock_guard lock(mutex_);
            slots_.erase({*android, row.name});
        }
        return park(row);
    }

    // Only a row whose bytes are empty can be parked; nullopt for any other.
    std::optional<std::size_t> size_of(const EmitRow& sealed_row) const {
        if (!sealed_row.bytes.empty()) return std::nullopt;
        const std::lock_guard lock(mutex_);
        const auto it = slots_.find({sealed_row.type, sealed_row.name});
        return it == slots_.end() ? std::nullopt : std::optional<std::size_t>(it->second.size);
    }

    Status copy_to(const EmitRow& sealed_row, HANDLE out, u64 out_at) const {
        const std::lock_guard lock(mutex_);
        const Slot&           slot = slots_.at({sealed_row.type, sealed_row.name});
        std::vector<u8>       chunk(std::min<std::size_t>(slot.size, std::size_t{8} << 20));
        for (std::size_t done = 0; done < slot.size;) {
            const std::span<u8> part(chunk.data(), std::min(chunk.size(), slot.size - done));
            if (!read_at(file_, slot.at + done, part)) return Status(std::vector{work_file_refusal("a read failed")});
            if (!write_at(out, out_at + done, part)) return Status(std::vector{work_file_refusal("a write failed")});
            done += part.size();
        }
        return Status{};
    }

    // Brings a parked row (still Win10-typed) back into memory, for a step that rewrites it.
    Status restore(EmitRow& row) {
        if (!row.bytes.empty()) return Status{};
        const std::optional<u64> android = emit::quest_type(row.type);
        if (!android) return Status{};
        const std::lock_guard lock(mutex_);
        const auto it = slots_.find({*android, row.name});
        if (it == slots_.end()) return Status{};
        std::vector<u8> bytes(it->second.size);
        if (!read_at(file_, it->second.at, bytes)) return Status(std::vector{work_file_refusal("a read failed")});
        row.bytes = std::move(bytes);
        slots_.erase(it);
        return Status{};
    }

private:
    struct Slot {
        u64         at = 0;
        std::size_t size = 0;
    };
    std::filesystem::path                          dir_;
    mutable std::mutex                             mutex_;
    HANDLE                                         file_ = INVALID_HANDLE_VALUE;
    u64                                            size_ = 0;
    std::unordered_map<AssetKey, Slot, AssetKeyHash> slots_;
};

}  // namespace

// The rows go to the file one at a time and each row's bytes are freed once written, so a level never holds its rows
// and their package at once.
class SpilledRows {
public:
    static Result<std::shared_ptr<const SpilledRows>> write(const std::filesystem::path& dir, std::vector<EmitRow>& rows,
                                                            const ParkedRows* parked);
    SpilledRows(const SpilledRows&) = delete;
    SpilledRows& operator=(const SpilledRows&) = delete;
    ~SpilledRows() {
        if (view_ != nullptr) UnmapViewOfFile(view_);
        if (mapping_ != nullptr) CloseHandle(mapping_);
        if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_);
    }
    std::span<const u8> bytes() const noexcept { return {view_, size_}; }

private:
    SpilledRows() = default;
    HANDLE      file_ = INVALID_HANDLE_VALUE;
    HANDLE      mapping_ = nullptr;
    const u8*   view_ = nullptr;
    std::size_t size_ = 0;
};

Result<std::shared_ptr<const SpilledRows>> SpilledRows::write(const std::filesystem::path& dir, std::vector<EmitRow>& rows,
                                                              const ParkedRows* parked) {
    using Out = Result<std::shared_ptr<const SpilledRows>>;
    const auto refuse = [](const std::string& why) { return Out(std::vector{work_file_refusal(why)}); };
    std::shared_ptr<SpilledRows> out(new SpilledRows());
    out->file_ = create_work_file(dir, "rows");
    if (out->file_ == INVALID_HANDLE_VALUE) return refuse("it could not be created");
    for (EmitRow& r : rows) {
        if (const std::optional<std::size_t> size = parked ? parked->size_of(r) : std::nullopt) {
            if (Status s = parked->copy_to(r, out->file_, out->size_); !s.ok()) return Out(std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end()));
            out->size_ += *size;
            continue;
        }
        if (!write_at(out->file_, out->size_, r.bytes)) return refuse("a write failed");
        out->size_ += r.bytes.size();
        std::vector<u8>().swap(r.bytes);
    }
    if (out->size_ != 0) {   // a mapping of zero bytes is refused, and there is nothing to view
        out->mapping_ = CreateFileMappingW(out->file_, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (out->mapping_ == nullptr) return refuse("it could not be mapped");
        out->view_ = static_cast<const u8*>(MapViewOfFile(out->mapping_, FILE_MAP_READ, 0, 0, 0));
        if (out->view_ == nullptr) return refuse("it could not be mapped");
    }
    return Out(std::shared_ptr<const SpilledRows>(std::move(out)));
}

QuestPackage::QuestPackage(std::vector<IndexEntry> index, std::shared_ptr<const SpilledRows> rows)
    : index_(std::move(index)), spilled_(std::move(rows)) {}

std::span<const IndexEntry> QuestPackage::index() const noexcept { return memory_ ? memory_->index() : std::span<const IndexEntry>(index_); }

std::span<const u8> QuestPackage::bytes() const noexcept {
    if (memory_) return memory_->bytes();
    return spilled_ ? spilled_->bytes() : std::span<const u8>{};
}

namespace emit {

using detail::blocking;
using detail::IdSubject;

const FamilyType* family_type_row(u64 win10) noexcept {
    static const std::unordered_map<u64, const FamilyType*> rows = [] {
        std::unordered_map<u64, const FamilyType*> out;
        out.reserve(quest_family_types().size());
        for (const FamilyType& t : quest_family_types()) out.try_emplace(t.win10, &t);
        return out;
    }();
    const auto it = rows.find(win10);
    return it != rows.end() ? it->second : nullptr;
}

bool is_sidecar_type(u64 win10) noexcept {
    const FamilyType* row = family_type_row(win10);
    return row != nullptr && row->sidecar;
}

std::optional<u64> android_type(u64 win10) noexcept {
    if (const std::optional<u64> t = platform::retype(win10, Platform::Android)) return t;
    return platform::retype_sidecar(win10, Platform::Android);
}

u64 win10_type(std::string_view census_name) noexcept { return detail::family_type_hash(census_name); }

std::string subject_of(const Unit& u, const std::function<std::string(u64)>& name_of) {
    static const std::function<std::string(u64)> kNoNames;
    const auto& names = perf::mutant("subject-of-hex") ? kNoNames : name_of;
    const auto cpu = std::ranges::find_if(u.rows, [](const EmitRow& r) { return !is_sidecar_type(r.type); });
    if (cpu != u.rows.end()) return row_label(cpu->type, cpu->name, names);
    if (!u.inputs.empty()) return row_label(u.inputs.front().first, u.inputs.front().second, names);
    return std::string(family_name(u.family));
}

std::string row_label(u64 type, u64 name, const std::function<std::string(u64)>& name_of) {
    const std::string shown = name_of ? name_of(name) : std::string();
    return detail::family_type_name(type) + " " + (shown.empty() ? id_name(name, IdKind::Asset) : "'" + shown + "'");
}

void finish_report(ConversionReport& report, const std::function<std::string(u64)>& name_of) {
    if (!perf::mutant("quest-subject-hex")) report.name_subjects(name_of);
    report.assign_ids();
}

namespace {

// The CPU row and, when the PC stock has one, its sidecar; the failure's message says why the row is unreadable.
Result<Unit> read_carried(const CarryItem& item, const RowSource& pc) {
    const auto [type, name] = item.key;
    if (!pc.has(type, name))
        return std::vector<Diagnostic>{{Severity::Blocking, "QUEST.SRC.READ", "they do not hold it", "", std::nullopt}};
    Unit u{.family = item.family, .carried = true};
    Result<std::vector<u8>> cpu = pc.read(type, name);
    if (!cpu.ok()) return std::vector<Diagnostic>(cpu.diagnostics().begin(), cpu.diagnostics().end());
    u.rows.push_back(EmitRow{type, name, std::move(cpu.value())});
    u.inputs.push_back(item.key);
    const u64 sidecar = detail::family_sidecar_type(type);
    if (sidecar != 0 && pc.has(sidecar, name)) {
        Result<std::vector<u8>> gpu = pc.read(sidecar, name);
        if (!gpu.ok()) return std::vector<Diagnostic>(gpu.diagnostics().begin(), gpu.diagnostics().end());
        u.rows.push_back(EmitRow{sidecar, name, std::move(gpu.value())});
    }
    return u;
}

}  // namespace

Result<CarriedRows> read_carry(std::span<const CarryItem> items, const RowSource& pc, const std::function<std::string(u64)>& name_of) {
    CarriedRows out;
    for (const CarryItem& item : items) {
        if (item.outcome == CarryOutcome::Reference || item.outcome == CarryOutcome::Dropped) {
            out.reported.push_back(item);
            continue;
        }
        Result<Unit> u = read_carried(item, pc);
        if (u.ok()) {
            out.reported.push_back(item);
            out.units.push_back(std::move(u.value()));
            continue;
        }
        const std::string label = row_label(item.key.first, item.key.second, name_of);
        if (perf::mutant("carry-unreadable-stops"))   // before the never-refuse rule
            return std::vector<Diagnostic>{{Severity::Blocking, "QUEST.EMIT.REPORT.DEFECT",
                                            "a PC stock row the level needs cannot be read; check the PC game files", label, std::nullopt}};
        const std::string why = u.diagnostics().empty() ? std::string("the read failed") : u.diagnostics().front().message;
        const EmitRow row{item.key.first, item.key.second, {}};
        out.unreadable.push_back(detail::make_entry("QS.CARRY.UNREADABLE", item.family, label, row, detail::family_type_name(item.key.first), "", why, false));
        CarryItem dropped = item;
        dropped.outcome = CarryOutcome::Dropped;
        dropped.rule = "QS.CARRY.UNREADABLE";
        out.left_out.push_back(dropped);
    }
    return out;
}

Result<std::vector<Unit>> group_rows(std::vector<EmitRow> rows) {
    std::ranges::sort(rows, [](const EmitRow& a, const EmitRow& b) { return std::pair{a.name, a.type} < std::pair{b.name, b.type}; });
    std::vector<Unit> units;
    std::map<Family, std::size_t> of_name;   // family -> unit, for the current name
    u64 name = 0;
    for (EmitRow& row : rows) {
        const std::optional<Family> f = quest_family_of(row.type);
        if (!f)
            return std::vector<Diagnostic>{{Severity::Blocking, "QUEST.EMIT.NO_RULE",
                                            "type " + detail::family_type_name(row.type) + " belongs to no Quest family, so the export has no rule for it",
                                            id_name(row.name, IdKind::Asset), std::nullopt, row.name, IdKind::Asset}};
        if (units.empty() || row.name != name) {
            of_name.clear();
            name = row.name;
        }
        auto [it, fresh] = of_name.try_emplace(*f, units.size());
        if (fresh) units.push_back(Unit{.family = *f});
        Unit& u = units[it->second];
        u.inputs.emplace_back(row.type, row.name);
        u.rows.push_back(std::move(row));
    }
    return units;
}

bool native_eligible(Family f, u64 win10) noexcept {
    switch (f) {
    case Family::F5:
    case Family::F6:
    case Family::F7:
    case Family::F8:
    case Family::F12:
    case Family::F13:
    case Family::F14:
    case Family::F4: break;
    default: return false;
    }
    if (codecs::cr_emitter_for_type(static_cast<ResourceTypeHash>(win10)) != nullptr) return false;
    // The census row is the type's identity; a namer's text for the hash never decides an export (R2-B1).
    for (const FamilyType& t : quest_family_types())
        if (t.win10 == win10) return !t.name.ends_with("CR");
    return true;
}

std::size_t apply_natives(std::vector<Unit>& units, std::span<const NativeOriginal> natives) {
    if (natives.empty()) return 0;
    std::unordered_map<AssetKey, const NativeOriginal*, AssetKeyHash> by_key;
    for (const NativeOriginal& n : natives) by_key.emplace(AssetKey{n.pc.type, n.pc.name}, &n);
    std::size_t count = 0;
    for (Unit& u : units) {
        if (u.rows.empty() || u.native) continue;
        std::vector<const NativeOriginal*> match;
        for (const EmitRow& r : u.rows) {
            const auto it = by_key.find({r.type, r.name});
            if (it == by_key.end() || !native_eligible(u.family, r.type)) break;
            const std::string hex = dist::digest_hex(dist::Digest::Sha256, r.bytes);
            std::string want;
            for (const u8 b : it->second->canonical_sha256) {
                static constexpr char kHex[] = "0123456789abcdef";
                want += kHex[b >> 4];
                want += kHex[b & 15];
            }
            if (hex != want) break;
            match.push_back(it->second);
        }
        if (match.size() != u.rows.size()) continue;
        u.rows.clear();
        for (const NativeOriginal* n : match) u.quest_rows.push_back(EmitRow{n->quest.type, n->quest.name, n->quest_bytes});
        u.native = true;
        ++count;
    }
    return count;
}

Status run_f1(const Unit& u, const TypeClassTable& classes, ConversionReport& report, const std::function<std::string(u64)>& name_of) {
    static const u64 kCosmetic[] = {win10_type("CR15NetCustomizationCR"), win10_type("CR15BodyCR")};
    const std::string subject = subject_of(u, name_of);
    for (const EmitRow& row : u.rows) {
        if (is_sidecar_type(row.type)) continue;
        if (std::ranges::find(kCosmetic, row.type) != std::end(kCosmetic)) {
            const codecs::CrEmitter* emitter = codecs::cr_emitter_for_type(static_cast<ResourceTypeHash>(row.type));
            Result<codecs::CrTable> table = emitter ? codecs::decode_cr_table(*emitter, row.bytes) : Result<codecs::CrTable>(std::vector<Diagnostic>{});
            if (!table.ok()) {
                ConversionEntry e = detail::make_entry("QS.COSMETIC.UNVERIFIED", Family::F1, subject, row, detail::family_type_name(row.type), "",
                                                       "its table did not decode, so every cosmetic in it is listed here once", true);
                if (Status s = report.add(std::move(e)); !s.ok()) return s;
                continue;
            }
            for (const codecs::ComponentRecord& r : table.value().records) {
                ConversionEntry e = detail::make_entry("QS.COSMETIC.UNVERIFIED", Family::F1, "actor " + id_name(static_cast<u64>(r.owner), IdKind::Actor), row,
                                                       detail::family_type_name(row.type), "", "carried as the PC level places it", true);
                e.actor = static_cast<u64>(r.owner);
                if (Status s = report.add(std::move(e)); !s.ok()) return s;
            }
            continue;
        }
        if (classes.of(row.type) == TypeClass::E1) {
            ConversionEntry e = detail::make_entry("QS.F1.RETYPE", Family::F1, subject, row, detail::family_type_name(row.type), "",
                                                   "the Quest engine has this component but no Quest level was seen using it", true);
            if (Status s = report.add(std::move(e)); !s.ok()) return s;
        }
    }
    return Status{};
}

Status run_carry_family(Unit& u, const EmitContext& ectx, ConversionReport& report, const CarryInputs& in, const CombatPortRegistry& ports,
                        const std::function<std::string(u64)>& name_of) {
    const std::string subject = subject_of(u, name_of);
    if (u.family == Family::F3) {
        const auto cpu = std::ranges::find_if(u.rows, [](const EmitRow& r) { return !is_sidecar_type(r.type); });
        if (cpu != u.rows.end() && in.runtime == TargetRuntime::Nevr)
            if (const CombatPortProvider* provider = ports.find(cpu->type)) {
                std::optional<Result<EmitGroup>> ported = provider->port(u.rows, ectx);
                if (ported) {
                    if (!ported->ok()) {
                        Status s(std::vector<Diagnostic>(ported->diagnostics().begin(), ported->diagnostics().end()));
                        s.add({Severity::Blocking, "QUEST.EMIT.COMBAT_PORT",
                               "the combat port '" + std::string(provider->name()) + "' refused this row; update or remove the provider", subject, std::nullopt});
                        return s;
                    }
                    ConversionEntry e = detail::make_entry("QS.F3.COMBAT_PORT", Family::F3, subject, *cpu, detail::family_type_name(cpu->type),
                                                           std::string(provider->name()), "the provider '" + std::string(provider->name()) + "' supplied it", false);
                    if (Status s = report.add(std::move(e)); !s.ok()) return s;
                    u.rows = std::move(ported->value());
                    return Status{};
                }
            }
    }
    return run_carry_steps(u.rows, ectx, report, in, subject);
}

void add_project_bank_rows(std::vector<EmitRow>& rows, std::span<const ProjectBank> banks) {
    if (perf::mutant("project-bank-silent")) return;
    const u64 bank_type = win10_type("CWWiseSoundBankResource");
    for (const ProjectBank& bank : banks) {
        if (bank.resource.empty()) continue;
        const bool listed = std::ranges::any_of(rows, [&](const EmitRow& r) { return r.type == bank_type && r.name == bank.name; });
        if (!listed) rows.push_back(EmitRow{bank_type, bank.name, std::vector<u8>(bank.resource.begin(), bank.resource.end())});
    }
}

CarryRules project_carry_rules(std::span<const ProjectBank> banks) {
    CarryRules rules;
    for (const ProjectBank& bank : banks) rules.project_banks.push_back(bank.name);
    return rules;
}

Result<u64> run_small_diff_unit(Unit& u, const EmitContext& ectx, ConversionReport& report, const ProbeStepInputs& probe_inputs,
                                const std::function<std::string(u64)>& name_of) {
    static const u64 kProbeGpu = detail::family_type_hash(small_diff_type_name(SmallDiffKind::ReflectionProbe), true);
    const auto row_subject = [&](const EmitRow& r) { return row_label(r.type, r.name, name_of); };
    const auto status_of = [](Status s) { return s.ok() ? Result<u64>(u64{0}) : Result<u64>(std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end())); };
    const auto cpu = std::ranges::find_if(u.rows, [](const EmitRow& r) { return small_diff_kind(r.type) == SmallDiffKind::ReflectionProbe; });
    const auto gpu = std::ranges::find_if(u.rows, [](const EmitRow& r) { return r.type == kProbeGpu; });
    if (cpu == u.rows.end() || gpu == u.rows.end() || perf::mutant("probe-pair-first-row")) return status_of(run_small_diff_steps(u.rows, ectx, report, subject_of(u, name_of)));

    const std::string subject = row_subject(*cpu);
    Result<u64> bytes = run_probe_step(*cpu, *gpu, report, subject, probe_inputs);
    if (!bytes.ok()) {
        // Never refuse the export: a set the transcoder cannot take ships as the PC game has it, and the entry says why.
        const Diagnostic& why = bytes.diagnostics().front();
        if (why.code == kQuestEncodeCancelled) return bytes;
        if (Status s = report.add(detail::make_entry("QS.KEEP_PC_ROW", Family::F8, subject, *cpu, detail::family_type_name(cpu->type), "", why.message, false));
            !s.ok())
            return status_of(s);
        bytes = Result<u64>(u64{0});
    }

    const std::size_t probe_at = static_cast<std::size_t>(cpu - u.rows.begin()), gpu_at = static_cast<std::size_t>(gpu - u.rows.begin());
    std::vector<std::size_t> rest_at;
    EmitGroup rest;
    for (std::size_t i = 0; i < u.rows.size(); ++i)
        if (i != probe_at && i != gpu_at) {
            rest_at.push_back(i);
            rest.push_back(std::move(u.rows[i]));
        }
    if (rest.empty()) return bytes;
    const auto rest_cpu = std::ranges::find_if(rest, [](const EmitRow& r) { return !is_sidecar_type(r.type); });
    const Status s = run_small_diff_steps(rest, ectx, report, row_subject(rest_cpu != rest.end() ? *rest_cpu : rest.front()));
    for (std::size_t k = 0; k < rest.size(); ++k) u.rows[rest_at[k]] = std::move(rest[k]);
    return s.ok() ? bytes : status_of(s);
}

}  // namespace emit

namespace {

using detail::blocking;
using emit::Unit;

bool cancelled(const QuestEmitOptions& o) { return o.progress != nullptr && o.progress->cancel.load(); }

void set_phase(const QuestEmitOptions& o, EmitPhase p) {
    if (o.progress != nullptr) o.progress->phase.store(static_cast<u8>(p));
}

Status stop(std::string code, std::string message, std::string subject) { return blocking(std::move(code), std::move(message), std::move(subject)); }
Status stop(std::string code, std::string message, detail::IdSubject subject) { return blocking(std::move(code), std::move(message), subject); }

// Plan mode writes no package bytes, yet the output holds a Package, which only a builder can make: a moved-from
// package is the empty one (a moved-from vector is empty).
Result<Package> empty_package() {
    BuilderState b;
    const u8 byte = 0;
    b.add(ResourceTypeHash{1}, ResourceNameHash{1}, SpecId{}, std::span<const u8>(&byte, 1));
    Result<Package> sealed = seal_package(b);
    if (!sealed.ok()) return sealed;
    Package moved = std::move(sealed.value());
    (void)moved;
    return std::move(sealed.value());
}

template <class F>
Status for_family(std::vector<Unit>& units, std::initializer_list<Family> families, F&& f) {
    for (Unit& u : units) {
        if (u.native || u.reference || u.rows.empty() || std::ranges::find(families, u.family) == families.end()) continue;
        if (Status s = f(u); !s.ok()) return s;
    }
    return Status{};
}

struct Emitter {
    const QuestEmitInput&     in;
    const QuestExportContext& ctx;
    const QuestEmitOptions&   opt;
    ConversionReport&         report;
    EmitContext               ectx;

    std::vector<Unit>              units;
    CarryPlan                      carry;
    std::vector<CarryItem>         outside;   // carry items not in the package that write nothing
    std::vector<DynamicPlacement>  placements;
    std::vector<MaterialDecision>  decisions;
    std::vector<BudgetTexture>     budget_textures;
    u64                            probe_bytes{};   // the probe sets' Quest bytes: written (Full) or estimated (Plan)
    std::map<AssetKey, SpecId>     layouts;
    AssetKey                       level_row{};
    std::unique_ptr<ParkedRows>    parked;   // a Full export with a spill folder: encoded textures until the seal
    emit::TextureUses              uses;
    std::unordered_set<u64>        undrawn;   // materials the level's models list and no mesh of the level uses
    std::unordered_map<u64, LightMapFacing> facing;   // by light map
    std::unordered_map<u64, std::unordered_set<u64>> shadersets_of;   // by material: the Quest shadersets that draw it
    std::vector<AssetKey>          stock_textures;   // Quest's own textures this level loads
    emit::LedgerFacts              ledger_facts;
    emit::PictureCopies            copies;           // the map's own copies of large Quest textures, which the budget may make smaller
    std::set<u64>                  stock_shadersets; // Quest's own shaders its rows draw with
    ShippedTextures                shipped;
    LevelDemand                    demand;
    LevelCost                      cost;

    Status check_cancel() const {
        if (!cancelled(opt)) return Status{};
        return stop(std::string(kEmitCancelled), "the Quest export was cancelled; the PC export is unaffected", in.level_name);
    }

    Status read_package() {
        std::vector<EmitRow> rows;
        const std::span<const u8> bytes = in.pc.bytes();
        std::size_t at = 0;
        for (const IndexEntry& e : in.pc.index()) {
            if (at + e.bytes > bytes.size()) return stop("QUEST.EMIT.REPORT.DEFECT", "the PC package's index runs past its bytes", in.level_name);
            rows.push_back(EmitRow{static_cast<u64>(e.type), static_cast<u64>(e.name), std::vector<u8>(bytes.begin() + at, bytes.begin() + at + e.bytes)});
            layouts[{static_cast<u64>(e.type), static_cast<u64>(e.name)}] = e.layout;
            at += e.bytes;
        }
        emit::add_project_bank_rows(rows, in.project_banks);
        for (const MapRow& m : in.map_rows) {
            const bool listed = std::ranges::any_of(rows, [&](const EmitRow& r) { return r.type == m.type && r.name == m.name; });
            if (!listed) rows.push_back(EmitRow{m.type, m.name, std::vector<u8>(m.bytes.begin(), m.bytes.end())});
        }
        const u64 level_type = emit::win10_type("CGameLevelResource");
        level_row = {level_type, static_cast<u64>(rad_hash(in.level_name))};
        for (const EmitRow& r : rows)
            if (r.type == level_type) level_row = {r.type, r.name};
        Result<std::vector<Unit>> grouped = emit::group_rows(std::move(rows));
        if (!grouped.ok()) return Status(std::vector<Diagnostic>(grouped.diagnostics().begin(), grouped.diagnostics().end()));
        units = std::move(grouped.value());
        return Status{};
    }

    Status run_carry() {
        std::vector<AssetKey> needed = needed_assets(in.load_list, in.chain);
        for (const AssetKey& k : emit::replacement_keys(units, in.plan)) needed.push_back(k);
        std::ranges::sort(needed);
        needed.erase(std::unique(needed.begin(), needed.end()), needed.end());
        Result<CarryPlan> plan = plan_carry(*ctx.pc_graph, ctx.presence(), needed, emit::project_carry_rules(in.project_banks));
        if (!plan.ok()) return Status(std::vector<Diagnostic>(plan.diagnostics().begin(), plan.diagnostics().end()));
        carry = std::move(plan.value());

        std::set<AssetKey> in_package;
        for (const Unit& u : units) in_package.insert(u.inputs.begin(), u.inputs.end());
        CarryPlan reported;
        for (const CarryItem& item : carry.items)
            if (!in_package.contains(item.key)) reported.items.push_back(item);   // authored wins: the carry skips the key
        Result<emit::CarriedRows> carried = emit::read_carry(reported.items, *ctx.pc, in.name_of);
        if (!carried.ok()) return Status(std::vector<Diagnostic>(carried.diagnostics().begin(), carried.diagnostics().end()));
        reported.items = std::move(carried.value().reported);
        for (const CarryItem& item : reported.items)
            if (item.outcome == CarryOutcome::Reference || item.outcome == CarryOutcome::Dropped) outside.push_back(item);
        // The texture step gives each texture its one line, once it is known whether the Quest map uses it.
        std::erase_if(reported.items, [](const CarryItem& item) { return item.rule == "QS.F7.ASTC"; });
        if (Status s = report_carry(reported, report); !s.ok()) return s;
        for (ConversionEntry& e : carried.value().unreadable)
            if (Status s = report.add(std::move(e)); !s.ok()) return s;

        outside.insert(outside.end(), carried.value().left_out.begin(), carried.value().left_out.end());
        for (Unit& u : carried.value().units) units.push_back(std::move(u));
        return Status{};
    }

    // A texture streams its top levels from RawTexturePackfile rows. A map never holds an unchanged one and the asset
    // graph never walks texture pixels, so each level a converting texture names comes from the PC stock as a carry
    // item of its own; the texture step then folds it into its texture like a package level.
    // PC stock texture levels a Full export carries: their rows stay empty until their texture converts, so the
    // level's stock textures (gigabytes for a large level) are never all held at once.
    std::set<u64> stock_levels;
    std::mutex    stock_read_lock;   // the texture workers share ctx.pc

    Result<std::vector<u8>> read_stock_level(u64 level) {
        if (!stock_levels.contains(level)) return std::vector<u8>{};
        const std::lock_guard<std::mutex> lock(stock_read_lock);
        return ctx.pc->read(emit::win10_type("RawTexturePackfile"), copies.original(level));
    }

    Status carry_streamed_levels() {
        const u64 texture = emit::win10_type("cgtextureresource");
        const u64 packfile = emit::win10_type("RawTexturePackfile");
        std::set<AssetKey> present;
        for (const Unit& u : units) present.insert(u.inputs.begin(), u.inputs.end());
        std::set<u64> wanted;
        for (const Unit& u : units) {
            if (u.family != Family::F7 || u.native) continue;
            for (const EmitRow& r : u.rows) {
                if (r.type != texture) continue;
                for (const u64 level : emit::streamed_levels_of(r.bytes))
                    if (!present.contains({packfile, level})) wanted.insert(level);
            }
        }
        for (const u64 level : wanted) {
            const u64 original = copies.original(level);
            if (!ctx.pc->has(packfile, original)) continue;   // the texture step reports the missing level by name
            std::vector<u8> bytes;
            if (opt.mode == EmitMode::Full) {
                stock_levels.insert(level);
            } else {
                Result<std::vector<u8>> read = ctx.pc->read(packfile, original);
                if (!read.ok()) return stop(std::string(kStockLevelUnreadable.code), std::string(kStockLevelUnreadable.message), "RawTexturePackfile " + id_name(level, IdKind::Texture));
                bytes = std::move(read.value());
            }
            Unit u{.family = Family::F7, .carried = true};
            u.rows.push_back(EmitRow{packfile, level, std::move(bytes)});
            u.inputs.push_back({packfile, level});
            units.push_back(std::move(u));
            if (level != original) {
                ledger_facts.copies.insert({packfile, level});
                continue;
            }
            carry.items.push_back({{packfile, level}, Family::F7, CarryOutcome::Converted, "QS.F7.ASTC"});
            ++carry.counts[static_cast<std::size_t>(CarryOutcome::Converted)];
        }
        std::ranges::sort(carry.items, {}, &CarryItem::key);
        return Status{};
    }

    Status run_materials() {
        if (ctx.materials == nullptr || ctx.layouts == nullptr)
            return stop("QUEST.EMIT.CONTEXT", "the Quest material capability is not loaded; reload the Quest data and export again", in.level_name);
        MaterialDraws draws;
        if (Status s = emit::visit_draw_rows(units, ctx.pc.get(), [&](const DrawRow& r) -> std::optional<emit::DrawSwitch> {
                for (const auto& elements : r.draws) draws[r.material].push_back({r.owner, r.index, elements, r.row});
                if (r.draws.empty()) undrawn.insert(r.material);
                return std::nullopt;
            });
            !s.ok())
            return s;
        std::erase_if(undrawn, [&](u64 material) { return draws.contains(material); });
        static const std::vector<codecs::DrawVertexLayout> kNone;
        const u64 shaderset_type = emit::win10_type("CGShaderSetResource");
        MaterialStepInputs msi;
        msi.capability = ctx.materials.get();
        msi.layouts = ctx.layouts.get();
        std::map<std::pair<u64, u32>, Result<std::vector<codecs::VertexInputElement>>> signatures;
        msi.vs_inputs = [&, shaderset_type](const codecs::ShadersetRowKey& row) {
            const auto at = signatures.find({row.shaderset, row.element});
            if (at != signatures.end()) return at->second;
            Result<std::vector<u8>> bytes = ctx.pc->read(shaderset_type, row.shaderset);
            return signatures.emplace(std::pair{row.shaderset, row.element},
                                      bytes.ok() ? codecs::vs_input_signature(bytes.value(), row.element)
                                                 : Result<std::vector<codecs::VertexInputElement>>(std::vector<Diagnostic>(bytes.diagnostics().begin(), bytes.diagnostics().end())))
                .first->second;
        };
        msi.draws_of = [&draws](u64 material) -> std::span<const codecs::DrawVertexLayout> {
            const auto it = draws.find(material);
            return it == draws.end() ? std::span<const codecs::DrawVertexLayout>(kNone) : std::span<const codecs::DrawVertexLayout>(it->second);
        };
        std::map<std::pair<u64, u32>, std::vector<TextureBinding>> row_textures;
        std::unordered_map<u64, std::vector<std::vector<ShaderInput>>> set_inputs;
        const auto inputs_of = [&, shaderset_type](const codecs::ShadersetRowKey& row) -> std::span<const ShaderInput> {
            const auto [inputs, unread] = set_inputs.try_emplace(row.shaderset);
            if (unread)
                if (Result<std::vector<u8>> bytes = ctx.pc->read(shaderset_type, row.shaderset); bytes.ok())
                    if (auto decoded = decode_shaderset_inputs(bytes.value()); decoded.ok()) inputs->second = std::move(decoded.value());
            return row.element < inputs->second.size() ? std::span<const ShaderInput>(inputs->second[row.element]) : std::span<const ShaderInput>{};
        };
        msi.row_textures = [&, inputs_of](const codecs::ShadersetRowKey& row) -> std::span<const TextureBinding> {
            const auto [at, fresh] = row_textures.try_emplace({row.shaderset, row.element});
            if (fresh)
                for (const ShaderInput& i : inputs_of(row))
                    if (i.engineresource == 0 && i.textureassetid != 0 && i.textureassetid != ~0ull) at->second.emplace_back(i.inputname, i.textureassetid);
            return at->second;
        };
        msi.reads_picture = [inputs_of](const codecs::ShadersetRowKey& row, u64 input) {
            const std::span<const ShaderInput> inputs = inputs_of(row);
            return inputs.empty() || std::ranges::find(inputs, input, &ShaderInput::inputname) != inputs.end();
        };
        std::unordered_map<u64, bool> one_colour;
        msi.one_colour = [&](u64 texture) {
            const auto [at, fresh] = one_colour.try_emplace(texture, false);
            if (!fresh) return at->second;
            const Result<std::vector<u8>> header = ctx.pc->read(emit::win10_type("cgtextureresource"), texture);
            const Result<std::vector<u8>> pixels = ctx.pc->read(detail::family_type_hash("cgtextureresource", true), texture);
            return at->second = header.ok() && pixels.ok() && emit::one_colour_picture(header.value(), pixels.value());
        };
        std::unordered_map<u64, std::optional<std::array<f32, 3>>> mean_colours;
        msi.mean_colour = [&](u64 texture) {
            const auto [at, fresh] = mean_colours.try_emplace(texture);
            if (!fresh) return at->second;
            const Result<std::vector<u8>> header = ctx.pc->read(emit::win10_type("cgtextureresource"), texture);
            const Result<std::vector<u8>> pixels = ctx.pc->read(detail::family_type_hash("cgtextureresource", true), texture);
            if (header.ok() && pixels.ok()) at->second = emit::mean_colour(header.value(), pixels.value());
            return at->second;
        };
        if (in.family_level && ctx.stock_material_draws && !perf::mutant("quest-family-own-draws")) {
            const auto stock = in.family_levels.empty() ? ctx.stock_material_draws
                : std::make_shared<const MaterialDraws>(family_draws(*ctx.pc, *ctx.stock_material_draws, ctx.pc_shader_sites, in.family_levels));
            msi.level_draws_of = msi.draws_of;
            msi.draws_of = [own = msi.draws_of, stock](u64 material) -> std::span<const codecs::DrawVertexLayout> {
                const auto shared = stock->find(material);
                return shared != stock->end() ? std::span<const codecs::DrawVertexLayout>(shared->second) : own(material);
            };
        }
        struct ElementReads {
            bool lightmaps{}, instances{};
        };
        std::map<std::pair<u64, Platform>, std::vector<ElementReads>> element_reads;
        const auto reads_of = [&, shaderset_type](const codecs::ShadersetRowKey& row, Platform platform) -> std::optional<ElementReads> {
            const auto [at, fresh] = element_reads.try_emplace({row.shaderset, platform});
            if (fresh) {
                const RowSource& source = platform == Platform::Win10 ? *ctx.pc : *ctx.quest;
                const u64        type = platform == Platform::Win10 ? shaderset_type : emit::android_type(shaderset_type).value_or(0);
                if (source.has(type, row.shaderset))
                    if (Result<std::vector<u8>> bytes = source.read(type, row.shaderset); bytes.ok())
                        if (const auto inputs = decode_shaderset_inputs(bytes.value()); inputs.ok())
                            for (const std::vector<ShaderInput>& element : inputs.value())
                                at->second.push_back({reads_input(element, "k_ambient_lightmaps"), reads_instance_buffers(element)});
            }
            return row.element < at->second.size() ? std::optional(at->second[row.element]) : std::nullopt;
        };
        msi.baked_light = [&reads_of](const codecs::ShadersetRowKey& row, Platform platform) {
            const std::optional<ElementReads> reads = reads_of(row, platform);
            return reads && reads->lightmaps;
        };
        msi.instanced = [&reads_of](const codecs::ShadersetRowKey& row, Platform platform) {
            const std::optional<ElementReads> reads = reads_of(row, platform);
            return reads ? std::optional(reads->instances) : std::nullopt;
        };
        if (ctx.quest_rows) {
            msi.site_of = [this](u64 shaderset) {
                if (const std::optional<DrawSite> site = ctx.quest_rows->site_of(shaderset)) return *site;
                const auto pc = ctx.pc_shader_sites.find(shaderset);
                return pc == ctx.pc_shader_sites.end() ? DrawSite::Model : pc->second;
            };
            msi.quest_elements = [this](const codecs::ShadersetRowKey& row) { return ctx.quest_rows->elements_of(row); };
        }
        std::map<std::pair<u64, u32>, std::vector<u64>> pictures;
        msi.quest_pictures = [&, shaderset_type](const codecs::ShadersetRowKey& row) -> std::span<const u64> {
            const auto [at, fresh] = pictures.try_emplace({row.shaderset, row.element});
            if (!fresh) return at->second;
            const Result<std::vector<u8>> bytes = ctx.quest->read(emit::android_type(shaderset_type).value_or(0), row.shaderset);
            if (!bytes.ok()) return at->second;
            if (const auto inputs = decode_shaderset_inputs(bytes.value()); inputs.ok() && row.element < inputs.value().size())
                for (const ShaderInput& i : inputs.value()[row.element])
                    if (i.engineresource == 0) at->second.push_back(i.inputname);
            return at->second;
        };
        msi.decisions = &decisions;
        msi.script_objects = in.script_objects;
        if (Status s = for_family(units, {Family::F6}, [&](Unit& u) {
                const std::size_t given = u.rows.size();
                Status made = run_material_steps(u.rows, ectx, report, msi, emit::subject_of(u, in.name_of));
                if (u.rows.size() > given) u.cause = "STANDIN";
                return made;
            });
            !s.ok())
            return s;
        for (const MaterialDecision& d : decisions) {
            std::unordered_set<u64>& sets = shadersets_of[d.material];
            if (d.outcome != MaterialOutcome::Same) {
                sets.insert(d.target.shaderset);
                for (const auto& [pc, quest] : d.rows) sets.insert(quest.shaderset);
            } else {
                for (const codecs::DrawVertexLayout& draw : msi.draws_of(d.material))
                    if (ctx.materials->has_shaderset(draw.row.shaderset)) sets.insert(draw.row.shaderset);
            }
        }
        return switch_draw_rows(msi);
    }

    // Copies of materials Quest has too.
    std::pair<u64, std::optional<codecs::MeshListReader>> tint_list;   // the last one read
    std::map<std::pair<u64, u32>, bool>                   tints;       // by PC shader row: does the vertex colour tint its glow?

    struct PlaceCopies {
        std::map<u64, MaterialDecision>                      made;      // by the copy's name
        std::array<std::map<std::pair<u64, u64>, u64>, 2>    name_of;   // [drawn in a scene]: by the scene or model, and the material
        std::map<std::pair<u64, u32>, std::pair<DrawSite, u64>> tinted; // a mesh list's row whose meshes tint the glow
        const MaterialDecision* of(const DrawRow& r) const {
            if (const auto at = tinted.find({r.owner, r.index}); at != tinted.end() && r.site == at->second.first) return &made.at(at->second.second);
            const auto& names = name_of[r.site == DrawSite::Scene];
            const auto  at = names.find({r.owner, r.material});
            return at == names.end() ? nullptr : &made.at(at->second);
        }
    };

    // A material Quest has too keeps its Quest bytes, which lack the pictures and values another material's shader reads.
    // So where the map draws it in a way Quest has no shader for, the model or scene gets a copy written for that shader.
    std::vector<u8> pc_row(u64 type, u64 name) const {
        for (const Unit& u : units)
            for (const EmitRow& r : u.rows)
                if (r.type == type && r.name == name && !r.bytes.empty()) return r.bytes;
        Result<std::vector<u8>> stock = ctx.pc->read(type, name);
        return stock.ok() ? std::move(stock.value()) : std::vector<u8>{};
    }

    const codecs::MeshListReader* mesh_list(u64 name) {
        if (tint_list.first != name) {
            tint_list = {name, codecs::MeshListReader{}};
            std::string error;
            if (!tint_list.second->decode(pc_row(emit::win10_type("CGMeshListResource"), name), pc_row(detail::family_type_hash("CGMeshListResource", true), name), error))
                tint_list.second.reset();
        }
        return tint_list.second ? &*tint_list.second : nullptr;
    }

    bool colour_tints_glow(const codecs::ShadersetRowKey& row) {
        const auto [at, fresh] = tints.try_emplace({row.shaderset, row.element}, false);
        if (fresh) {
            const codecs::ColourUse use = codecs::row_colour_use(pc_row(emit::win10_type("CGShaderSetResource"), row.shaderset), row.element);
            at->second = use == codecs::ColourUse::Emissive || use == codecs::ColourUse::Both;
        }
        return at->second;
    }

    // The vertex colour these draws of level mesh lists tint their glow with, by area; white where the shader reads none.
    std::array<f32, 3> glow_tint(std::span<const DrawRow> rows) {
        std::array<double, 3> sum{};
        double                area = 0;
        for (const DrawRow& r : rows) {
            const codecs::MeshListReader* read = colour_tints_glow(r.row) ? mesh_list(r.owner) : nullptr;
            if (read == nullptr) continue;
            const codecs::MeshListReader& list = *read;
            for (u32 m = 0; m < list.resource().meshes.size(); ++m) {
                const auto draws = std::span(list.resource().draws).subspan(list.resource().meshes[m].draw_first, list.resource().meshes[m].draw_count);
                if (std::ranges::none_of(draws, [&](const codecs::MeshListDraw& d) { return d.shaderset_index == r.index; })) continue;
                const std::vector<u32>   colours = list.colours(m, 0), indices = list.indices(m);
                const std::vector<float> at = list.positions(m);
                const u32                base = std::ranges::min(draws, {}, &codecs::MeshListDraw::first_index).first_index;
                for (const codecs::MeshListDraw& d : draws) {
                    if (d.shaderset_index != r.index) continue;
                    for (std::size_t i = d.first_index - base; i + 2 < std::min<std::size_t>(d.first_index - base + d.index_count, indices.size()); i += 3) {
                        const auto corner = [&](std::size_t k) { return Vec3{at[indices[i + k] * std::size_t{3}], at[indices[i + k] * std::size_t{3} + 1], at[indices[i + k] * std::size_t{3} + 2]}; };
                        const Vec3   a = corner(0), b = corner(1), c = corner(2);
                        const Vec3   u{b.x - a.x, b.y - a.y, b.z - a.z}, v{c.x - a.x, c.y - a.y, c.z - a.z};
                        const double size = std::hypot(double(u.y) * v.z - double(u.z) * v.y, double(u.z) * v.x - double(u.x) * v.z, double(u.x) * v.y - double(u.y) * v.x);
                        const u32    colour = indices[i] < colours.size() ? colours[indices[i]] : 0xFFFFFFFFu;
                        // the PC vertex shader raises it to 2.2
                        for (std::size_t k = 0; k < 3; ++k) sum[k] += size * std::pow((colour >> (8 * k) & 255u) / 255.0, 2.2);
                        area += size;
                    }
                }
            }
        }
        if (area == 0) return {1, 1, 1};
        return {static_cast<f32>(sum[0] / area), static_cast<f32>(sum[1] / area), static_cast<f32>(sum[2] / area)};
    }

    Result<PlaceCopies> copy_misplaced_materials(const MaterialStepInputs& msi, const std::function<std::optional<QuestRowPick>(const DrawRow&)>& quest_pick) {
        if (in.uploaded) return PlaceCopies{};
        const u64 material_type = emit::win10_type("CGMaterialResource"), model = emit::win10_type("CGInstancedModelResource"), scene = emit::win10_type("CGSceneResource");
        const auto failed = [](const auto& s) { return std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end()); };
        std::set<u64> written;
        for (const Unit& u : units)
            if (!u.native && !u.reference)
                for (const EmitRow& r : u.rows)
                    if (r.type == model || r.type == scene) written.insert(r.name);

        using Use = std::pair<u64, bool>;   // a material, and whether a scene draws it
        std::map<Use, std::vector<DrawRow>> rows;
        std::map<Use, std::set<u64>>        owners;   // the ones that draw it with a borrowed shader
        const Status seen = emit::visit_draw_rows(units, ctx.pc.get(), [&](const DrawRow& r) -> std::optional<emit::DrawSwitch> {
            const std::optional<QuestRowPick> pick = quest_pick(r);
            if (!pick || r.draws.empty() || !written.contains(r.owner)) return std::nullopt;
            const Use use{r.material, r.site == DrawSite::Scene};
            rows[use].push_back(r);
            if (pick->borrowed_from != 0) owners[use].insert(r.owner);
            return std::nullopt;
        });
        if (!seen.ok()) return failed(seen);

        PlaceCopies out;
        for (const auto& [use, drawn_by] : owners) {
            const auto& [material, in_scene] = use;
            const Result<std::vector<u8>> pc = ctx.pc->read(material_type, material);
            if (!pc.ok()) continue;
            std::vector<codecs::DrawVertexLayout> draws;
            std::vector<DrawRow>                  placed;
            for (const DrawRow& r : rows.at(use))
                if (drawn_by.contains(r.owner)) {
                    for (const auto& elements : r.draws) draws.push_back({r.owner, r.index, elements, r.row});
                    placed.push_back(r);
                }
            Result<MaterialDecision> d = decide_place_copy(material, pc.value(), draws, msi);
            if (!d.ok()) return failed(d);
            d.value().glow_tint = glow_tint(placed);
            Result<std::vector<u8>> bytes = quest_material_bytes(pc.value(), d.value(), msi);
            if (!bytes.ok()) return failed(bytes);
            const Status told = report.add(detail::make_entry("QS.MAT.NEAREST", Family::F6, emit::row_label(material_type, material, in.name_of),
                                                              EmitRow{material_type, material, {}}, id_name(material, IdKind::Material),
                                                              id_name(d.value().template_material, IdKind::Material), pictures_text(d.value()), false));
            if (!told.ok()) return failed(told);
            // Named by its content, so two maps on one headset never give one name to different copies.
            const u64 name = static_cast<u64>(rad_hash("quest_place_copy_" + dist::digest_hex(dist::Digest::Sha256, bytes.value())));
            for (const u64 owner : drawn_by) out.name_of[in_scene][{owner, material}] = name;
            for (const auto& [from, to] : d.value().rows) shadersets_of[name].insert(to.shaderset);
            d.value().material = name;
            if (const auto [same, fresh] = out.made.try_emplace(name, d.value()); !fresh) {
                std::ranges::copy(d.value().rows, std::back_inserter(same->second.rows));
                continue;
            }
            Unit unit{.family = Family::F6, .cause = "STANDIN"};
            unit.rows.push_back(EmitRow{material_type, name, std::move(bytes.value())});
            units.push_back(std::move(unit));
        }
        return out;
    }

    // A material Quest lacks is written once, and other surfaces draw it in its own colour. The scenes whose meshes tint
    // its glow get copies in that tint.
    Status copy_tinted_glows(const MaterialStepInputs& msi, const std::function<const MaterialDecision*(const DrawRow&)>& decision_of, PlaceCopies& out) {
        constexpr f32 kSeen = .9f;   // a glow a tenth darker or more
        const u64     material_type = emit::win10_type("CGMaterialResource");
        std::vector<DrawRow> rows;
        if (Status s = emit::visit_draw_rows(units, ctx.pc.get(), [&](const DrawRow& r) -> std::optional<emit::DrawSwitch> {
                if (drawn_by_mesh_list(msi, r.row) && !r.draws.empty() && out.of(r) == nullptr && colour_tints_glow(r.row)) rows.push_back(r);
                return std::nullopt;
            });
            !s.ok())
            return s;
        for (const DrawRow& r : rows) {
            const MaterialDecision* shared = decision_of(r);
            if (shared == nullptr) continue;
            const std::array<f32, 3> tint = glow_tint({&r, 1});
            if (std::ranges::min(tint) > kSeen) continue;
            const std::vector<u8> pc = pc_row(material_type, r.material);
            if (pc.empty()) continue;
            MaterialDecision copy = *shared;
            copy.glow_tint = tint;
            Result<std::vector<u8>>       bytes = quest_material_bytes(pc, copy, msi);
            const Result<std::vector<u8>> plain = quest_material_bytes(pc, *shared, msi);
            for (const auto* made : {&std::as_const(bytes), &plain})
                if (!made->ok()) return Status(std::vector<Diagnostic>(made->diagnostics().begin(), made->diagnostics().end()));
            if (bytes.value() == plain.value()) continue;   // its stand-in has no glow colour to change
            const u64 name = static_cast<u64>(rad_hash("quest_place_copy_" + dist::digest_hex(dist::Digest::Sha256, bytes.value())));
            out.tinted[{r.owner, r.index}] = {r.site, name};
            shadersets_of[name].insert(copy.target.shaderset);
            for (const auto& [from, to] : copy.rows) shadersets_of[name].insert(to.shaderset);
            copy.material = name;
            if (const auto [same, fresh] = out.made.try_emplace(name, copy); !fresh) {
                std::ranges::copy(copy.rows, std::back_inserter(same->second.rows));
                continue;
            }
            Unit unit{.family = Family::F6, .cause = "STANDIN"};
            unit.rows.push_back(EmitRow{material_type, name, std::move(bytes.value())});
            units.push_back(std::move(unit));
        }
        tint_list = {};
        return Status{};
    }

    // Every row that names a shader Quest lacks draws with a Quest one. A material Quest has too keeps its Quest bytes,
    // so it takes a row the stock Quest levels draw it with, or a copy takes its place.
    Status switch_draw_rows(const MaterialStepInputs& msi) {
        std::unordered_map<u64, const MaterialDecision*> converted;
        for (const MaterialDecision& d : decisions)
            if (d.outcome != MaterialOutcome::Same) converted.emplace(d.material, &d);
        const u64 material_type = emit::win10_type("CGMaterialResource");
        std::map<u64, u64> borrowed;   // a Quest material, and the one whose shader it draws with
        const auto quest_pick = [&](const DrawRow& r) -> std::optional<QuestRowPick> {
            if (converted.contains(r.material)) return std::nullopt;
            if (ctx.materials->has_shaderset(r.row.shaderset)) return QuestRowPick{r.row};
            const std::vector<DrawRow>* quest = ctx.quest_rows ? ctx.quest_rows->of(r.material) : nullptr;
            const Result<std::vector<u8>> pc = ctx.pc->read(material_type, r.material);
            std::optional<QuestRowPick> pick;
            if (pc.ok()) pick = quest_row_for(r, quest != nullptr ? std::span<const DrawRow>(*quest) : std::span<const DrawRow>{}, pc.value(), msi);
            if (!pick && ctx.materials->fallback() != nullptr) pick = QuestRowPick{ctx.materials->fallback()->row, ctx.materials->fallback()->material};
            return pick;
        };
        Result<PlaceCopies> made = copy_misplaced_materials(msi, quest_pick);
        if (!made.ok()) return Status(std::vector<Diagnostic>(made.diagnostics().begin(), made.diagnostics().end()));
        PlaceCopies& place_copies = made.value();
        const auto decision_of = [&](const DrawRow& r) -> const MaterialDecision* {
            if (const MaterialDecision* copy = place_copies.of(r)) return copy;
            const auto d = converted.find(r.material);
            if (d == converted.end()) return nullptr;
            const auto scene = drawn_by_mesh_list(msi, r.row) ? converted.find(d->second->scene_copy) : converted.end();
            return scene == converted.end() ? d->second : scene->second;
        };
        if (!in.uploaded)
            if (Status s = copy_tinted_glows(msi, decision_of, place_copies); !s.ok()) return s;
        const auto quest_row = [&](const DrawRow& r, const MaterialDecision* d) -> codecs::ShadersetRowKey {
            if (d != nullptr) {
                auto at = std::ranges::find(d->rows, r.row, [](const auto& move) { return move.first; });
                if (at == d->rows.end() && msi.site_of)   // a row no mesh draws
                    at = std::ranges::find_if(d->rows, [&](const auto& move) {
                        return msi.site_of(move.first.shaderset) == r.site && msi.instanced(move.first, Platform::Win10) == msi.instanced(r.row, Platform::Win10);
                    });
                return at == d->rows.end() ? d->target : at->second;
            }
            const std::optional<QuestRowPick> pick = quest_pick(r);
            if (!pick) return r.row;
            if (pick->borrowed_from != 0) borrowed.try_emplace(r.material, pick->borrowed_from);
            return pick->row;
        };
        if (Status s = emit::visit_draw_rows(units, ctx.pc.get(), [&](const DrawRow& r) -> std::optional<emit::DrawSwitch> {
                const MaterialDecision*       d = decision_of(r);
                const codecs::ShadersetRowKey next = quest_row(r, d);
                stock_shadersets.insert(next.shaderset);
                const u64                     copy = d != nullptr && d->material != r.material ? d->material : 0;
                shadersets_of[copy != 0 ? copy : r.material].insert(next.shaderset);
                return next == r.row && copy == 0 ? std::nullopt : std::optional(emit::DrawSwitch{next, copy});
            });
            !s.ok())
            return s;
        if (ctx.quest_rows)   // the Quest game's own models draw its own materials
            for (const CarryItem& item : outside)
                if (item.key.first == material_type && item.outcome == CarryOutcome::Reference)
                    if (const std::vector<DrawRow>* stock = ctx.quest_rows->of(item.key.second))
                        for (const DrawRow& r : *stock) shadersets_of[item.key.second].insert(r.row.shaderset);
        if (Status s = emit::switch_model_materials(units, place_copies.name_of[false]); !s.ok()) return s;
        for (const auto& [material, from] : borrowed)
            if (Status s = report.add(detail::make_entry("QS.MAT.NEAREST", Family::F6, emit::row_label(material_type, material, in.name_of), EmitRow{material_type, material, {}},
                                                         id_name(material, IdKind::Material), id_name(from, IdKind::Material),
                                                         in.uploaded ? "lost: its exact colours; an online map brings no copy of a game material"
                                                                     : "lost: its exact colours; the Quest game has this material, but no shader for this use of it",
                                                         false));
                !s.ok())
                return s;
        return Status{};
    }

    // Read before conversion: a level the texture step or the budget leaves out is accounted to its texture.
    void claim_streamed_levels() {
        const u64 texture = emit::win10_type("cgtextureresource");
        const u64 packfile = emit::win10_type("RawTexturePackfile");
        std::unordered_map<u64, AssetKey> owner;
        for (const Unit& u : units)
            for (const EmitRow& r : u.rows) {
                if (r.type != texture) continue;
                for (const u64 level : emit::streamed_levels_of(r.bytes)) owner.try_emplace(level, AssetKey{r.type, r.name});
            }
        for (Unit& u : units)
            if (u.family == Family::F7 && !u.inputs.empty() && u.inputs.front().first == packfile)
                if (const auto it = owner.find(u.inputs.front().second); it != owner.end()) u.folded_into = it->second;
    }

    // A native texture ships its Quest original untouched; it still counts toward the budget, which never steps it.
    void count_native_textures() {
        const std::optional<u64> android = emit::android_type(emit::win10_type("cgtextureresource"));
        if (!android) return;
        for (const Unit& u : units) {
            if (u.family != Family::F7 || !u.native) continue;
            for (const EmitRow& r : u.quest_rows) {
                const AssetKey key{emit::win10_type("cgtextureresource"), r.name};
                if (r.type != *android || ctx.budget.parent_assets.contains(key)) continue;
                std::optional<BudgetTexture> b = budget_texture_from_header(r.bytes);
                if (!b) continue;
                b->key = key;
                b->name = emit::subject_of(u, in.name_of);
                b->user_sized = true;
                budget_textures.push_back(std::move(*b));
            }
        }
    }

    // Quest's own textures the level loads are in memory beside the ones it brings, so the budget counts them too, except
    // those the parent level holds anyway.
    void count_stock_textures() {
        const u64 texture = emit::win10_type("cgtextureresource");
        const std::optional<u64> android = emit::android_type(texture);
        if (!android || ctx.quest == nullptr) return;
        for (const AssetKey& k : stock_textures) {
            if (ctx.budget.parent_assets.contains(k)) continue;
            const Result<std::vector<u8>> header = ctx.quest->read(*android, k.second);
            std::optional<BudgetTexture>  b = header.ok() ? budget_texture_from_header(header.value()) : std::nullopt;
            if (!b) continue;
            b->key = k;
            b->name = id_name(k.second, IdKind::Texture);
            b->user_sized = true;
            budget_textures.push_back(std::move(*b));
        }
    }

    // The Quest game's own files are shared with its levels, so the budget can't make them smaller. Where only joined meshes
    // draw a material with large pictures, they draw a copy of it instead, and the map holds its pictures at a size that fits.
    Status copy_large_pictures() {
        if (ctx.quest == nullptr || ctx.pc == nullptr || in.uploaded || in.plan.budget.mode != BudgetMode::Fit) return Status{};
        std::unordered_set<u64> elsewhere = in.shipped_names != nullptr ? *in.shipped_names : std::unordered_set<u64>{};
        for (const LevelDemand& level : in.later_levels) elsewhere.insert(level.shared_names.begin(), level.shared_names.end());
        Result<emit::PictureCopies> made = emit::copy_large_pictures(units, outside, *ctx.pc, *ctx.quest, ctx.budget.parent_assets, shadersets_of, elsewhere);
        if (!made.ok()) return Status(std::vector<Diagnostic>(made.diagnostics().begin(), made.diagnostics().end()));
        copies = std::move(made.value());
        ledger_facts.copies.insert(copies.converted.begin(), copies.converted.end());
        return Status{};
    }

    // Remembers every row as the PC has it, so the ledger can tell a rewritten row from a kept one. Textures are always encoded anew.
    void remember_pc_rows() {
        static const u64 texture = emit::win10_type("cgtextureresource"), texture_gpu = detail::family_type_hash("cgtextureresource", true),
                         packfile = emit::win10_type("RawTexturePackfile");
        const auto encoded = [](u64 type) { return type == texture || type == texture_gpu || type == packfile; };
        const auto hash_of = [](const std::vector<u8>& bytes) {
            return std::hash<std::string_view>{}({reinterpret_cast<const char*>(bytes.data()), bytes.size()});
        };
        std::map<AssetKey, std::size_t> before;
        for (const Unit& u : units)
            for (const EmitRow& r : u.rows)
                if (!encoded(r.type)) before.emplace(AssetKey{r.type, r.name}, hash_of(r.bytes));
        ledger_facts.rewritten = [=, before = std::move(before)](const EmitRow& r) {
            if (encoded(r.type)) return true;
            const auto was = before.find({r.type, r.name});
            return was != before.end() && was->second != hash_of(r.bytes);
        };
    }

    // Leaves out every texture only the PC map shows, with the streamed levels the package holds for it.
    Status leave_out_unused_textures() {
        const u64 texture = emit::win10_type("cgtextureresource"), packfile = emit::win10_type("RawTexturePackfile");
        if (ctx.quest == nullptr || ctx.pc == nullptr) return Status{};
        for (const auto& [copy, original] : copies.original_of)
            if (const auto sets = shadersets_of.find(original); sets != shadersets_of.end()) shadersets_of.insert_or_assign(copy, std::unordered_set(sets->second));
        uses = emit::read_texture_uses({units, outside, *ctx.pc, *ctx.quest, shadersets_of, undrawn, in.family_levels});
        std::set<AssetKey> stock;
        for (const u64 name : uses.stock) stock.emplace(texture, name);
        for (const CarryItem& item : outside)
            if (item.key.first == texture && item.outcome == CarryOutcome::Reference && !uses.unread_stock.contains(item.key.second)) stock.insert(item.key);
        for (const Unit& u : units)
            for (const EmitRow& r : u.rows) stock.erase({r.type, r.name});   // the map's own version replaces it
        for (const AssetKey& k : copies.replaced) stock.erase(k);
        stock_textures.assign(stock.begin(), stock.end());

        std::unordered_set<u64> gone_levels;
        const auto leave_out = [&](Unit& u, std::string reason) -> Status {
            ConversionEntry e = detail::make_entry("QS.TEX.UNUSED", Family::F7, emit::subject_of(u, in.name_of), u.rows.front(),
                                                   id_name(u.rows.front().name, IdKind::Texture), "", std::move(reason), false);
            u.rows.clear();
            return report.add(std::move(e));
        };
        for (Unit& u : units) {
            if (u.family != Family::F7 || u.native || u.rows.empty() || u.rows.front().type == packfile) continue;
            const auto row = std::ranges::find(u.rows, texture, &EmitRow::type);
            if (row == u.rows.end() || !uses.unused.contains(row->name)) continue;
            for (const u64 level : emit::streamed_levels_of(row->bytes)) gone_levels.insert(level);
            if (Status s = leave_out(u, "its Quest materials do not read it, or only PC effects use it"); !s.ok()) return s;
        }
        for (Unit& u : units)
            if (u.family == Family::F7 && !u.rows.empty() && u.rows.front().type == packfile && gone_levels.contains(u.rows.front().name))
                if (Status s = leave_out(u, "its texture is left out"); !s.ok()) return s;
        return Status{};
    }

    Status run_textures() {
        claim_streamed_levels();
        count_native_textures();
        count_stock_textures();
        std::vector<std::size_t> at;
        std::vector<EmitGroup> groups;
        for (std::size_t i = 0; i < units.size(); ++i)
            if (units[i].family == Family::F7 && !units[i].native && !units[i].rows.empty()) {
                at.push_back(i);
                groups.push_back(std::move(units[i].rows));
            }
        if (opt.progress != nullptr) opt.progress->textures_total.store(static_cast<u32>(groups.size()));
        std::vector<u64> probe_sets;
        for (const Unit& u : units)
            for (const EmitRow& r : u.rows)
                if (u.family == Family::F8 && !emit::is_sidecar_type(r.type) && small_diff_kind(r.type) == SmallDiffKind::ReflectionProbe)
                    probe_sets.push_back(r.name);
        TextureStepInputs ti;
        ti.encode.overrides = &in.plan.textures;
        ti.probe_sets = probe_sets;
        ti.lightmap_sets = &uses.lightmap_sets;
        ti.light_map_facing = &facing;
        ti.unused = &uses.unused;
        ti.encode.cache = opt.texture_cache;
        ti.texture_max_dim = in.plan.budget.texture_max_dim;
        ti.workers = opt.texture_workers;
        ti.progress = opt.progress;
        ti.mode = opt.mode;
        ti.read_streamed_level = [this](u64 level) { return read_stock_level(level); };
        if (opt.mode == EmitMode::Full && !opt.spill_dir.empty()) {
            parked = std::make_unique<ParkedRows>(opt.spill_dir);
            ti.park = [this](EmitRow& row) { return parked->park(row); };
        }
        const Status s = run_texture_steps(groups, ectx, report, ti, budget_textures);
        for (std::size_t j = 0; j < at.size(); ++j) units[at[j]].rows = std::move(groups[j]);
        if (!s.ok()) return s;
        return bind_default_textures();
    }

    // A texture F7 dropped as unreadable keeps its name, and the materials binding it now find the Quest default
    // texture's rows under that name (QUEST_EXPORT_DESIGN §4 C1, edge cases).
    Status bind_default_textures() {
        const u64 texture = emit::win10_type("cgtextureresource");
        const u64 texture_gpu = detail::family_type_hash("cgtextureresource", true);
        for (Unit& u : units) {
            if (u.family != Family::F7 || u.native || !u.rows.empty() || u.inputs.empty()) continue;
            const bool unreadable = std::ranges::any_of(report.entries(), [&](const ConversionEntry& e) {
                return e.rule == "QS.TEX.UNREADABLE" && e.name == u.inputs.front().second;
            });
            if (!unreadable) continue;
            if (ctx.quest == nullptr || ctx.quest_default_texture == 0)
                return stop("QUEST.EMIT.CONTEXT", "the Quest default texture is unknown, so a dropped texture's bindings would dangle", emit::subject_of(u, in.name_of));
            for (const u64 win10 : {texture, texture_gpu}) {
                const std::optional<u64> android = emit::android_type(win10);
                if (!android || !ctx.quest->has(*android, ctx.quest_default_texture)) continue;
                Result<std::vector<u8>> bytes = ctx.quest->read(*android, ctx.quest_default_texture);
                if (!bytes.ok()) return Status(std::vector<Diagnostic>(bytes.diagnostics().begin(), bytes.diagnostics().end()));
                u.quest_rows.push_back(EmitRow{*android, u.inputs.front().second, std::move(bytes.value())});
            }
            u.cause = "STANDIN";
        }
        return Status{};
    }

    Status run_small_diffs() {
        ProbeStepInputs pi;
        pi.encode.overrides = &in.plan.textures;
        pi.encode.cache = opt.texture_cache;
        pi.encode.cancel = opt.progress ? &opt.progress->cancel : nullptr;
        pi.mode = opt.mode;
        return for_family(units, {Family::F8, Family::F11, Family::F12}, [&](Unit& u) -> Status {
            Result<u64> bytes = emit::run_small_diff_unit(u, ectx, report, pi, in.name_of);
            if (!bytes.ok()) return Status(std::vector<Diagnostic>(bytes.diagnostics().begin(), bytes.diagnostics().end()));
            probe_bytes += bytes.value();
            return Status{};
        });
    }

    Status run_graphics() {
        EmitGroup level;
        std::vector<std::size_t> from;
        for (std::size_t i = 0; i < units.size(); ++i)
            if ((units[i].family == Family::F9 || units[i].family == Family::F10) && !units[i].native && !units[i].reference) {
                from.push_back(i);
                for (EmitRow& r : units[i].rows) level.push_back(std::move(r));
                units[i].rows.clear();
            }
        if (level.empty()) return Status{};
        const GraphicsStepOptions graphics_options{in.plan.keep_all_lights, scene_light_origins(in.plan.doc, in.name_of, in.script_lights),
                                                  level_row.second};
        const Status s = run_graphics_steps(level, ectx, report, ctx.graphics, in.level_name, graphics_options);
        for (EmitRow& r : level) {
            const std::optional<Family> f = quest_family_of(r.type);
            const auto home = std::ranges::find_if(from, [&](std::size_t i) {
                return units[i].family == f && std::ranges::any_of(units[i].inputs, [&](const AssetKey& k) { return k.second == r.name; });
            });
            if (home != from.end()) {
                units[*home].rows.push_back(std::move(r));
            } else {
                Unit u{.family = f.value_or(Family::F9), .cause = "F15"};
                u.rows.push_back(std::move(r));
                units.push_back(std::move(u));
            }
        }
        return s;
    }

    // P4's contract: a module keeps the stub and adds the Android module; a QS.F4.SCRIPT_DROPPED entry drops the stub;
    // a stock script the Quest stock holds is carried by reference.
    Status leave_out_missing_script_rows() {
        const QuestPresence presence = ctx.presence();
        const std::optional<u64> stub = emit::android_type(emit::win10_type("CScriptResource"));
        if (!presence || !stub) return Status{};
        std::unordered_set<u64> built;
        for (const QuestScriptModule& m : in.scripts) built.insert(m.asset);
        return emit::leave_out_missing_script_rows(units, [&](u64 script) { return built.contains(script) || presence(*stub, script); });
    }

    Status run_scripts() {
        const u64 stub_type = emit::win10_type("CScriptResource");
        const u64 container = emit::win10_type("StreamingScript");
        const std::optional<u64> container_android = emit::android_type(container);
        if (!container_android) return stop("QUEST.EMIT.NO_SWAP", "StreamingScript has no Android type", in.level_name);
        std::unordered_map<u64, const QuestScriptModule*> modules;
        for (const QuestScriptModule& m : in.scripts) modules.emplace(m.asset, &m);
        const QuestPresence presence = ctx.presence();
        const std::optional<u64> stub_android = emit::android_type(stub_type);

        std::set<u64> placed;
        if (Status s = for_family(units, {Family::F4}, [&](Unit& u) -> Status {
                const u64 name = u.inputs.front().second;
                if (const auto m = modules.find(name); m != modules.end()) {
                    // A map ships its module beside the package: only the stub is a row, and the module is added below.
                    if (std::erase_if(u.rows, [&](const EmitRow& r) { return r.type == container; }) == 0) return Status{};
                    u.quest_rows.push_back(EmitRow{*container_android, name, m->second->resource});
                    u.cause = "SCRIPT";
                    placed.insert(name);
                    return Status{};
                }
                const bool quest_has = stub_android && presence && presence(*stub_android, name);
                // A script whose rebuild ran out of time still runs as the game made it, where Quest has it.
                const bool dropped = std::ranges::any_of(report.entries(), [&](const ConversionEntry& e) {
                    return e.name == name && (e.rule == "QS.F4.SCRIPT_DROPPED" || (e.rule == "QS.F4.SCRIPT_TIMED_OUT" && !quest_has));
                });
                if (dropped) {
                    u.rows.clear();
                    return Status{};
                }
                if (quest_has) {
                    u.reference = true;
                    return Status{};
                }
                const auto stub = std::ranges::find_if(u.rows, [&](const EmitRow& r) { return r.type == stub_type; });
                EmitRow keyed = stub != u.rows.end() ? *stub : EmitRow{stub_type, name, {}};
                ConversionEntry e = detail::make_entry("QS.F4.SCRIPT_DROPPED", Family::F4, emit::subject_of(u, in.name_of), keyed, id_name(name, IdKind::Asset), "",
                                                       "no Android module was built for it and the Quest stock does not hold it", false);
                if (Status s = report.add(std::move(e)); !s.ok()) return s;
                u.rows.clear();
                return Status{};
            });
            !s.ok())
            return s;
        for (const QuestScriptModule& m : in.scripts) {
            if (placed.contains(m.asset)) continue;
            Unit u{.family = Family::F4, .cause = "SCRIPT"};
            u.quest_rows.push_back(EmitRow{*container_android, m.asset, m.resource});
            units.push_back(std::move(u));
        }
        return Status{};
    }

    // apply_texture_cap names each streamed level it removes; the ledger needs an entry keyed to that level.
    Status report_capped_levels(const Unit& u, const Status& capped, u32 to_dim) {
        const u64 packfile = emit::win10_type("RawTexturePackfile");
        for (const Diagnostic& d : capped.diagnostics()) {
            if (d.code != "QUEST.TEXTURE.CAP_DROPPED_LEVEL") continue;
            u64 level = d.subject_id;
            std::string_view legacy = d.subject;   // a producer without subject_id spells the level in hex
            if (legacy.starts_with("0x")) legacy.remove_prefix(2);
            if (level == 0 && std::from_chars(legacy.data(), legacy.data() + legacy.size(), level, 16).ec != std::errc{})
                return stop("QUEST.EMIT.REPORT.DEFECT", "the texture budget left out a streamed level it did not name", emit::subject_of(u, in.name_of));
            const EmitRow keyed{packfile, level, {}};
            ConversionEntry e = detail::make_entry("QS.BUDGET.TEXTURE_CAP", Family::F7, emit::subject_of(u, in.name_of), keyed, "streamed level " + id_name(level, IdKind::Texture),
                                                   "left out", "the Quest texture budget capped the texture at " + std::to_string(to_dim) + " px", false);
            if (Status s = report.add(std::move(e)); !s.ok()) return s;
        }
        return Status{};
    }

    void describe_budget_textures(BudgetInput& input) const {
        std::unordered_set<u64> owner_set;
        for (const auto& [text, row] : in.plan.textures) {
            std::string_view digits = text;
            if (digits.starts_with("0x")) digits.remove_prefix(2);
            u64 name = 0;
            if (std::from_chars(digits.data(), digits.data() + digits.size(), name, 16).ec == std::errc{}) owner_set.insert(name);
        }
        std::set<AssetKey> here;
        for (BudgetTexture& t : input.textures) {
            const u64 name = t.key.second;
            here.insert(t.key);
            if (const auto original = copies.original_of.find(name); original != copies.original_of.end()) t.name = id_name(original->second, IdKind::Texture);
            t.user_sized |= owner_set.contains(name);
            if (const auto u = uses.used.find(name); u != uses.used.end()) t.use = u->second;
            if (const auto s = uses.smallest_scale.find(name); s != uses.smallest_scale.end())
                t.pixels_per_metre = static_cast<float>(std::max(t.width, t.height)) / std::sqrt(s->second);
            if (in.shipped_textures == nullptr) continue;
            if (const auto s = in.shipped_textures->find(t.key); s != in.shipped_textures->end()) t.shipped = s->second;
        }
        add_later_levels(input, in.later_levels, in.shipped_textures);
        input.family_bytes = in.shipped_fixed_bytes;
        if (in.shipped_textures == nullptr) return;
        for (const auto& [key, texture] : *in.shipped_textures)
            if (!here.contains(key)) input.family_bytes += texture.bytes;
    }

    // A texture's PC rows again, for a second encode: the texture step freed the units' copies.
    Result<EmitGroup> source_rows(const std::map<AssetKey, std::span<const u8>>& pc_rows, u64 name) {
        const u64 texture = emit::win10_type("cgtextureresource"), packfile = emit::win10_type("RawTexturePackfile");
        EmitGroup rows;
        for (const u64 type : {texture, detail::family_type_hash("cgtextureresource", true)}) {
            if (const auto own = pc_rows.find({type, name}); own != pc_rows.end()) {
                rows.push_back(EmitRow{type, name, std::vector<u8>(own->second.begin(), own->second.end())});
                continue;
            }
            const u64               original = copies.original(name);
            Result<std::vector<u8>> stock = ctx.pc->read(type, original);
            if (!stock.ok()) return std::vector<Diagnostic>(stock.diagnostics().begin(), stock.diagnostics().end());
            if (type == texture && original != name) (void)emit::rename_streamed_levels(stock.value());
            rows.push_back(EmitRow{type, name, std::move(stock.value())});
        }
        for (const u64 level : emit::streamed_levels_of(rows.front().bytes)) {
            const auto own = pc_rows.find({packfile, level});   // else empty: read_streamed_level brings it
            rows.push_back(EmitRow{packfile, level, own == pc_rows.end() ? std::vector<u8>{} : std::vector<u8>(own->second.begin(), own->second.end())});
        }
        return rows;
    }

    // The steps that change a texture's compression: each is encoded again from its PC pixels, once, at its final format and
    // size. One that will not encode again keeps its first form, and the plan no longer claims it.
    Status encode_smaller(BudgetPlan& plan, const std::map<AssetKey, Unit*>& unit_of) {
        std::map<AssetKey, std::span<const u8>> pc_rows;
        std::size_t                             at = 0;
        for (const IndexEntry& e : in.pc.index()) {
            pc_rows.emplace(AssetKey{static_cast<u64>(e.type), static_cast<u64>(e.name)}, in.pc.bytes().subspan(at, e.bytes));
            at += e.bytes;
        }
        constexpr u64         kBatchBytes = u64{512} << 20;   // PC rows held at once; a level's textures can be gigabytes
        SmallerBatch          batch;
        u64                   held = 0;
        std::set<AssetKey>    failed;
        for (const TextureStep& step : plan.textures) {
            if (!step.recompressed() || !unit_of.contains(step.key)) continue;
            Result<EmitGroup> rows = source_rows(pc_rows, step.key.second);
            if (!rows.ok()) return Status(std::vector<Diagnostic>(rows.diagnostics().begin(), rows.diagnostics().end()));
            for (const EmitRow& r : rows.value()) held += r.bytes.size();
            batch.groups.push_back(std::move(rows.value()));
            batch.keys.push_back(step.key);
            char hex[24];
            std::snprintf(hex, sizeof hex, "0x%016llX", static_cast<unsigned long long>(step.key.second));
            batch.smaller[hex] = QuestTextureOverride{step.to_footprint, step.to_dim < step.from_dim ? step.to_dim : 0};
            if (held < kBatchBytes) continue;
            if (Status s = encode_batch(batch, unit_of, failed); !s.ok()) return s;
            batch = {};
            held = 0;
        }
        if (Status s = encode_batch(batch, unit_of, failed); !s.ok()) return s;
        std::erase_if(plan.textures, [&](const TextureStep& step) {
            if (!failed.contains(step.key)) return false;
            plan.texture_bytes += step.from_bytes - step.to_bytes;
            return true;
        });
        return Status{};
    }

    struct SmallerBatch {
        std::vector<EmitGroup> groups;
        std::vector<AssetKey>  keys;   // the texture of each group
        QuestTextureOverrides  smaller;
    };

    Status encode_batch(SmallerBatch& batch, const std::map<AssetKey, Unit*>& unit_of, std::set<AssetKey>& failed) {
        auto& [groups, keys, smaller] = batch;
        if (groups.empty()) return Status{};
        TextureStepInputs ti;
        ti.encode.overrides = &smaller;
        ti.encode.cache = opt.texture_cache;
        ti.workers = opt.texture_workers;
        ti.progress = opt.progress;
        ti.mode = opt.mode;
        ti.read_streamed_level = [this](u64 level) { return read_stock_level(level); };
        if (parked) ti.park = [this](EmitRow& row) { return parked->replace(row); };
        ConversionReport           notes;   // report_budget names each texture; only the levels left out are taken from here
        std::vector<BudgetTexture> sizes;
        if (Status s = run_texture_steps(groups, ectx, notes, ti, sizes); !s.ok()) return s;
        set_phase(opt, EmitPhase::Converting);

        const u64          texture = emit::win10_type("cgtextureresource"), packfile = emit::win10_type("RawTexturePackfile");
        std::set<AssetKey> had;
        for (std::size_t i = 0; i < groups.size(); ++i) {
            if (std::ranges::none_of(groups[i], [&](const EmitRow& r) { return r.type == texture; })) {
                failed.insert(keys[i]);
                continue;
            }
            std::vector<EmitRow>& rows = unit_of.at(keys[i])->rows;
            for (const EmitRow& r : rows)
                if (r.type == packfile) had.emplace(r.type, r.name);
            std::erase_if(rows, [&](const EmitRow& r) { return r.type == packfile || r.name == keys[i].second; });
            for (EmitRow& r : groups[i]) rows.push_back(std::move(r));
        }
        for (const ConversionEntry& e : notes.entries())
            if (e.step == Step::Converted && had.contains({e.type, e.name}))
                if (Status s = report.add(e); !s.ok()) return s;
        return Status{};
    }

    Status apply_texture_plan(BudgetPlan& plan) {
        std::map<AssetKey, Unit*> unit_of;
        for (Unit& u : units)
            if (u.family == Family::F7 && !u.native && !u.rows.empty())
                for (const AssetKey& k : u.inputs) unit_of.emplace(k, &u);
        if (Status s = encode_smaller(plan, unit_of); !s.ok()) return s;
        for (const TextureStep& step : plan.textures) {
            const auto found = unit_of.find(step.key);
            if (step.recompressed() || found == unit_of.end()) continue;
            Unit& u = *found->second;
            if (parked)
                for (EmitRow& r : u.rows)
                    if (Status back = parked->restore(r); !back.ok()) return back;
            Status s = apply_texture_cap(u.rows, step.to_dim);
            if (!s.ok()) return s;
            if (Status e = report_capped_levels(u, s, step.to_dim); !e.ok()) return e;
            if (parked)
                for (EmitRow& r : u.rows)
                    if (Status away = parked->park(r); !away.ok()) return away;
        }
        return Status{};
    }

    Status run_budget() {
        BudgetInput input;
        input.textures = budget_textures;
        describe_budget_textures(input);
        const std::vector<ActorModel> actors = emit::actor_models(units);
        input.meshes = emit::budget_meshes(units);
        input.instances = actors.size();
        input.probe_bytes = probe_bytes;
        for (const Unit& u : units) {
            std::vector<BudgetRow> rows;
            for (const EmitRow& row : u.rows) rows.push_back({row.type, &row.bytes});
            count_budget_rows(input, rows);
        }
        apply_lod_bias(input.meshes, in.plan, actors);
        if (opt.mode == EmitMode::Plan) demand = LevelDemand{input.textures, probe_bytes, input.mesh_bytes, {}};
        for (const Unit& u : units)
            for (const EmitRow& r : u.rows)
                if (r.type == emit::win10_type("CGInstancedModelResource") || r.type == emit::win10_type("CGMaterialResource")) demand.shared_names.push_back(r.name);
        BudgetPlan plan = plan_budget(input, ctx.budget, in.plan.budget);
        if (opt.mode == EmitMode::Full)
            if (Status s = apply_texture_plan(plan); !s.ok()) return s;
        for (const BudgetTexture& t : input.textures) {
            u64 bytes = 0;
            for (const u64 level : t.level_bytes) bytes += level;
            shipped[t.key] = ShippedTexture{std::nullopt, std::max(t.width, t.height), bytes, t.name};
        }
        for (const TextureStep& step : plan.textures)
            shipped[step.key] = ShippedTexture{step.recompressed() ? std::optional(step.to_footprint) : std::nullopt, step.to_dim, step.to_bytes, step.name};
        // No mesh re-encoder exists for Quest yet, so a ladder mesh step is never claimed as applied: its triangles
        // stay counted and report_budget reports the residual as QS.BUDGET.HEAVY.
        for (const MeshStep& m : plan.meshes) plan.triangles += m.from_triangles - m.to_triangles;
        plan.meshes.clear();
        for (const BudgetTexture& t : input.textures) cost.textures.push_back({t.name, shipped.at(t.key).bytes});
        for (const BudgetMesh& m : input.meshes) cost.models.push_back({m.name, m.triangles});
        cost.textures = heaviest_items(std::move(cost.textures));
        if (!plan.more_levels && in.shipped_textures != nullptr) plan.largest = largest_of_map();
        cost.models = heaviest_items(std::move(cost.models));
        cost.plan = std::move(plan);
        return report_budget(cost.plan, ctx.budget, in.level_name, report);
    }

    std::vector<std::string> largest_of_map() const {
        ShippedTextures all = shipped;
        all.insert(in.shipped_textures->begin(), in.shipped_textures->end());
        std::vector<CostItem> items;
        for (auto& [key, t] : all) items.push_back({t.name, t.bytes});
        std::vector<std::string> names;
        for (CostItem& item : heaviest_items(std::move(items)))
            if (names.size() < 3) names.push_back(std::move(item.name));
        return names;
    }

    SpecId layout_of(const EmitRow& r) const {
        if (const std::optional<Win10Key> w = to_win10(AndroidKey{r.type, r.name}))
            if (const auto it = layouts.find({w->type, w->name}); it != layouts.end()) return it->second;
        return SpecId{};
    }

    // A level's rows can be gigabytes: they move into the builder, or into the spill file in seal_package's order,
    // and either is done with them before the census runs.
    Result<QuestPackage> seal_rows(std::vector<EmitRow> rows) {
        const auto size_of = [this](const EmitRow& r) {
            const std::optional<std::size_t> parked_size = parked ? parked->size_of(r) : std::nullopt;
            return parked_size.value_or(r.bytes.size());
        };
        for (const EmitRow& r : rows)
            if (size_of(r) > 0xFFFFFFFFull)
                return std::vector<Diagnostic>{{Severity::Blocking, "QUEST.EMIT.TOO_LARGE", "a Quest row is larger than a package entry can hold", id_name(r.name, IdKind::Asset), std::nullopt, r.name, IdKind::Asset}};
        if (opt.spill_dir.empty()) {
            BuilderState builder;
            builder.artifacts.reserve(rows.size());
            for (EmitRow& r : rows)
                builder.artifacts.push_back({static_cast<ResourceTypeHash>(r.type), static_cast<ResourceNameHash>(r.name), layout_of(r), std::move(r.bytes)});
            Result<Package> sealed = seal_package(builder);
            if (!sealed.ok()) return std::vector<Diagnostic>(sealed.diagnostics().begin(), sealed.diagnostics().end());
            return QuestPackage(std::move(sealed.value()));
        }
        if (rows.empty())
            return std::vector<Diagnostic>{{Severity::Blocking, "ASM.PACKAGE.EMPTY",
                                            "the assembler produced no artifacts; a package with no entries is not a level", {}, {}}};
        std::ranges::stable_sort(rows, [](const EmitRow& a, const EmitRow& b) {
            return a.type != b.type ? signed64_less(a.type, b.type) : signed64_less(a.name, b.name);
        });
        std::vector<IndexEntry> index;
        index.reserve(rows.size());
        for (const EmitRow& r : rows)
            index.push_back({static_cast<ResourceTypeHash>(r.type), static_cast<ResourceNameHash>(r.name), layout_of(r), static_cast<u32>(size_of(r))});
        Result<std::shared_ptr<const SpilledRows>> file = SpilledRows::write(opt.spill_dir, rows, parked.get());
        parked.reset();
        if (!file.ok()) return std::vector<Diagnostic>(file.diagnostics().begin(), file.diagnostics().end());
        return QuestPackage(std::move(index), std::move(file.value()));
    }

    Result<QuestEmitOutput> finish(std::vector<LedgerRow> ledger, std::vector<AssetKey> quest_load_list) {
        std::vector<std::pair<AssetKey, AssetKey>> stock_replaced;
        const std::optional<u64> level_android = emit::android_type(level_row.first);
        const u64 quest_name = static_cast<u64>(rad_hash(in.quest_level_name));
        const QuestPresence presence = ctx.presence();
        const bool replaces = level_android && !in.quest_level_name.empty() && quest_name != level_row.second && presence && presence(*level_android, quest_name);
        if (replaces) {
            EmitRow keyed{level_row.first, level_row.second, {}};
            ConversionEntry e = detail::make_entry("QS.F15.STOCK_REPLACED", Family::F15, in.level_name, keyed, in.level_name, in.quest_level_name,
                                                   "the headset loads your level under the stock level's name", false);
            if (Status s = report.add(std::move(e)); !s.ok()) return std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end());
        }

        if (opt.mode == EmitMode::Plan) {
            if (replaces) stock_replaced.emplace_back(AssetKey{*level_android, quest_name}, AssetKey{*level_android, level_row.second});
            Result<Package> empty = empty_package();
            if (!empty.ok()) return std::vector<Diagnostic>(empty.diagnostics().begin(), empty.diagnostics().end());
            return QuestEmitOutput{std::move(empty.value()), std::move(ledger), std::move(quest_load_list), std::move(stock_replaced)};
        }

        Result<std::vector<EmitRow>> rows = emit::retype_units(std::move(units));
        if (!rows.ok()) return std::vector<Diagnostic>(rows.diagnostics().begin(), rows.diagnostics().end());
        // The engine loads the level's tables by the level's name, so each one the stock level has is replaced, not the root alone.
        if (replaces)
            for (const EmitRow& r : rows.value())
                if (r.name == level_row.second && presence(r.type, quest_name)) stock_replaced.emplace_back(AssetKey{r.type, quest_name}, AssetKey{r.type, r.name});
        Result<QuestPackage> sealed = seal_rows(std::move(rows.value()));
        if (!sealed.ok()) return std::vector<Diagnostic>(sealed.diagnostics().begin(), sealed.diagnostics().end());

        std::vector<AssetKey> quest_index;
        for (const IndexEntry& e : sealed.value().index()) quest_index.emplace_back(static_cast<u64>(e.type), static_cast<u64>(e.name));
        const CensusInput census{in.pc.index(), carry, quest_index, ledger, report, presence, level_row};
        std::vector<Diagnostic> defects;
        for (std::string& line : census_export(census))
            defects.push_back({Severity::Blocking, "QUEST.EMIT.CENSUS", std::move(line), in.level_name, std::nullopt});
        if (!defects.empty()) return defects;
        return QuestEmitOutput{std::move(sealed.value()), std::move(ledger), std::move(quest_load_list), std::move(stock_replaced)};
    }

    Result<QuestEmitOutput> run() {
        const auto fail = [&](const Status& s) { return Result<QuestEmitOutput>(std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end())); };
        set_phase(opt, EmitPhase::Converting);
        if (Status s = read_package(); !s.ok()) return fail(s);
        if (Status s = run_carry(); !s.ok()) return fail(s);
        emit::apply_natives(units, in.natives);
        remember_pc_rows();
        if (ctx.pc != nullptr) facing = emit::light_map_facing(units, *ctx.pc);   // before any step changes a PC row

        CarryInputs ci;
        ci.twins = &ctx.twins;
        const auto statics = emit::static_models(units);
        ci.static_model_of = [&statics](u64 actor, u32 slot) -> std::optional<u64> {
            const auto a = statics.find(actor);
            if (a == statics.end()) return std::nullopt;
            const auto s = a->second.find(slot);
            return s == a->second.end() ? std::nullopt : std::optional<u64>(s->second.model);
        };
        ci.placements = &placements;
        ci.project_banks = in.project_banks;
        ci.quest_wwise_ids = ctx.quest_wwise_ids;
        ci.runtime = in.runtime;
        std::vector<const EmitRow*> level_rows;   // read once here: the events each bank keeps are the ones the level names
        for (const Unit& u : units)
            for (const EmitRow& r : u.rows) level_rows.push_back(&r);
        ci.referenced_events = level_referenced_events(level_rows);

        const std::initializer_list<std::function<Status()>> steps = {
            [&] { return for_family(units, {Family::F1}, [&](Unit& u) { return emit::run_f1(u, ctx.classes, report, in.name_of); }); },
            [&] {
                return for_family(units, {Family::F2, Family::F3, Family::F5s, Family::F13, Family::F14},
                                  [&](Unit& u) { return emit::run_carry_family(u, ectx, report, ci, combat_ports(), in.name_of); });
            },
            // Before the graphics step, so a decal table is never reported kept and then left out.
            [&] { return emit::leave_out_typeless(units, in.runtime, report, in.level_name); },
            [&] { return run_materials(); },
            [&] { return copy_large_pictures(); },
            [&] { return leave_out_unused_textures(); },
            [&] { return emit::leave_out_shaders(units, report, in.name_of); },
            [&] { return carry_streamed_levels(); },
            [&] {
                set_phase(opt, EmitPhase::Textures);
                return run_textures();
            },
            [&] {
                set_phase(opt, EmitPhase::Converting);
                return emit::apply_model_rows(units, placements, in.plan, report);
            },
            [&] { return run_small_diffs(); },
            [&] { return run_graphics(); },
            [&] { return run_scripts(); },
            [&] { return leave_out_missing_script_rows(); },
            [&] { return run_budget(); },
            [&] { return emit::leave_out_typeless(units, in.runtime, report, in.level_name); },   // rows the later steps added
        };
        for (const std::function<Status()>& step : steps) {
            if (Status s = check_cancel(); !s.ok()) return fail(s);
            if (Status s = step(); !s.ok()) return fail(s);
        }

        set_phase(opt, EmitPhase::Packaging);
        std::set<AssetKey> written;   // across units: the texture step moves streamed levels into their texture's unit
        for (const Unit& u : units)
            for (const EmitRow& r : u.rows) written.emplace(r.type, r.name);
        std::set<AssetKey> dropped;
        for (const Unit& u : units)
            if (!u.native && !u.reference)
                for (const AssetKey& k : u.inputs)
                    if (!written.contains(k)) dropped.insert(k);
        for (const CarryItem& item : outside)
            if (item.outcome == CarryOutcome::Dropped) dropped.insert(item.key);
        dropped.insert(copies.replaced.begin(), copies.replaced.end());   // the level loads the copies instead
        std::vector<AssetKey> stock_rows = stock_textures;
        stock_rows.insert(stock_rows.end(), copies.listed.begin(), copies.listed.end());
        for (const u64 name : stock_shadersets) stock_rows.emplace_back(emit::win10_type("CGShaderSetResource"), name);
        Result<emit::PackagingResult> packaging = emit::rebuild_packaging(units, dropped, report, in.level_name, stock_rows);
        if (!packaging.ok()) return std::vector<Diagnostic>(packaging.diagnostics().begin(), packaging.diagnostics().end());
        if (Status s = check_cancel(); !s.ok()) return fail(s);

        if (Status s = emit::report_left_out_companions(units, written, report); !s.ok()) return fail(s);
        report.key_level_wide(level_row.first, level_row.second);
        Result<std::vector<LedgerRow>> ledger = emit::build_ledger(units, outside, report, ledger_facts);
        if (!ledger.ok()) return std::vector<Diagnostic>(ledger.diagnostics().begin(), ledger.diagnostics().end());
        Result<QuestEmitOutput> out = finish(std::move(ledger.value()), std::move(packaging.value().quest_load_list));
        if (out.ok()) {
            out.value().textures = std::move(shipped);
            out.value().cost = std::move(cost);
            out.value().demand = std::move(demand);
            set_phase(opt, EmitPhase::Done);
        }
        return out;
    }
};

}  // namespace

Result<QuestEmitOutput> emit_quest(const QuestEmitInput& in, const QuestExportContext& ctx, const QuestEmitOptions& opt,
                                   ConversionReport& report) {
    std::unordered_map<u64, u64> copy_of;
    Result<QuestEmitOutput> out = [&]() -> Result<QuestEmitOutput> {
        if (ctx.pc_stock == nullptr || ctx.quest_stock == nullptr || ctx.quest_corpus == nullptr || ctx.roster == nullptr || ctx.pc == nullptr ||
            ctx.pc_graph == nullptr)
            return std::vector<Diagnostic>{{Severity::Blocking, "QUEST.EMIT.CONTEXT",
                                            "the Quest export context is incomplete; reload the Quest data folder and export again", in.level_name, std::nullopt}};
        Emitter e{in, ctx, opt, report, ctx.emit_context()};
        Result<QuestEmitOutput> made = e.run();
        copy_of = std::move(e.copies.original_of);
        return made;
    }();
    for (const Diagnostic& d : out.diagnostics())
        if (d.severity == Severity::Blocking) report.hard_stop(d);
    emit::finish_report(report, [&](u64 id) -> std::string {
        const auto copy = copy_of.find(id);
        const u64  known = copy == copy_of.end() ? id : copy->second;
        std::string name = in.name_of ? in.name_of(known) : std::string{};
        return name.empty() && known != id ? id_name(known, IdKind::Texture) : name;
    });
    return out;
}

Predicted predict_component(u64 win10_type, const GraphicsPolicy& policy) noexcept {
    // Each feature's type hash builds a string, and the preflight predicts thousands of types per run.
    static const std::unordered_map<u64, const GraphicsFeatureInfo*> component_tables = [] {
        std::unordered_map<u64, const GraphicsFeatureInfo*> out;
        for (const GraphicsFeatureInfo& info : graphics_features())
            if (info.source == FeatureSource::ComponentTable) out.try_emplace(graphics_type_hash(info, Platform::Win10), &info);
        return out;
    }();
    if (const auto table = component_tables.find(win10_type); table != component_tables.end()) {
        const GraphicsFeatureInfo& info = *table->second;
        if (policy.features.size() <= static_cast<std::size_t>(info.feature)) return Predicted::Unverified;
        const FeatureStep& step = policy.of(info.feature).step;
        switch (step.step) {
        case Step::Dropped: return Predicted::Dropped;
        case Step::Converted: return Predicted::ReducedOrDropped;
        default: return step.unverified ? Predicted::Unverified : Predicted::Kept;
        }
    }
    const std::optional<Family> f = quest_family_of(win10_type);
    if (!f) return Predicted::Dropped;   // QUEST.EMIT.NO_RULE would stop the export
    if (!emit::quest_type(win10_type)) return Predicted::Dropped;
    switch (*f) {
    case Family::F2:
    case Family::F3:
    case Family::F4: return Predicted::Unverified;
    default: return Predicted::Kept;
    }
}

}  // namespace echo::quest
